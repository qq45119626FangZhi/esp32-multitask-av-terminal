# bin 大小优化规划

> 目标：在不改变现有功能、交互和业务逻辑的前提下，尽可能减小 app bin，给 A/B OTA 留出安全余量。  
> 本文只做规划，不直接修改代码、不直接改 sdkconfig、不动分区表；每阶段执行前需确认。

---

## 1. 当前基线

### 1.1 当前固件与分区

| 项目 | 数值 |
|---|---:|
| OTA 包 `OTA/ai_xiaozhi_V1.0.bin` | 3,798,256 字节 ≈ 3.62 MiB |
| OTA 包 `OTA/ai_xiaozhi_V2.0.bin` | 3,798,256 字节 ≈ 3.62 MiB |
| `ota_0` 分区 | `0x3D0000` = 3,997,696 字节 ≈ 3.81 MiB |
| `ota_1` 分区 | `0x3D0000` = 3,997,696 字节 ≈ 3.81 MiB |
| 当前剩余空间 | 199,440 字节 ≈ 195 KiB |
| model 分区 | `0x4E000` = 319,488 字节，srmodels 约 291,043 字节 |
| Flash | 8 MiB |
| IDF | 5.3.4 |
| 工程名 | `esp32_aixiaozhi` |

结论：

- 当前 app bin 已经接近 OTA 槽上限，**只剩约 195KB**。
- 后续只要增加页面、字体、协议或组件，就可能 OTA 失败。
- 8MB Flash 下 A/B 双槽已经基本到顶，**不能靠扩大分区解决**，只能减体积或减功能。
- `QIO 80MHz` 只影响 Flash 读取/启动速度，不减小 bin。

### 1.2 体积目标

| 目标 | bin 目标 | 剩余空间 | 说明 |
|---|---:|---:|---|
| 最低安全线 | ≤ 3.50 MiB | ≥ 300KB | 建议至少达到 |
| 推荐目标 | ≤ 3.30 MiB | ≥ 500KB | 给后续迭代留余量 |
| 进取目标 | ≤ 3.10 MiB | ≥ 700KB | 需要动字体/TLS/BLE 等大头 |

优先级：**先做零功能风险项，再做可验证的组件裁剪，最后才评估 TLS/BLE 等中风险项。**

---

## 2. 约束与原则

### 2.1 不允许改变的内容

- 不改三模式状态机和 enter/exit 顺序。
- 不改语音链路的采样率、Opus 参数、任务优先级、core 绑定和 ringbuf 大小。
- 不改摄像头取帧、frame tap、LVGL 视频视图和 JPEG 解码流程。
- 不改 HTTP MJPEG 协议、multipart 格式和网页/Android 接口。
- 不改 OTA 的 A/B 分区、回滚链路和上传接口。
- 不改 SD 卡录像切片、循环覆盖、降频重挂载和录像降级逻辑。
- 不关闭 TLS 证书校验来换体积。
- 不删除现场排障必需的 `ESP_LOGE/ESP_LOGW`。

### 2.2 允许改变的内容

- 编译优化级别、链接裁剪、日志级别。
- 未使用组件、未使用字体、未使用 LVGL widget。
- 未使用摄像头 sensor 驱动、未使用音频 codec。
- 未使用依赖（例如只被注释掉的 qrcode 调用）。
- 不改变功能的资源裁剪。

### 2.3 不建议的做法

- 不建议关闭 Wi-Fi/BLE/TLS/Opus/esp-sr/摄像头/HTTPD/OTA。
- 不建议为省空间关闭证书校验。
- 不建议把中文字体裁剪成只含源码里的字：AI 回复是动态文本，裁剪会导致缺字。
- 不建议把 Emoji 字体裁剪成固定几个：服务端可能下发新 Emoji。
- 不建议先改分区表；A/B 双槽已经到 8MB 上限，改分区是产品决策，不是体积优化。
- 不建议用“压缩 OTA 包”当作第一方案；当前 OTA 是原始镜像写入，压缩需要自定义方案。

---

## 3. 阶段 0：建立基线（必须先做）

### 3.1 目的

先知道 3.62MB 里到底是谁占的，避免盲目删代码。

### 3.2 操作

在工程根目录执行：

```bash
idf.py build
idf.py size
idf.py size-components
idf.py size-files
```

同时保留：

- `build/esp32_aixiaozhi.bin` 的实际大小。
- `build/esp32_aixiaozhi.map`。
- `idf.py size-components` 的前 15 名。
- `idf.py size-files` 的前 30 名。
- `idf.py partition-table` 输出。

### 3.3 记录表

| 指标 | 优化前 | 阶段 1 后 | 阶段 2 后（实测 2026-11-28） | 阶段 3 后 |
|---|---:|---:|---:|---:|
| app bin 字节 | 3,798,256 | 与阶段 2 合并编译（3,623,440） | **3,623,440**（-174,816，-4.60%） |  |
| 剩余 OTA 空间 | 199,440 | 同上 | **374,256**（+174,816，约 365 KiB） |  |
| Flash 占用 | 3,623,346（.text 2,615,090 + .rodata 1,008,000） | 同上 | **3,457,542**（.text 2,493,718 + .rodata 963,568，-165,804） |  |
| IRAM 占用 | 16,383 / 16,384（已满） | 同上 | 16,383 / 16,384（不变） |  |
| DRAM 占用 | DIRAM 266,503 / 341,760（77.98%） | 同上 | **DIRAM 257,487 / 341,760（75.34%，-9,016）** |  |

### 3.5 实测组件体积 Top（`idf_size.py --archives`，优化前）

| 组件 | 合计字节 | 说明 |
|---|---:|---|
| `libespressif__esp-dl.a` | 805,887 | esp-sr 依赖，`dl_module_creator` 197KB + TIE728 卷积汇编约 470KB |
| `lib78__xiaozhi-fonts.a` | 530,965 | `font_puhui_14_1` 272KB + `font_emoji_64` 21×12.3KB≈259KB |
| `liblvgl__lvgl.a` | 361,064 | 其中 .bss 66KB 是 RAM，Flash 约 295KB |
| `libespressif__esp_audio_codec.a` | 172,302 | 仅 Opus 编解码被链接 |
| `libdl_lib.a` | 180,149 | esp-sr 前端/FFT |
| `libbtdm_app.a` + `libbt.a` | 162,472 | Bluedroid + BTDM 控制器 |
| `libmbedtls.a`×2 + `libmbedx509.a` + `x509_crt_bundle.S` | 171,498 | 其中证书 bundle 67,810 |
| `libespressif__esp32-camera.a` | 69,640 | 优化前 16 个 sensor 驱动全开 |

