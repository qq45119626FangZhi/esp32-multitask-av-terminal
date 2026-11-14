# OTA 固件升级方案（分析文档 · 未写代码）

> 项目：AI小智 ESP32-S3 可视门铃（`f:/C202606/project/ESP/ai_xiaozhi`）
> 手机端：`F:/C202606/project/ESP/xiaozhi-android-display`（com.xiaozhi.display）
> 文档版本：v0.1（2026-11-14，仅分析，待确认后才动代码）

---

## 1. 需求原文与解读

> 1. 下位机（当前项目）修改，在首页右下角显示 **V1.0**，需要做 OTA 升级功能；
> 2. 提问：OTA 必须放 flash 里面吗，可以 PSRAM 或者 SD 卡中吗？
> 3. Android 首页最下一行新增一个按钮，跳转 OTA 升级页面，列表显示下位机的升级包；
>    - 功能1：点击升级包 → 切换包文件、重新安装；
>    - 功能2：选择手机中的文件包 → 发给下位机安装 → 重启生效。

解读成 4 个可交付项：

| 编号 | 交付项 | 落在哪个工程 |
|---|---|---|
| D1 | 设备首页右下角显示固件版本 `V1.0`，版本号可编译期维护 | ESP32（`main/display/xiaozhi_lvgl.c`） |
| D2 | 设备端 OTA 服务：接收手机推送的 `.bin` / 读取 SD 卡上的包 → 写入 flash → 重启生效 | ESP32（新增 `main/ota/`） |
| D3 | 手机端「OTA 升级」入口页面：设备包列表 + 手机文件推送 | Android |
| D4 | 一次性前置动作：改分区表 + 重新烧录（见第 5 章，**必做**） | ESP32（工程配置 + 手动烧录一次） |

---

## 2. 结论摘要（TL;DR）

1. **功能可以实现**，且不需要换硬件；但**必须先做一次"分区表迁移"**（当前是单 `factory` 分区，没有 OTA 槽，无法 OTA）。
2. **OTA 最终必须写 flash**。PSRAM / SD 卡**只能作为"升级包的暂存/中转"**，因为 ESP32-S3 只支持从 flash XIP 执行代码，bootloader 只会去 flash 的 `ota_x` 分区取镜像。
3. **体积是最大的约束**：当前 app 镜像 **3,959,056 B（3.78 MiB）**，而 8 MB flash 拆成双 OTA 槽后每槽约 **3.81 MiB**，余量只有 **33.7 KB（0.9%）**。建议先"瘦身"到 ≤3.6 MiB 再上 OTA，否则以后加功能容易超分区。
4. **传输走局域网 HTTP**（现成的 `esp_http_server`，手机端现成的 `XiaozhiApi`）。**不要走蓝牙**：本机 BLE 只用于 WiFi 配网（`PROV_XXXXXX`），没有业务 GATT 通道，3.9 MB 走 BLE 也要 1~2 分钟。
5. **OTA 只能更新 app 分区**：`srmodels`（唤醒词模型）、bootloader、分区表**不在 OTA 范围内**，仍须 USB 重烧。app 与模型版本需人工配套。
6. 建议配套开启 **回滚保护**（`BOOTLOADER_APP_ROLLBACK_ENABLE`）+ 新固件启动成功后 `mark_app_valid`，否则中途崩溃会一直起不来。
7. 现有局域网接口**无任何鉴权**，OTA 加上后"同网任何人都能刷机"，建议加一个简单 token（待确认，见第 12 章 Q4）。

---

## 3. 关键问题：OTA 必须放 flash 吗？PSRAM / SD 行不行？

### 3.1 结论表

| 存放位置 | 能否"直接运行新固件" | 能否"暂存升级包" | 说明 |
|---|---|---|---|
| **Flash 的 `ota_0`/`ota_1` 分区** | ✅ 唯一可行 | ✅（且掉电保留） | 二级 bootloader 只会从 `ota_x`（或旧 `factory`）分区加载镜像 |
| **PSRAM** | ❌ | ✅（掉电即丢） | PSRAM 是可读写数据 RAM，没有 flash 的 XIP 映射，bootloader 不认；适合做上传中转缓冲 |
| **SD 卡** | ❌ | ✅（掉电保留） | bootloader 不读 SD；适合做"设备端升级包仓库"（对应需求里的列表） |

