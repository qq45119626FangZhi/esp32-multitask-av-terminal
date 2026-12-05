#include "xiaozhi_http.h"

#include "xiaozhi_common.h"

#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "lwip/sockets.h"

#include "xiaozhi_appmode.h"
#include "xiaozhi_camera.h"
#include "xiaozhi_camview.h"
#include "xiaozhi_ota.h"
#include "xiaozhi_recorder.h"
#include "xiaozhi_sdcard.h"

#define TAG "http"

#if XIAOZHI_HTTP_ENABLE

/* ---------------- 静态资源 ---------------- */

static httpd_handle_t s_server = NULL;

/* 并行管线运行时开关（A/B 用，GET /api/dbg_pipe?on=1|0 可改） */
static volatile int s_pipe_on = XIAOZHI_HTTP_PIPE_DEFAULT;
static char s_url[40] = "";

/* MJPEG 帧：tap 按目标帧率写环形缓冲，发送任务取最旧一帧拷到 s_frame_tx 再发出。
 *
 * 2026-11-30 改造（配合采集/显示解耦）：采集现在能到 25~30fps，推流如果还按"单槽
 * 最新帧"发，WiFi 稍有抖动就会一帧接一帧地丢，上位机看起来一顿一顿的。
 * 这里给 2 帧缓冲（15fps 时约 130ms 延迟），上位机画面比下位机晚 ~100ms，
 * 换来发送侧可以按自己的节奏消化突发，不再和采集强绑定。缓冲满时丢最旧的帧，
 * 保证延迟不会越积越大。 */
#define XIAOZHI_HTTP_STREAM_FPS    15
/* 2026-12-04 由 2 提到 3（PSRAM 充足）：2 槽在 15fps 下只有 ~130ms 余量，
 * WiFi 一抖动就丢最旧帧；3 槽约 200ms，延迟仍可接受，抗抖动明显更好。 */
#define XIAOZHI_HTTP_STREAM_SLOTS  3

static SemaphoreHandle_t s_frame_lock = NULL;
static SemaphoreHandle_t s_frame_sem = NULL;
static uint8_t *s_ring[XIAOZHI_HTTP_STREAM_SLOTS];
static size_t s_ring_len[XIAOZHI_HTTP_STREAM_SLOTS];
static uint32_t s_ring_seq[XIAOZHI_HTTP_STREAM_SLOTS];
static int s_ring_head = 0;
static int s_ring_count = 0;
static uint32_t s_seq_next = 0;
static int64_t s_stream_next_us = 0;
static uint8_t *s_frame_tx = NULL;
static volatile bool s_stream_active = false;

static QueueHandle_t s_stream_q = NULL;
static TaskHandle_t s_stream_task = NULL;

/* ---------------- HTML ---------------- */

static const char *HTML_HEAD =
    "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>AI监控 · 局域网</title><style>"
    "body{margin:0;padding:12px;background:#16181c;color:#e6e6e6;"
    "font:14px/1.6 -apple-system,'PingFang SC','Microsoft YaHei',sans-serif}"
    "a{color:#5aa9ff;text-decoration:none}a:active{opacity:.6}"
    "h3{margin:6px 0 10px;font-size:17px}"
    "h4{margin:16px 0 6px;font-size:13px;color:#9aa4b2;font-weight:600}"
    ".card{background:#1e2126;border:1px solid #2b3038;border-radius:10px;padding:10px;margin-bottom:10px}"
    ".row{display:flex;gap:8px;align-items:center;justify-content:space-between;"
    "padding:7px 0;border-bottom:1px solid #262b33}"
    ".row:last-child{border-bottom:0}"
    ".nm{overflow:hidden;text-overflow:ellipsis;white-space:nowrap}"
    ".sz{color:#8b93a1;font-size:12px;flex:none;margin-left:8px}"
    ".hint{color:#9aa4b2;font-size:12px}"
    ".live{width:100%;border-radius:8px;display:block;background:#000}"
    "input[type=file]{width:100%;color:#c9d1d9;font-size:12px;margin:2px 0 8px}"
    ".btn{width:100%;padding:9px;border:0;border-radius:8px;background:#2f6fdd;color:#fff;font-size:14px}"
    ".btn:active{opacity:.75}"
    "</style></head><body>";

static const char *HTML_TAIL = "</body></html>";

/* 上传卡片（上位机/手机 → SD 卡）。用 XHR 直接 POST 文件原始字节：
 * 比 multipart/form-data 少一层解析，设备端 handler 只做 recv→fwrite。 */
static const char *HTML_UPLOAD =
    "<h4>文件上传（上位机 → SD 卡）</h4><div class=\"card\">"
    "<input type=\"file\" id=\"upf\">"
    "<button class=\"btn\" onclick=\"xzUp()\">上传到 /sdcard/" XIAOZHI_SD_UPLOAD_DIR_REL "/</button>"
    "<div class=\"hint\" id=\"upm\">可传 .bin / .avi / .jpg 等任意文件，边收边写卡。</div>"
    "<script>function xzUp(){var f=document.getElementById('upf').files[0];"
    "var m=document.getElementById('upm');"
    "if(!f){m.textContent='请先选择文件';return;}"
    "var x=new XMLHttpRequest();"
    "x.open('POST','/api/upload?path=" XIAOZHI_SD_UPLOAD_DIR_REL "/'+encodeURIComponent(f.name)+'&mkdir=1');"
    "x.upload.onprogress=function(e){if(e.lengthComputable){m.textContent='上传中 '"
    "+(e.loaded/1048576).toFixed(1)+' / '+(e.total/1048576).toFixed(1)+' MB';}};"
    "x.onload=function(){m.textContent=x.responseText;};"
    "x.onerror=function(){m.textContent='上传失败（连接中断）';};"
    "m.textContent='上传中 ...';x.send(f);}</script></div>";

/* ---------------- 小工具 ---------------- */

static esp_err_t http_chunk_printf(httpd_req_t *req, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) {
        return ESP_OK;
    }
    if (n >= (int)sizeof(buf)) {
        n = (int)sizeof(buf) - 1;
    }
    return httpd_resp_send_chunk(req, buf, n);
}

/* 文件名里可能有 < & " 等字符：网页里统一转义，避免 XSS/排版错乱 */
static void http_html_escape(const char *src, char *dst, size_t cap)
{
    size_t o = 0;
    for (const char *p = src; p != NULL && *p != '\0' && o + 8 < cap; p++) {
        switch (*p) {
            case '<':
                memcpy(dst + o, "&lt;", 4);
                o += 4;
                break;
            case '>':
                memcpy(dst + o, "&gt;", 4);
                o += 4;
                break;
            case '&':
                memcpy(dst + o, "&amp;", 5);
                o += 5;
                break;
            case '"':
                memcpy(dst + o, "&quot;", 6);
                o += 6;
                break;
            case '\'':
                memcpy(dst + o, "&#39;", 5);
                o += 5;
                break;
            default:
                dst[o++] = *p;
                break;
        }
    }
    dst[o] = '\0';
}

/* URL 编码：放进 href/query 的值（保留 / - . _ ~，其余 %XX） */
static void http_url_encode(const char *src, char *dst, size_t cap)
{
    static const char *hex = "0123456789ABCDEF";
    size_t o = 0;
    for (const char *p = src; p != NULL && *p != '\0' && o + 4 < cap; p++) {
        unsigned char c = (unsigned char)*p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '/' || c == '-' ||
            c == '.' || c == '_' || c == '~') {
            dst[o++] = (char)c;
        } else {
            dst[o++] = '%';
            dst[o++] = hex[(c >> 4) & 0x0F];
            dst[o++] = hex[c & 0x0F];
        }
    }
    dst[o] = '\0';
}