结论（实测）：

- `.text` 与 `.rodata` 各约一半；省体积的关键是**字符串（日志）**和**未用组件代码**。
- `font_puhui_16_4` / `font_puhui_20_4` 在 ELF 中不存在，说明链接器已 GC，**字体字号裁剪没有收益**（只需清理死引用）。
- `audio_codec` 中 AAC/MP3/G711/AMR/FLAC/SBC 等未链接，只有 Opus，**codec 开关对 bin 无收益**（只影响编译时间）。
- 真正有余量的是：日志字符串、LVGL 未用控件、摄像头未用 sensor、qrcode 死依赖。

### 3.4 验收

- 能说清 Top 5 组件是什么。
- 能说清 Top 10 文件是什么。
- 能确认 `font_puhui_14_1`、`font_emoji_64`、mbedTLS、WiFi/BT、esp-sr/esp-dl、LVGL 各自占比。

---

## 4. 阶段 1：零功能风险优化

> 目标：不改任何业务逻辑，仅通过编译、链接、日志和未使用依赖减体积。  
> 预计收益：约 30~100KB，具体以 `size-components` 为准。

### 4.1 编译优化

menuconfig 路径：`Compiler options`。

| 选项 | 建议 | 说明 |
|---|---|---|
| Optimization Level | `Optimize for size (-Os)` | 默认如果是 `-Og`，改 `-Os` 通常收益明显 |
| Link Time Optimization | 先评估后开启 | LTO 可能进一步减体积，但可能暴露链接问题 |
| Assertion Level | 暂不动 | 先不改断言行为，避免影响排障 |
| C++ Exceptions/RTTI | 确认无 C++ 依赖后再关 | 有组件用 C++ 时不要贸然关 |

同时确认链接器已启用：

- `-ffunction-sections`
- `-fdata-sections`
- `-Wl,--gc-sections`

IDF 默认通常已开启，但要用 map 文件确认没有被关闭。

### 4.2 日志级别

menuconfig 路径：`Component config → Log output`。

| 选项 | 建议 | 风险 |
|---|---|---|
| Default log verbosity | `Warning` 或 `Error` | 减少 `ESP_LOGI` 字符串，功能不变 |
| Maximum log verbosity | `Warning` 或 `Error` | 编译期裁掉高等级日志 |
| Bootloader log level | `Warning` | 减少启动日志 |
| `esp_err_to_name` 全量表 | 评估关闭 | 日志里错误名会变成数字，排障略受影响 |

注意：

- 保留 `ESP_LOGE` 和关键 `ESP_LOGW`。
- 不建议把所有日志都关掉，现场排障会变困难。

### 4.3 未使用依赖清理

当前 `main/idf_component.yml` 直接依赖：

- `78/xiaozhi-fonts`
- `espressif/button`
- `espressif/esp-dl`
- `espressif/esp-sr`
- `espressif/esp32-camera`
- `espressif/esp_audio_codec`
- `espressif/esp_codec_dev`
- `espressif/esp_jpeg`
- `espressif/esp_lvgl_port`
- `espressif/esp_websocket_client`
- `espressif/qrcode`

优先检查：

1. `espressif/qrcode`
   - `main/internet/xiaozhi_wifi.c` 里 `esp_qrcode_generate()` 已被注释。
   - 当前屏幕二维码用的是 LVGL 的 `lv_qrcode_create()`，不是 `esp_qrcode_*`。
   - 如果全工程没有其他 `esp_qrcode_*` 调用，可以移除该依赖和 `#include "qrcode.h"`。
   - 这属于“死代码/未使用依赖清理”，不改变功能。

2. `espressif/esp-dl`
   - 它是 `esp-sr` 的依赖，不能直接删。
   - 先确认 `esp-sr` 是否必须带 `esp-dl`，不要盲目移除。

3. `espressif/esp_jpeg` 与 `esp_new_jpeg`
   - `esp32-camera` 用 `esp_jpeg`；`esp-dl` 可能带 `esp_new_jpeg`。
   - 先看 map，确认是否真的重复链接；不要直接删依赖。

### 4.4 阶段 1 验收

- `idf.py build` 通过。
- 启动、WiFi、BLE 配网、语音唤醒、监控预览、门铃、网页/App、OTA 全部回归。
- 记录 bin 大小变化。
- 如果 LTO 导致异常，回退 LTO，保留 `-Os` 和日志优化。

---

## 5. 阶段 2：安全组件裁剪

> 目标：只关闭确定未使用的组件/驱动/字体/widget。  
> 预计收益：约 80~250KB，具体取决于组件配置。

### 5.1 字体与 Emoji

当前代码使用：

- `font_puhui_14_1`：界面中文、标题、详情页、地址条。
- `font_emoji_64`：中央 Emoji。
- `lv_font_montserrat_14`：WiFi 图标。
- `lv_font_montserrat_12`：时间。

代码中还有：

- `extern const lv_font_t font_puhui_16_4;`
- `extern const lv_font_t font_puhui_20_4;`

但当前没有看到实际使用点。需要：

1. 用 `idf.py size-files` 确认 `font_puhui_16_4`、`font_puhui_20_4` 是否被链接进 bin。
2. 如果被链接，移除未使用的 extern 引用，确认对应字体对象没有被强制链接。
3. 如果 `78/xiaozhi-fonts` 组件配置会编译所有字号，关闭未使用字号。

安全边界：

- **不要裁剪 `font_puhui_14_1` 的中文字符集**：AI 回复是动态文本，裁剪会缺字。
- **不要裁剪 `font_emoji_64` 的 Emoji 集合**：服务端可能下发新 Emoji。
- 只处理“完全未使用”的 16/20 字号。

### 5.2 LVGL widget 裁剪

检查当前实际使用的控件：

