#include "xiaozhi_net.h"

#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

#include "xiaozhi_common.h"
#include "xiaozhi_sdcard.h"

#define TAG "net"

#if XIAOZHI_NET_ENABLE

static TaskHandle_t s_task = NULL;
static volatile bool s_client_active = false;
static int s_listen_fd = -1;

/* -------------------------------------------------------------------------- */
/* 内部工具                                                                    */
/* -------------------------------------------------------------------------- */

/* 只接受 /sdcard 下的相对路径：拒绝空、绝对路径、".." 与 ':' */
static bool net_path_ok(const char *rel)
{
    if (rel == NULL || rel[0] == '\0' || rel[0] == '/') {
        return false;
    }
    if (strstr(rel, "..") != NULL || strchr(rel, ':') != NULL) {
        return false;
    }
    return true;
}

static void net_full_path(char *dst, size_t cap, const char *rel)
{
    snprintf(dst, cap, "%s/%s", XIAOZHI_SD_MOUNT_POINT, rel);
}

/* 上位机传输速率提示：每次 GET/PUT 打印一行（WARN 级，当前 sdkconfig 只保留 W/E） */
static void net_log_transfer(const char *what_cn, const char *path, uint64_t bytes, int64_t us)
{
    unsigned kbps = (us > 0) ? (unsigned)(bytes * 1000000ULL / (uint64_t)us / 1024ULL) : 0;
    unsigned mbps100 = (unsigned)((uint64_t)kbps * 800ULL / 1024ULL);
    ESP_LOGW(TAG, "上位机%s %s: %u KB / %u ms = %u KB/s (%u.%02u Mbps)", what_cn, path,
             (unsigned)(bytes / 1024), (unsigned)(us / 1000), kbps, mbps100 / 100U, mbps100 % 100U);
}

/* 大块传输的连接调优：Nagle 只会给尾包加延迟，直接关掉 */
static void net_sock_tune(int fd)
{
    int nodelay = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

    /* 发送缓冲不在这里改（实测直接覆盖 SO_SNDBUF 会让传输卡在缓冲大小处，
     * 详见 xiaozhi_http.c 里 http_sock_tune() 的注释）；统一走 sdkconfig 的
     * CONFIG_LWIP_TCP_SND_BUF_DEFAULT。 */

    struct timeval tv;
    tv.tv_sec = XIAOZHI_NET_RECV_TIMEOUT_MS / 1000;
    tv.tv_usec = (XIAOZHI_NET_RECV_TIMEOUT_MS % 1000) * 1000;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    tv.tv_sec = XIAOZHI_NET_SEND_TIMEOUT_MS / 1000;
    tv.tv_usec = (XIAOZHI_NET_SEND_TIMEOUT_MS % 1000) * 1000;
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

static int net_send_all(int fd, const void *data, size_t len)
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

static int net_recv_exact(int fd, uint8_t *buf, size_t len)
{
    size_t got = 0;
    while (got < len) {
        int n = recv(fd, buf + got, len - got, 0);
        if (n <= 0) {
            return -1;
        }
        got += (size_t)n;
    }
    return 0;
}

/* 应答行缓冲：static 复用（单客户端、单任务，串行执行，安全） */
static char s_line_out[256];

static int net_reply(int fd, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(s_line_out, sizeof(s_line_out), fmt, ap);
    va_end(ap);
    if (n <= 0) {
        return -1;
    }
    size_t len = ((size_t)n >= sizeof(s_line_out)) ? (sizeof(s_line_out) - 1) : (size_t)n;
    return net_send_all(fd, s_line_out, len);
}

/* 逐字节读一行（命令行最长百来字节，syscall 次数可忽略）。
 * 返回行长；<=0 表示连接断开/出错。 */
static int net_read_line(int fd, char *buf, size_t cap)
{
    size_t o = 0;
    for (;;) {
        char c = 0;
        int n = recv(fd, &c, 1, 0);
        if (n <= 0) {
            return -1;
        }
        if (c == '\n') {
            break;
        }
        if (c == '\r') {
            continue;
        }
        if (o + 1 < cap) {
            buf[o++] = c;
        }
    }
    buf[o] = '\0';
    return (int)o;
}

static uint8_t *net_chunk_alloc(void)
{
    uint8_t *buf = (uint8_t *)heap_caps_malloc(XIAOZHI_NET_CHUNK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = (uint8_t *)malloc(XIAOZHI_NET_CHUNK);
    }
    return buf;
}

/* -------------------------------------------------------------------------- */
/* 命令处理                                                                    */
/* -------------------------------------------------------------------------- */

static void net_do_ls(int fd, char *args)
{
    char full[220];
    net_full_path(full, sizeof(full), (args != NULL) ? args : "");

    DIR *d = opendir(full);
    if (d == NULL) {
        (void)net_reply(fd, "-ERR cannot open dir\n");
        return;
    }

    /* 先数一遍，客户端可以据此预分配；readdir 用 rewind 走两趟 */
    int count = 0;
    struct dirent *ent = NULL;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        char child[576];
        snprintf(child, sizeof(child), "%s/%s", full, ent->d_name);
        struct stat st;
        if (stat(child, &st) != 0) {
            continue;
        }
        count++;
    }
    if (net_reply(fd, "+OK %d\n", count) != 0) {
        closedir(d);
        return;
    }

    rewinddir(d);
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        char child[576];
        snprintf(child, sizeof(child), "%s/%s", full, ent->d_name);
        struct stat st;
        if (stat(child, &st) != 0) {
            continue;
        }
        if (net_reply(fd, "%c %u %s\n", S_ISDIR(st.st_mode) ? 'd' : 'f', (unsigned)st.st_size,
                      ent->d_name) != 0) {
            break;
        }
    }
    closedir(d);
}

