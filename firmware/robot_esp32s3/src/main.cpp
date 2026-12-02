// ESP32-S3-N16R8 共读机器人固件
// 语音由电脑上的小读服务合成/识别；开发板负责：WiFi、喇叭、三键、OLED 表情。
// 协议：WebSocket /ws/device/<session>?token=...；音频是服务端 WAV（16k 单声道）。
#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WebSocketsClient.h>
#include <ArduinoJson.h>
#include <U8g2lib.h>
#include <Wire.h>
#include <driver/i2s.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include "config.h"

// ---------------- 状态 ----------------
enum FaceState : uint8_t { FACE_IDLE, FACE_LISTEN, FACE_THINK, FACE_TALK, FACE_ERROR, FACE_REST };
static volatile FaceState face = FACE_IDLE;
static volatile bool wsConnected = false;
static volatile bool audioStopFlag = false;
static volatile uint16_t pageNo = 0;
static uint32_t errorUntil = 0;

static QueueHandle_t audioQueue = nullptr;
static QueueHandle_t netQueue = nullptr;

struct AudioJob { char url[192]; };

enum NetKind : uint8_t { NET_SHOOT, NET_UPLOAD };
struct NetJob { uint8_t kind; uint8_t *data; size_t len; bool freeAsk; };

U8G2_SSD1306_128X64_NONAME_F_HW_I2C oled(U8G2_R0, U8X8_PIN_NONE);
WebSocketsClient ws;

// ---------------- 小工具 ----------------
static const char *stateName(FaceState value) {
  switch (value) {
    case FACE_LISTEN: return "LISTEN";
    case FACE_THINK: return "THINK";
    case FACE_TALK: return "TALK";
    case FACE_ERROR: return "ERROR";
    case FACE_REST: return "REST";
    default: return "IDLE";
  }
}

static void enqueueUrl(const char *path) {
  if (!path || !*path || !audioQueue) return;
  AudioJob job = {};
  strlcpy(job.url, path, sizeof(job.url));
  audioStopFlag = true;              // 新的一句优先，旧句子立即让位
  xQueueReset(audioQueue);
  xQueueSend(audioQueue, &job, 0);
}

static void stopAudio() {
  audioStopFlag = true;
  if (audioQueue) xQueueReset(audioQueue);
  face = FACE_IDLE;
}

// ---------------- WAV 播放（I2S → MAX98357A） ----------------
static void i2sOutInit() {
  i2s_config_t cfg = {};
  cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX);
  cfg.sample_rate = 16000;
  cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
  cfg.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT;   // 双声道重复，MAX98357A 才满幅
  cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;   // TX
  cfg.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  cfg.dma_buf_count = 8;
  cfg.dma_buf_len = 512;
  cfg.use_apll = false;
  cfg.tx_desc_auto_clear = true;
  i2s_driver_install(I2S_NUM_0, &cfg, 0, nullptr);
  i2s_pin_config_t pins = {};
  pins.mck_io_num = I2S_PIN_NO_CHANGE;
  pins.bck_io_num = PIN_I2S_BCLK;
  pins.ws_io_num = PIN_I2S_LRC;
  pins.data_out_num = PIN_I2S_DOUT;
  pins.data_in_num = I2S_PIN_NO_CHANGE;
  i2s_set_pin(I2S_NUM_0, &pins);
  i2s_zero_dma_buffer(I2S_NUM_0);
}

static bool readFull(WiFiClient *stream, uint8_t *buffer, size_t length, uint32_t timeoutMs) {
  size_t got = 0;
  uint32_t started = millis();
  while (got < length && millis() - started < timeoutMs) {
    int available = stream->available();
    if (available > 0) {
      int want = min((int)(length - got), available);
      int n = stream->read(buffer + got, want);
      if (n > 0) { got += n; started = millis(); }
    } else if (!stream->connected()) {
      break;
    } else {
      delay(2);
    }
  }
  return got == length;
}

