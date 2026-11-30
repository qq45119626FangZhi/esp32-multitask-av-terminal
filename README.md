# ESP32-S3 智能可视门铃 / 多任务音视频终端（当前版本：V5）

> **当前固件版本：V5（5.0.0）**，Android App 名称：**AI监控**。版本号唯一来源为下位机 CMake 配置 `XZ_OTA_VER`。  
> 更新日期：2026-11-30。本文档已融合 `ai_xiaozhi/main/doc/项目介绍.md` 的 V5 定版功能说明。

<<<<<<< HEAD
ESP32-S3 多任务音视频终端，集 **AI 语音聊天、可视门铃、视频监控、SD 卡录像、局域网 Web 预览、Android 上位机控制、SD 文件管理、TCP 批量传输与 OTA 远程升级** 于一体。项目由一个 ESP32-S3 下位机工程和一个 Android 上位机工程组成，两者通过 HTTP/WebSocket/TCP 协同工作。

- 下位机：`ai_xiaozhi/`，基于 ESP-IDF 5.3.4 + FreeRTOS，负责音频采集/播放、语音识别、云端对话、摄像头预览、录像、配网、本地 HTTP/TCP 服务、SD 文件管理与 OTA。
- 上位机：`xiaozhi-android-display/`，Android App「AI监控」负责扫码配网、切换工作模式、查看实时 MJPEG 预览、浏览/下载/删除 SD 卡文件以及发起 OTA 升级。
- 适用硬件：ESP32-S3FN8（8 MB Flash / 8 MB PSRAM Quad）+ OV2640 + ST7789 320×240 + ES8311 + SD 卡。
- 项目参考了小智（虾哥）开源生态：`https://xiaozhi.dev/docs/`、`https://xiaozhi.me/docs`。
=======
- 下位机：`ai_xiaozhi/`，基于 ESP-IDF 5.3.4 + FreeRTOS，负责音频采集/播放、语音识别、云端对话、摄像头预览、录像、配网、本地 HTTP 服务和 OTA。
- 上位机：`xiaozhi-android-display/`，Android App 负责扫描二维码配网、切换工作模式、查看实时 MJPEG 预览、浏览 SD 卡文件以及发起 OTA 升级。
- 项目语音功能参考了小智（虾哥）开源生态：`https://xiaozhi.dev/docs/`、`https://xiaozhi.me/docs`。对话服务器用的虾哥提供的开源生态
>>>>>>> 8f0226dbe9ef5e479641b98ff27b751b5c0b4cb5

---

## 目录