static void net_do_get(int fd, char *args)
{
    char *path = strtok(args, " ");
    char *off_s = strtok(NULL, " ");
    char *len_s = strtok(NULL, " ");

    if (path == NULL || !net_path_ok(path)) {
        (void)net_reply(fd, "-ERR bad path\n");
        return;
    }

    char full[220];
    net_full_path(full, sizeof(full), path);

    struct stat st;
    if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) {
        (void)net_reply(fd, "-ERR not found\n");
        return;
    }

    uint64_t total = (uint64_t)st.st_size;
    uint64_t off = (off_s != NULL) ? strtoull(off_s, NULL, 10) : 0;
    uint64_t want = (total > off) ? (total - off) : 0;
    if (len_s != NULL) {
        uint64_t l = strtoull(len_s, NULL, 10);
        if (l < want) {
            want = l;
        }
    }

    FILE *fp = fopen(full, "rb");
    if (fp == NULL) {
        (void)net_reply(fd, "-ERR open failed\n");
        return;
    }
    if (off > 0 && fseek(fp, (long)off, SEEK_SET) != 0) {
        fclose(fp);
        (void)net_reply(fd, "-ERR seek failed\n");
        return;
    }

    uint8_t *buf = net_chunk_alloc();
    if (buf == NULL) {
        fclose(fp);
        (void)net_reply(fd, "-ERR no mem\n");
        return;
    }

    if (net_reply(fd, "+OK %u\n", (unsigned)want) != 0) {
        free(buf);
        fclose(fp);
        return;
    }

    int64_t t0 = esp_timer_get_time();
    uint64_t sent = 0;
    while (sent < want) {
        size_t req = (want - sent > XIAOZHI_NET_CHUNK) ? XIAOZHI_NET_CHUNK : (size_t)(want - sent);
        size_t n = fread(buf, 1, req, fp);
        if (n == 0) {
            break; /* 卡被拔走/读失败 */
        }
        if (net_send_all(fd, buf, n) != 0) {
            break; /* 客户端断开 */
        }
        sent += (uint64_t)n;
    }

    free(buf);
    fclose(fp);

    int64_t us = esp_timer_get_time() - t0;
    net_log_transfer((sent == want) ? "下载" : "下载(中断)", path, sent, us);
}