// 把一段 16-bit PCM 以双声道写进 I2S；单声道复制两份，立体声取平均
static void writePcm(const int16_t *samples, size_t count, uint32_t sampleRate) {
  i2s_set_clk(I2S_NUM_0, sampleRate, I2S_BITS_PER_SAMPLE_16BIT, I2S_CHANNEL_STEREO);
  const size_t chunk = 256;
  int16_t stereo[chunk * 2];
  size_t index = 0;
  while (index < count && !audioStopFlag) {
    size_t frames = min(chunk, count - index);
    for (size_t i = 0; i < frames; i++) {
      // 调用方已把双声道平均成单声道，这里只做音量衰减
      int32_t value = samples[index + i] * SPEAKER_VOLUME / 100;
      stereo[i * 2] = (int16_t)value;
      stereo[i * 2 + 1] = (int16_t)value;
    }
    size_t written = 0;
    i2s_write(I2S_NUM_0, stereo, frames * 4, &written, pdMS_TO_TICKS(500));
    index += frames;
  }
}

static void playUrl(const char *path) {
  if (!path || !*path) return;
  String url = String("http://") + SERVER_HOST + ":" + SERVER_PORT + path;
  HTTPClient http;
  http.setTimeout(15000);
  if (!http.begin(url)) { face = FACE_ERROR; return; }
  int code = http.GET();
  if (code != 200) {
    http.end();
    face = FACE_ERROR;
    return;
  }
  WiFiClient *stream = http.getStreamPtr();
  uint8_t riff[12];
  if (!readFull(stream, riff, 12, 5000) || memcmp(riff, "RIFF", 4) != 0) {
    http.end();
    face = FACE_ERROR;
    return;
  }
  uint16_t channels = 1;
  uint16_t bits = 16;
  uint32_t rate = 16000;
  uint32_t dataSize = 0;
  bool haveFmt = false;
  uint32_t started = millis();
  while (millis() - started < 10000) {
    uint8_t chunk[8];
    if (!readFull(stream, chunk, 8, 3000)) break;
    uint32_t size = (uint32_t)chunk[4] | ((uint32_t)chunk[5] << 8) |
                    ((uint32_t)chunk[6] << 16) | ((uint32_t)chunk[7] << 24);
    if (memcmp(chunk, "fmt ", 4) == 0) {
      uint8_t fmt[16] = {};
      readFull(stream, fmt, min((uint32_t)16, size), 3000);
      if (size > 16) {
        uint8_t skip[32];
        size_t left = size - 16;
        while (left) { size_t step = min(sizeof(skip), left); if (!readFull(stream, skip, step, 3000)) break; left -= step; }
      }
      channels = (uint16_t)(fmt[2] | (fmt[3] << 8));
      rate = (uint32_t)fmt[4] | ((uint32_t)fmt[5] << 8) | ((uint32_t)fmt[6] << 16) | ((uint32_t)fmt[7] << 24);
      bits = (uint16_t)(fmt[14] | (fmt[15] << 8));
      haveFmt = true;
      if (bits != 16 || channels < 1 || channels > 2) { http.end(); face = FACE_ERROR; return; }
    } else if (memcmp(chunk, "data", 4) == 0) {
      dataSize = size;
      break;
    } else {
      uint8_t skip[64];
      size_t left = size;
      while (left) { size_t step = min(sizeof(skip), left); if (!readFull(stream, skip, step, 3000)) break; left -= step; }
    }
  }
  if (!haveFmt || dataSize == 0) { http.end(); face = FACE_ERROR; return; }

  face = FACE_TALK;
  int16_t raw[512];
  size_t left = dataSize;
  while (left >= 2 && !audioStopFlag) {
    size_t want = min(sizeof(raw), left);
    if (!readFull(stream, (uint8_t *)raw, want, 8000)) break;
    size_t samples = want / 2;
    if (channels == 2) {
      // 双声道取平均，写单声道
      for (size_t i = 0; i < samples / 2; i++) {
        raw[i] = (int16_t)(((int32_t)raw[i * 2] + raw[i * 2 + 1]) / 2);
      }
      samples /= 2;
    }
    writePcm(raw, samples, rate);
    left -= want;
  }
  // 尾部补零，消掉爆音
  uint8_t silence[256] = {};
  size_t written = 0;
  i2s_write(I2S_NUM_0, silence, sizeof(silence), &written, pdMS_TO_TICKS(200));
  http.end();
  face = FACE_IDLE;
}

