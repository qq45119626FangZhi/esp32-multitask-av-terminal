#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/* ==========================================================================
 * 上位机高速 TCP 通道（默认端口 8080）
 *
 * 为什么还要它：HTTP 上传/下载每块都要带 chunked 头和 URL 解析，上位机做批量
 * 传输时开销与不确定性都更大。这条通道是纯二进制 + 一行文本命令，设备端只做
 * recv→fwrite / fread→send，单连接实测 0.6~1.5 MB/s（瓶颈在 SD 卡 1-bit 20MHz）。
 *
 * 协议（UTF-8 文本行，'\n' 结尾，字段单空格分隔）：
 *   PING                          -> "+PONG <0|1>\n"          (1 = SD 就绪)
 *   STAT                          -> "+OK <free_mb> <total_mb>\n"
 *   LS <reldir>                   -> "+OK <n>\n" + n 行 "<d|f> <size> <name>\n"
 *   GET <relpath>                 -> "+OK <size>\n" + size 字节原始数据
 *   GET <relpath> <offset> <len>  -> "+OK <len>\n"  + len 字节原始数据
 *   PUT <relpath> <len>           -> "+OK <len>\n"，客户端随后发 len 字节；
 *                                    写完后服务端回 "+DONE <len>\n"
 *   PUT <relpath> <len> <offset>  -> 同上，从 offset 处写（覆盖已有文件）
 *   DEL <relpath>                 -> "+OK\n"
 *   QUIT                          -> 服务端关闭连接
 *   任何错误                      -> "-ERR <描述>\n"
 *
 * 约束：
 *   1. 路径相对 /sdcard，禁止 ".."、绝对路径与 ':'（防目录穿越）；
 *   2. PUT 会自动创建一级父目录（如 xiaozhi/upload/xx.bin 会建 /sdcard/xiaozhi/upload）；
 *   3. 同一时刻只服务一个客户端，顺序 accept，不影响语音/录像/HTTP；
 *   4. XIAOZHI_NET_ENABLE=0 时为空实现，不创建任务、不占端口。
 * ========================================================================== */

#define XIAOZHI_NET_ENABLE          1

/* 监听端口（HTTP 用 80，这里用 8080，互不干扰） */
#define XIAOZHI_NET_PORT            8080

/* 单次传输分块（PSRAM 分配，不占内部 RAM） */
#define XIAOZHI_NET_CHUNK           (16 * 1024)

/* 收发超时（对端卡死/网线拔掉时能及时释放） */
#define XIAOZHI_NET_RECV_TIMEOUT_MS 10000
#define XIAOZHI_NET_SEND_TIMEOUT_MS 10000

/* 服务任务：core0 / 低优先级（语音链路优先），栈放 PSRAM */
#define XIAOZHI_NET_CORE            0

/* 初始化（WiFi 拿到 IP 后调用一次，幂等）。失败不影响其它功能。 */
esp_err_t xiaozhi_net_init(void);

/* 是否有上位机连着这条通道 */
bool xiaozhi_net_client_active(void);