static int http_hex_val(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/* URL 解码（%XX 与 +）；返回 false 表示非法编码或超长 */
static bool http_url_decode(const char *src, char *dst, size_t cap)
{
    size_t o = 0;
    for (const char *p = src; p != NULL && *p != '\0'; p++) {
        if (o + 1 >= cap) {
            return false;
        }
        if (*p == '%') {
            int hi = http_hex_val(p[1]);
            int lo = (hi < 0) ? -1 : http_hex_val(p[2]);
            if (hi < 0 || lo < 0) {
                return false;
            }
            dst[o++] = (char)((hi << 4) | lo);
            p += 2;
        } else if (*p == '+') {
            dst[o++] = ' ';
        } else {
            dst[o++] = *p;
        }
    }
    dst[o] = '\0';
    return true;
}

/* 只接受 /sdcard 下的相对路径：拒绝空、绝对路径与 ".."（防目录穿越） */
static bool http_path_ok(const char *rel)
{
    if (rel == NULL || rel[0] == '\0' || rel[0] == '/') {
        return false;
    }
    if (strstr(rel, "..") != NULL || strchr(rel, ':') != NULL) {
        return false;
    }
    return true;
}

/* 拼出 "/sdcard/<rel>"，rel 为空时得到 "/sdcard/" */
static void http_full_path(char *dst, size_t cap, const char *rel)
{
    if (rel == NULL || rel[0] == '\0') {
        snprintf(dst, cap, "%s", XIAOZHI_SD_MOUNT_POINT);
    } else {
        snprintf(dst, cap, "%s/%s", XIAOZHI_SD_MOUNT_POINT, rel);
    }
}

static const char *http_mime_of(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (dot == NULL) {
        return "application/octet-stream";
    }
    if (strcasecmp(dot, ".avi") == 0) {
        return "video/x-msvideo";
    }
    if (strcasecmp(dot, ".jpg") == 0 || strcasecmp(dot, ".jpeg") == 0) {
        return "image/jpeg";
    }
    if (strcasecmp(dot, ".csv") == 0 || strcasecmp(dot, ".txt") == 0 || strcasecmp(dot, ".log") == 0) {
        return "text/plain; charset=utf-8";
    }
    if (strcasecmp(dot, ".json") == 0) {
        return "application/json";
    }
    return "application/octet-stream";
}

/* 大块传输的连接调优：16KB 级一次 send 本身已经聚合得很好，Nagle 只会给
 * 尾包额外加最多 40 ms 延迟（表现为"每秒只跳几块"），这里直接关掉。
 * setsockopt 失败不影响功能，仅退回默认行为。 */
static void http_sock_tune(httpd_req_t *req)
{
    int fd = httpd_req_to_sockfd(req);
    if (fd < 0) {
        return;
    }
    int nodelay = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

    /* 注意：这里不要再 setsockopt(SO_SNDBUF)。
     * 实测（2026-11-28）把这个 socket 的发送缓冲直接覆盖成 32KB 后，
     * 下载会正好卡在 32KB 处不再前进，3 s 后 send 超时中断——
     * 说明 lwIP 里 "允许排队" 与 "实际能发出去" 是两笔账，硬改 snd_buf 会把它们掰开。
     * 发送缓冲统一走 sdkconfig 的 CONFIG_LWIP_TCP_SND_BUF_DEFAULT。 */
}

/* 上位机传输速率提示：每次传输打印一行（WARN 级，因为当前 sdkconfig 只保留 W/E 日志）。
 * 同时给出 KB/s、Mbps 和当前 RSSI，便于区分"链路差"还是"实现慢"。 */
static void http_log_transfer(const char *what_cn, const char *rel, size_t bytes, int64_t us)
{
    unsigned kbps = (us > 0) ? (unsigned)((uint64_t)bytes * 1000000ULL / (uint64_t)us / 1024ULL) : 0;
    /* KB/s → Mbps 的 100 倍定点（避免浮点格式化） */
    unsigned mbps100 = (unsigned)((uint64_t)kbps * 800ULL / 1024ULL);
    wifi_ap_record_t ap;
    int ok = (esp_wifi_sta_get_ap_info(&ap) == ESP_OK);
    int rssi = ok ? (int)ap.rssi : 0;
    unsigned ch = ok ? (unsigned)ap.primary : 0;
    /* 11b/g/n 能力位：如果只有 11b，说明协商速率上限只有 11M，吞吐 1Mbps 也就正常了 */
    const char *phy = !ok ? "?" : (ap.phy_11n ? "11n" : (ap.phy_11g ? "11g" : (ap.phy_11b ? "11b" : "?")));
    ESP_LOGW(TAG, "上位机%s %s: %u KB / %u ms = %u KB/s (%u.%02u Mbps), rssi=%d ch=%u phy=%s", what_cn, rel,
             (unsigned)(bytes / 1024), (unsigned)(us / 1000), kbps, mbps100 / 100U, mbps100 % 100U, rssi, ch, phy);
}

/* 阻塞 socket 上循环写满：大块数据不能假定一次 send 全发出去 */
static int http_send_all(int fd, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    while (len > 0) {
        int n = send(fd, p, len, 0);
        if (n <= 0) {
            return -1;
        }
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static void http_size_str(uint64_t bytes, char *dst, size_t cap)
{
    /* 整数定点（x.y 格式）代替 %.1f：CONFIG_NEWLIB_NANO_FORMAT 不支持浮点格式化 */
    /* 注意：CONFIG_NEWLIB_NANO_FORMAT=y 时 printf 不支持 %llu/%lld，
     * 会把 %llu 原样吐成 "lu"（网页/上位机就显示不出大小）。
     * 这里统一用 32 位定点：FAT32 单文件 < 4 GB、容量换算后数值都很小，不会溢出。 */
    if (bytes >= 1024ULL * 1024) {
        unsigned t = (unsigned)(bytes * 10ULL / (1024ULL * 1024ULL));
        snprintf(dst, cap, "%u.%u MB", t / 10U, t % 10U);
    } else if (bytes >= 1024ULL) {
        unsigned t = (unsigned)(bytes * 10ULL / 1024ULL);
        snprintf(dst, cap, "%u.%u KB", t / 10U, t % 10U);
    } else {
        snprintf(dst, cap, "%u B", (unsigned)bytes);
    }
}

/* ---------------- 目录列表 ---------------- */

/* 渲染一行为"文件/目录"，name 已转义、href 已编码 */
static esp_err_t http_row_file(httpd_req_t *req, const char *name, const char *rel, uint64_t size)
{
    char esc[256];
    char enc[640];
    char sz[24];
    http_html_escape(name, esc, sizeof(esc));
    http_url_encode(rel, enc, sizeof(enc));
    http_size_str(size, sz, sizeof(sz));
    return http_chunk_printf(req,
                             "<div class=\"row\"><a class=\"nm\" href=\"/download?path=%s\">%s</a>"
                             "<span class=\"sz\">%s</span></div>",
                             enc, esc, sz);
}

static esp_err_t http_row_dir(httpd_req_t *req, const char *name, const char *rel)
{
    char esc[256];
    char enc[640];
    http_html_escape(name, esc, sizeof(esc));
    http_url_encode(rel, enc, sizeof(enc));
    return http_chunk_printf(req, "<div class=\"row\"><a class=\"nm\" href=\"/list?dir=%s\">%s/</a></div>", enc, esc);
}

/* 列出 rel 目录（相对 /sdcard；"" 表示卡根目录）：先目录后文件，各一次遍历 */
static esp_err_t http_send_dir_list(httpd_req_t *req, const char *rel)
{
    char full[220];
    http_full_path(full, sizeof(full), rel);

    DIR *d = opendir(full);
    if (d == NULL) {
        return http_chunk_printf(req, "<div class=\"row\"><span class=\"hint\">打不开目录：%s</span></div>", full);
    }

    esp_err_t err = ESP_OK;
    for (int pass = 0; pass < 2 && err == ESP_OK; pass++) {
        rewinddir(d);
        struct dirent *ent = NULL;
        while ((ent = readdir(d)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
                continue;
            }

            char child_rel[512];
            if (rel == NULL || rel[0] == '\0') {
                snprintf(child_rel, sizeof(child_rel), "%s", ent->d_name);
            } else {
                snprintf(child_rel, sizeof(child_rel), "%s/%s", rel, ent->d_name);
            }

            char child_full[576];
            http_full_path(child_full, sizeof(child_full), child_rel);

            struct stat st;
            if (stat(child_full, &st) != 0) {
                continue;
            }

            bool is_dir = S_ISDIR(st.st_mode);
            if (pass == 0) {
                if (!is_dir) {
                    continue;
                }
                err = http_row_dir(req, ent->d_name, child_rel);
            } else {
                if (is_dir) {
                    continue;
                }
                err = http_row_file(req, ent->d_name, child_rel, (uint64_t)st.st_size);
            }
            if (err != ESP_OK) {
                break;
            }
        }
    }

    closedir(d);
    return err;
}

/* ---------------- 首页 ---------------- */

static esp_err_t index_handler(httpd_req_t *req)
{
    xiaozhi_rec_status_t st;
    xiaozhi_recorder_get_status(&st);

    httpd_resp_set_type(req, "text/html; charset=utf-8");

    esp_err_t err = httpd_resp_send_chunk(req, HTML_HEAD, strlen(HTML_HEAD));
    if (err != ESP_OK) {
        return err;
    }

    /* 定点整数代替 %.1f（nano printf 不支持浮点） */
    unsigned fps10 = (unsigned)(st.fps * 10.0f + 0.5f);
    err = http_chunk_printf(req, "<h3>AI 监控 · 局域网</h3>"
                                  "<div class=\"card\">模式 <b>%s</b> · 录像 <b>%s</b> · 文件 <b>%u</b>"
                                  " · 帧率 <b>%u.%u</b> · SD 剩余 <b>%u MB</b></div>",
                             xiaozhi_appmode_name(xiaozhi_appmode_get()), xiaozhi_recorder_state_name(st.state),
                             (unsigned)st.files, fps10 / 10U, fps10 % 10U,
                             (unsigned)(xiaozhi_sdcard_free_bytes_cached() / (1024ULL * 1024ULL)));
    if (err != ESP_OK) {
        return err;
    }
    if (st.file[0] != '\0') {
        err = http_chunk_printf(req, "<div class=\"card hint\">正在写：%s</div>", st.file);
        if (err != ESP_OK) {
            return err;
        }
    }

    /* 模式切换（远程）：点了之后 302 回首页，JS 轮询发现 mode 变化自动刷新 */
    const char *cur = xiaozhi_appmode_name(xiaozhi_appmode_get());
    err = http_chunk_printf(req,
                            "<h4>模式切换</h4><div class=\"card\"><b>%s</b>（当前）&nbsp;|&nbsp;"
                            "<a href=\"/api/mode?set=voice\">语音</a>&nbsp;"
                            "<a href=\"/api/mode?set=doorbell\">门铃</a>&nbsp;"
                            "<a href=\"/api/mode?set=monitor\">监控</a>&nbsp;"
                            "<a href=\"/api/mode?set=next\">下一个</a></div>"
                            "<script>var cur=\"%s\";setInterval(function(){"
                            "fetch('/api/status').then(function(r){return r.json()})"
                            ".then(function(j){if(j.mode!==cur){location.reload()}})"
                            ".catch(function(e){})},2000);</script>",
                            cur, cur);
    if (err != ESP_OK) {
        return err;
    }

    /* 上位机/手机上传（写到 /sdcard/xiaozhi/upload/） */
    err = httpd_resp_send_chunk(req, HTML_UPLOAD, strlen(HTML_UPLOAD));
    if (err != ESP_OK) {
        return err;
    }

    /* 实时预览：只有监控模式（摄像头已启动）才有源 */
    if (xiaozhi_camview_is_open()) {
        err = http_chunk_printf(req, "<img class=\"live\" src=\"/stream\" alt=\"实时预览\">"
                                     "<div class=\"hint\">MJPEG 实时预览（同一帧同步给本机屏幕）</div>");
    } else {
        err = http_chunk_printf(req, "<div class=\"card hint\">实时预览只在<b>监控模式</b>可用，"
                                     "请按 SW2 或对语音说“切换到监控模式”。</div>");
    }
    if (err != ESP_OK) {
        return err;
    }

    if (!xiaozhi_sdcard_cache_ready()) {
        err = http_chunk_printf(req, "<h4>SD 卡</h4><div class=\"card hint\">SD 未挂载或正忙（无卡/重挂载/读写异常），"
                                     "文件列表暂不可用。</div>");
    } else {
        err = httpd_resp_send_chunk(req, "<h4>SD 卡目录</h4><div class=\"card\">", strlen("<h4>SD 卡目录</h4><div class=\"card\">"));
        if (err == ESP_OK) {
            err = http_send_dir_list(req, "");
        }
        if (err == ESP_OK) {
            err = httpd_resp_send_chunk(req, "</div>", 6);
        }
    }
    if (err != ESP_OK) {
        return err;
    }

    err = http_chunk_printf(req, "<div class=\"hint\">状态接口：<a href=\"/api/status\">/api/status</a></div>");
    if (err == ESP_OK) {
        err = httpd_resp_send_chunk(req, HTML_TAIL, strlen(HTML_TAIL));
    }
    if (err == ESP_OK) {
        err = httpd_resp_send_chunk(req, NULL, 0);
    }
    return err;
}

/* ---------------- 目录浏览页 ---------------- */

static esp_err_t list_handler(httpd_req_t *req)
{
    char query[256];
    char raw[192];
    char rel[192] = "";

    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "dir", raw, sizeof(raw)) == ESP_OK) {
        if (!http_url_decode(raw, rel, sizeof(rel)) || (rel[0] != '\0' && !http_path_ok(rel))) {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_set_type(req, "text/plain; charset=utf-8");
            return httpd_resp_sendstr(req, "非法路径\n");
        }
    }

    if (!xiaozhi_sdcard_cache_ready()) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "text/html; charset=utf-8");
        return httpd_resp_sendstr(req, "<h3>SD 卡正忙或未就绪</h3><p>请稍后重试或检查卡。</p>");
    }

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    esp_err_t err = httpd_resp_send_chunk(req, HTML_HEAD, strlen(HTML_HEAD));
    if (err != ESP_OK) {
        return err;
    }

    char esc[192];
    http_html_escape(rel[0] ? rel : "/", esc, sizeof(esc));
    err = http_chunk_printf(req, "<h3>%s</h3><div class=\"card\">", esc);
    if (err != ESP_OK) {
        return err;
    }

    if (rel[0] != '\0') {
        /* 上一级 */
        char parent[192];
        snprintf(parent, sizeof(parent), "%s", rel);
        char *slash = strrchr(parent, '/');
        if (slash != NULL) {
            *slash = '\0';
        } else {
            parent[0] = '\0';
        }
        err = http_row_dir(req, "..", parent);
    }
    if (err == ESP_OK) {
        err = http_send_dir_list(req, rel);
    }
    if (err == ESP_OK) {
        static const char *tail = "</div><div class=\"hint\"><a href=\"/\">返回首页</a></div>";
        err = httpd_resp_send_chunk(req, tail, strlen(tail));
    }
    if (err == ESP_OK) {
        err = httpd_resp_send_chunk(req, HTML_TAIL, strlen(HTML_TAIL));
    }
    if (err == ESP_OK) {
        err = httpd_resp_send_chunk(req, NULL, 0);
    }
    return err;
}

/* ---------------- 目录 JSON（给安卓 App 用） ---------------- */

static void http_json_escape(const char *src, char *dst, size_t cap)
{
    size_t o = 0;
    if (cap == 0) {
        return;
    }
    for (const char *p = src; *p != '\0' && o + 8 < cap; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') {
            dst[o++] = '\\';
            dst[o++] = (char)c;
        } else if (c == '\n') {
            dst[o++] = '\\';
            dst[o++] = 'n';
        } else if (c == '\r') {
            dst[o++] = '\\';
            dst[o++] = 'r';
        } else if (c == '\t') {
            dst[o++] = '\\';
            dst[o++] = 't';
        } else if (c < 0x20) {
            o += (size_t)snprintf(dst + o, cap - o, "\\u%04x", (unsigned)c);
        } else {
            dst[o++] = (char)c;
        }
    }
    dst[o] = '\0';
}

static esp_err_t http_json_entry(httpd_req_t *req, const char *name, const char *rel,
                                 bool is_dir, uint64_t size, bool *first)
{
    /* static：httpd 任务栈只有 4~8 KB，1 KB 级缓冲不能放栈；
     * handler 只在 httpd 任务里串行执行，不会重入。
     * 不用 http_chunk_printf 的 512 B 缓冲：长路径/长文件名会把一条 JSON 截断，
     * 上位机拿到残缺 JSON 后整页解析失败（表现为文件大小全 0、点下载报错）。 */
    static char esc_name[256];
    static char esc_rel[640];
    static char line[1024];
    http_json_escape(name, esc_name, sizeof(esc_name));
    http_json_escape(rel, esc_rel, sizeof(esc_rel));
    /* size 用 32 位：nano printf 不支持 %llu，之前输出成 "size":lu，
     * 上位机 JSON 解析失败 → 文件列表大小全显示 0。FAT32 单文件 < 4 GB，32 位够。 */
    int n = snprintf(line, sizeof(line), "%s{\"name\":\"%s\",\"path\":\"%s\",\"dir\":%s,\"size\":%u}",
                     *first ? "" : ",", esc_name, esc_rel, is_dir ? "true" : "false", (unsigned)size);
    *first = false;
    if (n <= 0) {
        return ESP_FAIL;
    }
    size_t len = ((size_t)n >= sizeof(line)) ? (sizeof(line) - 1) : (size_t)n;
    return httpd_resp_send_chunk(req, line, len);
}

/* GET /api/list?dir=<相对路径> -> [{name,path,dir,size}, ...]（先目录后文件）
 * 安卓 App 的文件浏览页用它；网页仍用 /list 的 HTML 页面。 */
static esp_err_t api_list_handler(httpd_req_t *req)
{
    char query[256];
    char raw[192];
    char rel[192] = "";

    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "dir", raw, sizeof(raw)) == ESP_OK) {
        if (!http_url_decode(raw, rel, sizeof(rel)) || (rel[0] != '\0' && !http_path_ok(rel))) {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_set_type(req, "application/json");
            return httpd_resp_sendstr(req, "{\"error\":\"bad path\"}");
        }
    }

    /* 卡正忙/异常时直接返回，避免在 httpd 任务里阻塞 FATFS 拖死整个网页服务 */
    if (!xiaozhi_sdcard_cache_ready()) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"error\":\"sd busy\"}");
    }

    char full[220];
    http_full_path(full, sizeof(full), rel);
    DIR *d = opendir(full);
    if (d == NULL) {
        httpd_resp_set_status(req, "404 Not Found");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        return httpd_resp_sendstr(req, "[]");
    }

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    esp_err_t err = httpd_resp_send_chunk(req, "[", 1);
    bool first = true;
    for (int pass = 0; pass < 2 && err == ESP_OK; pass++) {
        rewinddir(d);
        struct dirent *ent = NULL;
        while ((ent = readdir(d)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
                continue;
            }

            char child_rel[512];
            if (rel[0] == '\0') {
                snprintf(child_rel, sizeof(child_rel), "%s", ent->d_name);
            } else {
                snprintf(child_rel, sizeof(child_rel), "%s/%s", rel, ent->d_name);
            }

            char child_full[576];
            http_full_path(child_full, sizeof(child_full), child_rel);

            struct stat st;
            if (stat(child_full, &st) != 0) {
                continue;
            }

            bool is_dir = S_ISDIR(st.st_mode);
            if ((pass == 0) != is_dir) {
                continue;
            }
            err = http_json_entry(req, ent->d_name, child_rel, is_dir, (uint64_t)st.st_size, &first);
            if (err != ESP_OK) {
                break;
            }
        }
    }

    closedir(d);
    if (err == ESP_OK) {
        err = httpd_resp_send_chunk(req, "]", 1);
    }
    if (err == ESP_OK) {
        err = httpd_resp_send_chunk(req, NULL, 0);
    }
    return err;
}