### 3.2 为什么

- ESP32-S3 的代码是 **XIP（execute in place）**：CPU 直接从 flash 取指，靠 cache 加速；
- SPI flash 内部有 **bootloader → 选择 boot 分区 → 跳转** 的固定流程，它只认分区表里的 `app` 类型分区；
- `esp_ota_begin()/esp_ota_write()/esp_ota_end()` 这一套 API 的语义就是"把镜像写进某个 OTA 分区"，**没有"写到 RAM 就生效"的路径**；
- 因此 PSRAM / SD 的合理角色是：
  - **手机 → 板子**：边收边写 flash（用 4 KB 小缓冲，**不需要**先在 PSRAM 里凑齐 3.9 MB）；
  - **SD → flash**：从 `/sdcard/OTA/xxx.bin` 读 4 KB 写一段（这就是"设备端已有升级包列表"的实现基础）。

### 3.3 不推荐的野路子

- ❌ "单分区就地覆盖自己"：擦写正在执行的 flash 区域会直接把运行中的代码擦掉，必须把擦写逻辑搬到 RAM 执行，官方不支持、掉电必砖。
- ❌ "自定义二级 bootloader 从 SD 加载"：等于自己写 bootloader + XIP 缓存管理，工作量与风险远超收益。

---

## 4. 现状盘点（已核对代码/构建产物）

### 4.1 Flash 与分区（`partitions.csv`，8 MiB）

| 分区 | 类型 | 偏移 | 大小 | 说明 |
|---|---|---|---|---|
| bootloader | — | 0x000000 | ≤32 KB | 0x8000 处放分区表 |
| nvs | data/nvs | 0x009000 | 24 KB（0x6000） | WiFi 配网信息等 |
| phy_init | data/phy | 0x00F000 | 4 KB | RF 校准 |
| **factory** | app/factory | 0x010000 | **4 MiB** | 只有一个 app 槽 → **无 OTA 能力** |
| model | data | 0x410000 | 500 KB（0x7D000） | `esp_srmodel_init("model")` 唤醒词模型 |
| （未使用） | — | 0x48D000 | **3.45 MiB** | 剩余空洞 |

- `sdkconfig`：`CONFIG_PARTITION_TABLE_CUSTOM=y`（`partitions.csv`）、`CONFIG_ESPTOOLPY_FLASHSIZE_8MB=y`、`CONFIG_ESPTOOLPY_FLASHMODE_QIO`（实际烧录用 `dio/80m`）。
- `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE` **未开启**。

### 4.2 镜像体积实测

| 产物 | 大小 | 说明 |
|---|---|---|
| `build/atguigu_aixiaozhi.bin` | **3,959,056 B = 3.78 MiB** | app 镜像（OTA 要传的就是它） |
| `build/srmodels/srmodels.bin` | 291,043 B = 284 KiB | 模型（OTA 不覆盖，仍占 500 KB 分区） |
| `build/bootloader/bootloader.bin` | ~20 KB | — |

> 注意：OTA 推送的文件必须是 **app 分区镜像**（`atguigu_aixiaozhi.bin`，烧到 0x10000 的那个），**不是** `esptool merge_bin` 出来的"0x0 起全片镜像"。后者带 bootloader/分区表/模型，OTA 会直接判为非法镜像。

### 4.3 设备端已有能力（可直接复用）

| 能力 | 位置 | 复用方式 |
|---|---|---|
| HTTP 服务器（端口 80） | `main/internet/xiaozhi_http.c` | 新增 `/api/ota/*` 路由 |
| SD 卡（`/sdcard`，FATFS） | `main/storage/xiaozhi_sdcard.c` | 包仓库 `/sdcard/OTA/` |
| 目录 JSON 列表 | `GET /api/list?dir=xxx` | 手机端列包可直接用（或新增带版本解析的 `/api/ota/list`） |
| 状态 JSON | `GET /api/status` | 扩展 `ver`/`slot`/`ota` 字段 |
| LVGL 界面 | `main/display/xiaozhi_lvgl.c` | 右下角版本号、升级进度提示 |
| 版本字符串 | `main/internet/xiaozhi_active.c` 里硬编码 `"1.0.1"` | **建议统一**到一个宏 + `esp_app_desc` |

HTTP 服务器现状（改造前必须知道）：