static void audioTask(void *) {
  AudioJob job;
  for (;;) {
    if (xQueueReceive(audioQueue, &job, portMAX_DELAY) == pdTRUE) {
      audioStopFlag = false;
      playUrl(job.url);
      face = FACE_IDLE;
    }
  }
}

// ---------------- 网络：抓拍 / 上传语音 ----------------
static String multipartHead(const String &boundary, const char *filename, const char *contentType) {
  String head = "--" + boundary + "\r\n";
  head += "Content-Disposition: form-data; name=\"token\"\r\n\r\n";
  head += SESSION_TOKEN;
  head += "\r\n--" + boundary + "\r\n";
  if (filename) {
    head += "Content-Disposition: form-data; name=\"file\"; filename=\"";
    head += filename;
    head += "\"\r\nContent-Type: ";
    head += contentType;
    head += "\r\n\r\n";
  }
  return head;
}

static void postShoot() {
  String url = String("http://") + SERVER_HOST + ":" + SERVER_PORT +
               "/api/device/" + SESSION_ID + "/shoot";
  String body = String("token=") + SESSION_TOKEN + "&camera=camera%3A0";
  HTTPClient http;
  http.setTimeout(60000);
  if (!http.begin(url)) { face = FACE_ERROR; return; }
  http.addHeader("Content-Type", "application/x-www-form-urlencoded");
  int code = http.POST(body);
  String reply = code > 0 ? http.getString() : "";
  http.end();
  if (code != 200) { face = FACE_ERROR; errorUntil = millis() + 1500; return; }
  DynamicJsonDocument doc(2048);
  if (!deserializeJson(doc, reply)) {
    if (doc["page_no"].is<int>()) pageNo = (uint16_t)doc["page_no"].as<int>();
    if (!(doc["ok"] | false)) { face = FACE_ERROR; errorUntil = millis() + 1500; }
  }
}

static void postAudio(const uint8_t *wav, size_t len, bool freeAsk) {
  String boundary = "----readingai" + String(millis());
  String head = multipartHead(boundary, "voice.wav", "audio/wav");
  String tail = "\r\n--" + boundary + "--\r\n";
  size_t total = head.length() + len + tail.length();
  uint8_t *body = (uint8_t *)heap_caps_malloc(total, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!body) { face = FACE_ERROR; return; }
  memcpy(body, head.c_str(), head.length());
  memcpy(body + head.length(), wav, len);
  memcpy(body + head.length() + len, tail.c_str(), tail.length());

  String url = String("http://") + SERVER_HOST + ":" + SERVER_PORT + "/api/device/" +
               SESSION_ID + (freeAsk ? "/free-audio" : "/listen");
  HTTPClient http;
  http.setTimeout(60000);
  if (!http.begin(url)) { heap_caps_free(body); face = FACE_ERROR; return; }
  http.addHeader("Content-Type", "multipart/form-data; boundary=" + boundary);
  int code = http.POST(body, total);
  http.end();
  heap_caps_free(body);
  if (code != 200) { face = FACE_ERROR; errorUntil = millis() + 1500; }
}