/* ---------------- 删除（App 长按删除文件/目录） ---------------- */

/* 递归深度上限：卡上目录结构只有 2~3 层，8 层足够，同时挡住异常软链/脏目录 */
#define HTTP_DELETE_MAX_DEPTH 8

/* 递归删除：文件 unlink，目录先清空再 rmdir。
 * 子路径全部放堆上（free 后立刻归还），避免在只有 4KB 栈的 httpd 任务里递归压栈。 */
static void http_remove_tree(const char *full, int depth, int *deleted, int *failed)
{
    if (depth > HTTP_DELETE_MAX_DEPTH) {
        (*failed)++;
        return;
    }

    struct stat st;
    if (stat(full, &st) != 0) {
        (*failed)++;
        return;
    }

    if (!S_ISDIR(st.st_mode)) {
        if (unlink(full) == 0) {
            (*deleted)++;
        } else {
            ESP_LOGE(TAG, "unlink failed: %s", full);
            (*failed)++;
        }
        return;
    }

    DIR *d = opendir(full);
    if (d != NULL) {
        struct dirent *ent = NULL;
        while ((ent = readdir(d)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
                continue;
            }
            size_t n = strlen(full) + strlen(ent->d_name) + 2;
            char *child = (char *)malloc(n);
            if (child == NULL) {
                ESP_LOGE(TAG, "no mem for child path under %s", full);
                (*failed)++;
                continue;
            }
            snprintf(child, n, "%s/%s", full, ent->d_name);
            http_remove_tree(child, depth + 1, deleted, failed);
            free(child);
        }
        closedir(d);
    }
    if (rmdir(full) == 0) {
        (*deleted)++;
    } else {
        ESP_LOGE(TAG, "rmdir failed: %s", full);
        (*failed)++;
    }
}

/* POST /api/delete?path=<相对 /sdcard 的路径>
 *   path 是文件   -> 删除该文件
 *   path 是目录   -> 连带其中所有文件与子目录一起删除（App 长按删除用）
 * 返回 {"ok":true,"deleted":N,"failed":M}；有失败项时 HTTP 500（仍带 N/M 便于界面提示）。
 * 如果目标里正好包含"正在写的录像文件"，先停录像再删，连续录像删完自动恢复——
 * 否则 FATFS 里会留下悬空句柄，rmdir 失败、文件还会被继续写回来。 */
static esp_err_t delete_handler(httpd_req_t *req)
{
    char query[256];
    char raw[192];
    char rel[192];

    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "path", raw, sizeof(raw)) != ESP_OK || !http_url_decode(raw, rel, sizeof(rel)) ||
        !http_path_ok(rel)) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"error\":\"bad path\"}");
    }

    if (!xiaozhi_sdcard_ready()) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"error\":\"sd not ready\"}");
    }

    char full[260];
    http_full_path(full, sizeof(full), rel);

    struct stat st;
    if (stat(full, &st) != 0) {
        httpd_resp_set_status(req, "404 Not Found");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"error\":\"not found\"}");
    }

    bool resume_continuous = false;
    xiaozhi_rec_status_t rec;
    xiaozhi_recorder_get_status(&rec);
    if (rec.file_open && rec.file[0] != '\0') {
        size_t n = strlen(rel);
        if (strncmp(rec.file, rel, n) == 0 && (rec.file[n] == '\0' || rec.file[n] == '/')) {
            resume_continuous = rec.active && !rec.event;
            ESP_LOGW(TAG, "delete %s touches open file %s, stop recording first", rel, rec.file);
            xiaozhi_recorder_stop();
        }
    }

    int deleted = 0;
    int failed = 0;
    http_remove_tree(full, 0, &deleted, &failed);

    if (resume_continuous) {
        esp_err_t rerr = xiaozhi_recorder_start_continuous();
        if (rerr != ESP_OK) {
            ESP_LOGW(TAG, "resume continuous record failed: %s", esp_err_to_name(rerr));
        }
    }

    ESP_LOGI(TAG, "delete %s: %d removed, %d failed", rel, deleted, failed);

    char body[96];
    int n = snprintf(body, sizeof(body), "{\"ok\":%s,\"deleted\":%d,\"failed\":%d}",
                     failed == 0 ? "true" : "false", deleted, failed);
    if (n <= 0) {
        n = 0;
    }
    httpd_resp_set_type(req, "application/json");
    if (failed != 0) {
        httpd_resp_set_status(req, "500 Internal Server Error");
    }
    return httpd_resp_send(req, body, (size_t)n);
}

/* ---------------- 下载：读卡 / 发送 并行管线 ----------------
 * 实测（2026-12-01，1MB 文件）：fread 读卡 ~1.0 s、socket 发送 ~0.9 s，两段串行相加
 * 只有 ~0.5 MB/s，而两段各自都能到 ~1 MB/s。这里用「读卡任务 + 双缓冲」把两段重叠，
 * 总时间从 read+send 降到约 max(read, send)。任务/内存申请失败时自动退回串行循环。 */
#define XIAOZHI_HTTP_PIPE_SLOTS 2

#if XIAOZHI_HTTP_PIPE_ENABLE

typedef struct {
    FILE *fp;
    size_t want;                          /* 本请求要发的总字节数（Range 时是区间长度） */
    size_t chunk;                         /* 单块上限 */
    uint8_t *buf[XIAOZHI_HTTP_PIPE_SLOTS];
    size_t len[XIAOZHI_HTTP_PIPE_SLOTS];  /* 0 = EOF 或读失败 */
    SemaphoreHandle_t free_sem;
    SemaphoreHandle_t data_sem;
    SemaphoreHandle_t done_sem;
    volatile int stop;
    int64_t read_us;                      /* 读卡累计耗时（交给原拆分日志） */
} http_dl_pipe_t;

static void http_dl_reader_task(void *arg)
{
    http_dl_pipe_t *p = (http_dl_pipe_t *)arg;
    size_t fed = 0;
    int idx = 0;
    while (!p->stop) {
        if (xSemaphoreTake(p->free_sem, pdMS_TO_TICKS(2000)) != pdTRUE) {
            continue;
        }
        if (p->stop) {
            break;
        }
        size_t ask = p->want - fed;
        if (ask > p->chunk) {
            ask = p->chunk;
        }
        int64_t t0 = esp_timer_get_time();
        size_t n = (ask > 0) ? fread(p->buf[idx], 1, ask, p->fp) : 0;
        p->read_us += esp_timer_get_time() - t0;
        p->len[idx] = n;
        fed += n;
        if (n == 0) {
            xSemaphoreGive(p->data_sem); /* 空块 = 结束标记 */
            break;
        }
        idx = (idx + 1) % XIAOZHI_HTTP_PIPE_SLOTS;
        xSemaphoreGive(p->data_sem);
    }
    xSemaphoreGive(p->done_sem);
    vTaskDelete(NULL);
}

#endif /* XIAOZHI_HTTP_PIPE_ENABLE */

/* ---------------- 文件下载 ---------------- */

static esp_err_t download_handler(httpd_req_t *req)
{
    char query[256];
    char raw[192];
    char rel[192];

    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "path", raw, sizeof(raw)) != ESP_OK || !http_url_decode(raw, rel, sizeof(rel)) ||
        !http_path_ok(rel)) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        return httpd_resp_sendstr(req, "缺少或非法的 path 参数\n");
    }

    char full[260];
    http_full_path(full, sizeof(full), rel);

    struct stat st;
    if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) {
        httpd_resp_set_status(req, "404 Not Found");
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        return httpd_resp_sendstr(req, "文件不存在\n");
    }

    FILE *fp = fopen(full, "rb");
    if (fp == NULL) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        return httpd_resp_sendstr(req, "打开文件失败\n");
    }

    /* 下载分块缓冲：优先内部 RAM（send 时不用从 PSRAM 取数，省掉 cache miss），
     * 申请不到再退到 PSRAM。内部 RAM 余量不足时会自动走 PSRAM。 */
    uint8_t *buf = (uint8_t *)heap_caps_malloc(XIAOZHI_HTTP_TX_CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = (uint8_t *)heap_caps_malloc(XIAOZHI_HTTP_TX_CHUNK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (buf == NULL) {
        buf = (uint8_t *)malloc(XIAOZHI_HTTP_TX_CHUNK);
    }
    if (buf == NULL) {
        fclose(fp);
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "内存不足\n");
    }

    const char *base = strrchr(full, '/');
    base = (base != NULL) ? base + 1 : full;

    http_sock_tune(req);

    /* ---- Range 支持：上位机用它做多连接分片并发下载 ----
     * 只支持单区间 "bytes=a-b" / "bytes=a-"；非法或越界一律按整文件返回（200），
     * 这样不支持 Range 的老客户端行为完全不变。 */
    size_t start_off = 0;
    size_t want_len = (size_t)st.st_size;
    bool partial = false;
    char range_hdr[64];
    if (httpd_req_get_hdr_value_str(req, "Range", range_hdr, sizeof(range_hdr)) == ESP_OK &&
        strncmp(range_hdr, "bytes=", 6) == 0) {
        const char *p = range_hdr + 6;
        const char *dash = strchr(p, '-');
        if (dash != NULL && dash != p) {
            unsigned long long a = strtoull(p, NULL, 10);
            unsigned long long b = (dash[1] != '\0') ? strtoull(dash + 1, NULL, 10) : 0;
            if (b == 0 || b >= (unsigned long long)st.st_size) {
                b = (unsigned long long)st.st_size - 1;
            }
            if (a < (unsigned long long)st.st_size && a <= b) {
                start_off = (size_t)a;
                want_len = (size_t)(b - a + 1);
                partial = true;
            }
        }
    }
    if (partial && fseek(fp, (long)start_off, SEEK_SET) != 0) {
        free(buf);
        fclose(fp);
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "定位文件失败\n");
    }

    /* 关键：这里不再用 httpd_resp_send_chunk（chunked 没有 Content-Length）。
     * 上位机/安卓 App 普遍先读 Content-Length 得到文件大小，再据此显示进度、
     * 判断传输是否完整；chunked 时长度为 -1，界面就显示 0 B，有的实现还会直接
     * 判为下载失败。所以改成"手工发响应头（带 Content-Length）+ 原始字节直发"，
     * HEAD 请求只回头不传正文，App 探测大小时也能拿到正确值。 */
    int fd = httpd_req_to_sockfd(req);
    if (fd < 0) {
        free(buf);
        fclose(fp);
        return ESP_FAIL;
    }

    char hdr[640];
    int hn;
    if (partial) {
        hn = snprintf(hdr, sizeof(hdr),
                      "HTTP/1.1 206 Partial Content\r\n"
                      "Content-Type: %s\r\n"
                      "Content-Length: %u\r\n"
                      "Content-Range: bytes %u-%u/%u\r\n"
                      "Content-Disposition: attachment; filename=\"%s\"\r\n"
                      "Cache-Control: no-store\r\n"
                      "Accept-Ranges: bytes\r\n"
                      "\r\n",
                      http_mime_of(base), (unsigned)want_len, (unsigned)start_off,
                      (unsigned)(start_off + want_len - 1), (unsigned)st.st_size, base);
    } else {
        hn = snprintf(hdr, sizeof(hdr),
                      "HTTP/1.1 200 OK\r\n"
                      "Content-Type: %s\r\n"
                      "Content-Length: %u\r\n"
                      "Content-Disposition: attachment; filename=\"%s\"\r\n"
                      "Cache-Control: no-store\r\n"
                      "Accept-Ranges: bytes\r\n"
                      "\r\n",
                      http_mime_of(base), (unsigned)st.st_size, base);
    }
    if (hn <= 0 || hn >= (int)sizeof(hdr) || http_send_all(fd, hdr, (size_t)hn) != 0) {
        free(buf);
        fclose(fp);
        return ESP_FAIL;
    }

    /* HEAD：只回响应头（App 用它读文件大小），不读卡、不传正文 */
    if (req->method == HTTP_HEAD) {
        free(buf);
        fclose(fp);
        return ESP_OK;
    }

    int64_t t_dl = esp_timer_get_time();
    int64_t t_read_us = 0;
    int64_t t_send_us = 0;
    esp_err_t err = ESP_OK;
    size_t total = 0;
    bool piped = false;

    /* 第二块缓冲：只有真要传正文、且文件大于一块时才申请（HEAD 请求不占内存） */
    uint8_t *buf2 = NULL;
