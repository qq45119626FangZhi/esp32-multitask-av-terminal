# esp32-multitask-av-terminal

ESP32-S3 多任务音视频终端，集 **AI 语音聊天、门铃、视频监控、SD 卡录像、局域网 Web 预览、Android 上位机控制、预览下载，OTA远程升级** 于一体。项目由一个 ESP32-S3 下位机工程和一个 Android 上位机工程组成，两者通过 HTTP/WebSocket 协同工作。

- 下位机：`ai_xiaozhi/`，基于 ESP-IDF 5.3.4 + FreeRTOS，负责音频采集/播放、语音识别、云端对话、摄像头预览、录像、配网、本地 HTTP 服务和 OTA。
- 上位机：`xiaozhi-android-display/`，Android App 负责扫描二维码配网、切换工作模式、查看实时 MJPEG 预览、浏览 SD 卡文件以及发起 OTA 升级。
- 项目参考了小智（虾哥）开源生态：`https://xiaozhi.dev/docs/`、`https://xiaozhi.me/docs`。

---

## 目录

- [项目简介](#项目简介)
- [系统架构](#系统架构)
- [功能特性](#功能特性)
- [目录结构](#目录结构)
- [硬件设计](#硬件设计)
- [软件架构](#软件架构)
- [工作模式与交互](#工作模式与交互)
- [网络服务与接口](#网络服务与接口)
- [构建、烧录与调试](#构建烧录与调试)
- [OTA 升级](#ota-升级)
- [Android 上位机](#android-上位机)
- [运行流程](#运行流程)
- [依赖与版本](#依赖与版本)
- [已知事项与维护说明](#已知事项与维护说明)
- [原始功能说明与截图（按原 README 保留）](#原始功能说明与截图按原-readme-保留)

---

## 项目简介

本项目是一套面向 ESP32-S3 的多任务音视频终端方案。设备上电后通过 BLE 配网接入 Wi-Fi，随后完成云端激活与时间同步，默认进入语音模式。用户可通过按键、语音指令或上位机 HTTP 接口，在语音、门铃、监控三种互斥模式之间切换。

语音模式下，设备通过 ES8311 采集 16 kHz/16 bit 单声道 PCM 音频，经 ESP-SR 完成唤醒与 VAD 检测，再由 Opus 编码后通过 WebSocket 发送到小智后端；后端返回的 Opus 音频经解码后播放，文本则交给 IoT 指令或界面展示。

门铃模式下，SW2 长按或语音可触发门铃事件，设备执行提示音、事件记录和事件录像。

监控模式下，OV2640 摄像头按需启动，画面同时供 LVGL 本地预览、SD 卡 MJPEG-AVI 循环录像和局域网 MJPEG 推流使用。设备自身不主动推送视频流，而是由浏览器或 Android App 主动拉取 `http://<设备IP>/stream`。

---

## 系统架构

```text
                         ┌──────────────────────── Android 上位机 ────────────────────────┐
                         │ 配网二维码 / 模式切换 / MJPEG 预览 / SD 文件浏览下载 / OTA       │
                         └───────────────────────────┬───────────────────────────────────┘
                                                     │ HTTP / WebSocket
┌────────────────────────────────────────────────────▼────────────────────────────────────────┐
│                                ESP32-S3 下位机（ai_xiaozhi）                                │
│                                                                                              │
│  ┌──────────┐   ┌──────────┐   ┌──────────┐   ┌──────────┐   ┌──────────┐                   │
│  │ 按键/LED │   │ Wi-Fi/BLE│   │ 音频 ES8311│  │ OV2640   │   │ SD/FATFS │                   │
│  └────┬─────┘   └────┬─────┘   └────┬─────┘   └────┬─────┘   └────┬─────┘                   │
│       │              │              │              │              │                          │
│  ┌────▼──────────────▼──────────────▼──────────────▼──────────────▼─────────────────────┐   │
│  │                      FreeRTOS 任务 + 环形缓冲（PSRAM 优先）                         │   │
│  │  appmode / SR+VAD / Opus / WebSocket / cam_preview / recorder / httpd / OTA / LED    │   │
│  └────┬──────────────┬──────────────┬──────────────┬──────────────┬─────────────────────┘   │
│       │              │              │              │              │                          │
│  ┌────▼─────┐   ┌────▼─────┐   ┌────▼─────┐   ┌────▼─────┐   ┌────▼─────┐                   │
│  │ LVGL UI │   │ 云端激活 │   │ WSS 对话 │   │ 本地 Web │   │ 双 OTA   │                   │
│  └──────────┘   └──────────┘   └──────────┘   └──────────┘   └──────────┘                   │
└──────────────────────────────────────────────────────────────────────────────────────────────┘
```

---

## 功能特性

### 下位机功能

1. **主控平台**：ESP32-S3FN8，双核 Xtensa LX7，最高 240 MHz，8 MB Flash，512 KB 片上 SRAM，外扩 PSRAM。
2. **BLE 配网**：基于 `wifi_prov_mgr` + NimBLE，LCD 显示二维码，PoP 为 `abcd1234`；SW3 长按可清除配网并重启。
3. **LVGL 界面**：ST7789V 320×240 SPI LCD，LVGL 9，显示欢迎页、语音交互页、模式标题、时间、二维码、设备详情、OTA 进度和底部推流地址。
4. **AI 语音聊天**：ES8311 音频编解码，ESP-SR 唤醒/VAD，Opus 编解码，WebSocket over TLS 与小智后端交互。
5. **门铃模式**：SW2 长按或语音触发，播放提示音、屏显提示、记录事件并联动事件录像。
6. **监控模式**：OV2640 DVP QVGA/JPEG 预览，本地 LVGL 全屏显示，MJPEG-AVI 录像写 SD 卡，3 分钟切片、循环覆盖、卡满/掉盘降级。
7. **局域网 Web**：设备监听 80 端口，提供首页、目录浏览、文件下载、MJPEG 预览、状态 JSON、模式切换与 OTA API。
8. **OTA 升级**：双 OTA 分区，支持手机推送包与 SD 卡安装包，启动成功后取消回滚保护。
9. **状态灯**：2 颗 WS2812，用 RMT 驱动，摄像头画面打开时点亮 LED2 绿色。
10. **多任务调度**：语音链路绑定 core1，其余业务多数绑定 core0；任务栈与环形缓冲优先放 PSRAM。

### 上位机功能

- 扫描设备 BLE 配网二维码。
- 读取设备状态并显示当前模式、流状态、SD 容量等。
- 远程切换 `voice` / `doorbell` / `monitor` 或循环下一个模式。
- 拉取 MJPEG 实时预览。
- 浏览、下载 SD 卡中的录像、抓拍与日志。
- 查看 OTA 列表、上传/应用升级包并重启设备。

---

## 目录结构

```text
esp32-multitask-av-terminal/
├── README.md                         # 本文档（含原始 README 内容）
├── LICENSE                           # 仓库许可证
├── ai_xiaozhi/                       # ESP32-S3 下位机工程
│   ├── main/
│   │   ├── main.c                    # app_main 入口与初始化编排
│   │   ├── CMakeLists.txt            # main 组件注册
│   │   ├── idf_component.yml         # ESP-IDF 组件依赖清单
│   │   ├── adc_button/               # ADC 按键（SW2/SW3）
│   │   ├── app/                      # 语音/门铃/监控三模式仲裁
│   │   ├── audio/                    # ES8311、SR/VAD、Opus 编解码
│   │   ├── camera/                   # OV2640 DVP 驱动与引脚
│   │   ├── common/                   # 任务、栈、优先级、环形缓冲公共封装
│   │   ├── display/                  # LCD、LVGL、摄像头预览与 UI 覆盖层
│   │   ├── doorbell/                 # 门铃业务
│   │   ├── internet/                 # Wi-Fi 配网、激活、WebSocket、HTTP、SNTP
│   │   ├── led/                      # WS2812 状态灯
│   │   ├── ota/                      # OTA 升级
│   │   ├── storage/                  # SD 卡、录像、事件日志
│   │   └── vol_iot_desc/             # IoT 描述 JSON 与初始状态
│   ├── OTA/                          # OTA 包输出目录
│   ├── tools/pack_ota.ps1            # 多版本 OTA 打包脚本
│   ├── dependencies.lock             # 组件锁定版本
│   └── partitions.csv                # 双 OTA 分区表
└── xiaozhi-android-display/          # Android 上位机工程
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
| 目标芯片 | ESP32-S3（target `esp32s3`） |
| CPU | 双核 Xtensa LX7，最高 240 MHz |
| Flash | 8 MB |
| SRAM | 512 KB 片上 SRAM |
| PSRAM | 启用，Quad 80 MHz；任务栈与环形缓冲优先放外部 RAM |
| FreeRTOS | 1000 Hz tick，最大优先级 25 |
| 串口 | UART0，115200 |
| BLE | NimBLE |
| IDF | 5.3.4 |

### 主要器件

| 模块 | 型号/说明 | 关键参数 |
|---|---|---|
| 音频编解码 | ES8311 | I2C 控制，I2S 数据，16 kHz / 16 bit / 单声道 PCM |
| 功放 | GPIO 控制（源码仅体现 PA 引脚，未硬编码型号） | PA pin = GPIO7 |
| 显示屏 | ST7789V | SPI2，320×240，RGB565，20 MHz |
| 摄像头 | OV2640 | DVP，QVGA 320×240，JPEG/RGB565，XCLK 20 MHz |
| 存储 | SDMMC 1-bit + FATFS | 挂载点 `/sdcard` |
| 状态灯 | WS2812 ×2 | RMT，DIN = GPIO46 |
| 按键 | ADC 按键 | SW2 / SW3，ADC1_CH7 |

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
| SD 卡 | SDMMC Slot1，1-bit：CLK=GPIO14、CMD=GPIO13、D0=GPIO15，无 CD；默认 20 MHz，失败降 10/5 MHz |
| WS2812 | DIN=GPIO46，2 颗级联 |
| ADC 按键 | SW2 约 0–500 mV，SW3 约 1300–1800 mV |
| PSRAM | CLK IO=GPIO30、CS IO=GPIO26 |

> 当前源码中未发现明确的开发板型号宏或板级配置文件；配网/激活代码中的 `bread-compact-wifi` 属于沿用小智示例的 board 字段，不宜直接视作本项目真实板型。

---

## 软件架构

### `app_main()` 初始化顺序

1. 创建 `sr→encoder`、`encoder→ws`、`ws→decoder` 三个 PSRAM 环形缓冲。
2. 创建 WebSocket 事件组，注册唤醒、VAD、文本帧、二进制音频帧回调。
3. 初始化三模式仲裁、ADC 按键、LVGL 并刷新标题。
4. 初始化 SD、OTA、Wi-Fi、SNTP 校时、云端激活、ES8311 音频。
5. 摄像头默认不上电初始化，只在进入监控模式时按需启动。
6. 初始化预览视图、状态灯、门铃、录像、SR、Opus 编解码、WebSocket 和 HTTP 服务。
7. 创建 WebSocket 音频发送任务。
8. 调用 `xiaozhi_ota_mark_valid()`，取消启动失败自动回滚。

### 主要 FreeRTOS 任务

| 任务名 | 功能 | 栈 | 优先级 | 核心 |
|---|---|---:|---:|---:|
| `appmode` | 三模式仲裁队列 | 4 KB | HIGH(4) | 0 |
| `xiaozhi_sr_feed_task` | ES8311 音频喂给 AFE | 32 KB | AUDIO(5) | 1 |
| `xiaozhi_sr_fetch_task` | 唤醒/VAD/PCM 输出 | 32 KB | AUDIO(5) | 1 |
| `xiaozhi_audio_encoder_task` | PCM → Opus | 32 KB | AUDIO(5) | 1 |
| `xiaozhi_audio_decoder_task` | Opus → PCM | 32 KB | AUDIO(5) | 1 |
| `xiaozhi_ws_send_audio_task` | 发送 Opus 至 WebSocket | 16 KB | AUDIO(5) | 1 |
| `cam_preview` | 摄像头预览与帧分发 | 8 KB | NORMAL(3) | 0 |
| `recorder` | MJPEG-AVI 写盘 | 6 KB | LOW(2) | 0 |
| `doorbell` | 门铃事件处理 | 4 KB | NORMAL(3) | 0 |
| `sd_monitor` | SD 插拔与重挂载守护 | 4 KB | LOWEST(1) | 0 |
| `time` | SNTP 后每秒刷新时间 | 4 KB | LOW(2) | 0 |
| `http_stream` | MJPEG 流发送 | 5 KB | NORMAL(3) | 0 |
| `led_follow` | 摄像头状态轮询与 WS2812 控制 | 2.5 KB | LOW(2) | 0 |

所有业务任务统一通过 `xiaozhi_task_create()` 创建：优先把栈放到 PSRAM，失败时回落内部 RAM。LVGL 任务与定时器由 `esp_lvgl_port` 管理。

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
OV2640（QVGA JPEG）
  → cam_preview
      ├→ LVGL 全屏预览
      ├→ recorder（MJPEG-AVI → /sdcard/DCIM/<日期>）
      └→ xiaozhi_http /stream（MJPEG multipart）
```

- 预览目标 10 fps，录像目标 8 fps，录像每 3 分钟切片。
- HTTP 流复用摄像头预览帧，不单独再次抓帧，避免拖慢本地预览。
- 只有监控模式下 `/stream` 有视频源，其它模式返回 503。
- 同一时刻只服务一个 MJPEG 预览客户端。

---

## 工作模式与交互

三种模式由 `xiaozhi_appmode` 统一仲裁，互斥运行：同一时刻只有一个模式处于 active 状态。各模块通过 `xiaozhi_appmode_register()` 注册 `enter/exit/trigger` 钩子，进入按注册顺序执行，退出按相反顺序执行。

| 入口 | 行为 |
|---|---|
| SW2 单击 | 循环切换：语音 → 门铃 → 监控 → 语音 |
| SW2 长按 | 触发门铃；若不在门铃模式则先切到门铃模式 |
| SW2 双击 | 打开/关闭设备详情页（版本 / Flash / PSRAM / SD） |
| SW3 单击 | 显示/隐藏屏幕底部推流地址 |
| SW3 长按 | 清除 Wi-Fi 配网信息并重启，需重新扫码配网 |
| 语音 `Mode.SetMode` | 云端 IoT 指令切换模式 |
| ASR 文本兜底 | 云端未下发 IoT 指令时，用识别文本关键词切模式（默认开启） |
| HTTP `/api/mode?set=...` | 上位机或浏览器远程切换模式 |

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

### 本地 HTTP API

设备监听 80 端口，浏览器或 Android App 可直接访问 `http://<设备IP>/`。

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/`、`/index.html` | 首页：当前模式、录像状态、SD 容量、实时预览与目录入口 |
| GET | `/list?dir=...` | 浏览 SD 卡目录页（HTML） |
| GET | `/download?path=...` | 下载文件（`.avi` / `.jpg` / `.csv`） |
| GET | `/stream` | MJPEG 实时预览，multipart/x-mixed-replace |
| GET | `/api/status` | 状态 JSON，供网页/App 轮询 |
| GET | `/api/list?dir=...` | 目录 JSON，供 Android App 使用 |
| GET | `/api/mode?set=...` | 切换模式：`voice` / `doorbell` / `monitor` / `next` |
| GET | `/api/ota/list` | OTA 包列表 |
| GET | `/api/ota/status` | OTA 状态 |
| POST | `/api/ota/apply` | 应用指定 OTA 包 |
| POST | `/api/ota/upload` | 上传 OTA 包 |
| POST | `/api/ota/reboot` | 重启设备 |

路径参数只接受 `/sdcard` 下的相对路径，拒绝 `..` 与绝对路径；大文件下载按 4 KB 分块 chunked 发送。

---

## 构建、烧录与调试

### ESP32 下位机

推荐环境：ESP-IDF 5.3.4，目标 `esp32s3`。

```powershell
cd ai_xiaozhi
idf.py set-target esp32s3
idf.py menuconfig
idf.py build
idf.py -p COMx flash monitor
```

- `COMx` 替换为实际串口号。
- 串口波特率 115200。
- 分区表使用 `partitions.csv`，双 OTA 槽：

```text
nvs       data nvs     0x9000    0x6000
otadata   data ota     0xf000    0x2000
phy_init  data phy     0x11000   0x1000
model     data spiffs  0x12000   0x4e000
ota_0     app  ota_0    0x60000   0x3d0000
ota_1     app  ota_1    0x430000  0x3d0000
```

> 注意：当前工作树中只找到 `ai_xiaozhi/main/CMakeLists.txt`，未找到 `ai_xiaozhi/CMakeLists.txt`。但 `pack_ota.ps1` 与 `main.c` 注释均引用根 `CMakeLists.txt`。从干净源码构建前，请补齐/恢复该文件，否则 `idf.py` 无法正常初始化工程。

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

- 分区采用双 OTA 槽，升级只更新 app 分区；`srmodels`、bootloader、分区表仍需 USB 烧录。
- 设备启动流程走到 `app_main()` 末尾后调用 `xiaozhi_ota_mark_valid()`，取消“下次自动回退旧分区”。
- 支持两种入口：
  - 手机/浏览器通过 `/api/ota/upload` 推送升级包；
  - 将升级包放入 SD 卡 `/sdcard/OTA`，通过设备详情页或 App 选择安装。
- `tools/pack_ota.ps1` 可批量生成多版本 app 镜像：

```powershell
powershell -ExecutionPolicy Bypass -File tools\pack_ota.ps1
powershell -ExecutionPolicy Bypass -File tools\pack_ota.ps1 -Versions 1.0.0,2.0.0,3.0.0
```

脚本默认加载 IDF 环境：

```text
C:\Espressif\tools\Microsoft.v5.3.4.PowerShell_profile.ps1
```

可用 `-IdfProfile` 覆盖。产物位于 `ai_xiaozhi/OTA/ai_xiaozhi_V1.0.bin` 等文件，内容即 `build\atguigu_aixiaozhi.bin` app 镜像。

---

## Android 上位机

Android 工程位于 `xiaozhi-android-display/`，采用 MVVM + ViewBinding：

- `data/`：封装 HTTP API、MJPEG 流、OTA API 与 SD 条目模型。
- `ui/`：`MainActivity`、`FileBrowserActivity`、`OtaActivity`。
- `viewmodel/`：状态持有与异步任务调度。

上位机与设备共用同一套 HTTP 接口，所有网络调用为阻塞式，必须在子线程执行。App 会优先请求 `/api/list` 的 JSON；旧固件没有该接口时回退解析 `/list` 的 HTML。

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

- 小智开发文档：`https://xiaozhi.dev/docs/`
- 小智文档站：`https://xiaozhi.me/docs`
- ESP-IDF：`https://docs.espressif.com/projects/esp-idf/`
- LVGL：`https://docs.lvgl.io/`

---

## 已知事项与维护说明

1. **顶层 CMakeLists 缺失**：当前工作树只有 `main/CMakeLists.txt`，构建/打包前需恢复 `ai_xiaozhi/CMakeLists.txt`。
2. **`sdkconfig` 被忽略**：`ai_xiaozhi/.gitignore` 忽略 `sdkconfig`，当前工作区存在 IDF 5.3.4 配置；新克隆后需生成或恢复。
3. **模型描述**：历史 README 曾写“DeepSeek 大模型”，源码中未出现 DeepSeek 字样；实际模型由小智后端配置。
4. **推流表述**：源码实现为设备提供 HTTP MJPEG 服务、上位机主动拉取，并非设备主动 push。
5. **功放型号**：历史 README 写 NS4150B，源码只体现 PA 控制脚 GPIO7，未找到型号证据。
6. **默认关闭项**：SD 写速自检默认为 0；门铃事件 CSV 日志默认为 0；监控模式下语音唤醒默认不被门控。
7. **文档缺口**：源码注释引用 `main/doc/OTA.md`、`Doc/整体规划.md`、`SCH_原理图.pdf`，但当前仓库未包含这些文件，`main/doc/` 还被 `.gitignore` 忽略。
8. **开机图**：`main/image.jpg` 存在，但 `main/CMakeLists.txt` 与 `xiaozhi_lcd.c` 注释称开机图已删除；描述开机画面前需先澄清。
9. **机器相关配置**：Android `local.properties` 中的 SDK 路径需按本机修改。
10. **原始内容保留**：下文原样保留旧 README 的功能说明与截图，便于历史追溯。

---

## 原始功能说明与截图（按原 README 保留）

AI语音聊天，视频监控项目

下机位主要功能

  1. 主控芯片选型：`ESP32-S3FN8`
   1. Xtensa® 32 位 LX7 **双核**处理器, 时钟频率：最高 240 MHz
   2. 384 KB ROM：用于程序启动和内核功能调用
   3. 512 KB 片上 SRAM：用于数据和指令存储，时钟频率可配置，最大 240 MH
   4. 8MB片内Flash(用于烧写程序)
   5. 45 个可编程 GPIO
   6.  2 个 SPI 接口用于连接 flash 和 RAM
   7. 2 个通用 SPI 接口
   8.  LCD 接口
   9.  DVP 8 位 + 16 位摄像头接口
   10.  3 个 UART 接口
   11. 2 个 I2C 接口
   12.  2 个 I2S 接口
   13. RMT (TX/RX)
   14. 4个54 位通用定时器 , 1个52位系统定时器和 3个看门狗定时器

  <img width="2035" height="1279" alt="6765e22489e9a040207c45bebacf4d72" src="https://github.com/user-attachments/assets/c57566ca-cc13-4a10-999d-7afb91f0c81a" />
  
  2、蓝牙wifi 低功耗蓝牙（基于 GATT）传输方式，二维码扫描配网，SW3重新复位配网，需要重新扫描连接，配网成功，自动连接已配置的wifi

 <img width="394" height="685" alt="image" src="https://github.com/user-attachments/assets/565fc6bd-4358-458e-8722-270f7d6906c2" />

  <img width="389" height="402" alt="image" src="https://github.com/user-attachments/assets/b2d77b5d-301a-487d-a1c6-22289bf15e7b" />

 <img width="385" height="537" alt="image" src="https://github.com/user-attachments/assets/b215888d-e146-4eaf-b801-4a2464052c76" />

  
  3、LVGL渲染 ，配网成功，欢迎页面，也是语音交互页面，可语音切换模式，按键切换模式
  
  <img width="2270" height="1024" alt="25308522e5c8f1d3b0935bd8fb1347d2" src="https://github.com/user-attachments/assets/93bc2cd8-6314-44fe-9e97-c7b68d730036" />


  
  4、语音模式，AI智能聊天，采用DeepSeek大模型，使用websocekt通信,任何模式都可以语音交互
  
  语音交换流程：<img width="1565" height="612" alt="语音处理架构" src="https://github.com/user-attachments/assets/5ce26760-8180-4746-aef0-a897b18d8bf8" />
  
  开发参考虾哥开源文档：https://xiaozhi.dev/docs/ \n
  
  虾哥提供的后端交互智能体平台：<img width="696" height="373" alt="image" src="https://github.com/user-attachments/assets/92bf93ac-bc71-4b7e-b404-44ce2e04d9ac" />

  5、门铃模式
    <img width="2837" height="1280" alt="2bb18505b8b0a1b49e578ae8dadbd152" src="https://github.com/user-attachments/assets/80c03d2e-95ba-43f2-a7e0-6b7f104bdcec" />

  6、监控模式，摄像头OV2640驱动 缓存监控录像到SD卡，使用http协议，推流摄像头数据到上机位展示
  <img width="2837" height="1280" alt="8e2178661c4c8bf709dc2b7981fc0747" src="https://github.com/user-attachments/assets/a9df8302-fc71-42cb-9aaa-9383b7c48286" />



上机位

安卓和HTML分别实现，控制切换模式，安卓扫描二维码，使用蓝牙配网，接收下机位监控画面，展示SD卡数据

安卓界面

<img width="387" height="823" alt="image" src="https://github.com/user-attachments/assets/dc7164fd-85b0-4913-9279-0e9b85900c21" />
<img width="380" height="814" alt="image" src="https://github.com/user-attachments/assets/911c1bb3-70bd-45c1-bcbb-5aa088538512" />


HTML界面

<img width="385" height="818" alt="image" src="https://github.com/user-attachments/assets/dec74102-142d-4aae-a288-20d6b038570e" />

