// 接线与网络配置：刷机前只改这一个文件。
// 引脚按面包板默认走线，实际接线以 README 的表格为准。
#pragma once

// ---------------- WiFi / 服务端 ----------------
#define WIFI_SSID "your-wifi"
#define WIFI_PASS "your-password"
#define SERVER_HOST "192.168.1.10"   // 运行 run.py 的那台电脑
#define SERVER_PORT 8000

// 教师端开始一次共读后，把机器人端链接里的这两个值抄进来
#define SESSION_ID "replace-with-session-id"
#define SESSION_TOKEN "replace-with-token"

// “页”键抓拍用哪路摄像头：camera:0 = 电脑上的 USB 摄像头
#define CAMERA_URL "camera:0"

// ---------------- 音频：MAX98357A ----------------
#define PIN_I2S_BCLK 4
#define PIN_I2S_LRC 5
#define PIN_I2S_DOUT 6

// ---------------- 麦克风：INMP441（没接就保持 0） ----------------
#define MIC_ENABLED 0
#define PIN_MIC_SCK 7
#define PIN_MIC_WS 15
#define PIN_MIC_SD 16
#define MIC_RECORD_SECONDS 6

// ---------------- 按键：说 / 页 / 停（另一端接 GND） ----------------
#define PIN_BTN_TALK 10
#define PIN_BTN_PAGE 11
#define PIN_BTN_STOP 12
#define LONG_PRESS_MS 800     // 长按“说”= 孩子自由提问

// ---------------- OLED：SSD1306 128x64 I2C ----------------
#define PIN_OLED_SDA 8
#define PIN_OLED_SCL 9
#define OLED_ADDR 0x3C

// 音量：I2S 输出软件衰减（0-100），MAX98357A 的 GAIN 脚决定硬件增益
#define SPEAKER_VOLUME 70