#if XIAOZHI_HTTP_PIPE_ENABLE
    if (s_pipe_on && want_len > XIAOZHI_HTTP_TX_CHUNK) {
        /* 也优先内部 RAM：读卡 DMA 落到内部 RAM 不用再经 PSRAM 拷一次，
         * 发送端也不用从 PSRAM 取数，避免和 WiFi 抢 PSRAM 带宽 */
        buf2 = (uint8_t *)heap_caps_malloc(XIAOZHI_HTTP_TX_CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (buf2 == NULL) {
            buf2 = (uint8_t *)heap_caps_malloc(XIAOZHI_HTTP_TX_CHUNK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        }
        if (buf2 == NULL) {
            buf2 = (uint8_t *)malloc(XIAOZHI_HTTP_TX_CHUNK);
        }
    }

    http_dl_pipe_t *pipe = NULL;
    if (buf2 != NULL) {
        pipe = (http_dl_pipe_t *)calloc(1, sizeof(http_dl_pipe_t));
    }
    if (pipe != NULL) {
        pipe->fp = fp;
        pipe->want = want_len;
        pipe->chunk = XIAOZHI_HTTP_TX_CHUNK;
        pipe->buf[0] = buf;
        pipe->buf[1] = buf2;
        pipe->free_sem = xSemaphoreCreateCounting(XIAOZHI_HTTP_PIPE_SLOTS, XIAOZHI_HTTP_PIPE_SLOTS);
        pipe->data_sem = xSemaphoreCreateCounting(XIAOZHI_HTTP_PIPE_SLOTS, 0);
        pipe->done_sem = xSemaphoreCreateBinary();
        if (pipe->free_sem != NULL && pipe->data_sem != NULL && pipe->done_sem != NULL &&
            xTaskCreate(http_dl_reader_task, "http_dl_pipe", 4096, pipe, XIAOZHI_PRIO_LOW, NULL) == pdPASS) {
            int idx = 0;
            while (total < want_len) {
                if (xSemaphoreTake(pipe->data_sem, pdMS_TO_TICKS(15000)) != pdTRUE) {
                    err = ESP_FAIL; /* 读卡卡死（拔卡等） */
                    break;
                }
                size_t n = pipe->len[idx];
                if (n == 0) {
                    break; /* 短读/EOF：下面按短传处理 */
                }
                int64_t ts = esp_timer_get_time();
                int rc = http_send_all(fd, pipe->buf[idx], n);
                t_send_us += esp_timer_get_time() - ts;
                if (rc != 0) {
                    err = ESP_FAIL; /* 客户端断开 */
                    break;
                }
                total += n;
                xSemaphoreGive(pipe->free_sem);
                idx = (idx + 1) % XIAOZHI_HTTP_PIPE_SLOTS;
            }
            /* 让读卡任务收工，等它退出后再释放缓冲/句柄 */
            pipe->stop = 1;
            xSemaphoreGive(pipe->free_sem);
            (void)xSemaphoreTake(pipe->done_sem, pdMS_TO_TICKS(5000));
            t_read_us = pipe->read_us;
            piped = true;
            vSemaphoreDelete(pipe->free_sem);
            vSemaphoreDelete(pipe->data_sem);
            vSemaphoreDelete(pipe->done_sem);
        } else {
            /* 任务/信号量创建失败：退回串行 */
            if (pipe->free_sem != NULL) {
                vSemaphoreDelete(pipe->free_sem);
            }
            if (pipe->data_sem != NULL) {
                vSemaphoreDelete(pipe->data_sem);
            }
            if (pipe->done_sem != NULL) {
                vSemaphoreDelete(pipe->done_sem);
            }
        }
        free(pipe);
    }
#endif /* XIAOZHI_HTTP_PIPE_ENABLE */

    if (!piped) {
        /* 串行回退路径（与旧实现一致） */
        while (total < want_len) {
            int64_t t0 = esp_timer_get_time();
            size_t ask = want_len - total;
            if (ask > XIAOZHI_HTTP_TX_CHUNK) {
                ask = XIAOZHI_HTTP_TX_CHUNK;
            }
            size_t n = fread(buf, 1, ask, fp);
            int64_t t1 = esp_timer_get_time();
            if (n == 0) {
                break; /* 卡被拔走/读失败 */
            }
            if (http_send_all(fd, buf, n) != 0) {
                err = ESP_FAIL; /* 客户端断开 */
                break;
            }
            int64_t t2 = esp_timer_get_time();
            t_read_us += (t1 - t0);
            t_send_us += (t2 - t1);
            total += n;
        }
    }

    if (buf2 != NULL) {
        free(buf2);
    }
    free(buf);
    fclose(fp);

    /* 短读（卡被拔/读失败）：返回失败让 httpd 直接关连接。
     * 已经承诺了 Content-Length，若不关，客户端会一直等剩余字节直到超时。 */
    if (total != want_len) {
        err = ESP_FAIL;
    }

    int64_t dl_us = esp_timer_get_time() - t_dl;
    http_log_transfer(err == ESP_OK ? "下载" : "下载(中断)", rel, total, dl_us);
    /* 时间拆分：read = SD 读卡耗时，send = 写 socket（含等 ACK）耗时。
     * 两者之差就是 fread/send 之间的调度空档，用于判断瓶颈在卡还是在 TCP/WiFi。
     * 同时给出内部 RAM 余量：lwIP 的 pbuf 只能用内部 RAM，余量太小会让 tcp_write 拿不到
     * 缓冲、send 反复等内存，表现为速率卡在某个固定档位。 */
    ESP_LOGW(TAG, "下载耗时拆分 %s: total=%u ms, sd_read=%u ms, sock_send=%u ms, iram_free=%u KB(max=%u KB), pipe=%d",
             rel, (unsigned)(dl_us / 1000), (unsigned)(t_read_us / 1000), (unsigned)(t_send_us / 1000),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024),
             (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024),
             (int)piped);

    /* 调试期用过的 wifi ps 模式与 lwIP 统计已移除：实测两者都正常
     * （ps=NONE、drop/memerr 全 0），保留下来只会刷屏并占 flash。 */
    return err;
}

/* ---------------- 状态 JSON ---------------- */

/* 状态 JSON 拼装缓冲：放在静态区，不占 httpd 任务栈。
 * handler 只在 httpd 任务里串行执行，不会重入，所以静态缓冲是安全的。 */
static char s_status_json[640];

/* 逐段追加：每段最多 3 个变参，保证不会有变参走栈。
 * 历史崩溃：单个 snprintf 带 15 个转换/18 个实参时，12 个实参走栈，
 * 某个 %s 取到了从未写入的栈槽（0xa5a5a5a5，FreeRTOS 栈填充值），
 * 在 memchr 里 LoadProhibited 反复重启。 */
static size_t status_json_cat(size_t used, const char *fmt, ...)
{
    if (used >= sizeof(s_status_json) - 1) {
        return used;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(s_status_json + used, sizeof(s_status_json) - used, fmt, ap);
    va_end(ap);
    if (n <= 0) {
        return used;
    }
    size_t room = sizeof(s_status_json) - used - 1;
    return used + ((size_t)n > room ? room : (size_t)n);
}

static esp_err_t status_handler(httpd_req_t *req)
{
    xiaozhi_rec_status_t st;
    xiaozhi_recorder_get_status(&st);

    /* fps 用整数定点拼成 "x.y"，既避开 nano printf 的 %f，也保持 JSON 数字格式 */
    unsigned fps10 = (unsigned)(st.fps * 10.0f + 0.5f);
    /* MB 用 32 位（SD 卡容量远小于 4 PB），避免 64 位实参走栈的对齐问题 */
    unsigned free_mb = (unsigned)(xiaozhi_sdcard_free_bytes_cached() / (1024ULL * 1024ULL));

    /* ver/slot：固件版本与当前启动槽（App 首页与 OTA 页都会读） */
    size_t n = 0;
    n = status_json_cat(n, "{\"mode\":\"%s\",\"rec\":\"%s\",\"file\":\"%s\",",
                        xiaozhi_appmode_name(xiaozhi_appmode_get()),
                        xiaozhi_recorder_state_name(st.state), st.file);
    n = status_json_cat(n, "\"frames\":%u,\"fps\":%u.%u,", (unsigned)st.frames, fps10 / 10U, fps10 % 10U);
    /* cam_fps：预览任务的实测采集帧率（录像/推流的上限），用来区分
     * "采集不够快" 还是 "写盘/发送跟不上" */
    {
        unsigned cam10 = xiaozhi_camview_grab_fps_x10();
        n = status_json_cat(n, "\"cam_fps\":%u.%u,", cam10 / 10U, cam10 % 10U);
        /* disp_fps：预览"真正画成"的帧率（5s 窗口），用来验证渲染优化的效果 */
        unsigned disp10 = xiaozhi_camview_disp_fps_x10();
        n = status_json_cat(n, "\"disp_fps\":%u.%u,", disp10 / 10U, disp10 % 10U);
    }
    n = status_json_cat(n, "\"dropped\":%u,\"files\":%u,\"reason\":\"%s\",", (unsigned)st.dropped,
                        (unsigned)st.files, st.reason);
    n = status_json_cat(n, "\"sd_ready\":%s,\"sd_free_mb\":%u,",
                        xiaozhi_sdcard_ready() ? "true" : "false", free_mb);

    /* 链路诊断（2026-11-30，只读，不改任何 WiFi 参数）：
     *   wifi_ps      省电模式读回：0=NONE 1=MIN_MODEM 2=MAX_MODEM，用于确认 esp_wifi_set_ps 真的生效
     *   wifi_phymode 协商结果：0=LR 1=11b 2=11g 3=11a 4=HT20 5=HT40 6=HE20 7=VHT20
     *   wifi_bw      带宽：1=20MHz 2=40MHz
     *   wifi_proto   协议位图：1=11b 2=11g 4=11n
     *   wifi_txp     最大发射功率（0.25 dBm 为单位）
     * 说明：IDF 没有公开"当前 MCS"接口，实发速率档位只能看驱动的收发统计
     * （见 /api/dbg_wifi 打印的 statis dump）。 */
    {
        wifi_ps_type_t ps = WIFI_PS_MIN_MODEM;
        (void)esp_wifi_get_ps(&ps);
        int rssi = 0;
        (void)esp_wifi_sta_get_rssi(&rssi);
        wifi_phy_mode_t pm = WIFI_PHY_MODE_HT20;
        (void)esp_wifi_sta_get_negotiated_phymode(&pm);
        wifi_bandwidth_t bw = WIFI_BW_HT20;
        (void)esp_wifi_get_bandwidth(WIFI_IF_STA, &bw);
        uint8_t proto = 0;
        (void)esp_wifi_get_protocol(WIFI_IF_STA, &proto);
        int8_t txp = 0;
        (void)esp_wifi_get_max_tx_power(&txp);
        n = status_json_cat(n,
                            "\"wifi_ps\":%d,\"wifi_rssi\":%d,\"wifi_phymode\":%d,\"wifi_bw\":%d,"
                            "\"wifi_proto\":%d,\"wifi_txp\":%d,",
                            (int)ps, rssi, (int)pm, (int)bw, (int)proto, (int)txp);
    }

    (void)status_json_cat(n, "\"stream\":%s,\"ver\":\"%s\",\"slot\":\"%s\",\"ota\":\"%s\"}",
                          s_stream_active ? "true" : "false", xiaozhi_ota_version(), xiaozhi_ota_slot(),
                          xiaozhi_ota_busy() ? "busy" : "idle");

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, s_status_json);
}

/* ---------------- 模式切换 API（网页远程切模式，M6 验收用） ---------------- */

static int http_mode_from_name(const char *name)
{
    if (strcmp(name, "voice") == 0) {
        return (int)XIAOZHI_MODE_VOICE;
    }
    if (strcmp(name, "doorbell") == 0) {
        return (int)XIAOZHI_MODE_DOORBELL;
    }
    if (strcmp(name, "monitor") == 0) {
        return (int)XIAOZHI_MODE_MONITOR;
    }
    return -1;
}

/* GET /api/mode?set=voice|doorbell|monitor|next
 * 走 xiaozhi_appmode 的 REMOTE 来源，与按键/语音同一仲裁队列，互不影响。
 * 切换是异步的：请求入队即返回 302 回首页，页面由 JS 轮询 /api/status
 * 发现 mode 变化后自动刷新，监控模式下自动挂出 <img src="/stream">。 */
static esp_err_t mode_handler(httpd_req_t *req)
{
    char query[64];
    char raw[32];
    char set[32] = "";

    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "set", raw, sizeof(raw)) == ESP_OK) {
        if (!http_url_decode(raw, set, sizeof(set)) || set[0] == '\0') {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_set_type(req, "text/plain; charset=utf-8");
            return httpd_resp_sendstr(req, "非法参数\n");
        }
    }

    esp_err_t err;
    if (strcmp(set, "next") == 0) {
        err = xiaozhi_appmode_request_next(XIAOZHI_MODE_SRC_REMOTE);
    } else {
        int mode = http_mode_from_name(set);
        if (mode < 0) {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_set_type(req, "text/plain; charset=utf-8");
            return httpd_resp_sendstr(req, "set 仅支持 voice/doorbell/monitor/next\n");
        }
        err = xiaozhi_appmode_request((xiaozhi_mode_t)mode, XIAOZHI_MODE_SRC_REMOTE);
    }

    if (err != ESP_OK) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        return httpd_resp_sendstr(req, "模式切换请求入队失败\n");
    }

    ESP_LOGI(TAG, "mode switch requested via web: %s", set);
    /* 302 回首页：浏览器点完按钮直接回到带预览的页面 */
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/");
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, "redirect\n");
}

/* ==========================================================================
 * OTA 固件升级接口（实现在 main/ota/xiaozhi_ota.c）
 *   GET  /api/ota/list               列 /sdcard/xiaozhi/ota 下的 .bin（含镜像里的版本号）
 *   POST /api/ota/apply?path=xiaozhi/ota/x.bin  用 SD 上的包安装（阻塞到写完并重启）
 *   POST /api/ota/upload?name=x.bin&save=1  手机推包：边收边写 flash，同时落卡
 *   GET  /api/ota/status             进度/状态
 *   POST /api/ota/reboot             手动重启
 * 注意：apply / upload 都在 httpd 任务内同步执行，所以进入前先停掉监控预览，
 *       避免 SD + flash + 摄像头同时抢占资源。
 * ========================================================================== */

static esp_err_t http_ota_json(httpd_req_t *req, const char *status, const char *json)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, json);
}

/* 把 src 追加到 dst[*off]；返回 false 表示放不下。
 * 不用 snprintf("%s")：src 长度编译期未知时会触发 -Wformat-truncation，本工程按错误处理。 */
static bool http_ota_append(char *dst, size_t cap, size_t *off, const char *src)
{
    if (src == NULL) {
        return true;
    }
    size_t n = strlen(src);
    if (*off + n >= cap) {
        return false;
    }
    memcpy(dst + *off, src, n);
    *off += n;
    dst[*off] = '\0';
    return true;
}



/* 文件名清洗：只允许 [0-9A-Za-z._-]，其余替换成 '_'，并强制 .bin 后缀。
 * 目的是防止路径穿越、FATFS 长文件名/中文名在 URL 里被编码出问题。 */
