# 小读机器人固件（ESP32-S3-N16R8）

开发板只负责"身体"：联网、放音、三个按键、OLED 表情。
"大脑"都在电脑上的小读服务里（语音合成、变声、识图提问、童言回应、记录）。

- 开发板：ESP32-S3-N16R8（16MB Flash / 8MB PSRAM）
- 功放：MAX98357A（I2S 输入，直接推小喇叭）
- 按键：说 / 页 / 停，另一端一律接 GND
- 屏幕：SSD1306 128x64 OLED（I2C 四针）
- 麦克风：INMP441（可选，先不接也能跑，第一版靠电脑麦克风对话）

## 接线表

| 模块 | 模块引脚 | 接到 ESP32-S3 | 说明 |
| --- | --- | --- | --- |
| MAX98357A | VIN | 5V | 3.3V 也能响但小声 |
| MAX98357A | GND | GND | 共地必须接 |
| MAX98357A | BCLK | GPIO4 | 位时钟 |
| MAX98357A | LRC | GPIO5 | 左右声道时钟 |
| MAX98357A | DIN | GPIO6 | 音频数据 |
| MAX98357A | GAIN | 悬空 | 悬空=9dB，接 GND=12dB |
| 喇叭 | + / - | 功放 + / - | 别短路 |
| OLED | VCC | 3.3V | 不要接 5V |
| OLED | GND | GND | |
| OLED | SDA | GPIO8 | |
| OLED | SCL | GPIO9 | |
| 按键"说" | 一脚 | GPIO10 | 另一脚接 GND |
| 按键"页" | 一脚 | GPIO11 | 另一脚接 GND |
| 按键"停" | 一脚 | GPIO12 | 另一脚接 GND |
| INMP441（可选） | SCK | GPIO7 | 麦克风暂不接 |
| INMP441（可选） | WS | GPIO15 | |
| INMP441（可选） | SD | GPIO16 | |
| INMP441（可选） | L/R | GND | 左声道 |

所有引脚都在 `include/config.h` 里，换线只改这一个文件。

## 三个按键怎么用

| 操作 | 开发板行为 | 电脑端发生什么 |
| --- | --- | --- |
| 按"页" | 眼睛变思考，举摄像头 | 抓拍一页绘本 → 识图 → 生成讲稿和提问 → 返回音频，喇叭读出来 |
| 按住"说"（松手上传） | 睁大眼睛听 | 上传这段录音 → 识别 → 回答 |
| 长按"说"超过 0.8 秒 | 同上 | 走"自由提问"通道：不受讲稿限制，天马行空的问题也能接 |
| 按"停" | 闭嘴 | 立即打断当前播放 |

没接麦克风（`MIC_ENABLED 0`）时，按"说"只会闪一下叉眼表情，不会假装在听。
第一版对话请用电脑浏览器里教师端的"录音"按钮，或直接打字提问。

## 刷机前要改的配置

打开 `include/config.h`，改四处：

1. `WIFI_SSID` / `WIFI_PASS`：园里的 WiFi（必须是 2.4G，ESP32 不支持 5G）。
2. `SERVER_HOST`：运行 `python run.py` 那台电脑的局域网 IP（`ipconfig` 查看）。
3. `SESSION_ID` / `SESSION_TOKEN`：在教师端点"开始共读"后，页面上的"机器人端链接"里能找到，例如
   `http://192.168.1.10:8000/robot?session=abc123&token=xyz789`
   就把 `abc123` 抄到 `SESSION_ID`，`xyz789` 抄到 `SESSION_TOKEN`。
   每次重新开始共读都要换一次。

## 编译与刷机

在项目根目录执行（PlatformIO 已装在 `.venv` 里）：

```bat
:: 只编译，检查代码
.venv\Scripts\python.exe -m platformio run -d firmware/robot_esp32s3

:: 编译并刷进开发板（USB 线插开发板的 USB 口）
.venv\Scripts\python.exe -m platformio run -d firmware/robot_esp32s3 -t upload

:: 看串口日志（WiFi IP、WS 连接、音量）
.venv\Scripts\python.exe -m platformio device monitor -d firmware/robot_esp32s3
```

刷机时如果报 `Failed to connect`：按住开发板 BOOT 键再点一下 RST，然后松开 BOOT 重试。

## OLED 表情对照

| 表情 | 什么时候 | 画的是什么 |
| --- | --- | --- |
| 待机 | 平时 | 大眼睛偶尔眨一下，左上角页码 P0，右上角 WiFi 格 |
| 聆听 | 收到提问 / 按住说 | 眼睛睁大 + 外圈呼吸圆 |
| 思考 | 抓拍、等回答 | 眼睛往上看 + 嘴变成三个跳动的点 |
| 说话 | 喇叭放音 | 嘴巴随节奏开合 |
| 出错 | 网络/服务失败 | 叉眼 + 1.5 秒后自动恢复 |
| 休息 | 护眼提醒 | 闭眼 + 小 z |

## 协议（给服务端开发者）

- `WS /ws/device/{session}?token=...`：服务端推 `snapshot / state / page / ask / reply / free / eye_rest / remind / error / quality / skipped`，音频字段都是相对路径（如 `/media/xxx.wav`），板子自己去 `http://SERVER_HOST:8000` 下载。
- `POST /api/device/{session}/shoot`：表单 `token` + `camera=camera:0`，电脑端抓一帧 → 走完整识图提问流程，返回 `page_no`。
- `POST /api/device/{session}/listen`：multipart，字段 `token` + `file`（16k/16bit 单声道 WAV）。
- `POST /api/device/{session}/free-audio`：同上，走自由提问通道。

## 常见问题

- **OLED 不亮**：先查 3.3V 和 GND；有的模块地址是 0x3D，改 `OLED_ADDR`。
- **喇叭只有电流声**：BCLK/LRC/DIN 三根线接错最常见；确认 GAIN 脚没接错到 GND 之外的地方。
- **连不上电脑**：Windows 防火墙会拦 8000 端口，第一次运行时选"允许访问"；手机热点也行，但要改 `SERVER_HOST`。
- **每次重启都要改 token**：正常。token 跟一次共读会话绑定，会话结束就失效。
- **想接麦克风**：把 `MIC_ENABLED` 改成 1，按接线表接 INMP441，重新编译。录音 6 秒上限，松手即上传。