- [项目简介](#项目简介)
- [V5 功能总览](#v5-功能总览)
- [系统架构](#系统架构)
- [功能特性](#功能特性)
- [目录结构](#目录结构)
- [硬件设计](#硬件设计)
- [软件架构](#软件架构)
- [工作模式与交互](#工作模式与交互)
- [网络服务与接口](#网络服务与接口)
- [文件管理与 SD 目录](#文件管理与-sd-目录)
- [构建、烧录与调试](#构建烧录与调试)
- [OTA 升级](#ota-升级)
- [Android 上位机](#android-上位机)
- [运行流程](#运行流程)
- [V5 关键参数](#v5-关键参数)
- [版本记录](#版本记录)
- [依赖与版本](#依赖与版本)
- [原始功能说明与截图（按原 README 保留）](#原始功能说明与截图按原-readme-保留)

---

## 项目简介

本项目是一套面向 ESP32-S3 的多任务音视频终端方案。V5 版本产品化名称为 **AI监控**，设备上电后通过 BLE/SoftAP 配网接入 Wi-Fi，随后完成云端激活与时间同步，默认进入语音模式。用户可通过按键、语音指令或上位机 HTTP 接口，在语音、门铃、监控三种互斥模式之间切换。

语音模式下，设备通过 ES8311 采集 16 kHz/16 bit 单声道 PCM 音频，经 ESP-SR 完成唤醒与 VAD 检测，再由 Opus 编码后通过 WebSocket 发送到小智后端；后端返回的 Opus 音频经解码后播放，文本则交给 IoT 指令或界面展示。V5 首页欢迎语为「你好，我是AI监控」，唤醒词为「小明同学，可以语音对话」。

门铃模式下，SW2 长按或语音可触发门铃事件，设备执行双音门铃、屏幕提示、事件编号和 **20 秒事件录像**，LED2 以白色满亮度指示录制状态。

监控模式下，OV2640 摄像头按需启动，画面同时供 LVGL 本地预览、SD 卡 MJPEG-AVI 循环录像和局域网 MJPEG 预览使用。设备自身不主动推送视频流，而是由浏览器或 Android App 主动拉取 `http://<设备IP>/stream`。三种模式共用同一颗摄像头、同一张 SD 卡、同一块屏和同一套音频资源。

---

## V5 功能总览

一块 ESP32-S3 板子同时承担三类业务，**三种工作模式互斥，由模式仲裁模块串行切换**：

| 模式 | V5 行为 |
|---|---|
| `voice`（默认） | 小智 AI 语音助手：唤醒 → 连接 WebSocket → 语音对话 → TTS 播放，屏幕同步表情与文字 |
| `doorbell` | 可视门铃：双音门铃 + 屏幕提示 + **20 s 事件录像**，LED2 白色指示 |
| `monitor` | 监控：全屏实时预览 + **连续录像**（3 分钟切片、循环覆盖）+ 网页/App MJPEG 预览 |

V5 主要变化包括：产品化改名（AI小智 → AI监控）、设备详情页展示当前 OTA 槽容量与空闲余量、摄像头输出限速 30 fps、采集与显示解耦、SD 文件管理支持长按删除与递归删除、HTTP/TCP 文件接口增强。

---

## 系统架构

```text
                         ┌──────────────────── Android 上位机「AI监控」 ──────────────────┐
                         │ 配网二维码 / 模式切换 / MJPEG 预览 / SD 浏览下载删除 / OTA       │
                         └───────────────────────────┬───────────────────────────────────┘
                                                     │ HTTP 80 / WSS / TCP 8080
┌────────────────────────────────────────────────────▼────────────────────────────────────────┐
│                                ESP32-S3 下位机（ai_xiaozhi）                                │
│                                                                                              │
│  ┌──────────┐   ┌──────────┐   ┌──────────┐   ┌──────────┐   ┌──────────┐                   │
│  │ 按键/LED │   │ Wi-Fi/BLE│   │ 音频 ES8311│  │ OV2640   │   │ SD/FATFS │                   │
│  └────┬─────┘   └────┬─────┘   └────┬─────┘   └────┬─────┘   └────┬─────┘                   │
│       │              │              │              │              │                          │
│  ┌────▼──────────────▼──────────────▼──────────────▼──────────────▼─────────────────────┐   │
│  │                      FreeRTOS 任务 + 环形缓冲（PSRAM 优先）                         │   │
│  │ appmode / SR+VAD / Opus / WebSocket / cam_preview / cam_disp / recorder / http_net   │   │
│  └────┬──────────────┬──────────────┬──────────────┬──────────────┬─────────────────────┘   │
│       │              │              │              │              │                          │
│  ┌────▼─────┐   ┌────▼─────┐   ┌────▼─────┐   ┌────▼─────┐   ┌────▼─────┐   ┌──────────┐   │
│  │ LVGL UI │   │ 云端激活 │   │ WSS 对话 │   │ 本地 Web │   │ 双 OTA   │   │ TCP 8080 │   │
│  └──────────┘   └──────────┘   └──────────┘   └──────────┘   └──────────┘   └──────────┘   │
└──────────────────────────────────────────────────────────────────────────────────────────────┘
```

---

## 功能特性

### 下位机功能

1. **主控平台**：ESP32-S3FN8，双核 Xtensa LX7 最高 240 MHz，8 MB Flash，512 KB 片上 SRAM，外挂 **8 MB PSRAM（Quad 80 MHz）**。
2. **配网方式**：Wi-Fi STA + BLE/SoftAP 配网，LCD 显示二维码，PoP 为 `abcd1234`；SW3 长按可清除配网并重启。
3. **LVGL 界面**：ST7789V 320×240 SPI LCD，SPI 40 MHz，LVGL 双缓冲；显示「AI监控」标题、欢迎语、语音交互、模式标题、时间、二维码、设备详情、OTA 进度和底部推流地址。
4. **AI 语音聊天**：ES8311 全双工 I2S（16 kHz/16 bit/单声道），ESP-SR 唤醒/VAD，Opus 编解码，WebSocket over TLS 与小智后端交互，支持 `SetMode`、`SetVolume`、`SetMute` 等 IoT 指令。
5. **可视门铃**：SW2 长按或语音触发，双音门铃、屏幕提示、事件编号、**20 s 事件录像（24 fps）**，LED2 白色满亮度指示。
6. **监控模式**：OV2640 DVP QVGA/JPEG，摄像头输出限速 30 fps，采集与显示解耦（新增 `cam_disp` 解码任务）；画面刷新 15 fps，录像 24 fps、3 分钟切片、循环覆盖、卡满保护。
7. **局域网 Web**：HTTP 80 端口，提供首页、目录浏览、文件下载、MJPEG 预览、状态 JSON、模式切换、文件上传/删除、带宽诊断与 OTA API。
8. **TCP 高速通道**：`xiaozhi_net` 监听 8080，供 PC 上位机批量执行 `LS` / `GET` / `PUT` / `DEL`。
9. **SD 文件管理**：统一目录 `/sdcard/xiaozhi`，支持浏览、下载、上传、删除；目录删除为递归删除，删除正在写的录像会先停录并在删除后恢复。
10. **OTA 升级**：双 OTA 分区，支持手机推送包与 SD 卡安装包，启动成功后取消回滚保护。
11. **状态灯**：2 颗 WS2812，用 RMT 驱动；V5 中 LED2 在门铃事件录像期间为白色满亮度。
12. **多任务调度**：core1 主要留给语音链路，`cam_disp` 以低优先级运行于 core1；其它业务多数绑定 core0；任务栈、帧缓冲和 JPEG 解码缓冲优先放 PSRAM。

### 上位机功能

- Android App 名称：**AI监控**。
- 扫描设备配网二维码或输入设备地址。
- 读取设备状态并显示当前模式、流状态、SD 容量、版本和 OTA 槽信息。
- 远程切换 `voice` / `doorbell` / `monitor` 或循环下一个模式。
- 拉取 MJPEG 实时预览。
- 浏览、下载 SD 卡中的录像、抓拍与日志；Android 10+ 走 MediaStore 落地到 `DCIM/Xiaozhi` 或 `Download/Xiaozhi`。
- 长按条目删除文件/目录，目录递归删除并刷新当前目录。
- 查看 OTA 列表、上传/应用升级包并重启设备。

---

## 目录结构

```text
esp32-multitask-av-terminal/
├── README.md                         # 本文档（含 V5 说明与原始 README 内容）
├── LICENSE                           # 仓库许可证
├── ai_xiaozhi/                       # ESP32-S3 下位机工程
│   ├── CMakeLists.txt                # 工程级 CMake，包含 XZ_OTA_VER 版本唯一来源
│   ├── sdkconfig                     # ESP-IDF 5.3.4 配置（被 .gitignore 忽略）
│   ├── partitions.csv                # 双 OTA 分区表
│   ├── dependencies.lock             # 组件锁定版本
│   ├── OTA/                          # OTA 包输出目录
│   ├── tools/pack_ota.ps1            # 多版本 OTA 打包脚本
│   └── main/
│       ├── main.c                    # app_main 入口与初始化编排
│       ├── CMakeLists.txt            # main 组件注册
│       ├── idf_component.yml         # ESP-IDF 组件依赖清单
│       ├── adc_button/               # ADC 按键（SW2/SW3，iot_button）
│       ├── app/                      # 语音/门铃/监控三模式仲裁
│       ├── audio/                    # ES8311/I2S、SR(AFE 唤醒/VAD)、Opus 编解码
│       ├── camera/                   # OV2640 DVP 初始化、抓拍、归还
│       ├── common/                   # 统一任务封装（栈优先 PSRAM）、优先级/栈枚举
│       ├── display/                  # ST7789 + LVGL、摄像头预览采集与显示解码
│       ├── doorbell/                 # 门铃业务：响铃、事件编号、日志、录像后端
│       ├── internet/                 # Wi-Fi、SNTP、激活、WebSocket、HTTP、TCP 8080、OTA
│       │   └── xiaozhi_net.c/.h      # TCP 二进制通道（LS/GET/PUT/DEL）
│       ├── led/                      # WS2812 状态灯
│       ├── ota/                      # OTA 校验/切换/回滚保护
│       ├── storage/                  # SD 卡挂载守护、MJPEG-AVI 录像、卡满回收
│       ├── vol_iot_desc/             # 小智 IoT 物模型描述（含 Mode.SetMode）
│       └── doc/                      # 项目介绍.md / 整体规划.md / OTA.md
└── xiaozhi-android-display/          # Android 上位机工程（AI监控）
    ├── app/src/main/java/com/xiaozhi/display/
    │   ├── data/                     # HTTP API、MJPEG 流、OTA API、SD 条目模型
    │   ├── ui/                       # MainActivity / FileBrowserActivity / OtaActivity
    │   └── viewmodel/                # MVVM ViewModel
    ├── gradle/wrapper/               # Gradle Wrapper
    ├── gradlew / gradlew.bat         # 构建入口
    └── local.properties              # 本机 Android SDK 路径（机器相关）
```

---

## 硬件设计

### 芯片与系统配置

| 项目 | 配置 |
|---|---|
| 目标芯片 | ESP32-S3FN8（target `esp32s3`，QFN56 rev v0.2） |
| CPU | 双核 Xtensa LX7，最高 240 MHz |
| Flash | 8 MB，双 OTA 槽各 0x3d0000 |
| SRAM | 512 KB 片上 SRAM |
| PSRAM | 外挂 8 MB，Quad 80 MHz；任务栈、帧缓冲、JPEG 解码缓冲优先放外部 RAM |
| FreeRTOS | `CONFIG_FREERTOS_HZ=1000`，最大优先级 25 |
| 串口 | UART0，115200 |
| BLE | NimBLE |
| IDF | 5.3.4 |

### 主要器件

| 模块 | 型号/说明 | 关键参数 |
|---|---|---|
| 音频编解码 | ES8311 | I2S0 全双工，16 kHz / 16 bit / 单声道 PCM，功放使能 GPIO7 |
| 功放 | GPIO 控制（源码仅体现 PA 引脚，未硬编码型号） | PA pin = GPIO7 |
| 显示屏 | ST7789V | SPI2，320×240，RGB565，**40 MHz**，LVGL 双缓冲，一帧刷屏约 31 ms |
| 摄像头 | OV2640 | DVP，QVGA 320×240 JPEG，XCLK 20 MHz，JPEG 质量 12，`fb_count=3`，应用侧限速 30 fps |
| 存储 | SDMMC 1-bit + FATFS | 挂载点 `/sdcard`，**40 MHz**（失败自动 40→20→10→5 MHz） |
| 状态灯 | WS2812 ×2 | RMT，DIN = GPIO46；LED2 = 索引 0（靠近 DIN） |
| 按键 | ADC 分压按键网络 | ADC1_CH7：SW2 = 0~500 mV，SW3 = 1300~1800 mV |
| 网络 | Wi-Fi STA + HTTP 80 + TCP 8080 | IP 由路由器 DHCP 分配 |

### 引脚表

| 外设 | 引脚/参数 |
|---|---|
| LCD SPI2 | SCLK=GPIO47、MOSI=GPIO48、CS=GPIO21、DC=GPIO45、RST=GPIO16、背光=GPIO40 |
| ES8311 I2C0 | SCL=GPIO1、SDA=GPIO0（内部上拉） |
| I2S0 | MCLK=GPIO3、BCLK=GPIO2、WS=GPIO5、DOUT=GPIO6、DIN=GPIO4 |
| 功放控制 | GPIO7 |
| OV2640 DVP | XCLK=GPIO37、VSYNC=GPIO41、HREF=GPIO39、PCLK=GPIO34 |
| OV2640 数据位 | D7=GPIO38、D6=GPIO36、D5=GPIO35、D4=GPIO33、D3=GPIO10、D2=GPIO12、D1=GPIO11、D0=GPIO9 |
| 摄像头 SCCB | 与 ES8311 共用 I2C0；SIOD/SIOC 置 -1，PWDN/RESET 无 GPIO 控制 |
| SD 卡 | SDMMC Slot1，1-bit：CLK=GPIO14、CMD=GPIO13、D0=GPIO15，无 CD；40 MHz，失败自动降 20/10/5 MHz |
| WS2812 | DIN=GPIO46，2 颗级联 |
| ADC 按键 | SW2 约 0–500 mV，SW3 约 1300–1800 mV |
| PSRAM | CLK IO=GPIO30、CS IO=GPIO26 |

> 当前源码中未发现明确的开发板型号宏或板级配置文件；配网/激活代码中的 `bread-compact-wifi` 属于沿用小智示例的 board 字段，不宜直接视作本项目真实板型。

---

## 软件架构

### `app_main()` 初始化顺序

1. `create_all_ring_buffer()`：创建 `sr2encoder`、`encoder2ws`、`ws2decoder` 三个 PSRAM 环形缓冲。
2. `appmode_init()`：创建模式仲裁任务与请求队列。
3. `adc_button_init()`：注册 SW2/SW3 单击、长按、双击回调。
4. `xiaozhi_lvgl_init()` → `appmode_refresh_ui()`：LCD 40 MHz + LVGL 初始化，标题显示当前模式。
5. `sdcard_init()`：挂载 `/sdcard`，建立 `xiaozhi/*` 目录，启动 `sd_monitor`。
6. `ota_init()` → `lvgl_set_version(V5.0)` → `wifi_init()`（阻塞到拿到 IP）。
7. `time_start()` → `active_init()`（小程序激活）→ `audio_init()`（ES8311）。
8. `camview_init()` → `led_init()` → `doorbell_init()` → `recorder_init()`。
9. `sr_init()` → `encoder_init()` → `decoder_init()` → `ws_init()`。
10. `http_init()`（80）→ `net_init()`（8080）。
11. 创建 `xiaozhi_ws_send_audio_task`。
12. `xiaozhi_ota_mark_valid()`：取消启动失败自动回滚。

### 主要 FreeRTOS 任务

| 任务名 | 功能 | 栈 | 优先级 | 核心 |
|---|---|---:|---:|---:|
| `xiaozhi_sr_feed_task` | I2S 读 MIC → AFE feed | 32 KB | AUDIO(5) | 1 |
| `xiaozhi_sr_fetch_task` | AFE fetch → 唤醒词 / VAD 回调 | 32 KB | AUDIO(5) | 1 |
| `xiaozhi_audio_encoder_task` | PCM → Opus → 环形缓冲 | 32 KB | AUDIO(5) | 1 |
| `xiaozhi_audio_decoder_task` | Opus → PCM → I2S 播放 | 32 KB | AUDIO(5) | 1 |
| `xiaozhi_ws_send_audio_task` | 环形缓冲取 Opus → WebSocket 发送 | 16 KB | AUDIO(5) | 1 |
| `taskLVGL` | LVGL 定时器/刷新（`task_max_sleep_ms=500`） | 8 KB | 4 | 不绑定 |
| `appmode` | 串行执行 enter/exit/trigger 模式钩子 | 4 KB | HIGH(4) | 0 |
| `cam_preview` | 摄像头采集 + tap 分发（录像/推流/显示） | 8 KB | NORMAL(3) | 0 |
| `cam_disp` | JPEG 解码 + 缩放 + 水印 + 交给 LVGL | 8 KB | LOW(2) | 1 |
| `doorbell` | 响铃、事件编号、录像起停 | 4 KB | NORMAL(3) | 0 |
| `http_stream` | `/stream` MJPEG 发送任务 | 5 KB | NORMAL(3) | 0 |
| `recorder` | AVI 封装与 SD 写盘（唯一写卡任务） | 6 KB | LOW(2) | 0 |
| `xiaozhi_net` | TCP 8080 高速通道（`LS/DEL/GET/PUT`） | 6 KB | LOW(2) | 0 |
| `time` | SNTP 校时 + 屏幕时间刷新 | 4 KB | LOW(2) | 0 |
| `led_follow` | 灯效跟随（`XIAOZHI_LED_FOLLOW_CAMVIEW`） | 2.5 KB | LOW(2) | 0 |
| `sd_monitor` | 拔卡/重插探测、自动重挂载 | 4 KB | LOWEST(1) | 0 |
| `cam_task` | esp32-camera DVP DMA 取帧、VSYNC 中断处理 | 4 KB | 依组件 | 依组件 |
| `httpd` | esp_http_server 网页/HTTP API 主任务 | Kconfig 默认 | 依组件 | 依组件 |

所有业务任务统一通过 `xiaozhi_task_create()` 创建：栈优先分配在 PSRAM，失败自动回落内部 RAM；栈大小与优先级只使用 `xiaozhi_common.h` 中的枚举，不写魔法数字。任务体内不得调用会禁用 cache 的 flash 操作（如 `spi_flash` 写、`nvs_commit`）。核分配原则：core1 主要留给语音链路，`cam_disp` 作为可被抢占的解码任务放 core1 低优先级；其余业务一律 core0。

### 音频数据流

```text
ES8311 MIC
  → I2S
  → xiaozhi_sr_feed_task
  → esp-sr AFE / WakeNet / VAD
  → ring_buffer_sr2encoder
  → xiaozhi_audio_encoder_task（PCM → Opus）
  → ring_buffer_encoder2ws
  → xiaozhi_ws_send_audio_task
  → WSS 小智后端
  → ring_buffer_ws2decoder
  → xiaozhi_audio_decoder_task（Opus → PCM）
  → ES8311 播放
```

- 音频参数：16 kHz、单声道、16 bit。
- Opus 参数：16 kHz、单声道、16 bit、32 kbps、60 ms 帧。
- 语音模型从 `model` 分区加载；`vad_mode = VAD_MODE_1`，`wakenet_mode = DET_MODE_90`。
- 默认关闭 AEC/SE/NS，内存优先使用 PSRAM。

### 视频数据流

```text
OV2640（QVGA JPEG，传感器约 50 fps，应用侧取帧限速 30 fps）
  → cam_preview（core0）
      ├→ tap0 recorder：24 fps 节流 → 帧池 → AVI 写盘（/sdcard/xiaozhi/record/<日期>/REC_*.avi）
      ├→ tap1 http_stream：15 fps 节流 → 2 帧环形缓冲 → /stream（multipart MJPEG）
      └→ 显示：15 fps 拷帧 → cam_disp（core1）
                              → esp_jpeg_decode → 缩放 → 时间水印 → xiaozhi_lvgl_video_update()
```

- 摄像头输出上限 30 fps，画面刷新目标 15 fps，推流目标 15 fps（2 帧缓冲）。
- 门铃事件录像与监控连续录像均为 24 fps；录像每 3 分钟切片，AVI 每 3 秒回填头并 `fsync`。
- 卡满保护：每 5 秒检查剩余空间，低于 500 MB 时按时间从旧到新删除 `xiaozhi/record`、`xiaozhi/door` 下文件。
- 采集与显示已解耦：`cam_disp` 拿不到 LVGL 锁时直接丢帧，绝不阻塞采集。
- HTTP 流复用摄像头预览帧，不单独再次抓帧；只有监控模式下 `/stream` 有视频源，其它模式返回 503，同一时刻只服务一个预览客户端。
- 退出监控模式时摄像头保持初始化不 deinit（本板 OV2640 无 PWDN/RESET，deinit 后二次 init 会 SCCB 超时）。

---

## 工作模式与交互

三种模式由 `xiaozhi_appmode` 统一仲裁，互斥运行：同一时刻只有一个模式处于 active 状态。各模块通过 `xiaozhi_appmode_register()` 注册 `enter/exit/trigger` 钩子，进入按注册顺序执行，退出按相反顺序执行。

| 物理键 / 入口 | 电压区间 | 行为 | 编译开关 |
|---|---|---|---|
| SW2 单击 | 0–500 mV | 循环切换：语音 → 门铃 → 监控 → 语音 | `XIAOZHI_APPMODE_SW2_SINGLE_SWITCH=1` |
| SW2 长按 | 0–500 mV | 触发门铃；已在该模式则重复按铃 | `XIAOZHI_APPMODE_SW2_LONG_DOORBELL=1` |
| SW2 双击 | 0–500 mV | 打开/关闭设备详情页（版本 / Flash / 当前 OTA 槽 / PSRAM / SD） | `XIAOZHI_APPMODE_SW2_DOUBLE_DETAIL=1` |
| SW3 单击 | 1300–1800 mV | 显示/隐藏屏幕底部推流地址 | `XIAOZHI_APPMODE_SW3_SINGLE_SWITCH=0`（置 1 改为切模式） |
| SW3 长按 | 1300–1800 mV | 清除 Wi-Fi 配网信息并重启配网 | 始终生效 |
| 语音 `Mode.SetMode` | — | 云端 IoT 指令切换模式 | — |
| ASR 文本兜底 | — | 关键词「切换/切到/换到/进入 + 语音/门铃/监控」切模式 | `XIAOZHI_APPMODE_STT_FALLBACK=1` |
| HTTP `/api/mode?set=...` | — | 上位机或浏览器远程切换 `voice` / `doorbell` / `monitor` | — |

编译期开关位于 `main/app/xiaozhi_appmode.h`：

| 宏 | 默认值 | 含义 |
|---|---:|---|
| `XIAOZHI_APPMODE_VOICE_GATE` | 0 | 0 表示不屏蔽监控模式下的语音唤醒 |
| `XIAOZHI_APPMODE_SW2_SINGLE_SWITCH` | 1 | SW2 单击切换模式 |
| `XIAOZHI_APPMODE_SW3_SINGLE_SWITCH` | 0 | 0 表示 SW3 单击显示/隐藏推流地址 |
| `XIAOZHI_APPMODE_SW2_LONG_DOORBELL` | 1 | SW2 长按触发门铃 |
| `XIAOZHI_APPMODE_SW2_DOUBLE_DETAIL` | 1 | SW2 双击打开设备详情页 |
| `XIAOZHI_APPMODE_STT_FALLBACK` | 1 | 开启 ASR 文本关键词兜底 |

---

## 网络服务与接口

### 云端链路

- 配网：BLE `wifi_prov_mgr`，二维码显示于 LCD，PoP 固定 `abcd1234`。
- 激活：HTTPS POST `https://api.tenclass.net/xiaozhi/ota/`，获取 `websocket.url` 与 `websocket.token`。
- 对话：WSS，请求头包含 `Authorization: Bearer <token>`、`Protocol-Version: 1`、`Device-Id`、`Client-Id`。
- 校时：SNTP `ntp.aliyun.com`，时区 `CST-8`，开机拿到 IP 后同步一次。
- 语音对话所用大模型由小智后端配置；源码中未硬编码具体模型名称。

### 本地 HTTP API（端口 80）

设备监听 80 端口，浏览器或 Android App 可直接访问 `http://<设备IP>/`。

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/`、`/index.html` | 内置网页：当前模式、录像状态、SD 容量、实时预览、文件浏览、上传与 OTA |
| GET | `/list?dir=...` | 目录列表 HTML 页，服务端分块输出，`path` 相对 `/sdcard` |
| GET / HEAD | `/download?path=...` | 下载文件，支持 Range（206），HEAD 探测大小 |
| GET | `/stream` | MJPEG 实时预览（仅监控模式），15 fps 目标、约 130 ms 缓冲 |
| GET | `/api/status` | 状态 JSON：`mode/rec/file/frames/fps/cam_fps/dropped/files/reason/sd_ready/sd_free_mb/stream/ver/slot/ota` |
| GET | `/api/list?dir=...` | 目录 JSON `name/path/dir/size`，App 使用，先目录后文件 |
| GET | `/api/mode?set=...` | 切换模式：`voice` / `doorbell` / `monitor` / `next` |
| POST | `/api/upload` | 上位机上传文件到 SD（`xiaozhi/upload`；建多级目录需带 `mkdir=1`） |
| POST | `/api/delete?path=...` | 删除文件/目录；目录递归删除，返回 `{"ok":true,"deleted":N,"failed":M}` |
| GET | `/api/ota/list` | OTA 包列表 |
| GET | `/api/ota/status` | OTA 状态 |
| POST | `/api/ota/apply` | 应用指定 OTA 包 |
| POST | `/api/ota/upload` | 上传 OTA 包 |
| POST | `/api/ota/reboot` | 重启设备 |
| GET / POST | `/api/dbg_send`、`/api/dbg_recv`、`/api/dbg_udp` | 带宽诊断（不碰 SD） |

路径参数只接受 `/sdcard` 下的相对路径，拒绝 `..`、绝对路径与空路径；大文件下载按 4 KB 分块 chunked 发送。

### TCP 二进制通道（端口 8080）

`xiaozhi_net` 提供 PC 上位机批量传输能力，支持 `LS`（列目录）、`GET`（下载）、`PUT`（上传）、`DEL`（删除），协议详见 `internet/xiaozhi_net.h`。

---

## 文件管理与 SD 目录

App「AI监控」的 SD 文件页与内置网页共用同一套 HTTP 接口，**板上不缓存任何文件状态，删除即真删 FATFS**。

| 能力 | App（`xiaozhi-android-display`） | 内置网页 |
|---|---|---|
| 浏览目录 | `GET /api/list?dir=`，先目录后文件 | `GET /list?dir=`，服务端分块渲染 |
| 下载 | 点文件 → `GET /download?path=`，完成后提示完整路径 | 点文件名 → 浏览器下载 |
| 删除 | 长按条目 → 确认弹窗 → `POST /api/delete?path=` | 不提供，避免误触 |
| 上传 | OTA 页推固件包 | 网页选择文件 → `POST /api/upload` |

V5 删除逻辑：

- 文件直接 `unlink`；目录递归删除其中所有文件与子目录，逐层清空后 `rmdir`。
- 整棵子树由一次请求完成，返回 `{"ok":true,"deleted":N,"failed":M}`；有失败项时返回 HTTP 500 但仍带计数。
- 路径校验只接受相对 `/sdcard` 的路径，`..`、绝对路径、空路径一律 `400`；卡未就绪 `503`，目标不存在 `404`。
- 若删除目标包含正在写的录像文件，固件先 `xiaozhi_recorder_stop()` 再删，连续录像删除完成后自动 `start_continuous()` 恢复。
- 递归在 httpd 任务内执行，子路径使用 `malloc`/`free`，不压 4 KB 任务栈，深度上限 8 层。
- 删除成功后 App 自动刷新当前目录；`record`/`door` 被删空后不自动重建，下次录像前按需创建。

下载落地（App）：Android 10+ 走 MediaStore，图片/视频进 `DCIM/Xiaozhi`（相册可见），其它文件进 `Download/Xiaozhi`；Android 9 及以下写公共目录并用 `MediaScannerConnection` 扫描入库。下载与删除共用同一个单线程队列，不会并发抢 SD 卡。

### SD 卡目录

```text
/sdcard/xiaozhi/record/<YYYY-MM-DD>/REC_*.avi   监控连续录像（3 分钟切片）
/sdcard/xiaozhi/door/<YYYY-MM-DD>/EVT_*.avi     门铃事件录像 + SNAP_*.jpg 抓拍
/sdcard/xiaozhi/log/event.csv                   门铃事件日志（当前开关关闭）
/sdcard/xiaozhi/config/                         配置
/sdcard/xiaozhi/ota/                            OTA 固件包
/sdcard/xiaozhi/upload/                         上位机上传
```

未授时（SNTP 未成功）时落在各自的 `BOOT/` 子目录。

---

## 构建、烧录与调试

### ESP32 下位机

推荐环境：ESP-IDF 5.3.4，目标 `esp32s3`。必须使用 IDF 自带 Python，避免与系统 Python 版本冲突。

```bat
set IDF_TOOLS_PATH=D:\C_Project_IDE\esp\v5.3.4
set IDF_PYTHON_ENV_PATH=D:\C_Project_IDE\esp\v5.3.4\tools\python\v5.3.4\venv
set IDF_PYTHON_CHECK_CONSTRAINTS=0
set PATH=D:\C_Project_IDE\esp\v5.3.4\tools\python\v5.3.4\venv\Scripts;%PATH%
call D:\C_Project_IDE\esp\v5.3.4\esp-idf\export.bat

cd /d F:\C202606\project\ESP\esp32-multitask-av-terminal\ai_xiaozhi
idf.py -DXZ_OTA_VER=5.0.0 build
idf.py -p COM6 flash
```

- 版本号走 CMake 缓存，改版本必须显式传 `-DXZ_OTA_VER=...`。
- `COM6` 替换为实际串口号；串口波特率 115200。
- 日志级别默认为 WARN（2），`ESP_LOGI` 被编译期删除；要抓帧率/状态日志需临时把 `CONFIG_LOG_DEFAULT_LEVEL`、`CONFIG_LOG_MAXIMUM_LEVEL` 调回 3。
- 实时帧率可通过 `curl http://<ip>/api/status` 查看 `fps`（录像实测）和 `cam_fps`（采集实测）。
- 烧录后如果串口被 `esp_idf_monitor` 的 Python 进程占用，先结束该进程再烧录。
- 分区表使用 `partitions.csv`，双 OTA 槽：

```text
nvs       data nvs     0x9000    0x6000
otadata   data ota     0xf000    0x2000
phy_init  data phy     0x11000   0x1000
model     data spiffs  0x12000   0x4e000
ota_0     app  ota_0    0x60000   0x3d0000
ota_1     app  ota_1    0x430000  0x3d0000
```

### Android 上位机

环境要求：Java 21、Gradle Wrapper 9.5.0、`minSdk = 26`、`targetSdk = 33`、`compileSdk = 36`。

```powershell
cd xiaozhi-android-display
gradlew.bat assembleDebug
```

首次构建前请按本机 Android SDK 路径修改 `local.properties`：

```properties
sdk.dir=D:\Android\SDK
```

该值为原作者本机路径，克隆后应改为自己的 SDK 位置。

---

## OTA 升级

- 当前固件版本 **V5（5.0.0）**，版本号唯一来源为工程级 `CMakeLists.txt` 的 `XZ_OTA_VER`。
- 分区采用双 OTA 槽，升级只更新 app 分区；`srmodels`、bootloader、分区表仍需 USB 烧录。
- 设备启动流程走到 `app_main()` 末尾后调用 `xiaozhi_ota_mark_valid()`，取消“下次自动回退旧分区”。
- 支持两种入口：
  - 手机/浏览器通过 `POST /api/ota/upload` 推送升级包，固件边写 flash 同时存一份到 SD 卡；
  - 将升级包放入 SD 卡 `/sdcard/xiaozhi/ota/`，通过设备详情页或 App 选择安装。
- OTA API：`GET /api/ota/list`、`GET /api/ota/status`、`POST /api/ota/apply`、`POST /api/ota/upload`、`POST /api/ota/reboot`。
- `tools/pack_ota.ps1` 可批量生成多版本 app 镜像：

```powershell
powershell -ExecutionPolicy Bypass -File tools\pack_ota.ps1
powershell -ExecutionPolicy Bypass -File tools\pack_ota.ps1 -Versions 5.0.0
```

可用 `-IdfProfile` 覆盖 IDF 环境脚本路径。产物位于 `ai_xiaozhi/OTA/ai_xiaozhi_V5.0.bin` 等文件，内容即 `build\atguigu_aixiaozhi.bin` app 镜像。

---

## Android 上位机

Android 工程位于 `xiaozhi-android-display/`，App 名称为 **AI监控**，采用 MVVM + ViewBinding：

- `data/`：封装 HTTP API、MJPEG 流、OTA API 与 SD 条目模型。
- `ui/`：`MainActivity`、`FileBrowserActivity`、`OtaActivity`。
- `viewmodel/`：状态持有与异步任务调度；下载与删除共用 `FileViewModel.executor` 单线程队列，避免并发抢 SD 卡。

上位机与设备共用同一套 HTTP 接口，所有网络调用为阻塞式，必须在子线程执行。App 会优先请求 `/api/list` 的 JSON；旧固件没有该接口时回退解析 `/list` 的 HTML。SD 文件页支持长按条目删除，删除前弹确认框，成功后自动刷新当前目录；下载进行中屏蔽删除，反之亦然。

---

## 运行流程

1. 设备首次上电，未保存 Wi-Fi 凭据时进入 BLE Provisioning，LCD 显示配网二维码。
2. 手机扫码连接，使用 PoP `abcd1234` 完成配网。
3. Wi-Fi STA 成功拿到 IP 后自动重连已配置网络。
4. HTTPS 激活，获取 WebSocket URL 与 token。
5. SNTP 校时，标题栏显示北京时间。
6. 默认进入语音模式；可通过 SW2、语音指令或 HTTP 接口切换模式。
7. 手机浏览器访问 `http://<设备IP>/`，或打开 Android App；SW3 单击可在屏幕底部显示该地址。
8. 切到监控模式后，摄像头、预览、录像与 `/stream` 才启动；切走时释放摄像头与画面资源。

---

## V5 关键参数

| 项目 | 值 | 位置 |
|---|---|---|
| 固件版本 | **5.0.0（V5，当前版本）** | 工程级 `CMakeLists.txt` 的 `XZ_OTA_VER` |
| 摄像头输出帧率上限 | 30 fps（传感器约 50 fps，多余丢弃） | `XIAOZHI_CAM_FPS` |
| 门铃事件录像帧率 | 24 fps（实测 24.0 fps，479 帧/20 s） | `XIAOZHI_REC_FPS` |
| 门铃事件时长 | 20 s | `XIAOZHI_DOORBELL_RECORD_MS` |
| 监控录像帧率 | 24 fps（实测 23.3~23.8） | `XIAOZHI_REC_FPS` |
| 监控切片 | 180 s | `XIAOZHI_REC_SLICE_MS` |
| 画面刷新目标 | 15 fps | `XIAOZHI_CAMVIEW_FULL_FPS` |
| 推流目标帧率 | 15 fps（2 帧环形缓冲） | `XIAOZHI_HTTP_STREAM_FPS` |
| 显示缓冲 | 320×240 JPEG 64 KB / 解码 153 KB | `CAMVIEW_DISP_BUF_MAX` |
| AVI fsync 周期 | 3000 ms | `XIAOZHI_REC_SYNC_MS` |
| 卡满保护阈值 | 保留 500 MB / 最少 16 MB | `XIAOZHI_REC_KEEP_FREE_BYTES` |
| 取帧池 | 4 帧 × 64 KB（PSRAM） | `XIAOZHI_REC_POOL_FRAMES` |
| JPEG 质量 | 12（画质优先，不下调） | `XIAOZHI_CAM_JPEG_QUALITY` |
| SD 时钟 | 40 MHz（失败自动 40→20→10→5） | `XIAOZHI_SD_FREQ_KHZ` |
| LCD SPI | 40 MHz | `EXAMPLE_LCD_PIXEL_CLOCK_HZ` |
| 日志级别 | WARN（2），`ESP_LOGI` 被编译期删除 | `sdkconfig` |

### V5 界面文案

| 位置 | 内容 |
|---|---|
| 标题栏 | `AI监控｜语音` / `AI监控｜门铃` / `AI监控｜监控` |
| 首页欢迎语 | `你好，我是AI监控` + 换行 + `唤醒词：小明同学，可以语音对话` |
| 激活成功 | 与首页欢迎语一致 |
| 门铃提示 | `有人按门铃` / `门铃再次按下`，退出模式后恢复欢迎语 |
| 设备详情页（5 行） | 版本 / Flash 整片 8.0 MB / 当前 OTA 区 3.8 MB + 空闲 1.3 MB / PSRAM 总+空闲 / SD 总+空闲 |
| 网页 | `AI 监控 · 局域网` |

> 设备详情页中 `Flash` 是整片容量（`esp_flash_get_size`，8.0 MB）；`当前OTA区` = 当前运行槽（`ota_0`/`ota_1`）分区大小 − 固件镜像实际长度。镜像长度由镜像头与各段头/段长累加得到，只做少量小读，不在 UI 线程读整包。

---

## 版本记录

| 版本 | 主要变化 |
|---|---|
| V1.x | 语音链路（唤醒/VAD/Opus/WebSocket/界面）、SD 卡、摄像头抓拍、网页浏览下载、OTA |
| V2 | TCP 8080 高速通道、上位机批量传输、SD 目录统一到 `/sdcard/xiaozhi` |
| V3 | 帧率重构：门铃 24 fps、监控录像 24 fps、采集/显示解耦（新增 `cam_disp` 任务）、LCD 40 MHz、SD 40 MHz、推流 15 fps + 2 帧缓冲、LED2 门铃指示由绿改白（满亮度） |
| **V5（当前）** | 产品化改名与信息完善：App 名称 **AI小智 → AI监控**（标题栏/网页/配网页）；首页欢迎语改为「你好，我是AI监控 + 唤醒词：小明同学，可以语音对话」；设备详情页 Flash 行改为当前 OTA 槽大小/空闲余量；摄像头输出限速 30 fps；文件管理新增 `GET /api/list` JSON 目录与长按删除（`POST /api/delete`，目录递归删除其中全部文件与子目录，删到正在写的录像先停录、删完自动恢复） |

---

## 依赖与版本

`main/idf_component.yml` 声明的主要组件：

| 组件 | 版本约束 |
|---|---|
| IDF | `>=4.1.0`（当前锁定 5.3.4） |
| `espressif/button` | `^4.2.1` |
| `espressif/qrcode` | `^0.2.0` |
| `esp_jpeg` | `==1.3.1` |
| `espressif/esp-dl` | `==3.3.13` |
| `espressif/esp_lvgl_port` | `^2.9.0` |
| `78/xiaozhi-fonts` | `^1.6.0` |
| `espressif/esp_codec_dev` | `^1.6.2` |
| `espressif/esp-sr` | `^2.5.3` |
| `espressif/esp_audio_codec` | `^2.6.2` |
| `espressif/esp_websocket_client` | `^1.8.0` |
| `espressif/esp32-camera` | `^2.0.15` |

`dependencies.lock` 中实际锁定：`esp32-camera 2.1.8`、`esp-sr 2.5.3`、`esp_codec_dev 1.6.2`、`esp_audio_codec 2.6.2`、`esp_websocket_client 1.8.0`、`LVGL 9.6.0~1`。

相关文档与生态：

- 本地 V5 项目介绍：`ai_xiaozhi/main/doc/项目介绍.md`
- 本地整体规划：`ai_xiaozhi/main/doc/整体规划.md`
- 本地 OTA 说明：`ai_xiaozhi/main/doc/OTA.md`
- 小智开发文档：`https://xiaozhi.dev/docs/`
- 小智文档站：`https://xiaozhi.me/docs`
- ESP-IDF：`https://docs.espressif.com/projects/esp-idf/`
- LVGL：`https://docs.lvgl.io/`

---

## 原始功能说明与截图（按原 README 保留）

AI语音聊天，视频监控项目


  <img width="2035" height="1279" alt="6765e22489e9a040207c45bebacf4d72" src="https://github.com/user-attachments/assets/c57566ca-cc13-4a10-999d-7afb91f0c81a" />
  
  2、蓝牙wifi 低功耗蓝牙（基于 GATT）传输方式，二维码扫描配网，SW3重新复位配网，需要重新扫描连接，配网成功，自动连接已配置的wifi

 <img width="350" height="637" alt="image" src="https://github.com/user-attachments/assets/9b38d554-7205-4fac-aced-2e644865eba2" />
 <img width="342" height="567" alt="image" src="https://github.com/user-attachments/assets/0eab073c-bad6-485b-929b-bbb1eecfc551" />

  
  3、LVGL渲染 ，配网成功，欢迎页面，也是语音交互页面，可语音切换模式，按键切换模式
  
  <img width="2270" height="1024" alt="25308522e5c8f1d3b0935bd8fb1347d2" src="https://github.com/user-attachments/assets/93bc2cd8-6314-44fe-9e97-c7b68d730036" />


  
  4、语音模式，AI智能聊天，采用DeepSeek大模型，使用websocekt通信,任何模式都可以语音交互
  
  语音交换流程：<img width="1565" height="612" alt="语音处理架构" src="https://github.com/user-attachments/assets/5ce26760-8180-4746-aef0-a897b18d8bf8" />
  
  开发参考虾哥开源文档：https://xiaozhi.dev/docs/ \n
  
  虾哥提供的后端交互智能体平台：<img width="696" height="373" alt="image" src="https://github.com/user-attachments/assets/92bf93ac-bc71-4b7e-b404-44ce2e04d9ac" />

  5、门铃模式，视频录制20s
    <img width="2837" height="1280" alt="2bb18505b8b0a1b49e578ae8dadbd152" src="https://github.com/user-attachments/assets/80c03d2e-95ba-43f2-a7e0-6b7f104bdcec" />

  6、监控模式，摄像头OV2640驱动采集数据，拷贝3份，1渲染到LCD，2缓存到SD卡，3使用http协议，推流摄像头数据到上机位展示
  <img width="2837" height="1280" alt="8e2178661c4c8bf709dc2b7981fc0747" src="https://github.com/user-attachments/assets/a9df8302-fc71-42cb-9aaa-9383b7c48286" />

  7、OTA升级，上机位上传，flash 直写 + SD 备份，第二种 从设备 SD 读包写 flash。
  <img width="574" height="276" alt="592f1d728367d209d7663c4b0b5562f2" src="https://github.com/user-attachments/assets/abb2e805-5a6d-4645-8be2-81428dac5622" />

  8、版本信息

上机位

安卓和HTML分别实现，控制切换模式，安卓扫描二维码，使用蓝牙配网，接收下机位监控画面，展示SD卡数据

安卓界面

<img width="364" height="806" alt="image" src="https://github.com/user-attachments/assets/666c1888-6da7-4239-b76f-bc71c928c962" />
<img width="380" height="814" alt="image" src="https://github.com/user-attachments/assets/911c1bb3-70bd-45c1-bcbb-5aa088538512" />
<img width="367" height="788" alt="image" src="https://github.com/user-attachments/assets/566547fa-a85e-4655-8ccb-42ec8c94cc4a" />



HTML界面

<img width="385" height="818" alt="image" src="https://github.com/user-attachments/assets/dec74102-142d-4aae-a288-20d6b038570e" />

