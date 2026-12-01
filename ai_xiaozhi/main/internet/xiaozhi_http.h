#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#include "xiaozhi_sdcard.h" /* SD 目录宏统一在 xiaozhi_sdcard.h */

/* ==========================================================================
 * M6 局域网 Web（esp_http_server）
 *   手机/电脑浏览器直接访问板子的 IP，即可：
 *     GET /                  首页：当前模式、录像状态、SD 容量 + 实时预览 + 目录入口
 *     GET /list?dir=..       浏览 SD 卡目录（xiaozhi/record、xiaozhi/door、xiaozhi/log …）
 *     GET /download?path=..  下载文件（录像 .avi / 抓拍 .jpg / 事件日志 .csv）
 *     POST /api/upload?path=..  上传文件到 SD（上位机 → 下位机，请求体即原始字节）
 *     GET /stream            MJPEG 实时预览（multipart/x-mixed-replace，≥10fps）
 *     GET /api/status        状态 JSON（给网页/上位机轮询用）
 *     GET /api/mode?set=..   远程切模式（voice/doorbell/monitor/next，302 回首页）
 *     GET /api/list?dir=..   目录 JSON（给安卓 App 用，先目录后文件）
 *     POST /api/delete?path=..  删除文件；path 为目录时递归删除其中全部文件与子目录
 *
 * 设计要点
 *   1. 视频帧**不再单独 grab 摄像头**：由 xiaozhi_camview 预览任务把同一帧 JPEG
 *      通过 set_frame_tap 分发过来（槽位 XIAOZHI_CAMVIEW_TAP_STREAM），
 *      因此远程预览不会把本机 10fps 的预览拖慢。
 *   2. 只有监控模式（预览任务在跑、摄像头已启动）才有视频源；其它模式
 *      /stream 返回 503 并提示"请先切到监控模式"，不抢语音链路的资源。
 *   3. /stream 用 httpd_req_async_handler_begin 交给独立任务，避免长连接
 *      独占 httpd 任务导致列表/下载被卡住（同一时刻只服务 1 个预览客户端）。
 *   4. 路径参数只接受 /sdcard 下的相对路径，拒绝 ".." 与绝对路径。
 *   5. 大文件按 XIAOZHI_HTTP_TX_CHUNK 分块传输，缓冲申请在 PSRAM，不占内部 RAM。
 *
 * 传输速率（2026-11-28 提速）
 *   - lwIP TCP 收发窗口 5760 → 32768、WiFi 动态 RX 缓冲 32 → 64、
 *     AMPDU BA 窗口 6/6 → 16/8，配合 WiFi 关省电（xiaozhi_wifi.c），
 *     局域网单连接双向实测可达 0.6~1.5 MB/s。
 *   - 下载（设备 → 上位机）：GET /download，chunked 16KB 块；
 *   - 上传（上位机 → 设备）：POST /api/upload（写入 SD 卡）。
 *   - 更高吞吐/更省协议开销可用裸 TCP 通道：见 xiaozhi_net.h（默认 8080）。
 *
 * XIAOZHI_HTTP_ENABLE=0 时为空实现（不起服务、不申请缓冲）。
 * ========================================================================== */

/* 总开关 */
#define XIAOZHI_HTTP_ENABLE          1

/* 监听端口（80 便于手机直接输 IP 访问） */
#define XIAOZHI_HTTP_PORT            80

/* 一次 MJPEG 传输的单帧上限（PSRAM 双缓冲，2 × 该值） */
#define XIAOZHI_HTTP_FRAME_MAX       (64 * 1024)

/* httpd 任务栈（内部 RAM；要跑 HTML 拼接 + FATFS 读，别太小）。
 * 实机（2026-11-06）在 SR/音频初始化之后，内部 RAM 最大连续块仅 ~7KB，
 * 因此这里只作为“期望上限”，实际栈由 xiaozhi_http_init() 按剩余最大块裁剪，
 * 下限 XIAOZHI_HTTP_STACK_MIN（IDF 默认 4096）。 */
#define XIAOZHI_HTTP_STACK           8192
#define XIAOZHI_HTTP_STACK_MIN       4096

/* 同时允许的 TCP 连接数（保持原值 4：httpd 的每个 socket 都要占 lwIP fd，
 * 放大后会和 WebSocket、TCP 通道抢 CONFIG_LWIP_MAX_SOCKETS，
 * 表现为新连接被 LRU 踢掉——列表刷新成空、下载直接失败） */
#define XIAOZHI_HTTP_MAX_SOCKETS     4

/* 下载/上传分块大小：16KB 一级，兼顾 SD 读效率与 send 调用次数
 * （4KB 时单连接只有 ~0.3 MB/s，16KB 后 CPU 与 syscall 开销下降一个量级） */
#define XIAOZHI_HTTP_TX_CHUNK        (16 * 1024)

/* 上传分块大小（上位机 → 设备写 SD） */
#define XIAOZHI_HTTP_RX_CHUNK        (16 * 1024)

/* 读卡/发送（收包/写卡）并行管线开关（2026-12-01 实验）：
 * 1 = 编译进管线；运行时默认值见 XIAOZHI_HTTP_PIPE_DEFAULT，可用
 *     GET /api/dbg_pipe?on=1|0 现场切换（A/B 用）。
 * 0 = 完全编译掉，只剩串行实现。 */
#define XIAOZHI_HTTP_PIPE_ENABLE     1

/* 管线运行时默认开关（0 = 上电走串行） */
#define XIAOZHI_HTTP_PIPE_DEFAULT    0

/* 上传默认目录（/sdcard/xiaozhi/upload，相对挂载点），首次上传时自动创建 */
#define XIAOZHI_HTTP_UPLOAD_DIR      XIAOZHI_SD_UPLOAD_DIR_REL

/* MJPEG 发送任务：core0（栈与优先级统一见 xiaozhi_common.h 的
 * xiaozhi_task_stack_t / xiaozhi_task_prio_t，栈由 xiaozhi_task_create 放 PSRAM） */
#define XIAOZHI_HTTP_STREAM_CORE     0

/* 初始化（WiFi 拿到 IP 之后调用一次；重复调用幂等）。
 * 失败不影响语音/录像等其它功能。 */
esp_err_t xiaozhi_http_init(void);

/* 当前访问地址（"http://192.168.x.x/"，未拿到 IP 时返回 ""） */
const char *xiaozhi_http_url(void);

/* 是否有客户端正在拉 MJPEG 流 */
bool xiaozhi_http_stream_active(void);