- `lv_obj`
- `lv_label`
- `lv_image`
- `lv_bar`
- `lv_qrcode`
- 可能还有 `lv_button`、`lv_line` 等

在 menuconfig 的 LVGL 配置中：

- 关闭 demo、example、benchmark。
- 关闭未使用的 widget：chart、table、calendar、keyboard、textarea、roller、dropdown、slider、switch、win、tabview 等。
- 关闭未使用的 theme、font、image decoder。
- 保留 `LV_USE_QRCODE`，因为配网二维码在用。

风险：

- LVGL widget 之间有依赖，关多了可能编译失败。
- 必须逐项编译 + 页面回归，不要一次性全关。

### 5.3 摄像头 sensor 裁剪

当前只用 OV2640。

在 `esp32-camera` 配置中：

- 只保留 OV2640。
- 关闭 OV7725、OV7670、OV3660、OV5640、GC0308、GC032A、SC030IOT 等未使用 sensor。
- 保留 JPEG/DVP 和 PSRAM 支持。

收益通常不大，但属于安全裁剪。

### 5.4 音频 codec 裁剪

当前语音链路只用 Opus。

检查 `esp_audio_codec` 配置：

- 保留 Opus encoder/decoder。
- 关闭 AAC、AMR、MP3、G711、ADPCM 等未使用 codec。
- 不改 Opus 参数、帧长、采样率和任务逻辑。

风险：

- 如果某个 codec 被组件默认链接，关闭后可能编译失败；需要逐项验证。
- 不要动 `esp_codec_dev` 的 ES8311 支持。

### 5.5 esp-sr / esp-dl 裁剪

当前使用：

- 唤醒词模型 `"M"`
- VAD
- AFE feed/fetch

可以评估：

- 关闭未使用的唤醒词模型、命令词模型、语言模型。
- 只保留实际使用的 `"M"` 模型。
- 保留 VAD、AFE、`dl_fft`、`esp-dsp` 等现有依赖。

注意：

- model 分区只有 319,488 字节，srmodels 约 291,043 字节；**model 分区本身不是 app bin 的主要部分**。
- 不要为了减 app bin 去动 model 分区；先看 `size-components` 里 esp-sr/esp-dl 的代码占比。

### 5.6 阶段 2 验收

- 编译通过。
- 配网二维码仍能显示。
- 语音唤醒、VAD、打断、上下行语音正常。
- 监控预览、录像、HTTP 推流正常。
- 门铃 20s 录像、自动停止正常。
- 网页/Android 状态、模式、文件浏览正常。
- OTA 上传/回滚正常。

---

## 6. 阶段 3：中风险优化（需单独确认）

> 这些项可能保持“用户功能”不变，但会改变证书管理、蓝牙协议栈或组件实现，必须单独评审。

### 6.1 TLS 证书 bundle

当前 `xiaozhi_ws.c` 使用：

- `esp_crt_bundle_attach`

可评估：

- 只保留 xiaozhi 服务器所需根 CA，替换完整证书 bundle。
- 或固定服务器证书/中间 CA。

收益：可能几十 KB。

风险：

- 服务器换证书/换 CA 后，设备可能连不上。
- 必须保留证书校验，不能改成“跳过校验”。
- 需要确认服务器证书更新策略。

### 6.2 BLE 协议栈

当前使用 Bluedroid + `wifi_prov_mgr`。

可评估：

- 只做 BLE 配网时，是否可切换到 NimBLE。
- 关闭 Classic BT、未使用 profile。

收益：可能几十到上百 KB。

风险：

- 配网流程、二维码、`FREE_BTDM` 释放行为都要重新回归。
- `wifi_prov_scheme_ble` 与 NimBLE 的兼容性必须实测。
- 不建议在未验证前直接替换。

### 6.3 mbedTLS 功能裁剪

可评估：

- 关闭未使用的 TLS 版本、cipher suite、DTLS、PSK。
- 保留 WSS 所需 TLS 1.2/1.3 和证书校验。

风险：

- 可能导致 WSS 握手失败。
- 必须用真实服务器回归。

### 6.4 不建议动的项

- 不改分区表。
- 不改 OTA A/B 布局。
- 不删 HTTPD/OTA/WS/camera/audio 核心组件。
- 不关闭证书校验。
- 不删除 `ESP_LOGE`。

---

## 7. 推荐执行顺序

```text
阶段 0：基线测量
  ↓
阶段 1：-Os + 日志 + 未使用依赖
  ↓
阶段 2：字体 16/20、LVGL widget、camera sensor、audio codec、esp-sr 未用模型
  ↓
阶段 3：TLS bundle、NimBLE、mbedTLS 裁剪（需确认）
  ↓
回归 + 记录 + 决定是否继续
```

建议先做到：

- **bin ≤ 3.50 MiB，剩余 ≥ 300KB**：满足基本安全。
- 再争取 **bin ≤ 3.30 MiB，剩余 ≥ 500KB**：给后续功能留余量。
- 不要为了追求极限体积牺牲语音、监控、OTA 的稳定性。

---

## 8. 每阶段回归清单

### 8.1 基础

- [ ] 上电启动正常，无 panic/reboot。
- [ ] WiFi 连接、断线重连正常。
- [ ] BLE 配网、二维码显示、配网结束释放 BTDM 正常。
- [ ] SNTP 时间同步正常。

### 8.2 语音

- [ ] 唤醒词可用。
- [ ] VAD 起停正常。
- [ ] 上行 Opus 发送正常。
- [ ] 下行 Opus 解码播放正常。
- [ ] 播放中打断正常。
- [ ] 音量/静音正常。

### 8.3 监控

- [ ] 进入监控模式，LCD 预览正常。
- [ ] 预览目标 10fps 无明显下降。
- [ ] SD 录像正常，180s 切片正常。
- [ ] HTTP MJPEG 网页端正常。
- [ ] Android App 拉流、模式切换、状态、文件浏览正常。
- [ ] 门铃 20s 事件录像、自动停止正常。
- [ ] SD 掉盘/重挂载/录像降级正常。

### 8.4 OTA / 存储

- [ ] `/api/ota/upload` 上传正常。
- [ ] SD 卡 OTA 包安装正常。
- [ ] A/B 分区切换正常。
- [ ] `mark valid` 回滚链路正常。
- [ ] 升级后版本号、设备详情页正常。
- [ ] SD 卡文件浏览/下载正常。