- `config.max_uri_handlers = 10`，**当前已注册 8 个** → 新增 3~4 个 OTA 路由前必须调大到 14；
- `config.max_open_sockets = 4`、`lru_purge_enable = true`；
- `config.recv_wait_timeout = 3`（秒）→ 上传大文件时若手机端停顿 3 s 会被断开，需要在上传 handler 内 `req->recv_wait_timeout = 30`；
- `CONFIG_HTTPD_MAX_REQ_HDR_LEN = 512` → **文件名放 query 参数**，不要塞自定义 header；
- httpd 任务栈只有 4~8 KB（按内部 RAM 最大块裁剪）→ OTA handler 里**不要**申请大块栈变量。

### 4.4 Android 端现状

| 项 | 现状 |
|---|---|
| 架构 | MVVM + ViewBinding + LiveData，无 `findViewById` |
| 通信 | 局域网 HTTP（`DeviceConfig.getBaseUrl()` → `XiaozhiApi`，默认 `http://10.62.113.139`） |
| 已用接口 | `/api/status`、`/api/mode?set=next`、`/api/list?dir=`、`/stream`、`/download?path=` |
| 首页底部 | 一行两个按钮：`btnSwitchMode`（切换模式）、`btnSdFiles`（SD 文件） |
| 二级页 | `FileBrowserActivity`（RecyclerView + `FileAdapter` + `FileViewModel`） |
| SDK | minSdk 26 / targetSdk 33，`usesCleartextTraffic=true`（明文 HTTP 可用） |
| 权限 | 只有 INTERNET / ACCESS_NETWORK_STATE（+ 旧版存储权限）→ **SAF 选文件不需要新权限** |
| 生命周期 | 进入二级页时 `MainActivity.onStop()` 会 `viewModel.stop()`，**自动停掉 MJPEG 拉流**（正好腾出 socket） |

---

## 5. 分区表改造（一次性 USB 重烧，必做）

### 5.1 新布局（推荐）

```csv
# Name,   Type, SubType, Offset,   Size,     Flags
nvs,      data, nvs,     0x9000,   0x6000,
otadata,  data, ota,     0xf000,   0x2000,
phy_init, data, phy,     0x11000,  0x1000,
ota_0,    app,  ota_0,   0x12000,  0x3CE000,
ota_1,    app,  ota_1,   0x3E0000, 0x3CE000,
model,    data,        , 0x7AC000, 0x50000,
```

| 分区 | 偏移 | 大小 | 与现状对比 |
|---|---|---|---|
| nvs | 0x009000 | 24 KB | **不变 → WiFi 配网信息可保留** |
| otadata | 0x00F000 | 8 KB | **新增**（记录"下次启动走哪个槽"） |
| phy_init | 0x011000 | 4 KB | 偏移后移（内容可自动重建） |
| ota_0 | 0x012000 | 3,993,600 B（3.81 MiB） | 由 factory 拆分而来 |
| ota_1 | 0x3E0000 | 3,993,600 B（3.81 MiB） | 新增 |
| model | 0x7AC000 | 320 KB | 大小不变，**偏移变了 → 必须重烧 `srmodels.bin`** |
| 余量 | 0x7FC000 | 16 KB | 预留 |

### 5.2 容量测算（关键风险）

- 每槽 3,993,600 B − 当前 app 3,959,056 B = **34,544 B（0.9%）余量**。
- `srmodels.bin` 291,043 B vs model 分区 327,680 B → 36,637 B 余量（正常）。
- 结论：**现在刚好放得下，但没有任何成长空间**。一旦 app 涨 34 KB 就编译不过（`region overflowed`）。

体积优化建议（实施前先做，按收益从高到低）：

1. `idf.py size-components` 先看清占用最大的组件（`esp-sr/afe`、`esp-dl`、`lvgl`、`78__xiaozhi-fonts` 是重点怀疑对象）；
2. `CONFIG_COMPILER_OPTIMIZATION_SIZE=y`（-Os）替代默认优化，通常可省几十~几百 KB；
3. 字体：`main/display/xiaozhi_lvgl.c` 用到 `font_puhui_14_1`（全字库，约 300~350 KB rodata），把界面文案收敛到常用字/改用 basic 子集可省一大截；
4. 去掉未使用的组件/大表（例如仅被 `xiaozhi_lcd_show()` 用到、且启动后不再使用的示例图 `image.jpg` 解码链）。
5. 目标：**app ≤ 3.6 MiB**，这样每槽留 ≥200 KB 余量，后续加功能不会立刻撞墙。