static void net_do_put(int fd, char *args)
{
    char *path = strtok(args, " ");
    char *len_s = strtok(NULL, " ");
    char *off_s = strtok(NULL, " ");

    if (path == NULL || len_s == NULL || !net_path_ok(path)) {
        (void)net_reply(fd, "-ERR bad args\n");
        return;
    }

    uint64_t len = strtoull(len_s, NULL, 10);
    uint64_t off = (off_s != NULL) ? strtoull(off_s, NULL, 10) : 0;
    if (len == 0) {
        (void)net_reply(fd, "-ERR zero length\n");
        return;
    }

    char full[220];
    net_full_path(full, sizeof(full), path);

    /* 自动建父目录（逐级）：xiaozhi/upload/xx.bin → /sdcard/xiaozhi/upload */
    char dir[220];
    snprintf(dir, sizeof(dir), "%s", full);
    char *slash = strrchr(dir, '/');
    if (slash != NULL && slash != dir) {
        *slash = '\0';
        (void)xiaozhi_sdcard_ensure_path(dir);
    }

    FILE *fp = (off > 0) ? fopen(full, "r+b") : fopen(full, "wb");
    if (fp == NULL) {
        (void)net_reply(fd, "-ERR open failed\n");
        return;
    }
    if (off > 0 && fseek(fp, (long)off, SEEK_SET) != 0) {
        fclose(fp);
        (void)net_reply(fd, "-ERR seek failed\n");
        return;
    }

    uint8_t *buf = net_chunk_alloc();
    if (buf == NULL) {
        fclose(fp);
        (void)net_reply(fd, "-ERR no mem\n");
        return;
    }

    /* 先回 +OK，客户端看到后才开始推数据 */
    if (net_reply(fd, "+OK %u\n", (unsigned)len) != 0) {
        free(buf);
        fclose(fp);
        return;
    }

    int64_t t0 = esp_timer_get_time();
    uint64_t done = 0;
    bool ok = true;
    while (done < len) {
        size_t req = (len - done > XIAOZHI_NET_CHUNK) ? XIAOZHI_NET_CHUNK : (size_t)(len - done);
        if (net_recv_exact(fd, buf, req) != 0) {
            ok = false;
            break;
        }
        if (fwrite(buf, 1, req, fp) != req) {
            ok = false;
            break;
        }
        done += (uint64_t)req;
    }
    free(buf);

    if (fflush(fp) != 0) {
        ok = false;
    }
    if (fclose(fp) != 0) {
        ok = false;
    }

    int64_t us = esp_timer_get_time() - t0;

    if (ok && done == len) {
        net_log_transfer("上传", path, done, us);
        (void)net_reply(fd, "+DONE %u\n", (unsigned)done);
    } else {
        ESP_LOGE(TAG, "PUT %s: aborted at %u/%u bytes", path, (unsigned)done, (unsigned)len);
        (void)net_reply(fd, "-ERR write aborted\n");
    }
}

static void net_do_del(int fd, char *args)
{
    if (args == NULL || !net_path_ok(args)) {
        (void)net_reply(fd, "-ERR bad path\n");
        return;
    }
    char full[220];
    net_full_path(full, sizeof(full), args);
    if (remove(full) != 0) {
        (void)net_reply(fd, "-ERR remove failed\n");
        return;
    }
    ESP_LOGI(TAG, "DEL %s", args);
    (void)net_reply(fd, "+OK\n");
}