static void netTask(void *) {
  NetJob job;
  for (;;) {
    if (xQueueReceive(netQueue, &job, portMAX_DELAY) == pdTRUE) {
      if (job.kind == NET_SHOOT) {
        face = FACE_THINK;
        postShoot();
      } else if (job.kind == NET_UPLOAD) {
        face = FACE_THINK;
        postAudio(job.data, job.len, job.freeAsk);
        heap_caps_free(job.data);
      }
    }
  }
}

// ---------------- 麦克风（INMP441，可选） ----------------
#if MIC_ENABLED
static bool micInit() {
  i2s_config_t cfg = {};
  cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX);
  cfg.sample_rate = 16000;
  cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT;
  cfg.channel_format = I2S_CHANNEL_FMT_ONLY_LEFT;   // INMP441 的 L/R 接地
  cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;   // RX
  cfg.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  cfg.dma_buf_count = 8;
  cfg.dma_buf_len = 256;
  if (i2s_driver_install(I2S_NUM_1, &cfg, 0, nullptr) != ESP_OK) return false;
  i2s_pin_config_t pins = {};
  pins.mck_io_num = I2S_PIN_NO_CHANGE;
  pins.bck_io_num = PIN_MIC_SCK;
  pins.ws_io_num = PIN_MIC_WS;
  pins.data_out_num = I2S_PIN_NO_CHANGE;
  pins.data_in_num = PIN_MIC_SD;
  return i2s_set_pin(I2S_NUM_1, &pins) == ESP_OK;
}

static void wavHeader(uint8_t *header, uint32_t dataLen, uint32_t rate) {
  uint32_t byteRate = rate * 2;
  memcpy(header, "RIFF", 4);
  uint32_t chunkSize = dataLen + 36;
  memcpy(header + 4, &chunkSize, 4);
  memcpy(header + 8, "WAVEfmt ", 8);
  uint32_t fmtSize = 16;
  memcpy(header + 16, &fmtSize, 4);
  uint16_t pcm = 1, channels = 1, blockAlign = 2, bits = 16;
  memcpy(header + 20, &pcm, 2);
  memcpy(header + 22, &channels, 2);
  memcpy(header + 24, &rate, 4);
  memcpy(header + 28, &byteRate, 4);
  memcpy(header + 32, &blockAlign, 2);
  memcpy(header + 34, &bits, 2);
  memcpy(header + 36, "data", 4);
  memcpy(header + 40, &dataLen, 4);
}

// 按住“说”时阻塞录音；期间继续喂 WS 心跳，避免 6 秒录音把连接判死
static void recordAndUpload(bool freeAsk) {
  size_t maxSamples = 16000 * MIC_RECORD_SECONDS;
  int16_t *samples = (int16_t *)heap_caps_malloc(maxSamples * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!samples) { face = FACE_ERROR; return; }
  face = FACE_LISTEN;
  size_t count = 0;
  uint32_t started = millis();
  int32_t raw[256];
  while (millis() - started < MIC_RECORD_SECONDS * 1000 && digitalRead(PIN_BTN_TALK) == LOW) {
    size_t bytesRead = 0;
    if (i2s_read(I2S_NUM_1, raw, sizeof(raw), &bytesRead, pdMS_TO_TICKS(200)) == ESP_OK) {
      size_t got = bytesRead / 4;
      for (size_t i = 0; i < got && count < maxSamples; i++) {
        int32_t value = raw[i] >> 14;   // INMP441 24 位左对齐，右移补足音量
        if (value > 32767) value = 32767;
        if (value < -32768) value = -32768;
        samples[count++] = (int16_t)value;
      }
    }
    ws.loop();
    delay(1);
  }
  if (count < 1600) {   // 不到 0.1 秒，多半没接麦
    heap_caps_free(samples);
    face = FACE_ERROR;
    errorUntil = millis() + 1500;
    return;
  }
  size_t dataLen = count * 2;
  NetJob job = {};
  job.kind = NET_UPLOAD;
  job.len = dataLen + 44;
  job.freeAsk = freeAsk;
  job.data = (uint8_t *)heap_caps_malloc(job.len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!job.data) { heap_caps_free(samples); face = FACE_ERROR; return; }
  wavHeader(job.data, dataLen, 16000);
  memcpy(job.data + 44, samples, dataLen);
  heap_caps_free(samples);
  if (xQueueSend(netQueue, &job, pdMS_TO_TICKS(200)) != pdTRUE) {
    heap_caps_free(job.data);
    face = FACE_ERROR;
  }
  face = FACE_THINK;
}
#endif