> 若坚持不瘦身，也可把 `model` 缩到 `0x48000`（294,912 B，仅比 291,043 B 多 3.8 KB），每槽可到 3.83 MiB（余量 50 KB）——但模型侧几乎没有余量，换唤醒词就要重新算账，不推荐。

### 5.3 迁移步骤（保留配网信息）

```powershell
& C:\Espressif\tools\Microsoft.v5.3.4.PowerShell_profile.ps1
cd f:\C202606\project\ESP\ai_xiaozhi
idf.py build
# 1) 只擦 otadata（0xF000~0x11000 原来是 phy_init，现在改成 otadata，
#    必须清零，否则 bootloader 会把旧的 RF 校准数据误读成"启动哪个槽"，可能起不来）
esptool.py --chip esp32s3 -p COM6 -b 460800 erase_region 0xF000 0x2000
# 2) 依次写入 4 个镜像（注意 ota_0 / model 的新偏移）
esptool.py --chip esp32s3 -p COM6 -b 460800 write_flash `
  0x0      build\bootloader\bootloader.bin `
  0x8000   build\partition_table\partition-table.bin `
  0x12000  build\atguigu_aixiaozhi.bin `
  0x7AC000 build\srmodels\srmodels.bin
```

- **不要** `idf.py erase-flash`：会把 `nvs`（WiFi 凭据）一起清掉，需要重新配网。
- 迁移后第一次启动，`/api/status` 里应能看到 `slot: ota_0`（本章验证点）。
- 这一步只需要做一次；之后所有升级都可以走 OTA。

---

## 6. 设备端设计

### 6.1 模块划分

```
main/
├── ota/
│   ├── xiaozhi_ota.h     // 对外 API（见 6.2），不含任何 httpd 类型
│   └── xiaozhi_ota.c     // 状态机 + esp_ota_* 调用 + SD 读包 + 进度统计
├── internet/xiaozhi_http.c   // 只加 3~4 个 thin handler（解析参数 → 调 xiaozhi_ota_*）
├── display/xiaozhi_lvgl.c    // 右下角版本号 + 升级中的提示（可选）
└── main.c                    // 初始化一行：xiaozhi_ota_init();
```

理由：httpd 的 `s_server` 是 `xiaozhi_http.c` 里的 static，OTA 另起 httpd 实例会白占 socket；把"协议处理"留在 `xiaozhi_http.c`、"镜像写入"放进 `xiaozhi_ota.c`，依赖方向干净，也符合项目"模块化、互不影响"的既有约定。

### 6.2 设备端 HTTP 接口（草案）

| 方法 | 路径 | 参数 | 返回 | 说明 |
|---|---|---|---|---|
| GET | `/api/status` | — | JSON | **扩展**：`"ver":"1.0.0"`、`"slot":"ota_0"`、`"ota":"idle"` |
| GET | `/api/ota/list` | — | JSON 数组 | 列 `/sdcard/OTA/*.bin`，含 `name/size/ver/valid`（`ver` 读镜像头里的 `esp_app_desc`，`valid` = 镜像校验是否通过） |
| POST | `/api/ota/upload` | `?name=xx.bin&save=0\|1`，body = 原始 bin | JSON | **流式**写目标 OTA 分区；`save=1` 时先落 SD 再安装（供"设备端包列表"复用） |
| POST | `/api/ota/apply` | `?path=OTA/xx.bin` | JSON | 从 SD 读包安装 |
| GET | `/api/ota/status` | — | JSON | `{"state":"idle\|writing\|done\|error","pct":42,"msg":"..."}`，App 每 500 ms 轮询 |
| POST | `/api/ota/reboot` | — | 202 | 手动重启（`esp_ota_set_boot_partition()` 已在新固件里调用过） |

错误返回统一 `{"ok":false,"err":"..."}` + HTTP 码：`400` 非法包/超分区大小、`409` 正在升级、`500` 写 flash 失败、`503` SD 不可用。

### 6.3 写镜像流程（核心逻辑）