/* 返回 false 表示要关闭连接 */
static bool net_dispatch(int fd, char *line)
{
    /* 命令与参数分开：strtok 会改写 line，参数整体交给各 handler 继续切分 */
    char *cmd = strtok(line, " ");
    if (cmd == NULL) {
        return true;
    }

    if (strcasecmp(cmd, "GET") == 0 || strcasecmp(cmd, "PUT") == 0) {
        /* GET/PUT 的参数含路径，不能先被 strtok 切碎：直接传整行剩余部分。
         * strtok 已把命令后的第一个空格改写成 '\0'，所以从其后一个字节开始，
         * 再跳过连续空格。 */
        char *args = cmd + strlen(cmd) + 1;
        while (*args == ' ') {
            args++;
        }
        if (strcasecmp(cmd, "GET") == 0) {
            net_do_get(fd, args);
        } else {
            net_do_put(fd, args);
        }
        return true;
    }

    char *args = strtok(NULL, "");

    if (strcasecmp(cmd, "PING") == 0) {
        return net_reply(fd, "+PONG %d\n", xiaozhi_sdcard_cache_ready() ? 1 : 0) == 0;
    }
    if (strcasecmp(cmd, "STAT") == 0) {
        unsigned free_mb = (unsigned)(xiaozhi_sdcard_free_bytes_cached() / (1024ULL * 1024ULL));
        unsigned total_mb = (unsigned)(xiaozhi_sdcard_total_bytes_cached() / (1024ULL * 1024ULL));
        return net_reply(fd, "+OK %u %u\n", free_mb, total_mb) == 0;
    }
    if (strcasecmp(cmd, "LS") == 0) {
        net_do_ls(fd, args);
        return true;
    }
    if (strcasecmp(cmd, "DEL") == 0) {
        net_do_del(fd, args);
        return true;
    }
    if (strcasecmp(cmd, "QUIT") == 0) {
        (void)net_reply(fd, "+BYE\n");
        return false;
    }

    (void)net_reply(fd, "-ERR unknown cmd\n");
    return true;
}

static void net_serve(int fd)
{
    char line[256];
    for (;;) {
        int n = net_read_line(fd, line, sizeof(line));
        if (n <= 0) {
            break;
        }
        if (n == 0) {
            continue;
        }
        if (!net_dispatch(fd, line)) {
            break;
        }
    }
}

/* -------------------------------------------------------------------------- */
/* 任务 / 初始化                                                               */
/* -------------------------------------------------------------------------- */

static void net_task(void *arg)
{
    (void)arg;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(XIAOZHI_NET_PORT);

    s_listen_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (s_listen_fd < 0) {
        ESP_LOGE(TAG, "socket() failed (errno=%d)", errno);
        vTaskDelete(NULL);
        return;
    }

    int opt = 1;
    (void)setsockopt(s_listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    if (bind(s_listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "bind(%d) failed (errno=%d)", XIAOZHI_NET_PORT, errno);
        close(s_listen_fd);
        s_listen_fd = -1;
        vTaskDelete(NULL);
        return;
    }
    if (listen(s_listen_fd, 2) != 0) {
        ESP_LOGE(TAG, "listen() failed (errno=%d)", errno);
        close(s_listen_fd);
        s_listen_fd = -1;
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "tcp channel listening on port %d", XIAOZHI_NET_PORT);

    for (;;) {
        struct sockaddr_in peer;
        socklen_t plen = sizeof(peer);
        int fd = accept(s_listen_fd, (struct sockaddr *)&peer, &plen);
        if (fd < 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        s_client_active = true;
        ESP_LOGI(TAG, "client %s:%u connected", inet_ntoa(peer.sin_addr), (unsigned)ntohs(peer.sin_port));

        net_sock_tune(fd);
        net_serve(fd);

        close(fd);
        s_client_active = false;
        ESP_LOGI(TAG, "client closed");
    }
}

esp_err_t xiaozhi_net_init(void)
{
    if (s_task != NULL) {
        return ESP_OK;
    }
    /* 栈放 PSRAM（xiaozhi_task_create 失败自动回落内部 RAM） */
    if (xiaozhi_task_create(net_task, "xiaozhi_net", XIAOZHI_STACK_6K, NULL, XIAOZHI_PRIO_LOW,
                            &s_task, XIAOZHI_NET_CORE) != pdPASS) {
        s_task = NULL;
        ESP_LOGE(TAG, "create net task failed, tcp channel disabled");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

bool xiaozhi_net_client_active(void)
{
    return s_client_active;
}

#else /* XIAOZHI_NET_ENABLE == 0：空实现 */

esp_err_t xiaozhi_net_init(void)
{
    return ESP_OK;
}

bool xiaozhi_net_client_active(void)
{
    return false;
}

#endif /* XIAOZHI_NET_ENABLE */