// ---------------- OLED 表情 ----------------
static uint16_t pageFromDoc(JsonDocument &doc) {
  if (doc["page_no"].is<int>()) return (uint16_t)doc["page_no"].as<int>();
  if (doc["data"]["page_no"].is<int>()) return (uint16_t)doc["data"]["page_no"].as<int>();
  return pageNo;
}

static void drawWifiIcon() {
  bool up = WiFi.status() == WL_CONNECTED && wsConnected;
  for (int i = 0; i < 4; i++) {
    int height = 3 + i * 3;
    int x = 112 + i * 4;
    if (up) oled.drawBox(x, 10 - height, 3, height);
    else oled.drawFrame(x, 10 - height, 3, height);
  }
}

static void drawFaceFrame() {
  uint32_t now = millis();
  if (errorUntil && millis() > errorUntil) { errorUntil = 0; if (face == FACE_ERROR) face = FACE_IDLE; }
  oled.clearBuffer();
  oled.setFont(u8g2_font_5x7_tf);

  // 页码 + 连接状态
  oled.setCursor(0, 8);
  oled.print("P");
  oled.print(pageNo);
  drawWifiIcon();

  int leftX = 42, rightX = 86, eyeY = 26;
  bool blink = false;
  if (face == FACE_IDLE) {
    uint32_t phase = now % 3600;
    blink = phase > 3400 && phase < 3530;
  }

  if (face == FACE_REST) {
    oled.drawLine(leftX - 11, eyeY, leftX + 11, eyeY);
    oled.drawLine(rightX - 11, eyeY, rightX + 11, eyeY);
    oled.setCursor(98, 34);
    oled.print("z");
  } else if (face == FACE_ERROR) {
    oled.drawLine(leftX - 9, eyeY - 8, leftX + 9, eyeY + 8);
    oled.drawLine(leftX - 9, eyeY + 8, leftX + 9, eyeY - 8);
    oled.drawLine(rightX - 9, eyeY - 8, rightX + 9, eyeY + 8);
    oled.drawLine(rightX - 9, eyeY + 8, rightX + 9, eyeY - 8);
    oled.drawCircle(64, 52, 9);
  } else if (blink) {
    oled.drawLine(leftX - 10, eyeY, leftX + 10, eyeY);
    oled.drawLine(rightX - 10, eyeY, rightX + 10, eyeY);
  } else {
    int radius = face == FACE_LISTEN ? 12 : 10;
    oled.drawDisc(leftX, eyeY, radius);
    oled.drawDisc(rightX, eyeY, radius);
    int pupilX = 0, pupilY = 0;
    if (face == FACE_THINK) { pupilX = 3; pupilY = -3; }
    if (face == FACE_LISTEN) { pupilY = -2; }
    oled.setDrawColor(0);
    oled.drawDisc(leftX + pupilX, eyeY + pupilY, 4);
    oled.drawDisc(rightX + pupilX, eyeY + pupilY, 4);
    oled.setDrawColor(1);
  }

  // 嘴：说话时张合，思考时小圆点
  if (face == FACE_TALK) {
    int open = 3 + (int)(4 * fabs(sin(now / 90.0)));
    oled.drawDisc(64, 50, open);
  } else if (face == FACE_THINK) {
    int step = (now / 260) % 4;
    for (int i = 0; i < 3; i++) {
      if (i == step) oled.drawDisc(56 + i * 8, 50, 2);
      else oled.drawCircle(56 + i * 8, 50, 2);
    }
  } else if (face == FACE_LISTEN) {
    int radius = 4 + (int)(2 * (1 + sin(now / 180.0)));
    oled.drawCircle(64, 50, radius);
  } else if (face != FACE_ERROR && face != FACE_REST) {
    oled.drawLine(56, 50, 72, 50);
  }

  // 聆听时头部外圈呼吸，孩子能看出“它在等我说话”
  if (face == FACE_LISTEN) {
    int radius = 30 + (int)(4 * (1 + sin(now / 200.0)));
    oled.drawCircle(64, 34, radius);
  }

  oled.sendBuffer();
}