static void http_ota_sanitize_name(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    const char *base = in;
    if (base != NULL) {
        const char *slash = strrchr(base, '/');
        const char *bslash = strrchr(base, '\\');
        if (slash != NULL) {
            base = slash + 1;
        }
        if (bslash != NULL && bslash + 1 > base) {
            base = bslash + 1;
        }
    }
    if (base == NULL || base[0] == '\0') {
        snprintf(out, cap, "upload.bin");
        return;
    }
    for (const char *p = base; *p != '\0' && o + 1 < cap; p++) {
        char c = *p;
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '.' || c == '_' ||
                  c == '-';
        out[o++] = ok ? c : '_';
    }
    out[o] = '\0';
    if (o < 5 || strcasecmp(out + o - 4, ".bin") != 0) {
        if (o + 5 <= cap - 1) {
            snprintf(out + o, cap - o, ".bin");
        }
    }
}

/* GET /api/ota/list */
static esp_err_t ota_list_handler(httpd_req_t *req)
{
    /* static：httpd 任务栈只有 4~8 KB，8 条包信息（约 100 B/条）放栈上太冒险 */
    static xiaozhi_ota_pkg_t pkgs[XIAOZHI_OTA_MAX_PKGS];
    int n = xiaozhi_ota_list(pkgs, XIAOZHI_OTA_MAX_PKGS);

    /* static：httpd 任务栈很小（4~8 KB），1 KB 级 JSON 缓冲不能放栈上 */
    static char buf[1400];
    size_t off = 0;
    buf[0] = '\0';
    bool ok = http_ota_append(buf, sizeof(buf), &off, "{\"ver\":\"") &&
              http_ota_append(buf, sizeof(buf), &off, xiaozhi_ota_version()) &&
              http_ota_append(buf, sizeof(buf), &off, "\",\"slot\":\"") &&
              http_ota_append(buf, sizeof(buf), &off, xiaozhi_ota_slot()) &&
              http_ota_append(buf, sizeof(buf), &off, "\",\"pkgs\":[");
    if (!ok) {
        return http_ota_json(req, "500 Internal Server Error", "{\"ok\":false,\"err\":\"json overflow\"}");
    }
    for (int i = 0; i < n; i++) {
        /* 单条：全部是定长数组/字面量，snprintf 不会触发截断告警 */
        char item[256];
        int w = snprintf(item, sizeof(item),
                         "%s{\"name\":\"%s\",\"path\":\"%s/%s\",\"size\":%u,\"ver\":\"%s\",\"valid\":%s}",
                         (i == 0) ? "" : ",", pkgs[i].name, XIAOZHI_OTA_DIR_REL, pkgs[i].name,
                         (unsigned)pkgs[i].size, pkgs[i].version, pkgs[i].valid ? "true" : "false");
        if (w < 0 || (size_t)w >= sizeof(item)) {
            continue;
        }
        if (!http_ota_append(buf, sizeof(buf), &off, item)) {
            break; /* 理论上到不了：最多 8 条 × ~150 B < 1.4 KB */
        }
    }
    (void)http_ota_append(buf, sizeof(buf), &off, "]}");
    return http_ota_json(req, "200 OK", buf);
}

/* GET /api/ota/status */
static esp_err_t ota_status_handler(httpd_req_t *req)
{
    xiaozhi_ota_status_t st;
    xiaozhi_ota_get_status(&st);

    /* msg(96) + src(64) + 其它字段 → 384 够；全部走 http_ota_append 避免 %s 截断告警 */
    char buf[384];
    char num[24];
    size_t off = 0;
    buf[0] = '\0';
    bool ok = http_ota_append(buf, sizeof(buf), &off, "{\"state\":\"") &&
              http_ota_append(buf, sizeof(buf), &off, xiaozhi_ota_state_name(st.state)) &&
              http_ota_append(buf, sizeof(buf), &off, "\",\"pct\":");
    if (ok) {
        snprintf(num, sizeof(num), "%d", st.pct);
        ok = http_ota_append(buf, sizeof(buf), &off, num);
    }
    if (ok) {
        snprintf(num, sizeof(num), ",\"done\":%u,\"total\":%u", (unsigned)st.bytes_done, (unsigned)st.bytes_total);
        ok = http_ota_append(buf, sizeof(buf), &off, num);
    }
    if (ok) {
        ok = http_ota_append(buf, sizeof(buf), &off, ",\"msg\":\"") &&
             http_ota_append(buf, sizeof(buf), &off, st.msg) &&
             http_ota_append(buf, sizeof(buf), &off, "\",\"src\":\"") &&
             http_ota_append(buf, sizeof(buf), &off, st.src) &&
             http_ota_append(buf, sizeof(buf), &off, "\",\"ver\":\"") &&
             http_ota_append(buf, sizeof(buf), &off, xiaozhi_ota_version()) &&
             http_ota_append(buf, sizeof(buf), &off, "\",\"slot\":\"") &&
             http_ota_append(buf, sizeof(buf), &off, xiaozhi_ota_slot()) &&
             http_ota_append(buf, sizeof(buf), &off, "\"}");
    }
    if (!ok) {
        return http_ota_json(req, "500 Internal Server Error", "{\"ok\":false,\"err\":\"json overflow\"}");
    }
    return http_ota_json(req, "200 OK", buf);
}

/* POST /api/ota/apply?path=OTA/xxx.bin（同步：写完 → 校验 → 切分区 → 1.5 s 后重启） */
static esp_err_t ota_apply_handler(httpd_req_t *req)
{
    if (xiaozhi_ota_busy()) {
        return http_ota_json(req, "409 Conflict", "{\"ok\":false,\"err\":\"正在升级中，请稍候\"}");
    }

    char query[256];
    char raw[160];
    char path[160] = "";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "path", raw, sizeof(raw)) != ESP_OK ||
        !http_url_decode(raw, path, sizeof(path)) || path[0] == '\0') {
        return http_ota_json(req, "400 Bad Request", "{\"ok\":false,\"err\":\"缺少 path 参数\"}");
    }
    if (strstr(path, "..") != NULL) {
        return http_ota_json(req, "400 Bad Request", "{\"ok\":false,\"err\":\"非法路径\"}");
    }

    ESP_LOGW(TAG, "ota apply requested: %s", path);
    esp_err_t err = xiaozhi_ota_apply_path(path);
    if (err != ESP_OK) {
        xiaozhi_ota_status_t st;
        xiaozhi_ota_get_status(&st);
        char errbuf[64];
        esp_err_to_name_r(err, errbuf, sizeof(errbuf));
        char buf[192];
        size_t eoff = 0;
        buf[0] = '\0';
        (void)http_ota_append(buf, sizeof(buf), &eoff, "{\"ok\":false,\"err\":\"");
        (void)http_ota_append(buf, sizeof(buf), &eoff, (st.msg[0] != '\0') ? st.msg : errbuf);
        (void)http_ota_append(buf, sizeof(buf), &eoff, "\"}");
        return http_ota_json(req, "400 Bad Request", buf);
    }

    char buf[192];
    char num[24];
    size_t off = 0;
    buf[0] = '\0';
    bool ok = http_ota_append(buf, sizeof(buf), &off, "{\"ok\":true,\"ver\":\"") &&
              http_ota_append(buf, sizeof(buf), &off, xiaozhi_ota_version()) &&
              http_ota_append(buf, sizeof(buf), &off, "\",\"slot\":\"") &&
              http_ota_append(buf, sizeof(buf), &off, xiaozhi_ota_slot()) &&
              http_ota_append(buf, sizeof(buf), &off, "\",\"reboot_ms\":");
    if (ok) {
        snprintf(num, sizeof(num), "%d", XIAOZHI_OTA_REBOOT_DELAY_MS);
        (void)http_ota_append(buf, sizeof(buf), &off, num);
    }
    (void)http_ota_append(buf, sizeof(buf), &off, "}");
    return http_ota_json(req, "200 OK", buf);
}

/* POST /api/ota/upload?name=xx.bin&save=1   请求体 = 应用分区镜像原始字节 */
static esp_err_t ota_upload_handler(httpd_req_t *req)
{
    if (xiaozhi_ota_busy()) {
        return http_ota_json(req, "409 Conflict", "{\"ok\":false,\"err\":\"正在升级中，请稍候\"}");
    }

    char query[256];
    char raw[128];
    char raw_name[96] = "";
    char name[64];
    bool save = true;

    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        if (httpd_query_key_value(query, "name", raw, sizeof(raw)) == ESP_OK) {
            (void)http_url_decode(raw, raw_name, sizeof(raw_name));
        }
        if (httpd_query_key_value(query, "save", raw, sizeof(raw)) == ESP_OK) {
            save = (raw[0] != '0');
        }
    }
    http_ota_sanitize_name(raw_name, name, sizeof(name));

    size_t total = req->content_len;
    if (total == 0) {
        return http_ota_json(req, "400 Bad Request", "{\"ok\":false,\"err\":\"请求体为空\"}");
    }

    esp_err_t err = xiaozhi_ota_upload_begin(name, (uint32_t)total, save);
    if (err != ESP_OK) {
        xiaozhi_ota_status_t st;
        xiaozhi_ota_get_status(&st);
        char errbuf[64];
        esp_err_to_name_r(err, errbuf, sizeof(errbuf));
        char buf[224];
        size_t eoff = 0;
        buf[0] = '\0';
        (void)http_ota_append(buf, sizeof(buf), &eoff, "{\"ok\":false,\"err\":\"");
        (void)http_ota_append(buf, sizeof(buf), &eoff, (st.msg[0] != '\0') ? st.msg : errbuf);
        (void)http_ota_append(buf, sizeof(buf), &eoff, "\"}");
        return http_ota_json(req,
                             (err == ESP_ERR_INVALID_STATE) ? "409 Conflict"
                                                            : ((err == ESP_ERR_INVALID_SIZE) ? "400 Bad Request"
                                                                                             : "500 Internal Server Error"),
                             buf);
    }

    uint8_t *buf = xiaozhi_ota_chunk_buf();
    size_t chunk = xiaozhi_ota_chunk_size();
    if (buf == NULL || chunk == 0) {
        xiaozhi_ota_upload_abort();
        return http_ota_json(req, "500 Internal Server Error", "{\"ok\":false,\"err\":\"缓冲不可用\"}");
    }

    /* 手机端可能中途卡顿：单次 recv 超时（config.recv_wait_timeout=10s）后重试，
     * 连续 5 次都收不到才放弃（总容忍约 50 s 停顿） */
    size_t remain = total;
    int timeouts = 0;
    while (remain > 0) {
        size_t want = (remain > chunk) ? chunk : remain;
        int n = httpd_req_recv(req, (char *)buf, want);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts > 5) {
                ESP_LOGE(TAG, "ota upload: recv timeout too many times, abort");
                xiaozhi_ota_upload_abort();
                return http_ota_json(req, "408 Request Timeout", "{\"ok\":false,\"err\":\"接收超时\"}");
            }
            continue;
        }
        if (n <= 0) {
            ESP_LOGE(TAG, "ota upload: recv failed (%d), abort", n);
            xiaozhi_ota_upload_abort();
            return http_ota_json(req, "400 Bad Request", "{\"ok\":false,\"err\":\"连接中断\"}");
        }
        timeouts = 0;
        err = xiaozhi_ota_upload_write(buf, (size_t)n);
        if (err != ESP_OK) {
            xiaozhi_ota_upload_abort();
            return http_ota_json(req, "500 Internal Server Error", "{\"ok\":false,\"err\":\"写入 flash 失败\"}");
        }
        remain -= (size_t)n;
    }

    err = xiaozhi_ota_upload_end();
    if (err != ESP_OK) {
        xiaozhi_ota_status_t st;
        xiaozhi_ota_get_status(&st);
        char errbuf[64];
        esp_err_to_name_r(err, errbuf, sizeof(errbuf));
        char json[224];
        size_t eoff = 0;
        json[0] = '\0';
        (void)http_ota_append(json, sizeof(json), &eoff, "{\"ok\":false,\"err\":\"");
        (void)http_ota_append(json, sizeof(json), &eoff, (st.msg[0] != '\0') ? st.msg : errbuf);
        (void)http_ota_append(json, sizeof(json), &eoff, "\"}");
        return http_ota_json(req, "400 Bad Request", json);
    }

    char json[224];
    char num[24];
    size_t off = 0;
    json[0] = '\0';
    bool ok = http_ota_append(json, sizeof(json), &off, "{\"ok\":true,\"ver\":\"") &&
              http_ota_append(json, sizeof(json), &off, xiaozhi_ota_version()) &&
              http_ota_append(json, sizeof(json), &off, "\",\"reboot_ms\":");
    if (ok) {
        snprintf(num, sizeof(num), "%d", XIAOZHI_OTA_REBOOT_DELAY_MS);
        (void)http_ota_append(json, sizeof(json), &off, num);
    }
    if (ok) {
        (void)http_ota_append(json, sizeof(json), &off, save ? ",\"saved\":true}" : ",\"saved\":false}");
    }
    return http_ota_json(req, "200 OK", json);
}

/* POST /api/ota/reboot：新手固件已切好启动分区，手动重启立即生效 */
static esp_err_t ota_reboot_handler(httpd_req_t *req)
{
    xiaozhi_ota_schedule_reboot(300);
    return http_ota_json(req, "200 OK", "{\"ok\":true}");
}

/* ---------------- 文件上传（上位机 → SD 卡） ---------------- */

/* ============================================================================
 * 临时带宽诊断接口（不碰 SD，只测网络+协议栈）
 *   GET  /api/dbg_send?mb=5   直接吐 N MB 0x5A，用于区分"卡慢"还是"网络慢"
 *   POST /api/dbg_recv        收下 body 但不落盘，只看接收速率
 * 定位完可以整段删掉，不影响其它功能。
 * ========================================================================== */