### 8.5 体积

- [ ] `idf.py size` 记录变化。
- [ ] bin ≤ 目标值。
- [ ] OTA 槽剩余 ≥ 300KB（最低）。
- [ ] 没有新增 IRAM/DRAM 溢出。

---

## 9. 风险登记

| 风险 | 影响 | 规避 |
|---|---|---|
| `-Os`/LTO 改变时序 | 语音/摄像头偶发异常 | 分阶段开启，逐项回归 |
| 日志降级 | 现场排障困难 | 保留 ERROR/WARN，保留关键日志 |
| 字体裁剪 | AI 动态中文/Emoji 缺字 | 只删未使用字号，不裁剪 14/emoji 字符集 |
| LVGL widget 裁剪 | 页面编译失败/控件缺失 | 逐项关闭，页面回归 |
| camera sensor 裁剪 | 换摄像头型号不支持 | 当前只用 OV2640 才做 |
| audio codec 裁剪 | 某个 codec 编译失败 | 只保留 Opus，逐项验证 |
| TLS bundle 裁剪 | 服务器换证后连不上 | 固定 CA + 明确更新策略 |
| NimBLE 替换 | 配网失败/释放内存行为变化 | 单独评审，完整配网回归 |
| 分区调整 | OTA 回滚/升级失败 | 本方案不动分区 |

---

## 10. 待确认问题

执行前请确认：

1. `font_puhui_16_4`、`font_puhui_20_4` 是否确实没有使用？
2. `espressif/qrcode` 是否只被注释代码引用，可以移除？
3. 是否可以接受把日志默认级别降到 Warning/Error？
4. 是否可以评估 LTO？如果 LTO 不稳定，是否接受只开 `-Os`？
5. TLS 是否允许改成固定 CA/证书？服务器证书更新策略是什么？
6. BLE 是否允许评估 NimBLE？配网流程是否必须保持 Bluedroid？
7. 是否有“必须保留”的调试日志或组件？
8. 目标体积是“最低 300KB 余量”还是“尽量到 500KB 以上”？

---

## 11. 建议的下一步

1. 先执行阶段 0，拿到 `size-components` / `size-files` 结果。
2. 根据结果确定 Top 5 优化对象，不按猜测动手。
3. 先做阶段 1，确认 bin 变化和功能回归。
4. 再做阶段 2，按“字体 → LVGL → sensor → codec → esp-sr”的顺序逐项验证。
5. 阶段 3 单独评审，不跟阶段 1/2 混在一起。
6. 每阶段保留 bin 大小、map 文件和回归记录。

---

## 12. 结论

当前 3.62MB / 3.81MB 的 OTA 布局只剩约 195KB，**必须优化**。

最稳妥的路线是：

> 先 `-Os` + 日志 + 未使用依赖，  
> 再清未使用字体/LVGL widget/camera sensor/audio codec，  
> 最后才评估 TLS bundle 和 NimBLE。

按这个顺序，目标先做到 **剩余 ≥ 300KB**，再争取 **≥ 500KB**，同时保持语音、监控、门铃、网页/App、OTA 的现有功能和逻辑不变。

---

## 13. 已执行记录（2026-11-28，阶段 1 + 阶段 2 合并实施）

### 13.1 结果

| | 优化前 | 优化后 | 差值 |
|---|---:|---:|---:|
| app bin | 3,798,256 | 3,623,440 | **-174,816 B（-170.7 KiB，-4.60%）** |
| 剩余 OTA 槽（3,997,696） | 199,440 | 374,256 | **+174,816 B**（约 365 KiB，已过 300KB 安全线） |
| `.text` | 2,615,090 | 2,493,718 | -121,372 |
| `.rodata` | 1,008,000 | 963,568 | -44,432 |
| DIRAM `.data` | 41,752 | 32,944 | -8,808 |
| DIRAM 合计 | 266,503 | 257,487 | -9,016 |

### 13.2 各组件实际收益

| 组件 | 优化前 | 优化后 | 差值 | 归因 |
|---|---:|---:|---:|---|
| `liblvgl__lvgl.a` | 361,064 | 295,683 | **-65,381** | 关闭 27 个未用 widget + simple/mono 主题 + examples/demos（其中 Flash .text 261,699→199,310） |
| `libespressif__esp32-camera.a` | 69,640 | 16,404 | **-53,236** | 16 个 sensor 驱动只留 OV2640（Flash .text 49,680→11,671） |
| `libespressif__esp-dl.a` | 805,887 | 797,293 | -8,594 | 日志级别下降带来的连带裁剪 |
| `.rodata` 全局 | 1,008,000 | 963,568 | -44,432 | `CONFIG_LOG_MAXIMUM_LEVEL=2` 编译期删掉全部 `ESP_LOGI` 字符串（大部分是本工程的中文日志） |
| `lib78__xiaozhi-fonts.a` | 530,965 | 530,965 | 0 | 只清理死 extern，字号裁剪无收益（已被 GC） |
| `libesp_audio_codec.a` | 172,302 | 172,314 | +12（噪声） | 只有 Opus 被链接，codec 开关无收益 |
| `espressif/qrcode` 依赖 | 已移除 | — | 少量 | 仅一处注释调用，删除依赖与 `qrcode.h` 引用 |

### 13.3 代码与配置改动清单

配置（`sdkconfig`，备份在 `sdkconfig.before_binsize`）：