// ---------------- WebSocket ----------------
static void handleEvent(JsonDocument &doc) {
  const char *type = doc["type"] | "";
  if (!strcmp(type, "snapshot")) {
    pageNo = pageFromDoc(doc);
    face = FACE_IDLE;
  } else if (!strcmp(type, "state")) {
    pageNo = pageFromDoc(doc);
    if (face != FACE_TALK) face = FACE_IDLE;
  } else if (!strcmp(type, "page")) {
    pageNo = pageFromDoc(doc);
    enqueueUrl(doc["read"]["audio"]["url"] | "");
  } else if (!strcmp(type, "ask")) {
    pageNo = pageFromDoc(doc);
    face = FACE_LISTEN;
    enqueueUrl(doc["audio"]["url"] | "");
  } else if (!strcmp(type, "reply") || !strcmp(type, "free")) {
    enqueueUrl(doc["audio"]["url"] | "");
  } else if (!strcmp(type, "eye_rest") || !strcmp(type, "remind")) {
    face = FACE_REST;
    enqueueUrl(doc["audio"]["url"] | "");
  } else if (!strcmp(type, "error") || !strcmp(type, "quality")) {
    face = FACE_ERROR;
    errorUntil = millis() + 1600;
  } else if (!strcmp(type, "skipped")) {
    face = FACE_IDLE;
  }
}

static void onWsEvent(WStype_t type, uint8_t *payload, size_t length) {
  if (type == WStype_CONNECTED) {
    wsConnected = true;
    face = FACE_IDLE;
  } else if (type == WStype_DISCONNECTED) {
    wsConnected = false;
    face = FACE_ERROR;
  } else if (type == WStype_TEXT) {
    DynamicJsonDocument doc(6144);
    if (deserializeJson(doc, payload, length)) return;
    handleEvent(doc);
  }
}

// ---------------- 按键 ----------------
struct ButtonState {
  uint8_t pin;
  bool down;
  uint32_t at;
  bool longFired;
};

static ButtonState btnTalk = {PIN_BTN_TALK, false, 0, false};
static ButtonState btnPage = {PIN_BTN_PAGE, false, 0, false};
static ButtonState btnStop = {PIN_BTN_STOP, false, 0, false};

static void pollButtons() {
  uint32_t now = millis();

  bool talk = digitalRead(PIN_BTN_TALK) == LOW;
  if (talk && !btnTalk.down) {
    btnTalk.down = true;
    btnTalk.at = now;
    btnTalk.longFired = false;
#if MIC_ENABLED
    // 按下即开录，松手上传；长按 = 自由提问
    face = FACE_LISTEN;
#endif
  } else if (talk && btnTalk.down && !btnTalk.longFired && now - btnTalk.at >= LONG_PRESS_MS) {
    btnTalk.longFired = true;
  } else if (!talk && btnTalk.down) {
    btnTalk.down = false;
#if MIC_ENABLED
    recordAndUpload(btnTalk.longFired);
#else
    // 没接麦时不给假反馈：闪一下叉眼提示，不假装在听
    face = FACE_ERROR;
    errorUntil = now + 1500;
#endif
  }

  bool page = digitalRead(PIN_BTN_PAGE) == LOW;
  if (page && !btnPage.down) { btnPage.down = true; btnPage.at = now; }
  else if (!page && btnPage.down) {
    btnPage.down = false;
    if (now - btnPage.at >= 40) {
      NetJob job = {};
      job.kind = NET_SHOOT;
      if (xQueueSend(netQueue, &job, pdMS_TO_TICKS(100)) != pdTRUE) {
        face = FACE_ERROR;
        errorUntil = now + 1200;
      } else {
        face = FACE_THINK;
      }
    }
  }

  bool stop = digitalRead(PIN_BTN_STOP) == LOW;
  if (stop && !btnStop.down) { btnStop.down = true; btnStop.at = now; }
  else if (!stop && btnStop.down) {
    btnStop.down = false;
    if (now - btnStop.at >= 40) stopAudio();
  }
}