```
POST /api/ota/upload
  └─ esp_ota_begin(esp_ota_get_next_update_partition(NULL), OTA_SIZE_UNKNOWN, &h)
       ├─ 4 KB 静态缓冲：httpd_req_recv() → esp_ota_write(h, buf, n) 循环
       │    · 每满 4 KB 写一次；累计值算 pct，写进状态供 /api/ota/status
       │    · req->recv_wait_timeout = 30（默认 3 s 会被大包断开）
       └─ 结束：esp_ota_end(h)  ← 这里才真正校验镜像头/chip id/SHA256
            ├─ 失败 → esp_ota_abort(h) / 返回 400，**不**改启动分区（旧固件照常运行）
            └─ 成功 → esp_ota_set_boot_partition(partition) → esp_restart()

POST /api/ota/apply?path=OTA/xx.bin
  └─ fopen("/sdcard/OTA/xx.bin") → 同样的 4 KB → esp_ota_write 循环（跳过网络层）
```

要点：

1. **不需要**把 3.9 MB 先放进 PSRAM（省内存、省一次拷贝）；PSRAM 最多做 64 KB 预读缓冲。
2. 镜像合法性由 `esp_ota_end()` 保证（magic 0xE9、chip id、尾部 SHA256）；SD 里的包在 `apply` 前也会被校验，**非法包不动运行中的固件**。
3. 上传前先比较分区剩余空间与 `Content-Length`（`esp_ota_get_next_update_partition()->size`），超限直接 400，避免写一半才发现。
4. 升级期间：
   - 拒绝 `/stream`（返回 503），并先 `xiaozhi_appmode_request(VOICE)` 让监控模式退出（停摄像头/停录像），避免 SD + flash + 摄像头同时抢资源；
   - 保留 `/api/ota/status`（App 进度轮询要用），它是轻量 GET，不会占满 4 个 socket。
5. 防变砖：`esp_ota_set_boot_partition()` 只在**全部写完且校验通过**后调用；任何中途失败/断电/断网都保持原启动分区不变。
6. 建议顺手开启 `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`，并在新固件各子系统初始化成功后调用 `esp_ota_mark_app_valid_cancel_rollback()`；
   ⚠️ 开了回滚保护却**忘记** mark valid，新固件会"重启一次后自动回退到旧版本"，表现为"升级怎么也生效不了"。

### 6.4 版本号与首页右下角 `V1.0`

| 位置 | 做法 |
|---|---|
| 唯一来源 | 根 `CMakeLists.txt`：`project(atguigu_aixiaozhi VERSION 1.0.0)` → `esp_app_get_description()->version` 自动为 `"1.0.0"` |
| 显示字符串 | 新增 `XIAOZHI_FW_VERSION_DISPLAY "V1.0"`（放 `main/common/xiaozhi_common.h`），避免各处硬编码 |
| 首页右下角 | `xiaozhi_lvgl_show_init()` 里新建一个 label：12 px `lv_font_montserrat_12`（纯 ASCII）、颜色 `0x8A8A8A`、`LV_ALIGN_BOTTOM_RIGHT` + `(-4, -2)` |
| 层级 | 与上次新增的 SW3 推流地址条**同一行**：地址条是全宽 20 px 覆盖层，显示时会临时盖住版本号（可接受）；若要两者同时可见，建议地址条文字左对齐、版本号右对齐 |
| 监控模式 | 全屏预览画面会盖住底部，属正常（"首页"指语音模式主界面） |
| `/api/status` | 增加 `"ver"` 与 `"slot"`，App 与网页都能直接看到 |
| 其他 | `xiaozhi_active.c` 里硬编码的 `"1.0.1"` 一并改为统一宏，避免两处版本号不一致 |

---

## 7. Android 端设计

### 7.1 首页改动（最下一行新增按钮）

`activity_main.xml` 现状：底部一行两按钮（切换模式 / SD 文件）。改为：

```
┌──────────────────────────────┐
│ 标题：AI小智｜语音      连接状态│
│                              │
│      监控画面（60% 高）        │
│                              │
├──────────────┬───────────────┤
│  切换模式     │    SD 文件     │   ← 现有
├──────────────┴───────────────┤
│      OTA 升级（固件更新）      │   ← 新增（整宽 52dp，样式同现有按钮）
└──────────────────────────────┘
```

- 新按钮 id：`btnOta`，文案进 `strings.xml`（`btn_ota` = `OTA 升级`）；
- 点击 `startActivity(new Intent(this, OtaActivity.class))`；
- 长按标题改地址的能力对 OTA 页同样有效（复用 `DeviceConfig`）。