1. 日志：`CONFIG_LOG_DEFAULT_LEVEL=2`、`CONFIG_LOG_MAXIMUM_LEVEL=2`（WARN；`ESP_LOGE/ESP_LOGW` 保留）。
2. 摄像头：只保留 `CONFIG_OV2640_SUPPORT=y`，关闭 OV7670/OV7725/NT99141/OV3660/OV3640/OV5640/GC2145/GC032A/GC0308/BF3005/BF20A6/SC030IOT/HM1055/HM0360/MEGA_CCM。
3. LVGL 保留：`LABEL/IMAGE/BAR/QRCODE/CANVAS`（canvas 由 qrcode 依赖）+ `FLEX/GRID`；关闭：ANIMIMG、ARC、ARCLABEL、BUTTON、BUTTONMATRIX、CALENDAR（含 header 配置）、CHART、CHECKBOX、DROPDOWN、IMAGEBUTTON、KEYBOARD、LED、LINE、LIST、MENU、MSGBOX、ROLLER、SCALE、SLIDER、SPAN、SPINBOX、SPINNER、SWITCH、TEXTAREA、TABLE、TABVIEW、TILEVIEW、WIN。
4. 主题：关闭 `LV_USE_THEME_SIMPLE`、`LV_USE_THEME_MONO`，只留 default。
5. 编译：关闭 `LV_BUILD_EXAMPLES`、`LV_BUILD_DEMOS`（examples 会引用被裁掉的 slider/button，导致 `-Werror` 编译失败）。

代码：

1. `main/idf_component.yml`：删除 `espressif/qrcode: ^0.2.0`。
2. `main/internet/xiaozhi_wifi.h`：删除 `#include "qrcode.h"`。
3. `main/internet/xiaozhi_wifi.c`：删除指向 `esp_qrcode_*` 的注释代码。
4. `main/display/xiaozhi_lvgl.c`：删除 `font_puhui_16_4`、`font_puhui_20_4` 死 extern。

### 13.4 踩坑记录

- **`LV_USE_IMGFONT` 不能关**：`font_emoji_32/64_init()` 用 `lv_imgfont_create()`，关掉后 `-Werror=implicit-function-declaration` 直接编译失败。Emoji 字体依赖链 = `font_emoji_64` → `lv_imgfont` → `LV_USE_IMGFONT`。
- **`LV_BUILD_EXAMPLES` 必须关**：examples 里的 `lv_example_anim_timeline_1.c` 依赖 slider/button，widget 裁剪后必然报错。
- **`.rodata` 的组件归属不可信**：`idf_size.py --archives` 会把大量 rodata 归到 `esp_app_format.a` / `libefuse.a`（同一份数据在两次统计里换了主人），所以只看全局 `.rodata` 总量和 `--files` 明细，不要相信单组件 rodata 排名。

### 13.5 未做 / 不建议做（当前收益为零或风险高）

- 字体字号裁剪（16/20 号）：已被链接器 GC，零收益。
- `esp_audio_codec` 关闭 AAC/MP3/G711 等：未链接，零收益，只影响编译时间。
- `esp-dl`（797KB，占 bin 21%）：esp-sr 强依赖，暂不动。
- 证书 bundle（67.8KB）、NimBLE 替换 BLE（约 160KB）：属阶段 3，需单独评审 + 完整配网回归。

### 13.6 待回归

voice 唤醒/VAD/打断、监控预览/录像/推流、门铃、网页与 App、BLE 配网二维码（`lv_qrcode` 仍启用）、OTA 上传与回滚。

---

## 14. A 组（低风险项）执行结果（2026-11-28）

### 14.1 结果

| | A 组前 | A 组后 | 差值 |
|---|---:|---:|---:|
| app bin（文件） | 3,623,440 | **3,507,360** | **-116,080 B（-113.4 KiB，-3.20%）** |
| 镜像大小（`idf_size` 报告） | 3,623,328 | 3,507,236 | -116,092 |
| OTA 槽剩余（3,997,696） | 374,256 | **490,336**（约 478.8 KiB） | +116,080 |
| `.text` | 2,493,718 | 2,470,318 | -23,400 |
| `.rodata` | 963,568 | 877,976 | **-85,592** |
| DIRAM | 257,487 | 249,835 | -7,652（.data -2,540 / .bss -552 / .text -4,560） |

**累计（相对最初 3,798,256）**：-290,896 B（-284.1 KiB，-7.66%），OTA 剩余从 199,440 提到 490,336。

### 14.2 归因（组件级）

| 组件 | A 组前 | A 组后 | 差值 | 归因 |
|---|---:|---:|---:|---|
| `libfreertos.a` | 67,392 | 19,457 | **-47,935** | `configASSERT` 断言表达式字符串（改 SILENT 后整段消失，原 `port.c` 里 47.6KB rodata） |
| `libefuse.a`（rodata 归属池） | 170,086 | 115,641 | **-54,445** | mbedTLS 错误字符串 + 断言字符串 + 汇总 rodata 的实际减少 |
| `libbt.a` | 75,809 | 65,127 | -10,682 | NimBLE 关闭 CENTRAL/OBSERVER/GATT_CLIENT |
| `liblwip.a` | 90,848 | 81,501 | -9,347 | 部分为 rodata 归属漂移，部分为错误名表相关 |
| `libhal.a` | 30,012 | 23,960 | -6,052 | 断言宏（HAL_ASSERT）字符串 |
| `libesp_common.a` | 1,899 | 82 | -1,817 | 关闭 `esp_err_to_name` 名称表 |
| `libwifi_provisioning.a` | 19,924 | 18,146 | -1,778 | BLE 角色裁剪连带 |
| `libheap.a` / `libesp_ringbuf.a` | 10,110 / 3,803 | 8,735 / 2,704 | -1,375 / -1,099 | 断言字符串 |

结论：**断言 SILENT 是 A 组最大收益项（约 -54KB，FreeRTOS + HAL）**，mbedTLS 错误字符串次之；我原先估的 -45~-70KB 偏低，实际 -116KB。

### 14.3 改动清单

| # | 配置项 | 变更 |
|---|---|---|
| A1 | `CONFIG_COMPILER_OPTIMIZATION_ASSERTIONS_ENABLE` → `..._SILENT`；`CONFIG_COMPILER_OPTIMIZATION_ASSERTION_LEVEL` 2→1 | 断言仍 abort，但不打印表达式 |
| A2 | `CONFIG_BT_NIMBLE_MAX_CONNECTIONS` 3→1 | 配网只需 1 条连接 |
| A3 | `CONFIG_BT_NIMBLE_ROLE_CENTRAL/OBSERVER`、`CONFIG_BT_NIMBLE_GATT_CLIENT` y→n | 保留 PERIPHERAL/BROADCASTER/GATT_SERVER |
| A4 | `CONFIG_MBEDTLS_ERROR_STRINGS` y→n | TLS 错误日志显示数字码 |
| A5 | `CONFIG_ESP_ERR_TO_NAME_LOOKUP` y→n | `esp_err_to_name()` 输出数字 |
| A6 | `CONFIG_LOG_COLORS` y→n | 串口日志无 ANSI 颜色 |
| A7 | `CONFIG_LV_LABEL_TEXT_SELECTION` y→n | 未使用 |