static esp_err_t dbg_send_handler(httpd_req_t *req)
{
    int mb = 5;
    char q[48];
    if (httpd_req_get_url_query_len(req) > 0 && httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        char v[8];
        if (httpd_query_key_value(q, "mb", v, sizeof(v)) == ESP_OK) {
            mb = atoi(v);
        }
    }
    if (mb <= 0 || mb > 64) {
        mb = 5;
    }

    size_t total = (size_t)mb * 1024 * 1024;
    size_t chunk = XIAOZHI_HTTP_TX_CHUNK;
    char *buf = (char *)heap_caps_malloc(chunk, MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        buf = (char *)malloc(chunk);
    }
    if (buf == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "nomem");
    }
    memset(buf, 0x5A, chunk);

    char clen[24];
    snprintf(clen, sizeof(clen), "%u", (unsigned)total);
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Length", clen);

    int fd = httpd_req_to_sockfd(req);
    http_sock_tune(req);
    int64_t t0 = esp_timer_get_time();
    size_t sent = 0;
    esp_err_t err = ESP_OK;
    while (sent < total) {
        size_t n = (total - sent > chunk) ? chunk : (total - sent);
        if (http_send_all(fd, buf, n) != 0) {
            err = ESP_FAIL;
            break;
        }
        sent += n;
    }
    int64_t us = esp_timer_get_time() - t0;
    free(buf);
    http_log_transfer("测速(纯网络)", "dbg_send", sent, us);
    return err;
}

static esp_err_t dbg_recv_handler(httpd_req_t *req)
{
    size_t remain = req->content_len;
    size_t chunk = XIAOZHI_HTTP_RX_CHUNK;
    char *buf = (char *)heap_caps_malloc(chunk, MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        buf = (char *)malloc(chunk);
    }
    if (buf == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "nomem");
    }

    int64_t t0 = esp_timer_get_time();
    size_t done = 0;
    int timeouts = 0;
    while (done < remain) {
        size_t want = (remain - done > chunk) ? chunk : (remain - done);
        int n = httpd_req_recv(req, buf, want);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts > 5) {
                break;
            }
            continue;
        }
        if (n <= 0) {
            break;
        }
        done += (size_t)n;
    }
    int64_t us = esp_timer_get_time() - t0;
    free(buf);
    http_log_transfer("测速(纯网络)", "dbg_recv", done, us);
    return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
}

/* GET /api/dbg_udp?ip=10.229.40.98&port=9999&kb=5000
 * 纯 WiFi 发送能力测试：UDP 打流，不受 TCP 窗口/ACK 影响。
 * 若 UDP 也只有 1~2 Mbps，说明是空口/AP 限制；若 UDP 有 5~10 Mbps，
 * 说明瓶颈在 TCP 实现（窗口/ACK），可以继续在协议栈上做文章。 */
static esp_err_t dbg_udp_handler(httpd_req_t *req)
{
    char q[96];
    char ip[24] = "255.255.255.255";
    int port = 9999;
    int kb = 5000;
    int burst = 9; /* 每 10 ms 发多少包：9 包 ≈ 1.26 MB/s ≈ 10 Mbps，用来给空口定速 */
    if (httpd_req_get_url_query_len(req) > 0 && httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        char v[24];
        if (httpd_query_key_value(q, "ip", v, sizeof(v)) == ESP_OK) {
            snprintf(ip, sizeof(ip), "%s", v);
        }
        if (httpd_query_key_value(q, "port", v, sizeof(v)) == ESP_OK) {
            port = atoi(v);
        }
        if (httpd_query_key_value(q, "kb", v, sizeof(v)) == ESP_OK) {
            kb = atoi(v);
        }
        if (httpd_query_key_value(q, "burst", v, sizeof(v)) == ESP_OK) {
            burst = atoi(v);
        }
    }
    if (burst <= 0 || burst > 200) {
        burst = 9;
    }
    if (port <= 0 || port > 65535) {
        port = 9999;
    }
    if (kb <= 0 || kb > 64 * 1024) {
        kb = 5000;
    }

    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "socket");
    }
    struct sockaddr_in dst = {0};
    dst.sin_family = AF_INET;
    dst.sin_port = htons((uint16_t)port);
    if (inet_aton(ip, &dst.sin_addr) == 0) {
        close(fd);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "ip");
    }

    enum { PKT = 1400 };
    char *buf = (char *)malloc(PKT);
    if (buf == NULL) {
        close(fd);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "nomem");
    }
    memset(buf, 0x5A, PKT);

    size_t total = (size_t)kb * 1024;
    size_t sent = 0;
    int in_burst = 0;
    int64_t t0 = esp_timer_get_time();
    while (sent < total) {
        int n = sendto(fd, buf, PKT, 0, (struct sockaddr *)&dst, sizeof(dst));
        if (n <= 0) {
            break;
        }
        sent += (size_t)n;
        if (++in_burst >= burst) {
            in_burst = 0;
            vTaskDelay(1); /* 按 10 ms 节流，模拟 ~burst*1.4KB*100 B/s 的发送速率 */
        }
    }
    int64_t us = esp_timer_get_time() - t0;
    free(buf);
    close(fd);

    http_log_transfer("UDP下行", ip, sent, us);
    return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
}

/* GET /api/dbg_wifi?dump=1
 * 链路诊断（只读，不改任何 WiFi 参数）：把驱动的收发统计（各速率档位的成功/重传计数、
 * PS 统计）打到串口。sdkconfig 把默认日志级别压到 WARN，所以这里临时把 wifi 相关标签
 * 提到 DEBUG 再 dump，dump 完恢复，避免平时刷屏。
 * 返回 {"ok":true,"ps":N,"phymode":N,"bw":N,"proto":N,"txp":N,"rssi":N}。 */
static esp_err_t dbg_wifi_handler(httpd_req_t *req)
{
    char q[64];
    bool dump = true;
    if (httpd_req_get_url_query_len(req) > 0 && httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        char v[8];
        if (httpd_query_key_value(q, "dump", v, sizeof(v)) == ESP_OK) {
            dump = (atoi(v) != 0);
        }
    }

    if (dump) {
        esp_log_level_set("wifi", ESP_LOG_DEBUG);
        esp_log_level_set("wifi_init", ESP_LOG_DEBUG);
        esp_log_level_set("pp", ESP_LOG_DEBUG);
        (void)esp_wifi_statis_dump((uint32_t)WIFI_STATIS_ALL);
        /* dump 是同步写串口，200 ms 足够把行刷出去 */
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_log_level_set("wifi", ESP_LOG_WARN);
        esp_log_level_set("wifi_init", ESP_LOG_WARN);
        esp_log_level_set("pp", ESP_LOG_WARN);
    }

    wifi_ps_type_t ps = WIFI_PS_MIN_MODEM;
    (void)esp_wifi_get_ps(&ps);
    int rssi = 0;
    (void)esp_wifi_sta_get_rssi(&rssi);
    wifi_phy_mode_t pm = WIFI_PHY_MODE_HT20;
    (void)esp_wifi_sta_get_negotiated_phymode(&pm);
    wifi_bandwidth_t bw = WIFI_BW_HT20;
    (void)esp_wifi_get_bandwidth(WIFI_IF_STA, &bw);
    uint8_t proto = 0;
    (void)esp_wifi_get_protocol(WIFI_IF_STA, &proto);
    int8_t txp = 0;
    (void)esp_wifi_get_max_tx_power(&txp);

    char body[192];
    snprintf(body, sizeof(body),
             "{\"ok\":true,\"ps\":%d,\"phymode\":%d,\"bw\":%d,\"proto\":%d,\"txp\":%d,\"rssi\":%d}",
             (int)ps, (int)pm, (int)bw, (int)proto, (int)txp, rssi);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, body);
}

/* ---------------- 上传：收包 / 写卡 并行管线 ----------------
 * 与下载相反方向：httpd 任务负责 httpd_req_recv（只能在本任务里调），
 * 把写卡交给子任务，两边重叠。任务/内存申请失败时退回「收一块写一块」的串行实现。 */
#if XIAOZHI_HTTP_PIPE_ENABLE

typedef struct {
    FILE *fp;
    uint8_t *buf[XIAOZHI_HTTP_PIPE_SLOTS];
    size_t len[XIAOZHI_HTTP_PIPE_SLOTS];  /* 0 = 结束标记 */
    SemaphoreHandle_t free_sem;
    SemaphoreHandle_t data_sem;
    SemaphoreHandle_t done_sem;
    volatile int write_err;
    int64_t write_us;
} http_ul_pipe_t;

static void http_ul_writer_task(void *arg)
{
    http_ul_pipe_t *p = (http_ul_pipe_t *)arg;
    int idx = 0;
    while (1) {
        if (xSemaphoreTake(p->data_sem, pdMS_TO_TICKS(15000)) != pdTRUE) {
            break; /* 上位机停了：直接退出 */
        }
        size_t n = p->len[idx];
        if (n == 0) {
            break; /* 结束标记 */
        }
        int64_t ts = esp_timer_get_time();
        if (fwrite(p->buf[idx], 1, n, p->fp) != n) {
            p->write_err = 1;
        }
        p->write_us += esp_timer_get_time() - ts;
        xSemaphoreGive(p->free_sem);
        idx = (idx + 1) % XIAOZHI_HTTP_PIPE_SLOTS;
        if (p->write_err) {
            break;
        }
    }
    xSemaphoreGive(p->done_sem);
    vTaskDelete(NULL);
}

#endif /* XIAOZHI_HTTP_PIPE_ENABLE */

/* POST /api/upload?path=xiaozhi/upload/xxx.bin[&mkdir=1]
 *   请求体 = 文件原始字节，长度必须由 Content-Length 给出。
 *   不支持 Transfer-Encoding: chunked（curl -T / XHR / fetch 默认都带长度，
 *   与 /api/ota/upload 的行为保持一致）。边收边写 SD，16KB 一块，不整文件入内存。
 *   返回 {"ok":true,"path":"..","size":N,"ms":N,"kbps":N} */
static esp_err_t upload_handler(httpd_req_t *req)
{
    if (xiaozhi_ota_busy()) {
        return http_ota_json(req, "409 Conflict", "{\"ok\":false,\"err\":\"正在升级固件\"}");
    }
    if (!xiaozhi_sdcard_cache_ready()) {
        return http_ota_json(req, "503 Service Unavailable", "{\"ok\":false,\"err\":\"SD 卡未就绪\"}");
    }

    size_t total = req->content_len;
    if (total == 0) {
        return http_ota_json(req, "400 Bad Request", "{\"ok\":false,\"err\":\"需要 Content-Length\"}");
    }

    char query[256];
    char raw[224];
    char rel[192] = "";
    bool mkdir = false;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        if (httpd_query_key_value(query, "path", raw, sizeof(raw)) == ESP_OK &&
            !http_url_decode(raw, rel, sizeof(rel))) {
            return http_ota_json(req, "400 Bad Request", "{\"ok\":false,\"err\":\"path 编码非法\"}");
        }
        if (httpd_query_key_value(query, "mkdir", raw, sizeof(raw)) == ESP_OK) {
            mkdir = (raw[0] != '0');
        }
    }
    if (rel[0] == '\0') {
        /* 没给 path：按开机毫秒数生成默认文件名，便于上位机"直接推流" */
        snprintf(rel, sizeof(rel), "%s/UP_%08x.bin", XIAOZHI_HTTP_UPLOAD_DIR,
                 (unsigned)(esp_timer_get_time() / 1000));
    }
    if (!http_path_ok(rel)) {
        return http_ota_json(req, "400 Bad Request", "{\"ok\":false,\"err\":\"非法 path\"}");
    }

    /* 建父目录：默认上传目录无条件建；带 mkdir=1 时父路径逐级建出来
     * （逐级很重要：xiaozhi/upload/a/b.bin 的父目录有两级，mkdir 不建父目录） */
    char dir[200];
    snprintf(dir, sizeof(dir), "%s", rel);
    char *slash = strrchr(dir, '/');
    if (slash != NULL) {
        *slash = '\0';
        if (dir[0] != '\0' && (mkdir || strcmp(dir, XIAOZHI_HTTP_UPLOAD_DIR) == 0)) {
            (void)xiaozhi_sdcard_ensure_path(dir);
        }
    }

    char full[260];
    http_full_path(full, sizeof(full), rel);

    FILE *fp = fopen(full, "wb");
    if (fp == NULL) {
        return http_ota_json(req, "500 Internal Server Error", "{\"ok\":false,\"err\":\"创建文件失败\"}");
    }

    http_sock_tune(req);

    uint8_t *buf = (uint8_t *)heap_caps_malloc(XIAOZHI_HTTP_RX_CHUNK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = (uint8_t *)malloc(XIAOZHI_HTTP_RX_CHUNK);
    }
    if (buf == NULL) {
        fclose(fp);
        (void)remove(full);
        return http_ota_json(req, "500 Internal Server Error", "{\"ok\":false,\"err\":\"内存不足\"}");
    }

    int64_t t0 = esp_timer_get_time();
    size_t done = 0;
    int timeouts = 0;
    bool io_ok = true;
    bool piped = false;

    /* 第二块缓冲：只有多块上传才申请；申请不到就走串行 */
    uint8_t *buf2 = NULL;
