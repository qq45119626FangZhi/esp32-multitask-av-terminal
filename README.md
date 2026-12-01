**# esp32-multitask-av-terminal**



ESP32-S3 多任务音视频终端，

集 ***\*AI 语音聊天、门铃、视频监控、SD 卡录像、局域网 Web 预览、Android 上位机控制、预览下载，OTA远程升级\**** 于一体。项目由一个 ESP32-S3 下位机工程和一个 Android 上位机工程组成，两者通过 HTTP/WebSocket 协同工作。



\- 下位机：`ai_xiaozhi/`，基于 ESP-IDF 5.3.4 + FreeRTOS，负责音频采集/播放、语音识别、云端对话、摄像头预览、录像、配网、本地 HTTP 服务和 OTA。

\- 上位机：`xiaozhi-android-display/`，Android App 负责扫描二维码配网、切换工作模式、查看实时 MJPEG 预览、浏览 SD 卡文件以及发起 OTA 升级。

\- 项目参考了小智（虾哥）开源生态：`https://xiaozhi.dev/docs/`、`https://xiaozhi.me/docs`。



\---



**## 目录**



\- [项目简介](#项目简介)

\- [系统架构](#系统架构)

\- [功能特性](#功能特性)

\- [目录结构](#目录结构)

\- [硬件设计](#硬件设计)

\- [软件架构](#软件架构)

\- [工作模式与交互](#工作模式与交互)

\- [网络服务与接口](#网络服务与接口)

\- [文件管理（SD 卡）](#文件管理sd-卡)

\- [构建、烧录与调试](#构建烧录与调试)

\- [OTA 升级](#ota-升级)

\- [Android 上位机](#android-上位机)

\- [运行流程](#运行流程)

\- [依赖与版本](#依赖与版本)

\- [已知事项与维护说明](#已知事项与维护说明)

\- [原始功能说明与截图（按原 README 保留）](#原始功能说明与截图按原-readme-保留)



\---



**## 项目简介**



本项目是一套面向 ESP32-S3 的多任务音视频终端方案。设备上电后通过 BLE 配网接入 Wi-Fi，随后完成云端激活与时间同步，默认进入语音模式。用户可通过按键、语音指令或上位机 HTTP 接口，在语音、门铃、监控三种互斥模式之间切换。



语音模式下，设备通过 ES8311 采集 16 kHz/16 bit 单声道 PCM 音频，经 ESP-SR 完成唤醒与 VAD 检测，再由 Opus 编码后通过 WebSocket 发送到小智后端；后端返回的 Opus 音频经解码后播放，文本则交给 IoT 指令或界面展示。



门铃模式下，SW2 长按或语音可触发门铃事件，设备执行提示音、事件记录和事件录像。



监控模式下，OV2640 摄像头按需启动，画面同时供 LVGL 本地预览、SD 卡 MJPEG-AVI 循环录像和局域网 MJPEG 推流使用。设备自身不主动推送视频流，而是由浏览器或 Android App 主动拉取 `http://<设备IP>/stream`。



\---



**## 系统架构**



\```text

​             ┌──────────────────────── Android 上位机 ────────────────────────┐

​             │ 配网二维码 / 模式切换 / MJPEG 预览 / SD 文件浏览下载删除 / OTA   │

​             └───────────────────────────┬───────────────────────────────────┘

​                           │ HTTP / WebSocket

┌────────────────────────────────────────────────────▼────────────────────────────────────────┐

│                 ESP32-S3 下位机（ai_xiaozhi）                 │

│                                                │

│  ┌──────────┐  ┌──────────┐  ┌──────────┐  ┌──────────┐  ┌──────────┐          │

│  │ 按键/LED │  │ Wi-Fi/BLE│  │ 音频 ES8311│  │ OV2640  │  │ SD/FATFS │          │

│  └────┬─────┘  └────┬─────┘  └────┬─────┘  └────┬─────┘  └────┬─────┘          │

│    │        │        │        │        │              │

│  ┌────▼──────────────▼──────────────▼──────────────▼──────────────▼─────────────────────┐  │

│  │            FreeRTOS 任务 + 环形缓冲（PSRAM 优先）             │  │

│  │  appmode / SR+VAD / Opus / WebSocket / cam_preview / recorder / httpd / OTA / LED   │  │

│  └────┬──────────────┬──────────────┬──────────────┬──────────────┬─────────────────────┘  │

│    │        │        │        │        │              │

│  ┌────▼─────┐  ┌────▼─────┐  ┌────▼─────┐  ┌────▼─────┐  ┌────▼─────┐          │

│  │ LVGL UI │  │ 云端激活 │  │ WSS 对话 │  │ 本地 Web │  │ 双 OTA  │          │

│  └──────────┘  └──────────┘  └──────────┘  └──────────┘  └──────────┘          │

└──────────────────────────────────────────────────────────────────────────────────────────────┘

\```



\---



**## 功能特性**



**### 下位机功能**



\1. ***\*主控平台\****：ESP32-S3FN8，双核 Xtensa LX7，最高 240 MHz，8 MB Flash，512 KB 片上 SRAM，外扩 PSRAM。

\2. ***\*BLE 配网\****：基于 `wifi_prov_mgr` + NimBLE，LCD 显示二维码，PoP 为 `abcd1234`；SW3 长按可清除配网并重启。

\3. ***\*LVGL 界面\****：ST7789V 320×240 SPI LCD，LVGL 9，显示欢迎页、语音交互页、模式标题、时间、二维码、设备详情、OTA 进度和底部推流地址。

\4. ***\*AI 语音聊天\****：ES8311 音频编解码，ESP-SR 唤醒/VAD，Opus 编解码，WebSocket over TLS 与小智后端交互。

\5. ***\*门铃模式\****：SW2 长按或语音触发，播放提示音、屏显提示、记录事件并联动事件录像。

\6. ***\*监控模式\****：OV2640 DVP QVGA/JPEG 预览，本地 LVGL 全屏显示，MJPEG-AVI 录像写 SD 卡，3 分钟切片、循环覆盖、卡满/掉盘降级。

\7. ***\*局域网 Web\****：设备监听 80 端口，提供首页、目录浏览、文件下载、MJPEG 预览、状态 JSON、模式切换、文件上传/删除与 OTA API。

\8. ***\*文件管理\****：HTTP 侧支持目录 JSON 列表、下载（含 Range）、上传（自动建多级目录）与***\*递归删除\****；`/sdcard/xiaozhi` 下统一管理录像、抓拍、日志、配置、OTA 包与上传文件。

\9. ***\*OTA 升级\****：双 OTA 分区，支持手机推送包与 SD 卡安装包，启动成功后取消回滚保护。

\10. ***\*状态灯\****：2 颗 WS2812，用 RMT 驱动；门铃事件录像期间 LED2 白色满亮度，退出模式熄灭。

\11. ***\*多任务调度\****：语音链路绑定 core1，其余业务多数绑定 core0；任务栈与环形缓冲优先放 PSRAM。



**### 上位机功能**



\- 扫描设备 BLE 配网二维码，下发 Wi-Fi 名称与密码。

\- 读取设备状态并显示当前模式、流状态、SD 容量等。

\- 远程切换 `voice` / `doorbell` / `monitor` 或循环下一个模式。

\- 拉取 MJPEG 实时预览。

\- 浏览 SD 卡中的录像、抓拍与日志（`/api/list`，先目录后文件，旧固件回退解析 `/list` HTML）。

\- 点击文件下载到手机：实时显示百分比 / 速率 / 已传字节，图片视频进 `DCIM/Xiaozhi`（相册可见），其它文件进 `Download/Xiaozhi`。

\- ***\*长按文件或目录删除\****：目录由下位机递归删除其中全部文件与子目录，删除后自动刷新列表。

\- 查看 OTA 列表、上传/应用升级包并重启设备。



\---



**## 目录结构**



\```text

esp32-multitask-av-terminal/

├── README.md             # 本文档（含原始 README 内容）

├── LICENSE              # 仓库许可证

├── ai_xiaozhi/            # ESP32-S3 下位机工程

│  ├── main/

│  │  ├── main.c           # app_main 入口与初始化编排

│  │  ├── CMakeLists.txt       # main 组件注册

│  │  ├── idf_component.yml     # ESP-IDF 组件依赖清单

│  │  ├── adc_button/        # ADC 按键（SW2/SW3）

│  │  ├── app/            # 语音/门铃/监控三模式仲裁

│  │  ├── audio/           # ES8311、SR/VAD、Opus 编解码

│  │  ├── camera/          # OV2640 DVP 驱动与引脚

│  │  ├── common/          # 任务、栈、优先级、环形缓冲公共封装

│  │  ├── display/          # LCD、LVGL、摄像头预览与 UI 覆盖层

│  │  ├── doorbell/         # 门铃业务

│  │  ├── internet/         # Wi-Fi 配网、激活、WebSocket、HTTP、SNTP

│  │  ├── led/            # WS2812 状态灯

│  │  ├── ota/            # OTA 升级

│  │  ├── storage/          # SD 卡、录像、事件日志

│  │  ├── vol_iot_desc/       # IoT 描述 JSON 与初始状态

│  │  └── doc/            # 项目介绍 / 整体规划 / OTA 说明

│  ├── OTA/              # OTA 包输出目录

│  ├── tools/pack_ota.ps1       # 多版本 OTA 打包脚本

│  ├── dependencies.lock       # 组件锁定版本

│  └── partitions.csv         # 双 OTA 分区表

└── xiaozhi-android-display/      # Android 上位机工程

  ├── app/src/main/java/com/xiaozhi/display/

  │  ├── data/           # HTTP API（状态/模式/列表/下载/删除）、MJPEG 流、OTA API、SD 条目模型

  │  ├── ui/            # MainActivity / FileBrowserActivity / OtaActivity

  │  └── viewmodel/         # MVVM ViewModel

  ├── gradle/wrapper/        # Gradle Wrapper

  ├── gradlew / gradlew.bat     # 构建入口

  └── local.properties        # 本机 Android SDK 路径（机器相关）

\```



\---



**## 硬件设计**



**### 芯片与系统配置**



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



**### 主要器件**



| 模块 | 型号/说明 | 关键参数 |

|---|---|---|

| 音频编解码 | ES8311 | I2C 控制，I2S 数据，16 kHz / 16 bit / 单声道 PCM |

| 功放 | GPIO 控制（源码仅体现 PA 引脚，未硬编码型号） | PA pin = GPIO7 |

| 显示屏 | ST7789V | SPI2，320×240，RGB565，20 MHz |

| 摄像头 | OV2640 | DVP，QVGA 320×240，JPEG/RGB565，XCLK 20 MHz |

| 存储 | SDMMC 1-bit + FATFS | 挂载点 `/sdcard` |

| 状态灯 | WS2812 ×2 | RMT，DIN = GPIO46 |

| 按键 | ADC 按键 | SW2 / SW3，ADC1_CH7 |



**### 引脚表**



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



\> 当前源码中未发现明确的开发板型号宏或板级配置文件；配网/激活代码中的 `bread-compact-wifi` 属于沿用小智示例的 board 字段，不宜直接视作本项目真实板型。



\---



**## 软件架构**



**###** **`app_main()`** **初始化顺序**



\1. 创建 `sr→encoder`、`encoder→ws`、`ws→decoder` 三个 PSRAM 环形缓冲。

\2. 创建 WebSocket 事件组，注册唤醒、VAD、文本帧、二进制音频帧回调。

\3. 初始化三模式仲裁、ADC 按键、LVGL 并刷新标题。

\4. 初始化 SD、OTA、Wi-Fi、SNTP 校时、云端激活、ES8311 音频。

\5. 摄像头默认不上电初始化，只在进入监控模式时按需启动。

\6. 初始化预览视图、状态灯、门铃、录像、SR、Opus 编解码、WebSocket 和 HTTP 服务。

\7. 创建 WebSocket 音频发送任务。

\8. 调用 `xiaozhi_ota_mark_valid()`，取消启动失败自动回滚。



**### 任务、栈与内存占用**



约定：业务任务一律通过 `xiaozhi_task_create()` 创建，栈***\*优先分配在 PSRAM\****（`MALLOC_CAP_SPIRAM`），失败才回落内部 RAM；

栈大小与优先级枚举集中在 `main/common/xiaozhi_common.h`（`xiaozhi_task_stack_t` / `xiaozhi_task_prio_t`），禁止写魔法数字。



***\*业务任务（默认创建 14 个，栈在 PSRAM，合计 197,632 B ≈ 193 KB）\****



| 任务 | 栈 | 优先级 | 核心 | 主循环逻辑 |

|---|---:|---:|---:|---|

| `appmode` | 4 KB | HIGH(4) | 0 | 阻塞等模式切换队列，串行执行旧模式 `on_exit` → 新模式 `on_enter`，刷新标题/表情并上报 IoT `Mode`；本身不碰硬件，外设启停全靠各模块注册的钩子 |

| `xiaozhi_sr_feed_task` | 32 KB | AUDIO(5) | 1 | I2S 读一块 ES8311 PCM → `afe->feed()`；阻塞点就是 I2S 读，节奏由音频硬件时钟决定 |

| `xiaozhi_sr_fetch_task` | 32 KB | AUDIO(5) | 1 | `afe->fetch()` 取 WakeNet/VAD 结果；唤醒后先补 `vad_cache`（前滚缓存，避免吃字）再输出，仅"已唤醒 + `VAD_SPEECH`"时写 `sr2encoder` |

| `xiaozhi_audio_encoder_task` | 32 KB | AUDIO(5) | 1 | 从 `sr2encoder` 反复取块凑满 60 ms PCM 一帧 → Opus（16 kHz/单声道/32 kbps）→ 写 `encoder2ws` |

| `xiaozhi_audio_decoder_task` | 32 KB | AUDIO(5) | 1 | 从 `ws2decoder` 取 Opus 帧逐帧解码 → `esp_codec_dev_write()` 直接播；是否该播由 WS 文本帧控制，本任务只管往下流 |

| `xiaozhi_ws_send_audio_task` | 16 KB | AUDIO(5) | 1 | 从 `encoder2ws` 取一包；只有 `LISTENING` 状态才 `send_bin`，其它状态取出即丢（收纳状态空转） |

| `cam_preview` | 8 KB | NORMAL(3) | 0 | 30 fps 限速 grab；同一帧按 tap 分发给录像/推流（不二次抓帧）；到绘制时刻把 JPEG 拷进 64 KB 帧缓冲并释放信号量 |

| `cam_disp` | 8 KB | LOW(2) | 1 | 等新帧信号量 → JPEG 解 RGB565 → 缩放 + 北京时间水印 → 非阻塞取 LVGL 锁刷屏，取不到就丢帧，绝不阻塞采集 |

| `recorder` | 6 KB | LOW(2) | 0 | 监控模式吃 camview 的 tap 队列、事件录像自己 grab；写 MJPEG-AVI（24 fps），180 s 切片、每 3 s 回填 AVI 头 + fsync、剩余 < 16 MB 触发回收最旧文件 |

| `doorbell` | 4 KB | NORMAL(3) | 0 | 等门铃队列：去抖 → 起事件录像 → 响铃 → WS 上报 `Doorbell` → 追加 `event.csv`（每次写完即 flush） |

| `sd_monitor` | 4 KB | LOWEST(1) | 0 | 周期 fstatfs 探卡（无 CD 脚）；掉卡卸载，下一轮按 20/10/5 MHz 逐档降速重挂 |

| `time` | 4 KB | LOW(2) | 0 | 一次性 SNTP 校时（成功后 `deinit` 停掉后台轮询），之后每 1 s 刷新屏幕时间；未授时或全屏预览时跳过 |

| `xiaozhi_net` | 6 KB | LOW(2) | 0 | TCP 8080：listen/accept 单客户端，行协议 `GET/PUT/LS/DEL/STAT/PING/QUIT` |

| `http_stream` | 5 KB | NORMAL(3) | 0 | 收 `/stream` 请求；帧 tap 回调把 JPEG 拷进 2 槽 PSRAM 环缓（15 fps，满则丢最旧）；发送时 multipart 头 + JPEG 合并成一次 `send_chunk` |

| `led_follow` | 2.5 KB | LOW(2) | 0 | 200 ms 轮询预览开关，仅状态跳变时点灯；`XIAOZHI_LED_FOLLOW_CAMVIEW=0`，***\*默认不创建\****（加上则为 15 个任务、200,192 B ≈ 195.5 KB） |



\- 核心分配：core1 只放语音链路 + `cam_disp`（155,648 B ≈ 152 KB），其余业务任务在 core0（41,984 B ≈ 41 KB），

 让 AFE/Opus 与显示、存储、网络互不抢同一个核。

\- 栈本身在 PSRAM，但每个任务的 TCB（约 0.5 KB）仍在内部 RAM；启动日志逐条打印

 `stack=… prio=… core=… -> PSRAM/internal RAM`，现场可据此确认是否发生过回落。



***\*组件与系统任务（内部 RAM，合计约 40 KB）\****



| 任务 | 栈 | 优先级 | 核心 | 说明 |

|---|---:|---:|---:|---|

| `httpd` | 4~8 KB 自适应 | 5 | 无绑定 | 本地 HTTP 服务；期望 8 KB，按启动时内部 RAM 最大连续块裁剪，下限 4 KB（IDF 默认 4096） |

| `websocket_task` | 4 KB | 5 | 无绑定 | `esp_websocket_client` 内部收发与重连（连接/网络超时 3 s），TLS 握手也在这里 |

| `cam_task` | 4 KB | 23 | 0 | `esp32-camera` 内部取帧任务（`CONFIG_CAMERA_TASK_STACK_SIZE`，优先级 `configMAX_PRIORITIES-2`） |

| `lvgl` | 8 KB | 4 | 无绑定 | `esp_lvgl_port` 渲染/刷新任务，最大睡眠 500 ms，tick 5 ms |

| `http_dl_pipe` / `http_ul_pipe` | 4 KB ×1 | 2 | 无绑定 | 仅 `pipe=1` 时按下载/上传临时创建（一个连接一个），结束即退出 |

| `main` | 3.5 KB | 1 | 0 | `app_main`，初始化完返回即被删除，栈随之回收 |

| `esp_timer` | 3.5 KB | 22 | 0 | 高精度定时器回调（OTA 延时重启） |

| `sys_evt` | 2.25 KB | 20 | 0 | 系统事件循环（WiFi/IP/配网事件分发） |

| `ipc0` / `ipc1` | 1.25 KB ×2 | 24 | 各核 | 核间调用 |

| `tcpip` | 3 KB | 18 | 0 | lwIP 协议栈 |

| `Tmr Svc` | 2 KB | 1 | 无绑定 | FreeRTOS 软件定时器服务 |

| `IDLE0` / `IDLE1` | 1.5 KB ×2 | 0 | 各核 | 空闲任务，兼任务看门狗（5 s） |

| `BLE (NimBLE + controller)` | 4 KB(host) | — | 0 | 仅首次 BLE 配网期间存在，`wifi_prov_mgr_deinit()` 后释放 |



\- 栈合计：业务 ≈ 193 KB（PSRAM）+ 系统/组件 ≈ 40 KB（内部 RAM），不含 WiFi 驱动内部固定栈与 lwIP pbuf。

\- 系统任务优先级为 IDF 默认值，`sdkconfig` 只显式覆盖了栈大小（`MAIN/TIMER=3584`、`SYSTEM_EVENT=2304`、

 `LWIP_TCPIP=3072`、`IPC=1280`、`IDLE=1536`、`FREERTOS_TIMER=2048`、`CAMERA=4096`、`NIMBLE_HOST=4096`）。

\- 除栈之外，PSRAM 上的固定缓冲：3 个 16 KB 音频 ringbuf（48 KB）、`cam_disp` 64 KB 帧副本、

 MJPEG 推流 2 × 64 KB 上限；内部 RAM 只留给 DMA（mbedtls AES-DMA、摄像头、LVGL、I2S）。

\- 当前未开 `CONFIG_FREERTOS_USE_TRACE_FACILITY`，因此没有运行时栈水位接口；需要时打开该选项并加一条

 `uxTaskGetSystemState()` 路由即可统计各任务 `usStackHighWaterMark`。



**### 音频数据流**



\```text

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

\```



\- 音频参数：16 kHz、单声道、16 bit。

\- Opus 参数：16 kHz、单声道、16 bit、32 kbps、60 ms 帧。

\- 语音模型从 `model` 分区加载；`vad_mode = VAD_MODE_1`，`wakenet_mode = DET_MODE_90`。

\- 默认关闭 AEC/SE/NS，内存优先使用 PSRAM。



**### 视频数据流**



\```text

OV2640（QVGA JPEG，传感器 ~50 fps，应用侧按 30 fps 取帧）

 → cam_preview（tap 分发，采集与显示解耦）

   ├→ cam_disp（core1，JPEG 解码 → 缩放 → 水印 → LVGL，目标 15 fps）

   ├→ recorder（MJPEG-AVI → /sdcard/xiaozhi/record|door/<日期>，24 fps、180 s 切片）

   └→ xiaozhi_http /stream（MJPEG multipart，15 fps、2 帧环形缓冲）

\```



\- 采集上限 30 fps，本地刷新 15 fps，录像 24 fps，推流 15 fps；各消费者自行节流，互不阻塞采集。

\- HTTP 流复用摄像头预览帧，不单独再次抓帧，避免拖慢本地预览。

\- 只有监控模式下 `/stream` 有视频源，其它模式返回 503。

\- 同一时刻只服务一个 MJPEG 预览客户端。

\- 剩余空间低于保留水位时，按时间从旧到新删除 `xiaozhi/record` → `xiaozhi/door` 的文件，

 `log/config/ota/upload` 永不自动清理。



\---



**## 工作模式与交互**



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



\---



**## 网络服务与接口**



**### 云端链路**



\- 配网：BLE `wifi_prov_mgr`，二维码显示于 LCD，PoP 固定 `abcd1234`。

\- 激活：HTTPS POST `https://api.tenclass.net/xiaozhi/ota/`，获取 `websocket.url` 与 `websocket.token`。

\- 对话：WSS，请求头包含 `Authorization: Bearer <token>`、`Protocol-Version: 1`、`Device-Id`、`Client-Id`。

\- 校时：SNTP `ntp.aliyun.com`，时区 `CST-8`，开机拿到 IP 后同步一次。

\- 语音对话所用大模型由小智后端配置；源码中未硬编码具体模型名称。



**### 本地 HTTP API**



设备监听 80 端口，浏览器或 Android App 可直接访问 `http://<设备IP>/`。



| 方法 | 路径 | 说明 |

|---|---|---|

| GET | `/`、`/index.html` | 首页：当前模式、录像状态、SD 容量、实时预览与目录入口 |

| GET | `/list?dir=...` | 浏览 SD 卡目录页（HTML，服务端分块渲染） |

| GET / HEAD | `/download?path=...` | 下载文件（`.avi` / `.jpg` / `.csv`），支持 Range（206），HEAD 探测大小 |

| GET | `/stream` | MJPEG 实时预览，multipart/x-mixed-replace（仅监控模式） |

| GET | `/api/status` | 状态 JSON，供网页/App 轮询 |

| GET | `/api/list?dir=...` | 目录 ***\*JSON\**** 列表 `name/path/dir/size`，供 Android App 使用 |

| GET | `/api/mode?set=...` | 切换模式：`voice` / `doorbell` / `monitor` / `next` |

| POST | `/api/upload?path=...[&mkdir=1]` | 请求体即文件字节，写入 SD；`mkdir=1` 时自动建多级父目录 |

| POST | `/api/delete?path=...` | 删除文件；`path` 为目录时***\*递归删除其中全部文件与子目录\**** |

| GET | `/api/ota/list` | OTA 包列表 |

| GET | `/api/ota/status` | OTA 状态 |

| POST | `/api/ota/apply` | 应用指定 OTA 包 |

| POST | `/api/ota/upload` | 上传 OTA 包（边收边写 flash，同时落卡） |

| POST | `/api/ota/reboot` | 重启设备 |

| GET/POST | `/api/dbg_send`、`/api/dbg_recv`、`/api/dbg_udp` | 带宽诊断，不碰 SD |



路径参数只接受 `/sdcard` 下的相对路径，拒绝 `..` 与绝对路径；大文件下载按 16 KB 分块 chunked 发送，

上传同样 16 KB 一块；httpd 同时最多 4 个连接，URI handler 上限 19 个。



**### TCP 高速通道（端口 8080）**



`internet/xiaozhi_net.c` 提供裸 TCP 文本协议，供 PC 上位机批量传输：`LS`（列目录）、`GET`（下载）、

`PUT`（上传）、`DEL`（删除），协议细节见 `internet/xiaozhi_net.h`。



\---



**## 文件管理（SD 卡）**



设备侧不缓存任何文件状态，列表与删除都直接读/改 FATFS；网页、Android App 与 TCP 通道共用同一套路径规则。



**### 目录布局**



\```text

/sdcard/xiaozhi/record/<YYYY-MM-DD>/REC_*.avi  监控连续录像（180 s 切片）

/sdcard/xiaozhi/door/<YYYY-MM-DD>/EVT_*.avi   门铃事件录像（20 s）+ SNAP_*.jpg 抓拍

/sdcard/xiaozhi/log/event.csv          事件日志（当前开关关闭）

/sdcard/xiaozhi/config/             配置

/sdcard/xiaozhi/ota/               OTA 固件包

/sdcard/xiaozhi/upload/             上位机上传

\```



未授时（SNTP 未成功）时落在各自的 `BOOT/` 子目录。目录宏统一在 `storage/xiaozhi_sdcard.h`，

挂载时按“根 → 子”逐级创建，各模块不自行拼路径。



**### 能力对照**



| 能力 | 内置网页 | Android App | TCP 8080 |

|---|---|---|---|

| 浏览 | `GET /list?dir=`（HTML） | `GET /api/list?dir=`（JSON，先目录后文件） | `LS` |

| 下载 | `GET /download?path=` | 点文件 → `GET /download?path=`，显示百分比/速率/已传字节 | `GET` |

| 上传 | 选择文件 → `POST /api/upload` | OTA 页推固件包 | `PUT` |

| 删除 | 不提供（避免误触） | ***\*长按条目 → 确认 →** **`POST /api/delete?path=`*****\*** | `DEL`（仅单文件） |



**### 删除语义（HTTP，V5 新增）**



\- 文件：`unlink`；目录：***\*递归删除其中所有文件与子目录\****，逐层清空后 `rmdir`。

\- 整棵子树由***\*一次请求\****完成（App 不做逐文件循环），返回 `{"ok":true,"deleted":N,"failed":M}`；

 有失败项时返回 HTTP 500，但仍带 `deleted/failed` 计数，App 提示「删除未完成，失败 N 项」。

\- 路径校验：`..`、绝对路径、空路径一律 `400`；卡未就绪 `503`；目标不存在 `404`。

\- 若删除目标包含***\*正在写的录像文件\****，固件先 `xiaozhi_recorder_stop()` 再删，连续录像删除完成后自动

 `start_continuous()` 恢复——否则 FATFS 会留悬空句柄，`rmdir` 失败且文件被继续写回来。

\- 递归在 httpd 任务内执行，子路径全部在堆上拼（不压 4 KB 任务栈），深度上限 8 层。

\- 删除成功后 App 自动刷新当前目录；被删空的目录不自动重建，下次录像/上传前由

 `xiaozhi_sdcard_ensure_path()` 按需创建。



**### 下载落地（App）**



Android 10+ 走 MediaStore：图片/视频进 `DCIM/Xiaozhi`（相册可见），其它文件进 `Download/Xiaozhi`；

Android 9- 直接写公共目录并用 `MediaScannerConnection` 扫描入库。下载与删除共用同一个单线程队列，

不会并发抢 SD 卡，下载进行中屏蔽删除（反之亦然）。



\---



**## 构建、烧录与调试**



**### ESP32 下位机**



推荐环境：ESP-IDF 5.3.4，目标 `esp32s3`。



\```powershell

cd ai_xiaozhi

idf.py set-target esp32s3

idf.py menuconfig

idf.py build

idf.py -p COMx flash monitor

\```



\- `COMx` 替换为实际串口号。

\- 串口波特率 115200。

\- 分区表使用 `partitions.csv`，双 OTA 槽：



\```text

nvs    data nvs   0x9000   0x6000

otadata  data ota   0xf000   0x2000

phy_init  data phy   0x11000  0x1000

model   data spiffs  0x12000  0x4e000

ota_0   app  ota_0   0x60000  0x3d0000

ota_1   app  ota_1   0x430000  0x3d0000

\```



\> 工程根目录的 `CMakeLists.txt` 定义工程名与 `XZ_OTA_VER`（写进 `esp_app_desc.version`），`main/CMakeLists.txt` 只注册 main 组件。

\> 本机 IDF 装在 `D:\C_Project_IDE\esp\v5.3.4`，不是 `C:\Espressif`，编译前需先设置 `IDF_TOOLS_PATH`、

\> `IDF_PYTHON_ENV_PATH`（指向 IDF 自带 venv，系统 Python 3.14 与 IDF 不兼容）再把 venv 的 `Scripts` 放到 `PATH` 最前，

\> 然后 `call ...\esp-idf\export.bat`；在 PowerShell 里用 `cmd /c "set ""X=..."" && ..."` 会因引号转义丢失变量，

\> 建议写成一个 `.bat` 逐行 `set "X=..."` 再执行。



**### Android 上位机**



环境要求：Java 21、Gradle Wrapper 9.5.0、`minSdk = 26`、`targetSdk = 33`、`compileSdk = 36`。



\```powershell

cd xiaozhi-android-display

gradlew.bat assembleDebug       # 离线构建可加 --offline

adb install -r app\build\outputs\apk\debug\app-debug.apk

\```



首次构建前请按本机 Android SDK 路径修改 `local.properties`：



\```properties

sdk.dir=D:\Android\SDK

\```



该值为原作者本机路径，克隆后应改为自己的 SDK 位置。



\---



**## OTA 升级**



\- 分区采用双 OTA 槽，升级只更新 app 分区；`srmodels`、bootloader、分区表仍需 USB 烧录。

\- 设备启动流程走到 `app_main()` 末尾后调用 `xiaozhi_ota_mark_valid()`，取消“下次自动回退旧分区”。

\- 支持两种入口：

 \- 手机/浏览器通过 `/api/ota/upload` 推送升级包（边收边写 flash，同时落卡 `xiaozhi/ota`）；

 \- 将升级包放入 SD 卡 `/sdcard/xiaozhi/ota`，通过 App 的 OTA 页或 `/api/ota/apply` 选择安装。

\- 版本号由 `CMakeLists.txt` 的 `XZ_OTA_VER` 决定（写入 `esp_app_desc.version`，App/详情页读它显示），

 当前默认 `6.0.0`（V6，2026-12-01 起网速优化冻结）；打包其它版本用 `-DXZ_OTA_VER=x.y.z`，该值会缓存在 `build/CMakeCache.txt`，

 之后不带 `-D` 仍是上次的值，要回默认需再显式编译一次默认版本。

\- `tools/pack_ota.ps1` 可批量生成多版本 app 镜像（默认出 V5.0 / V6.0 两个包）：



\```powershell

powershell -ExecutionPolicy Bypass -File tools\pack_ota.ps1

powershell -ExecutionPolicy Bypass -File tools\pack_ota.ps1 -Versions 5.0.0,6.0.0,7.0.0

\```



可用 `-IdfProfile` 指定 IDF 环境脚本（本机为 `D:\C_Project_IDE\esp\v5.3.4\esp-idf\export.bat` 对应的

PowerShell profile）。产物位于 `ai_xiaozhi/OTA/ai_xiaozhi_V5.0.bin`、`ai_xiaozhi_V6.0.bin`，

内容即 `build\esp32_aixiaozhi.bin`（***\*app 分区镜像\****，不是 merge 出来的全片镜像，全片镜像会被设备拒绝）。



\---



**## Android 上位机**



Android 工程位于 `xiaozhi-android-display/`，采用 MVVM + ViewBinding：



\- `data/`：封装 HTTP API、MJPEG 流、OTA API 与 SD 条目模型。

\- `ui/`：`MainActivity`、`FileBrowserActivity`、`OtaActivity`。

\- `viewmodel/`：状态持有与异步任务调度。



上位机与设备共用同一套 HTTP 接口，所有网络调用为阻塞式，必须在子线程执行。App 会优先请求 `/api/list` 的 JSON；旧固件没有该接口时回退解析 `/list` 的 HTML。



**### SD 文件页（****`FileBrowserActivity`** **+** **`FileViewModel`****）**



\- 点目录进入下一级，「上一级」/返回键回父目录；点文件即下载。

\- 下载显示真实百分比、瞬时/平均速率、已传/总字节，完成后 Toast 完整保存路径

 （图片视频 → `DCIM/Xiaozhi`，其它 → `Download/Xiaozhi`）。

\- ***\*长按条目弹出确认框 →** **`POST /api/delete?path=`*****\***：目录由下位机一次性递归删除，

 完成后 Toast「已删除目录 X（共 N 项）」并自动刷新当前列表。

\- 下载与删除共用同一个单线程 `executor`，互斥执行；网络超时 GET 4 s、删除 30 s（目录大时放宽）。



\---



**## 运行流程**



\1. 设备首次上电，未保存 Wi-Fi 凭据时进入 BLE Provisioning，LCD 显示配网二维码。

\2. 手机扫码连接，使用 PoP `abcd1234` 完成配网。

\3. Wi-Fi STA 成功拿到 IP 后自动重连已配置网络。

\4. HTTPS 激活，获取 WebSocket URL 与 token。

\5. SNTP 校时，标题栏显示北京时间。

\6. 默认进入语音模式；可通过 SW2、语音指令或 HTTP 接口切换模式。

\7. 手机浏览器访问 `http://<设备IP>/`，或打开 Android App；SW3 单击可在屏幕底部显示该地址。

\8. 切到监控模式后，摄像头、预览、录像与 `/stream` 才启动；切走时释放摄像头与画面资源。



\---



**## 依赖与版本**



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



\- 小智开发文档：`https://xiaozhi.dev/docs/`

\- 小智文档站：`https://xiaozhi.me/docs`

\- ESP-IDF：`https://docs.espressif.com/projects/esp-idf/`

\- LVGL：`https://docs.lvgl.io/`

## 

## 项目截图如下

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