### 14.4 副作用（已确认可接受）

- TLS 错误不再是文本（如 `-0x7280`），排障需查 mbedtls 错误码表。
- 断言触发时只 abort，不打印文件/行号/表达式。
- BLE 不能再做 central 扫描 / observer / GATT client（配网不需要）。
- 编译已验证通过，`sdkconfig` 中 A 组各项在 reconfigure 后仍保持关闭（未被 Kconfig select 回填）。

---

## 15. B 组（证书 / WPA3 / nano / 字体统一）执行结果（2026-11-28）

### 15.1 结果

| | A 组后 | B 组后（最终） | 差值 |
|---|---:|---:|---:|
| app bin | 3,507,360 | **3,369,488** | **-137,872 B（-134.6 KiB，-3.93%）** |
| 镜像大小（`idf_size`） | 3,507,236 | 3,369,460 | -137,776 |
| OTA 槽剩余（3,997,696） | 490,336 | **628,208**（约 613.5 KiB） | +137,872 |
| `.text` | 2,470,318 | 2,388,242 | -82,076 |
| `.rodata` | 877,976 | 822,208 | -55,768 |
| DIRAM | 249,835 | 249,627 | -208 |

**累计（相对最初 3,798,256）**：-428,768 B（-418.7 KiB，**-11.29%**），OTA 剩余从 199,440 提升到 628,208（约 613.5 KiB），已超过“推荐 500KB”目标。

### 15.2 归因（实测）

| 项 | 前 | 后 | 差值 | 说明 |
|---|---:|---:|---:|---|
| newlib nano format | `libc.a` 101,487 | `libc_nano.a` 40,863 | **-60,624** | 去掉完整 printf 浮点/长整型格式化代码；7 处 `%f` 已改整数定点 |
| 证书 bundle 常用子集 | `x509_crt_bundle.S.obj` 67,810 | 17,249 | **-50,561** | `MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_CMN`，证书校验保留 |
| 关闭 WPA3 SAE/OWE | `libwpa_supplicant.a` 56,961 | 31,382 | **-25,579** | 只影响 WPA3-only AP |
| 恢复 12px 字库（地址条） | — | `lv_font_montserrat_12` 12,760 | **+12,760** | 监控模式底部地址条用 12px 小字 |
| 其余零散/归属漂移 | — | — | 约 -13,868 | `esp-dl` -8、`net80211` -535、`mbedcrypto` -231、`lvgl` -180 等 |

### 15.3 改动清单

配置（`sdkconfig`）：

1. `CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_FULL` → `..._DEFAULT_CMN`（常用 CA 子集，约 99% 覆盖，仍校验证书）。
2. `CONFIG_ESP_WIFI_ENABLE_WPA3_SAE/OWE_STA` 与 `CONFIG_ESP32_WIFI_ENABLE_WPA3_SAE/OWE_STA` 全部 n。
3. `CONFIG_NEWLIB_NANO_FORMAT=y`。
4. `CONFIG_LV_FONT_MONTSERRAT_12` 保持 y（地址条需要）。

代码：

1. `xiaozhi_http.c`（4 处）、`xiaozhi_recorder.c`（2 处）、`xiaozhi_sdcard.c`（1 处）：`%f/%.1f/%.2f` 全部改整数定点（`x.y` 拼接），JSON 里 `"fps":%u.%u` 仍是合法数字。
2. `xiaozhi_lvgl.c`：标题栏时间 12px → 14px（`font_puhui_14_1`）；底部地址条 14px → **12px**（`lv_font_montserrat_12`），文案前缀 `上位机连接：` → `URL: `、兜底改 `waiting for WiFi IP`（纯 ASCII）。

### 15.4 LTO 实测失败，已回退（开关保留）

| 尝试 | 参数 | 结果 |
|---|---|---|
| 1 | `cu_gcc_lto_set()`（`-flto=auto -flto-partition=max`） | `make.exe: *** couldn't commit memory for cygwin heap, Win32 error 0` → `lto-wrapper failed` |
| 2 | 自写 `-flto=1 -flto-partition=one` | 编译端是 IR、链接端 IDF `LINK_OPTIONS` 仍是 `-fno-lto` → `plugin needed to handle lto object` → `undefined reference to app_main` |

结论：Windows + IDF 5.3.4 + EIDE 内置工具链下 LTO 不可用，`CONFIG_CU_GCC_LTO_ENABLE` **保持关闭**。开关与失败原因已写进根 `CMakeLists.txt` 注释，将来换 Linux 工具链可再评估（估算收益仅 3%~8%，且本工程大头是字体/esp-dl 只读数据，收益有限）。

### 15.5 副作用

- 只能连 WPA2 或 WPA2/WPA3 混合网络，**WPA3-only 路由会连不上**。
- 证书只保留常用根 CA 子集，若小智服务器换成冷门 CA，需要把 CA 补进 bundle（或回退到 `DEFAULT_FULL`，+50KB）。
- 日志中 `%f` 相关输出改为 `x.y` 整数拼接，数值精度保持 1~2 位小数。

---

## 16. 优化总记录（已烧录验收，2026-11-28）

> 状态：**用户已实测烧录成功、功能正常**（语音、监控等）。以下是全部已完成项的汇总。

### 16.1 总体结果

| 阶段 | bin 大小 | 本阶段减少 | 累计减少 | OTA 槽剩余（3,997,696） |
|---|---:|---:|---:|---:|
| 优化前 | 3,798,256 | — | — | 199,440（195 KiB） |
| 阶段 1+2（日志/LVGL/摄像头/死依赖） | 3,623,440 | -174,816 | -174,816（-4.60%） | 374,256 |
| A 组（断言/mbedTLS/NimBLE 等低风险项） | 3,507,360 | -116,080 | -290,896（-7.66%） | 490,336 |
| **B 组（证书/WPA3/nano/字体）** | **3,369,488** | **-137,872** | **-428,768（-11.29%）** | **628,208（613.5 KiB）** |