#if XIAOZHI_HTTP_PIPE_ENABLE
    if (s_pipe_on && total > XIAOZHI_HTTP_RX_CHUNK) {
        buf2 = (uint8_t *)heap_caps_malloc(XIAOZHI_HTTP_RX_CHUNK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (buf2 == NULL) {
            buf2 = (uint8_t *)malloc(XIAOZHI_HTTP_RX_CHUNK);
        }
    }
    http_ul_pipe_t *pipe = NULL;
    if (buf2 != NULL) {
        pipe = (http_ul_pipe_t *)calloc(1, sizeof(http_ul_pipe_t));
    }
    if (pipe != NULL) {
        pipe->fp = fp;
        pipe->buf[0] = buf;
        pipe->buf[1] = buf2;
        pipe->free_sem = xSemaphoreCreateCounting(XIAOZHI_HTTP_PIPE_SLOTS, XIAOZHI_HTTP_PIPE_SLOTS);
        pipe->data_sem = xSemaphoreCreateCounting(XIAOZHI_HTTP_PIPE_SLOTS, 0);
        pipe->done_sem = xSemaphoreCreateBinary();
        if (pipe->free_sem != NULL && pipe->data_sem != NULL && pipe->done_sem != NULL &&
            xTaskCreate(http_ul_writer_task, "http_ul_pipe", 4096, pipe, XIAOZHI_PRIO_LOW, NULL) == pdPASS) {
            int idx = 0;
            bool slot_taken = false; /* 当前缓冲是否还在本任务手上（超时重试时要保持） */
            while (done < total) {
                if (!slot_taken) {
                    if (xSemaphoreTake(pipe->free_sem, pdMS_TO_TICKS(15000)) != pdTRUE) {
                        ESP_LOGE(TAG, "upload: writer stuck, abort");
                        io_ok = false;
                        break;
                    }
                }
                size_t want = (total - done > XIAOZHI_HTTP_RX_CHUNK) ? XIAOZHI_HTTP_RX_CHUNK : (total - done);
                int n = httpd_req_recv(req, (char *)pipe->buf[idx], want);
                if (n == HTTPD_SOCK_ERR_TIMEOUT) {
                    /* 手机/PC 端抖动：单次超时（recv_wait_timeout=10s）后重试，连续 5 次才放弃 */
                    if (++timeouts > 5) {
                        ESP_LOGE(TAG, "upload: recv timeout too many times, abort");
                        io_ok = false;
                        break;
                    }
                    slot_taken = true;
                    continue;
                }
                if (n <= 0) {
                    ESP_LOGE(TAG, "upload: recv failed (%d), abort", n);
                    io_ok = false;
                    break;
                }
                timeouts = 0;
                slot_taken = false;
                pipe->len[idx] = (size_t)n;
                done += (size_t)n;
                xSemaphoreGive(pipe->data_sem);
                idx = (idx + 1) % XIAOZHI_HTTP_PIPE_SLOTS;
            }
            /* 收尾：给写卡任务一个结束标记，并等它真的退出（之后才能 fclose） */
            if (!slot_taken) {
                if (xSemaphoreTake(pipe->free_sem, pdMS_TO_TICKS(3000)) != pdTRUE) {
                    idx = 0; /* 拿不到就复用 0 号槽，写卡任务可能已退出 */
                }
            }
            pipe->len[idx] = 0;
            xSemaphoreGive(pipe->data_sem);
            (void)xSemaphoreTake(pipe->done_sem, pdMS_TO_TICKS(5000));
            if (pipe->write_err) {
                ESP_LOGE(TAG, "upload: write failed at %u", (unsigned)done);
                io_ok = false;
            }
            piped = true;
            vSemaphoreDelete(pipe->free_sem);
            vSemaphoreDelete(pipe->data_sem);
            vSemaphoreDelete(pipe->done_sem);
        } else {
            if (pipe->free_sem != NULL) {
                vSemaphoreDelete(pipe->free_sem);
            }
            if (pipe->data_sem != NULL) {
                vSemaphoreDelete(pipe->data_sem);
            }
            if (pipe->done_sem != NULL) {
                vSemaphoreDelete(pipe->done_sem);
            }
        }
        free(pipe);
    }
#endif /* XIAOZHI_HTTP_PIPE_ENABLE */

    if (!piped) {
        /* 串行回退路径（与旧实现一致） */
        while (done < total) {
            size_t want = (total - done > XIAOZHI_HTTP_RX_CHUNK) ? XIAOZHI_HTTP_RX_CHUNK : (total - done);
            int n = httpd_req_recv(req, (char *)buf, want);
            if (n == HTTPD_SOCK_ERR_TIMEOUT) {
                if (++timeouts > 5) {
                    ESP_LOGE(TAG, "upload: recv timeout too many times, abort");
                    io_ok = false;
                    break;
                }
                continue;
            }
            if (n <= 0) {
                ESP_LOGE(TAG, "upload: recv failed (%d), abort", n);
                io_ok = false;
                break;
            }
            timeouts = 0;
            if (fwrite(buf, 1, (size_t)n, fp) != (size_t)n) {
                ESP_LOGE(TAG, "upload: write failed at %u", (unsigned)done);
                io_ok = false;
                break;
            }
            done += (size_t)n;
        }
    }
    if (buf2 != NULL) {
        free(buf2);
    }
    free(buf);

    if (fflush(fp) != 0) {
        io_ok = false;
    }
    if (fclose(fp) != 0) {
        io_ok = false;
    }

    int64_t dur_us = esp_timer_get_time() - t0;
    unsigned kbps = (dur_us > 0) ? (unsigned)((uint64_t)done * 1000000ULL / (uint64_t)dur_us / 1024ULL) : 0;

    if (!io_ok || done != total) {
        (void)remove(full); /* 半截文件不留在卡上，避免上位机误当成完整文件 */
        ESP_LOGE(TAG, "upload %s: failed at %u/%u bytes", rel, (unsigned)done, (unsigned)total);
        char ej[192];
        char num[24];
        size_t eoff = 0;
        ej[0] = '\0';
        (void)http_ota_append(ej, sizeof(ej), &eoff, "{\"ok\":false,\"err\":\"写入中断\",\"size\":");
        snprintf(num, sizeof(num), "%u}", (unsigned)done);
        (void)http_ota_append(ej, sizeof(ej), &eoff, num);
        return http_ota_json(req, "500 Internal Server Error", ej);
    }

    http_log_transfer("上传", rel, done, dur_us);

    /* static：httpd 任务栈只有 4~8 KB，320 B 的 JSON 不放栈上；handler 串行执行，安全 */
    static char resp[384];
    char rel_json[400];
    char num[64];
    size_t off = 0;
    http_json_escape(rel, rel_json, sizeof(rel_json));
    resp[0] = '\0';
    (void)http_ota_append(resp, sizeof(resp), &off, "{\"ok\":true,\"path\":\"");
    (void)http_ota_append(resp, sizeof(resp), &off, rel_json);
    snprintf(num, sizeof(num), "\",\"size\":%u,\"ms\":%u,\"kbps\":%u}", (unsigned)done,
             (unsigned)(dur_us / 1000), kbps);
    (void)http_ota_append(resp, sizeof(resp), &off, num);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, resp);
}

/* ---------------- MJPEG 实时预览 ---------------- */

/* 预览任务每帧回调（同步执行）：只做限速 + 一次 memcpy，绝不能阻塞 */
static void http_stream_on_frame(const uint8_t *jpeg, size_t len, int w, int h, void *ctx)
{
    (void)w;
    (void)h;
    (void)ctx;
    if (!s_stream_active || len == 0 || len > XIAOZHI_HTTP_FRAME_MAX) {
        return;
    }

    /* 采集 25~30fps → 推流按 XIAOZHI_HTTP_STREAM_FPS 限速。
     * 同样用时间累加器：采集间隔和推流周期不整除时，简单的"最小间隔"判断
     * 会退化成"隔一帧丢一帧"（28fps 只剩 14fps），累加器才守得住平均值。 */
    int64_t now = esp_timer_get_time();
    const int64_t period_us = 1000000 / XIAOZHI_HTTP_STREAM_FPS;
    if (s_stream_next_us == 0) {
        s_stream_next_us = now;
    }
    if (now < s_stream_next_us) {
        return;
    }
    s_stream_next_us += period_us;
    if (s_stream_next_us <= now) {
        s_stream_next_us = now + period_us;
    }

    if (xSemaphoreTake(s_frame_lock, 0) != pdTRUE) {
        return; /* 发送任务正在取帧，这一帧直接丢 */
    }
    if (s_ring_count >= XIAOZHI_HTTP_STREAM_SLOTS) {
        /* 满：丢最旧，保证上位机延迟不越积越大 */
        s_ring_head = (s_ring_head + 1) % XIAOZHI_HTTP_STREAM_SLOTS;
        s_ring_count--;
    }
    int idx = (s_ring_head + s_ring_count) % XIAOZHI_HTTP_STREAM_SLOTS;
    memcpy(s_ring[idx], jpeg, len);
    s_ring_len[idx] = len;
    s_ring_seq[idx] = ++s_seq_next;
    s_ring_count++;
    xSemaphoreGive(s_frame_lock);
    xSemaphoreGive(s_frame_sem);
}

static esp_err_t http_stream_reject(httpd_req_t *req, const char *msg)
{
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_sendstr(req, msg);
}

/* 真正干活：在一个独立任务里跑，避免长连接堵住 httpd 任务 */
static void http_serve_stream(httpd_req_t *req)
{
    /* 升级期间必须让出带宽与 flash/SD，直接拒绝预览 */
    if (xiaozhi_ota_busy()) {
        (void)http_stream_reject(req, "设备正在升级固件，请稍后再试\n");
        return;
    }
    if (!xiaozhi_camera_ready() || !xiaozhi_camview_is_open()) {
        (void)http_stream_reject(req, "摄像头未启动：请先切到监控模式\n");
        return;
    }
    if (s_ring[0] == NULL || s_frame_tx == NULL || s_frame_lock == NULL || s_frame_sem == NULL) {
        (void)http_stream_reject(req, "服务器内存不足\n");
        return;
    }

    /* 清掉可能残留的信号量与环形缓冲，再挂上订阅 */
    while (xSemaphoreTake(s_frame_sem, 0) == pdTRUE) {
    }
    if (xSemaphoreTake(s_frame_lock, pdMS_TO_TICKS(200)) == pdTRUE) {
        s_ring_head = 0;
        s_ring_count = 0;
        s_seq_next = 0;
        xSemaphoreGive(s_frame_lock);
    }
    s_stream_next_us = 0;

    if (xiaozhi_camview_set_frame_tap(XIAOZHI_CAMVIEW_TAP_STREAM, http_stream_on_frame, NULL) != ESP_OK) {
        (void)http_stream_reject(req, "挂接预览失败\n");
        return;
    }
    s_stream_active = true;

    httpd_resp_set_type(req, "multipart/x-mixed-replace; boundary=frame");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    ESP_LOGI(TAG, "stream start");
    int64_t t0 = esp_timer_get_time();
    uint32_t sent = 0;
    int idle = 0;

    for (;;) {
        if (xSemaphoreTake(s_frame_sem, pdMS_TO_TICKS(1000)) != pdTRUE) {
            /* 2s 内没有新帧：模式切走 / 摄像头停了都会走到这里 */
            if (!xiaozhi_camview_is_open()) {
                ESP_LOGW(TAG, "stream: preview closed, stop");
                break;
            }
            if (++idle >= 5) {
                ESP_LOGW(TAG, "stream: no frame for 5s, stop");
                break;
            }
            continue;
        }
        idle = 0;

        uint32_t seq = 0;
        size_t len = 0;
        if (xSemaphoreTake(s_frame_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (s_ring_count > 0) {
                seq = s_ring_seq[s_ring_head];
                len = s_ring_len[s_ring_head];
                if (len > 0 && len <= XIAOZHI_HTTP_FRAME_MAX) {
                    /* 前 128 字节留给 multipart 头，避免合并时再拷一次 JPEG */
                    memcpy(s_frame_tx + 128, s_ring[s_ring_head], len);
                } else {
                    len = 0;
                }
                s_ring_head = (s_ring_head + 1) % XIAOZHI_HTTP_STREAM_SLOTS;
                s_ring_count--;
            }
            xSemaphoreGive(s_frame_lock);
        }
        if (len == 0) {
            continue;
        }

        char hdr[128];
        int n = snprintf(hdr, sizeof(hdr),
                         "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\nX-Seq: %u\r\n\r\n",
                         (unsigned)len, (unsigned)seq);
        /* snprintf 返回“想要写入的长度”，n >= sizeof(hdr) 表示已被截断，头部不可信。
         * 同时确认 n + len + 2 不超过 s_frame_tx 的分配量（FRAME_MAX + 512）。 */
        if (n < 0 || n >= (int)sizeof(hdr) ||
            ((size_t)n + len + 2) > (XIAOZHI_HTTP_FRAME_MAX + 512)) {
            ESP_LOGW(TAG, "stream: header overflow (n=%d len=%u)", n, (unsigned)len);
            break;
        }
        /* 头 + JPEG + CRLF 合并成一次 send_chunk。原来分 3 次发（头部几十字节、JPEG、
         * 2 字节 CRLF）在部分客户端会因延迟 ACK/Nagle 被拖到 ~1 帧/秒。 */
        memmove(s_frame_tx + n, s_frame_tx + 128, len);
        memcpy(s_frame_tx, hdr, (size_t)n);
        s_frame_tx[n + len] = '\r';
        s_frame_tx[n + len + 1] = '\n';
        if (httpd_resp_send_chunk(req, (const char *)s_frame_tx, (size_t)n + len + 2) != ESP_OK) {
            ESP_LOGI(TAG, "stream: client gone");
            break;
        }
        sent++;
    }

    (void)xiaozhi_camview_set_frame_tap(XIAOZHI_CAMVIEW_TAP_STREAM, NULL, NULL);
    s_stream_active = false;
    (void)httpd_resp_send_chunk(req, NULL, 0);

    int64_t dur_us = esp_timer_get_time() - t0;
    /* 定点整数代替 %.1f（nano printf 不支持浮点） */
    float fps = (dur_us > 0) ? ((float)sent * 1000000.0f / (float)dur_us) : 0.0f;
    unsigned fps10 = (unsigned)(fps * 10.0f + 0.5f);
    ESP_LOGI(TAG, "stream stop: %u frames in %u ms (%u.%u fps)", (unsigned)sent,
             (unsigned)(dur_us / 1000), fps10 / 10U, fps10 % 10U);
}

static void http_stream_task(void *arg)
{
    (void)arg;
    httpd_req_t *req = NULL;
    for (;;) {
        if (xQueueReceive(s_stream_q, &req, portMAX_DELAY) != pdTRUE || req == NULL) {
            continue;
        }
        http_serve_stream(req);
        (void)httpd_req_async_handler_complete(req);
        req = NULL;
    }
}

/* /stream 入口：立刻转交独立任务，返回后 httpd 继续服务其它请求 */
static esp_err_t stream_handler(httpd_req_t *req)
{
    if (!xiaozhi_camera_ready() || !xiaozhi_camview_is_open()) {
        return http_stream_reject(req, "摄像头未启动：请先切到监控模式\n");
    }
    /* 显式单客户端判定：不要只看队列深度。上一路客户端异常断开时，处理任务最多要等
     * 一次 send 超时或 5 s 空闲才会清 s_stream_active，期间直接拒绝并明确告知。 */
    if (s_stream_active) {
        return http_stream_reject(req, "已有预览客户端在连接\n");
    }

    httpd_req_t *arq = NULL;
    esp_err_t err = httpd_req_async_handler_begin(req, &arq);
    if (err != ESP_OK || arq == NULL) {
        ESP_LOGE(TAG, "async handler begin failed: %s", esp_err_to_name(err));
        return ESP_FAIL;
    }

    if (s_stream_q == NULL || xQueueSend(s_stream_q, &arq, 0) != pdTRUE) {
        (void)http_stream_reject(arq, "已有预览客户端在连接\n");
        (void)httpd_req_async_handler_complete(arq);
        return ESP_OK;
    }
    return ESP_OK;
}

/* GET /api/dbg_pipe[?on=1|0]
 * 读写并行管线运行时开关：不带参数只看状态，带 on= 则切换。
 * 只用于现场 A/B（网络环境波动大，靠它在一分钟内交替测串行/并行）。 */
static esp_err_t dbg_pipe_handler(httpd_req_t *req)
{
    char q[64];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        char val[8];
        if (httpd_query_key_value(q, "on", val, sizeof(val)) == ESP_OK) {
            s_pipe_on = (val[0] == '1') ? 1 : 0;
            ESP_LOGW(TAG, "pipe set to %d", s_pipe_on);
        }
    }
    char body[64];
    snprintf(body, sizeof(body), "{\"ok\":true,\"pipe\":%d}", s_pipe_on);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, body);
}