### 7.2 OTA 页面（新增 `OtaActivity`）

```
┌────────────────────────────────────────┐
│ ‹返回   OTA 升级                        │
│ 设备：http://10.62.113.139             │
│ 当前固件：V1.0（slot ota_0）            │  ← 取自 /api/status
├────────────────────────────────────────┤
│ 设备上的升级包（/sdcard/OTA）           │
│ ┌────────────────────────────────────┐ │
│ │ atguigu_aixiaozhi_v1.1.bin   3.96MB│ │ ← 点击 = 用该包升级
│ │ atguigu_aixiaozhi_v1.0.bin   3.96MB│ │ ← 点击 = 回退到旧版
│ └────────────────────────────────────┘ │
│  （空态：还没有包，请用下方按钮选择）    │
├────────────────────────────────────────┤
│ 进度：██████████░░░░░░ 62%  写入中…     │
├────────────────────────────────────────┤
│ [ 选择手机文件并升级 ]  [ 刷新列表 ]     │
└────────────────────────────────────────┘
```

页面元素：

| 区域 | 控件 | 数据来源 |
|---|---|---|
| 顶部信息 | `tvDevice` / `tvCurVer` | `DeviceConfig` + `GET /api/status`（`ver`、`slot`） |
| 包列表 | `RecyclerView` + 复用 `FileAdapter`（或新 `OtaPackageAdapter`） | `GET /api/ota/list`（或 `GET /api/list?dir=OTA` 过滤 `.bin`） |
| 进度 | `ProgressBar` + `tvProgress` | 上传时按字节算 + `GET /api/ota/status` 轮询 |
| 底部按钮 | `btnPickFile`（SAF）/ `btnRefresh` | — |

### 7.3 两个功能流程

**功能1：点击设备上的包 → 重新安装**

```
点 item → 确认框「用 xxx.bin 升级？设备将重启」
  → POST /api/ota/apply?path=OTA/xxx.bin
  → 每 500ms GET /api/ota/status（writing → done）
  → done：提示「升级完成，设备重启中…」，等待 15s 后重新 GET /api/status 校验 ver 是否变化
  → 失败：显示设备返回的 err（非法包/空间不足/写失败）
```

"点击切换包文件，重新安装"的语义建议明确定义为：

- 当前没有升级任务 → 直接开始刷写被点击的那个包（等于"换包重装"）；
- 正在升级中 → 弹「正在升级，请等待完成后再切换」并忽略点击（**不做**中途取消：中途 abort 会白写一遍，且容易出现半包状态让用户误解）。

**功能2：选择手机里的文件包 → 推送安装**

```
btnPickFile → Intent ACTION_OPEN_DOCUMENT (type=application/octet-stream)
  → 拿到 Uri → ContentResolver.openInputStream（SAF，无需存储权限）
  → HttpURLConnection POST /api/ota/upload?name=xxx.bin
       setFixedLengthStreamingMode(size)（大文件不能整块进内存）
       setChunkedStreamingMode 不推荐（板子端不做 chunked 解析）
  → 每 4~8 KB 写一次 socket，按已发送字节更新进度
  → 读响应 JSON {"ok":true,...} → 设备自动重启
```

细节要求：

- 上传前校验后缀 `.bin`、大小在 1 MB~3.9 MB（明显不对的包直接拦在手机侧，省得传完才失败）；
- 上传超时建议 60 s（现有 `XiaozhiApi` 是 4 s，OTA 要单独用一套超时）；
- 支持「取消」：断开连接即可，板子端 `esp_ota_abort()` 后旧固件继续正常；
- 若提供"保存到设备"能力：上传时带 `save=1`，板子先把包写进 `/sdcard/OTA/`，再从卡里安装 —— 这样列表里就留下了可复用的包（见 Q3）。

### 7.4 新增/改动文件清单（Android）