分段占用变化：

| 段 | 优化前 | 最终 | 变化 |
|---|---:|---:|---:|
| `.text` | 2,615,090 | 2,388,242 | -226,848 |
| `.rodata` | 1,008,000 | 822,208 | -185,792 |
| DIRAM | 266,503 | 249,627 | -16,876 |
| IRAM | 16,383 | 16,383 | 0 |

已超过“推荐 ≤ 3.30 MiB / 剩余 ≥ 500KB”目标（当前 3.21 MiB，剩余 613.5 KiB）。

### 16.2 每项优化的实测收益（按收益排序）

| # | 优化项 | 实测收益 | 所属阶段 | 风险等级 |
|---|---|---:|---|---|
| 1 | LVGL 只留 `label/image/bar/qrcode`，关 27 个 widget + simple/mono 主题 + examples/demos | **-65,381** | 1+2 | 低（已回归） |
| 2 | newlib nano format（并把 7 处 `%f` 改整数定点） | **-60,624** | B | 低 |
| 3 | 断言 ENABLE→SILENT（FreeRTOS -47,935 + HAL -6,052 的断言表达式字符串） | **约 -54,000** | A | 中（断言不再打印表达式） |
| 4 | 摄像头 16 个 sensor 只留 OV2640 | **-53,236** | 1+2 | 低 |
| 5 | 证书 bundle 改官方“常用 CA 子集”（FULL→CMN） | **-50,561** | B | 中（冷门 CA 需补） |
| 6 | mbedTLS 关闭错误字符串表 `MBEDTLS_ERROR_STRINGS` | **约 -40,000**（含在 rodata 汇总里） | A | 低（日志变数字码） |
| 7 | 日志级别 INFO→WARN（编译期删 `ESP_LOGI` 中文字符串） | **-44,432** | 1+2 | 中（现场排障少 INFO） |
| 8 | 关闭 WPA3 SAE / OWE | **-25,579** | B | 中（WPA3-only 连不上） |
| 9 | NimBLE 关 CENTRAL/OBSERVER/GATT_CLIENT、连接数 3→1 | **-10,682** | A | 低 |
| 10 | 删除未使用的 `espressif/qrcode` 依赖 | 约 -2,000 | 1+2 | 无 |
| 11 | 关闭 `esp_err_to_name` 名称表 | **-1,817** | A | 低 |
| 12 | 关闭 `LOG_COLORS` / `LV_LABEL_TEXT_SELECTION` / 清理死 extern | 约 -1,000 | A | 无 |
| — | 恢复 12px 字库（监控模式地址条） | **+12,760** | B | 属于 UI 需求，非优化 |
| — | 其余零散与 rodata 归属漂移 | 约 -13,868 | B | — |

说明：`idf_size.py --archives` 会把大量 `.rodata` 归到 `libefuse.a` / `libesp_app_format.a`（同一批数据在不同构建里“换主人”），所以单组件 rodata 数字只作参考，**以全局 `.text/.rodata` 和 bin 为准**。

### 16.3 明确的“无收益”项（已验证，勿重复投入）

| 项 | 结论 |
|---|---|
| 字体 16/20 号裁剪 | ELF 里根本不存在，链接器已 GC，**0 收益** |
| `esp_audio_codec` 关 AAC/MP3/G711/AMR/FLAC/SBC | 只有 Opus 被链接，**0 收益**（只省编译时间） |
| SPIFFS / mDNS / HTTPS-OTA / coredump | 未进 bin，**0 收益** |
| Bootloader 日志级别 | 不在 app bin 内 |
| 分区表调整 | 8MB 下 A/B 已到顶，属产品决策 |

---

## 17. 未完成的优化（清单与建议）

### 17.1 建议做（收益明确、风险可控）

| # | 优化项 | 预计收益 | 代价 / 风险 | 建议 |
|---|---|---:|---|---|
| N1 | 证书 bundle 再精简到只留小智所需 1~3 个根 CA（`DEFAULT_NONE` + 自定义 bundle） | **-10~12KB**（17,249 → 约 5~7KB） | 服务器换 CA 立刻连不上，需固定更新策略；要有回归手段 | 可选 |
| N2 | 关闭 `LV_USE_FONT_PLACEHOLDER` / `LV_USE_OBSERVER` / `LV_USE_CHECK_ARG`，精简 default 主题 | -5~10KB | 缺字时不再显示占位框；需页面回归 | 推荐 |
| N3 | BLE：`BT_NIMBLE_50_FEATURE_SUPPORT`、`SM_SC`、`MAX_BONDS` 进一步收缩 | -5~10KB | 配网流程需重新回归 | 推荐 |
| N4 | mbedTLS：关闭 `MBEDTLS_FS_IO`、未用 ECP 曲线（BP384/512，**保留 X25519**） | -5~10KB | 服务器若用非常规曲线会握手失败 | 可选 |
| N5 | FreeRTOS / VFS / 日志：关闭未用特性、`PANIC_PRINT_REBOOT`→silent、第二控制台 | -3~8KB | 排障信息减少 | 可选 |

### 17.2 收益大但需产品或硬件决策

| # | 优化项 | 预计收益 | 代价 |
|---|---|---:|---|
| N6 | Emoji 字体 64px → 32px | **-190~200KB** | 表情变小变糊（服务端下发 Emoji 仍可用） |
| N7 | 中文主字体 14px → 12px（或子集化） | -80~150KB | 12px 偏小；子集化会缺字（AI 回复动态文本，不建议） |
| N8 | 去掉 BLE，改 SoftAP 配网 | **约 -160KB** | 配网方式、App/网页流程全部重做 |
| N9 | 换轻量唤醒模型 / 裁剪 esp-dl（当前 795KB，占 bin 24%） | -200KB+ | 需改第三方组件或换模型，风险最高 |

### 17.3 已评估但当前不可用