/* ---------------- 初始化 ---------------- */

/* 内存余量诊断：内部 RAM 在 SR/音频初始化后很紧，httpd 栈分配失败时靠这行定位 */
static void http_log_heap(const char *when)
{
    /* WARN 级：sdkconfig 只保留 W/E，INFO 会被编译期删掉；这行是排查传输/内存问题的关键指标 */
    ESP_LOGW(TAG, "heap@%s: internal free=%u KB (largest=%u KB), psram free=%u KB", when,
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024),
             (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
}

/* 重新读取 netif 的实际 IP 填进 s_url。
 * refresh_only=true 时不打日志（给 xiaozhi_http_url() 每次调用用，避免刷屏） */
static void http_update_url(bool log_result)
{
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip = {0};
    if (netif != NULL && esp_netif_get_ip_info(netif, &ip) == ESP_OK && ip.ip.addr != 0) {
        char cur[40];
        snprintf(cur, sizeof(cur), "http://" IPSTR "/", IP2STR(&ip.ip));
        if (strcmp(cur, s_url) != 0) {
            snprintf(s_url, sizeof(s_url), "%s", cur);
            if (log_result) {
                ESP_LOGI(TAG, "web ready: %s （手机浏览器直接访问）", s_url);
            }
        }
    } else {
        if (s_url[0] != '\0' || log_result) {
            s_url[0] = '\0';
            if (log_result) {
                ESP_LOGW(TAG, "no wifi ip yet, web server still listening on port %d", XIAOZHI_HTTP_PORT);
            }
        }
    }
}

esp_err_t xiaozhi_http_init(void)
{
    if (s_server != NULL) {
        return ESP_OK;
    }

    /* 环形缓冲：SLOTS 帧（15fps 时 2 帧 ≈ 130ms 延迟） */
    for (int i = 0; i < XIAOZHI_HTTP_STREAM_SLOTS; i++) {
        s_ring[i] = (uint8_t *)heap_caps_malloc(XIAOZHI_HTTP_FRAME_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    /* 发送缓冲多留 512 字节：要把 multipart 头 + JPEG + CRLF 合并成一次 send */
    s_frame_tx = (uint8_t *)heap_caps_malloc(XIAOZHI_HTTP_FRAME_MAX + 512, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_frame_lock = xSemaphoreCreateMutex();
    s_frame_sem = xSemaphoreCreateBinary();
    s_stream_q = xQueueCreate(1, sizeof(httpd_req_t *));
    bool ring_ok = true;
    for (int i = 0; i < XIAOZHI_HTTP_STREAM_SLOTS; i++) {
        if (s_ring[i] == NULL) {
            ring_ok = false;
        }
    }
    if (!ring_ok || s_frame_tx == NULL || s_frame_lock == NULL || s_frame_sem == NULL ||
        s_stream_q == NULL) {
        ESP_LOGE(TAG, "buffer/queue alloc failed, web disabled");
        return ESP_ERR_NO_MEM;
    }

    /* 栈放 PSRAM（xiaozhi_task_create 统一处理，失败自动回落内部 RAM），
     * 把内部 RAM 让给 httpd 任务与 mbedtls AES-DMA。 */
    if (xiaozhi_task_create(http_stream_task, "http_stream", XIAOZHI_STACK_5K, NULL, XIAOZHI_PRIO_NORMAL,
                            &s_stream_task, XIAOZHI_HTTP_STREAM_CORE) != pdPASS) {
        ESP_LOGE(TAG, "create stream task failed, web disabled");
        return ESP_ERR_NO_MEM;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = XIAOZHI_HTTP_PORT;
    /* 原 10 个，新增 5 个 OTA 路由（list/apply/upload/status/reboot）+ /api/upload 后调到 18，
     * 再加 POST /api/delete（App 长按删除文件/目录）后调到 19，
     * 再加 GET /api/dbg_wifi（链路诊断）后调到 20 */
    /* 注册的路由总数 21（含 /api/dbg_pipe），留 3 个余量 */
    config.max_uri_handlers = 24;
    config.max_open_sockets = XIAOZHI_HTTP_MAX_SOCKETS;
    config.lru_purge_enable = true;
    /* 对端异常断开时尽快让 send 失败，避免推流任务卡在发不出去的 socket 上占住名额 */
    config.send_wait_timeout = 3;
    /* recv 超时只在 OTA 上传（POST 大包）时用得上，放宽到 10 s 以适应手机端抖动 */
    config.recv_wait_timeout = 10;

    /* httpd 任务栈必须留在内部 RAM。实测（2026-11-06）此刻内部最大连续块仅 ~7KB，
     * 直接要 8192 会 ESP_ERR_HTTPD_TASK；且 httpd_start 失败会残留监听 socket，
     * 同进程再重试会 EADDRINUSE(112)。因此只做单次创建：按“当前最大连续块-1KB”取栈，
     * 下限 4096（IDF 默认值，足够 chunked HTML + FATFS 4KB 分块读取）。 */
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t stack = XIAOZHI_HTTP_STACK;
    if (largest < stack) {
        stack = (largest > XIAOZHI_HTTP_STACK_MIN + 1024) ? (largest - 1024) : XIAOZHI_HTTP_STACK_MIN;
    }
    config.stack_size = stack;
    http_log_heap("httpd_start");
    esp_err_t err = httpd_start(&s_server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed (stack=%u): %s, web disabled", (unsigned)stack, esp_err_to_name(err));
        s_server = NULL;
        return err;
    }
    ESP_LOGI(TAG, "httpd started with stack=%u B", (unsigned)stack);

    static const httpd_uri_t uri_index = {.uri = "/", .method = HTTP_GET, .handler = index_handler, .user_ctx = NULL};
    static const httpd_uri_t uri_index2 = {.uri = "/index.html", .method = HTTP_GET, .handler = index_handler, .user_ctx = NULL};
    static const httpd_uri_t uri_list = {.uri = "/list", .method = HTTP_GET, .handler = list_handler, .user_ctx = NULL};
    static const httpd_uri_t uri_dl = {.uri = "/download", .method = HTTP_GET, .handler = download_handler, .user_ctx = NULL};
    /* HEAD /download：上位机用它探测文件大小（返回 Content-Length，无正文） */
    static const httpd_uri_t uri_dl_head = {.uri = "/download", .method = HTTP_HEAD, .handler = download_handler, .user_ctx = NULL};
    static const httpd_uri_t uri_status = {.uri = "/api/status", .method = HTTP_GET, .handler = status_handler, .user_ctx = NULL};
    static const httpd_uri_t uri_api_list = {.uri = "/api/list", .method = HTTP_GET, .handler = api_list_handler, .user_ctx = NULL};
    /* POST /api/delete：删除文件；path 为目录时递归删除其中全部内容 */
    static const httpd_uri_t uri_del = {.uri = "/api/delete", .method = HTTP_POST, .handler = delete_handler, .user_ctx = NULL};
    static const httpd_uri_t uri_mode = {.uri = "/api/mode", .method = HTTP_GET, .handler = mode_handler, .user_ctx = NULL};
    static const httpd_uri_t uri_stream = {.uri = "/stream", .method = HTTP_GET, .handler = stream_handler, .user_ctx = NULL};
    /* OTA（M7）：手机推送 + SD 卡包安装 */
    static const httpd_uri_t uri_ota_list = {.uri = "/api/ota/list", .method = HTTP_GET, .handler = ota_list_handler, .user_ctx = NULL};
    static const httpd_uri_t uri_ota_status = {.uri = "/api/ota/status", .method = HTTP_GET, .handler = ota_status_handler, .user_ctx = NULL};
    static const httpd_uri_t uri_ota_apply = {.uri = "/api/ota/apply", .method = HTTP_POST, .handler = ota_apply_handler, .user_ctx = NULL};
    static const httpd_uri_t uri_ota_upload = {.uri = "/api/ota/upload", .method = HTTP_POST, .handler = ota_upload_handler, .user_ctx = NULL};
    static const httpd_uri_t uri_ota_reboot = {.uri = "/api/ota/reboot", .method = HTTP_POST, .handler = ota_reboot_handler, .user_ctx = NULL};
    /* 高速上传（上位机 → SD 卡） */
    static const httpd_uri_t uri_upload = {.uri = "/api/upload", .method = HTTP_POST, .handler = upload_handler, .user_ctx = NULL};
    /* 临时带宽诊断（不碰 SD） */
    static const httpd_uri_t uri_dbg_send = {.uri = "/api/dbg_send", .method = HTTP_GET, .handler = dbg_send_handler, .user_ctx = NULL};
    static const httpd_uri_t uri_dbg_recv = {.uri = "/api/dbg_recv", .method = HTTP_POST, .handler = dbg_recv_handler, .user_ctx = NULL};
    static const httpd_uri_t uri_dbg_udp = {.uri = "/api/dbg_udp", .method = HTTP_GET, .handler = dbg_udp_handler, .user_ctx = NULL};
    /* 链路诊断：驱动收发统计 dump + 协商参数回读 */
    static const httpd_uri_t uri_dbg_wifi = {.uri = "/api/dbg_wifi", .method = HTTP_GET, .handler = dbg_wifi_handler, .user_ctx = NULL};
    static const httpd_uri_t uri_dbg_pipe = {.uri = "/api/dbg_pipe", .method = HTTP_GET, .handler = dbg_pipe_handler, .user_ctx = NULL};

    (void)httpd_register_uri_handler(s_server, &uri_index);
    (void)httpd_register_uri_handler(s_server, &uri_index2);
    (void)httpd_register_uri_handler(s_server, &uri_list);
    (void)httpd_register_uri_handler(s_server, &uri_dl);
    (void)httpd_register_uri_handler(s_server, &uri_dl_head);
    (void)httpd_register_uri_handler(s_server, &uri_status);
    (void)httpd_register_uri_handler(s_server, &uri_api_list);
    (void)httpd_register_uri_handler(s_server, &uri_del);
    (void)httpd_register_uri_handler(s_server, &uri_mode);
    (void)httpd_register_uri_handler(s_server, &uri_stream);
    (void)httpd_register_uri_handler(s_server, &uri_ota_list);
    (void)httpd_register_uri_handler(s_server, &uri_ota_status);
    (void)httpd_register_uri_handler(s_server, &uri_ota_apply);
    (void)httpd_register_uri_handler(s_server, &uri_ota_upload);
    (void)httpd_register_uri_handler(s_server, &uri_ota_reboot);
    (void)httpd_register_uri_handler(s_server, &uri_upload);
    (void)httpd_register_uri_handler(s_server, &uri_dbg_send);
    (void)httpd_register_uri_handler(s_server, &uri_dbg_recv);
    (void)httpd_register_uri_handler(s_server, &uri_dbg_udp);
    (void)httpd_register_uri_handler(s_server, &uri_dbg_wifi);
    (void)httpd_register_uri_handler(s_server, &uri_dbg_pipe);

    http_update_url(true);
    ESP_LOGI(TAG, "init ok: port=%d, frame=%d KB, stream by xiaozhi_camview tap", XIAOZHI_HTTP_PORT,
             XIAOZHI_HTTP_FRAME_MAX / 1024);
    return ESP_OK;
}

const char *xiaozhi_http_url(void)
{
    /* 每次调用都重读 netif：DHCP 续租/重连换 IP 后，屏幕上显示的地址也是实际地址
     * （用户要求"地址必须是实际地址，不能写死"） */
    http_update_url(false);
    return s_url;
}

bool xiaozhi_http_stream_active(void)
{
    return s_stream_active;
}

#else /* XIAOZHI_HTTP_ENABLE == 0：空实现 */

esp_err_t xiaozhi_http_init(void)
{
    return ESP_OK;
}
const char *xiaozhi_http_url(void)
{
    return "";
}
bool xiaozhi_http_stream_active(void)
{
    return false;
}

#endif /* XIAOZHI_HTTP_ENABLE */