| 文件 | 类型 | 说明 |
|---|---|---|
| `ui/OtaActivity.java` | 新增 | OTA 页（列表 + 上传 + 进度） |
| `data/OtaApi.java` | 新增 | `fetchOtaList` / `applyPackage` / `uploadFirmware` / `fetchOtaStatus`（`XiaozhiApi` 已有 4 s 超时，不复用其内部方法） |
| `viewmodel/OtaViewModel.java` | 新增 | LiveData：packages / progress / state / toast；子线程执行 |
| `res/layout/activity_ota.xml` | 新增 | 页面布局（`RecyclerView` + `ProgressBar` + 两按钮） |
| `res/layout/item_ota_package.xml` | 新增 | 包列表项（名称/大小/版本/状态） |
| `res/layout/activity_main.xml` | 改 | 底部新增整宽 `btnOta` |
| `res/values/strings.xml` | 改 | OTA 页文案 |
| `AndroidManifest.xml` | 改 | 注册 `OtaActivity`（`exported=false`，竖屏，同 `FileBrowserActivity`） |

---

## 8. 设备端界面提示（可选但建议）

| 时机 | 显示 | 实现位置 |
|---|---|---|
| 待机 | 右下角 `V1.0` | `xiaozhi_lvgl.c`（常驻） |
| 收到升级 | 底部条：`升级中 62% （请勿断电）` 覆盖在版本位置 | 复用上次做的"底部条"对象，新增 `xiaozhi_lvgl_set_ota_text()` |
| 校验失败 | `升级包无效，已取消` 显示 3 s | 同上，定时熄灭 |
| 完成 | 直接重启（无需显示） | `esp_restart()` |

> 复用底部条的好处：位置、层级、字体都是现成的；缺点是 SW3 的推流地址显示会出现"抢同一个控件"，需要加一个简单优先级（升级中 > 地址条）。

---

## 9. 测试计划

| # | 用例 | 预期 |
|---|---|---|
| T1 | 迁移后首次启动 | 正常进语音模式；`/api/status` 有 `ver=1.0.0`、`slot=ota_0`；NVS 配网信息保留、无需重新配网 |
| T2 | 手机上传 v1.1 升级 | 进度平滑上升；设备重启后首页显示 `V1.1`；`slot` 变为 `ota_1` |
| T3 | 再升 v1.2 | 写回 `ota_0`，两槽轮流使用 |
| T4 | 上传中途杀 App / 断网 | 设备**不重启**，仍跑旧版本；再上传可正常完成 |
| T5 | 上传过程中断电 | 重新上电仍跑旧版本（bootloader 有兜底），可再次升级 |
| T6 | 传错文件（合并全片镜像 / 别的芯片 bin / 0 字节 / 改过后缀的 jpg） | 400 拒绝，运行中的固件不受影响 |
| T7 | 传比分区大的包（>3.81 MiB） | 上传前即 400 拒绝（不写 flash） |
| T8 | SD 卡放两个包，点击切换安装 | 按点击的包刷写；旧包可用来回退 |
| T9 | 监控模式（正在录像）时升级 | 自动退出监控、停录像；升级完成后回到默认语音模式 |
| T10 | 升级期间 App 打开监控页拉流 | `/stream` 返回 503，不影响升级 |
| T11 | 连续两次升级不重启测试机 | 无 `EADDRINUSE`、无需手动复位 |
| T12 | 开启回滚保护后新固件启动异常 | 自动回退旧分区（需专门造一个会重启的版本验证） |
| T13 | 升级后 IP 变化 | App 提示重新设置地址（长按标题） |

---

## 10. 风险与限制

| # | 风险 | 影响 | 缓解 |
|---|---|---|---|
| R1 | app 只有 34.5 KB 余量 | 下次加功能可能直接编译不过 | 先瘦身到 ≤3.6 MiB（第 5.2 章）；把 `idf.py size` 当作提交前门禁 |
| R2 | 首次迁移必须 USB | 现场设备需要拆机/接线一次 | 一次性成本；建议出厂前完成 |
| R3 | OTA 不能更新 `srmodels`/bootloader/分区表 | 换唤醒词、改分区仍要 USB | 文档写清"模型与 app 需配套发布"；模型版本号进 `/api/status` |
| R4 | 无鉴权 | 同网任何人都能刷机（甚至刷坏） | 加 token 头校验（Q4）；或限定"仅在语音模式且无录音任务时可升级" |
| R5 | httpd 任务栈小、socket 只有 4 | 上传并发能力弱 | 上传时拒绝 `/stream`；App 进 OTA 页自动停流 |
| R6 | 3.9 MB 传输耗时 | 2.4G 弱网下 30 s+ | 进度条 + 可取消；不设短超时 |
| R7 | flash 写入时 cache 关闭 | 音频可能卡顿、WiFi 抖动 | 升级前先把语音链路静音/停止；分块写入之间让出 CPU |
| R8 | 升级后模式/状态被重置 | 用户感觉"设备重启了" | 属正常；重启后回到语音模式，App 提示已明确告知 |
| R9 | 8 MB flash 是硬上限 | 无法通过软件腾出更多空间 | 真的要更宽裕只能换 16 MB flash 模组 |