| # | 项 | 结论 |
|---|---|---|
| N10 | LTO（`CONFIG_CU_GCC_LTO_ENABLE`） | Windows + IDF 5.3.4 下两次失败：① `cu_gcc_lto_set` 用 `-flto=auto/-flto-partition=max`，lto-wrapper 经 msys make 报 `couldn't commit memory for cygwin heap`；② 改 `-flto=1 -flto-partition=one` 后链接端仍是 `-fno-lto`，报 `plugin needed to handle lto object` → `undefined reference to app_main`。开关与原因已写入根 `CMakeLists.txt`，换 Linux 工具链可再评估（估 3%~8%，本工程大头是字体/esp-dl 数据与汇编，实际收益有限） |
| N11 | `CONFIG_LWIP_IPV6=n` | -15~25KB，但用户明确要求保留 IPv6，**不做** |

### 17.4 建议的下一步顺序

```
N2 (LVGL 细项) → N3 (BLE 细项) → N5 (系统细项)   ≈ 累计 -13~28KB
   ↓
N1 (证书再精简) / N4 (mbedTLS 曲线)             ≈ 累计再 -15~22KB
   ↓
N6 (Emoji 32px)  ← 收益最大，但需要你确认 UI 可以接受
```

按 N2/N3/N5 做完，预计 bin 约 3.34~3.36 MiB，OTA 剩余约 640~660KB；若再加 N6，可到约 3.15 MiB、剩余约 850KB。

---

## 18. P0：esp-dl 编译期算子裁剪（2026-11-28 实施）

### 18.1 结果

| 指标 | 裁剪前 | 裁剪后 | 变化 |
|---|---:|---:|---:|
| app bin | 3,379,424 | **2,638,256** | **-741,168（-21.9%）** |
| OTA 槽剩余（3,997,696） | 618,272 | **1,360,464（1.30 MiB）** | +742,192 |
| `libespressif__esp-dl.a` | 795,279 | **64,313** | -730,966 |
| 分区占用率 | 约 85% | 约 66% | -19 pt |

远超原估的 -300~600 KB，是本次优化里单项收益最大的一项。

### 18.2 归因（为什么这 795 KB 全是垃圾）

用 `idf_size.py --archives` + 链接 map 的 “Archive member included to satisfy reference by file” 段追出来的完整链条：

```
libesp_audio_front_end.a(esp_afe_sr_1mic.c.obj)  esp_wn_handle_from_name
  └─ libwakenet.a(esp_wn_models.c.obj)          ← 唤醒词模型总表
       ├─ wakenet9l_quantized.c.obj             ← 实际使用（走 esp-sr 自带 dl_lib）
       └─ wakenetx.cpp.obj                      ← wakenet10 驱动（死代码）
            └─ dl::Model::Model() / minimize()  in dl_model_base.cpp
                 └─ ModuleCreator::register_dl_modules()
                      └─ dl_module_creator.cpp.obj（187 KB，77 个算子注册表）
                           └─ 各算子 module → dl/base/dl_base_*.cpp
                                └─ dl/base/isa/tie728/*_conv2d.S（约 435 KB 汇编核）
```

关键事实：

- 启用的是 `CONFIG_SR_WN_WN9_XIAOMINGTONGXUE_TTS2`，驱动 `wakenet9l_quantized.c.obj` 只用 `dl_nn_*` / `dl_conv_queue_*` / `dl_softmax_step`（esp-sr 自带 `libdl_lib.a` 的引擎），**不构造 `dl::Model`，也不创建任何 `dl::module`**。
- 唯一引用 `dl::Model` 的是 `wakenetx.cpp.obj`（wakenet10 驱动），它被 `esp_wn_models.c.obj` 的模型总表无条件带进来，属于运行时永不执行的死代码。
- 也就是说 esp-dl 的 NN 模块体系 + 全套 conv 汇编核在固件里纯属陪跑。

### 18.3 做法

esp-dl 3.3.13 自带按需编译机制（`cmake/compile_register.cmake` + `spec/ops.yml` + `cmake/compile_finalize.py`）：不给 req 文件时 `DL_COMPILE_ALL=1`（77 个算子全编）；给了之后只编/只链 req 里列出的算子。

新增两个文件/改动：

1. `main/esp-dl.compile_req.yml`：只列链接期真正被引用的算子 —— `GRU`（提供 `dl::base::dotprod`，被 wakenet 特征/触发代码调用）和 `RequantizeLinear`（提供 `dl::base::requantize_linear<>`，被 `dl::TensorBase::assign` 的反量化路径引用）。
2. `main/CMakeLists.txt`：`idf_component_register()` 之后调 `esp_dl_compile_add_yml()` 注册该文件。

踩坑：第一次只写 `GRU` 时链接报 `undefined reference to dl::base::get_requantize_operation_args` / `requantize_linear<...>` 共 6 个符号 —— 来自 `dl_tensor_base.cpp.obj`（始终编译），补 `RequantizeLinear` 后通过。`dl_tie728_memset.S` 在 `dl/tool/isa/tie728/`（`src_dirs` 常编）不受影响。

裁剪后仍保留、且必须保留的：`dl::tool::*`、`dl::TensorBase`、`dl::audio::*`（Fbank/speech_features）、`dl::base::dotprod`、`fbs::*`、`dl_module_base`。固件里剩下的 `dl_*conv2d*` 符号全部来自 esp-sr 的 `libdl_lib.a`，不是 esp-dl 的 tie728 核。

### 18.4 维护约定（重要）

`main/esp-dl.compile_req.yml` 里的 `ops` 就是 esp-dl 的“白名单”。**以后一旦改用/新增 ESP-DL flatbuffer 模型（例如换 wakenet10、加人脸/自训模型），必须把该模型用到的 `op_type` 追加进去**，否则模型加载时会报：

```
E dl::Model: Do not support xxx, please implement and register it first.
```

可用 `op_type` 见 `managed_components/espressif__esp-dl/spec/ops.yml`。只做 wakenet9 语音唤醒时无需改动。

### 18.5 后续体积构成（新的 Top）

| 组件/库 | 裁剪后 |
|---|---:|
| `lib78__xiaozhi-fonts.a` | 530,965 |
| `liblvgl__lvgl.a` | 295,211 |
| `libdl_lib.a`（esp-sr 自带引擎） | 180,137 |
| `libesp_audio_codec.a` | 172,354 |
| `libespressif__esp-dl.a` | 64,313 |

esp-dl 已从第一位掉到第五位，接下来的杠杆变成字体（N6/N7）和 LVGL 细项（N2）。