// ---------------- 启动 ----------------
static bool wifiConnect() {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  uint32_t started = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - started < 20000) {
    delay(200);
    oled.clearBuffer();
    oled.setFont(u8g2_font_5x7_tf);
    oled.setCursor(24, 28);
    oled.print("WiFi ...");
    oled.setCursor(24, 40);
    oled.print(WIFI_SSID);
    oled.sendBuffer();
  }
  return WiFi.status() == WL_CONNECTED;
}

void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println();
  Serial.println("[reading-ai] ESP32-S3 robot booting");

  pinMode(PIN_BTN_TALK, INPUT_PULLUP);
  pinMode(PIN_BTN_PAGE, INPUT_PULLUP);
  pinMode(PIN_BTN_STOP, INPUT_PULLUP);

  Wire.begin(PIN_OLED_SDA, PIN_OLED_SCL);
  Wire.setClock(400000);
  oled.setI2CAddress(OLED_ADDR << 1);
  oled.begin();
  oled.setFont(u8g2_font_6x10_tf);
  oled.clearBuffer();
  oled.drawStr(18, 24, "Reading AI");
  oled.drawStr(18, 40, "ESP32-S3");
  oled.sendBuffer();

  i2sOutInit();
  audioQueue = xQueueCreate(4, sizeof(AudioJob));
  netQueue = xQueueCreate(4, sizeof(NetJob));
  xTaskCreatePinnedToCore(audioTask, "audio", 8192, nullptr, 1, nullptr, 0);
  xTaskCreatePinnedToCore(netTask, "net", 10240, nullptr, 1, nullptr, 1);

#if MIC_ENABLED
  if (!micInit()) Serial.println("[reading-ai] INMP441 init failed");
#endif

  if (!wifiConnect()) {
    face = FACE_ERROR;
    Serial.println("[reading-ai] WiFi failed");
  } else {
    Serial.print("[reading-ai] IP ");
    Serial.println(WiFi.localIP());
    String path = String("/ws/device/") + SESSION_ID + "?token=" + SESSION_TOKEN;
    ws.begin(SERVER_HOST, SERVER_PORT, path.c_str());
    ws.setReconnectInterval(3000);
    ws.enableHeartbeat(15000, 3000, 2);
    ws.onEvent(onWsEvent);
    Serial.println("[reading-ai] WebSocket started");
  }
  Serial.print("[reading-ai] free heap ");
  Serial.println(ESP.getFreeHeap());
  Serial.print("[reading-ai] PSRAM ");
  Serial.println(ESP.getPsramSize());
}

void loop() {
  if (WiFi.status() == WL_CONNECTED) {
    ws.loop();
  } else {
    static uint32_t lastTry = 0;
    if (millis() - lastTry > 5000) { lastTry = millis(); WiFi.reconnect(); }
  }
  pollButtons();
  static uint32_t lastDraw = 0;
  if (millis() - lastDraw > 50) { lastDraw = millis(); drawFaceFrame(); }
  delay(2);
}