---

## 11. 工作量估算

| 项 | 内容 | 估算 |
|---|---|---|
| W1 | 分区表迁移 + 瘦身（`size-components` 分析、-Os、字体裁剪）+ 实机验证 | 0.5~1 天 |
| W2 | `xiaozhi_ota.c/.h`（状态机、upload/apply/status/reboot、校验、进度） | 1.5~2 天 |
| W3 | `xiaozhi_http.c` 路由与参数解析 + `max_uri_handlers`/超时调整 | 0.5 天 |
| W4 | 版本号统一 + 首页右下角 V1.0 + 底部升级提示 | 0.5 天 |
| W5 | Android：首页按钮 + OTA 页（列表/SAF 选包/上传进度/状态轮询） | 1.5~2 天 |
| W6 | 联调 + 第 9 章 13 条用例 | 1 天 |
| 合计 | — | **约 5.5~7 人天** |

---

## 12. 待确认问题（请拍板后我再动手）

| # | 问题 | 选项 / 我的建议 |
|---|---|---|
| **Q1** | 分区布局：先瘦身再上（推荐）还是先按现状 3.81 MiB 硬上？ | 建议 A：先瘦身到 ≤3.6 MiB，再按 5.1 的分区表落地 |
| **Q2** | 升级包是否允许"保存到设备 SD"（`/sdcard/OTA/`）？ | 建议允许：手机推送后默认直接安装；勾选"保存到设备"则同时落卡，这样功能1的列表才有东西可选 |
| **Q3** | 功能1 的列表数据源：新增 `/api/ota/list`（带版本解析）还是复用 `/api/list?dir=OTA`？ | 建议新增专用接口（能显示包内版本号，防止刷错） |
| **Q4** | 是否加简单鉴权（如 `X-OTA-Token` 固定串）？ | 建议加：成本极低，能挡住"同网误刷" |
| **Q5** | 是否开启回滚保护（`BOOTLOADER_APP_ROLLBACK_ENABLE`）？ | 建议开；若不想引入"忘了 mark valid 就自动回退"的新坑，也可先不开，只依赖 OTA 自身校验 |
| **Q6** | 升级完成后是否自动重启（当前设计）还是等手机发 `/api/ota/reboot`？ | 建议自动重启（少一次交互），App 侧显示"设备重启中…" |
| **Q7** | 版本号规则：`V1.0` 显示 + `1.0.0`（`esp_app_desc`）双轨可以吗？ | 建议：CMake `VERSION 1.0.0`，界面显示 `V1.0`（取前两段） |
| **Q8** | 首页右下角 `V1.0` 与上次 SW3 推流地址条共用最下一行，如何取舍？ | 建议：地址条文字居左、`V1.0` 固定居右；地址条显示时暂时盖住版本号 |

---

## 13. 附录

### 13.1 验收用的 curl 示例（迁移完成后）

```bash
# 看版本与启动槽
curl http://10.62.113.139/api/status

# 列设备上的包
curl http://10.62.113.139/api/ota/list

# 用设备上的包升级
curl -X POST "http://10.62.113.139/api/ota/apply?path=OTA/atguigu_aixiaozhi_v1.1.bin"

# 手机/电脑推送包（save=1 表示同时保存到 SD）
curl -X POST --data-binary @build/atguigu_aixiaozhi.bin \
     "http://10.62.113.139/api/ota/upload?name=v1.1.bin&save=1"

# 进度
curl http://10.62.113.139/api/ota/status
```

### 13.2 一句话回答"必须放 flash 吗"

> 是的，**能被 bootloader 启动的固件必须在 flash 的 app/OTA 分区里**；
> PSRAM 和 SD 卡只能"存放/中转升级包"，写进 flash 之后重启才生效。
> 因此推荐的做法是：手机 →（HTTP）→ 4 KB 小块直接写 OTA 分区；SD 卡作为"设备端包仓库"给列表用。
