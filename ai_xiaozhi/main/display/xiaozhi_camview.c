#include "xiaozhi_camview.h"

#include "xiaozhi_common.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "jpeg_decoder.h"

#include "xiaozhi_appmode.h"
#include "xiaozhi_camera.h"
#include "xiaozhi_camstamp.h"
#include "xiaozhi_lvgl.h"

#define TAG "camview"

#if XIAOZHI_CAMVIEW_ENABLE && XIAOZHI_CAM_ENABLE

/* 预览任务：core0 / 优先级 3（低于语音链路的 5，避免抢占 AFE/opus）
 * 栈与优先级统一见 xiaozhi_common.h 的 xiaozhi_task_stack_t / xiaozhi_task_prio_t */
#define CAMVIEW_TASK_CORE    0
#define CAMVIEW_TASK_NAME    "cam_preview"

/* 关闭画面时等待预览任务退出的上限（grab 最长阻塞一帧，约 40ms） */
#define CAMVIEW_STOP_WAIT_MS 2000

/* 视图是否已打开。LVGL 图像对象由 xiaozhi_lvgl 的视频视图统一管理，
 * 本模块不再持有 lv_obj_t / lv_image_dsc_t，也不直接调用任何 lv_* 接口。 */
static bool s_opened = false;

static uint16_t *s_pix = NULL;    /* 送显示的视频帧缓冲（PSRAM，交由 xiaozhi_lvgl 借用） */
static size_t s_pix_bytes = 0;
static uint16_t *s_dec = NULL;    /* JPEG 解码后的 RGB565 缓冲（PSRAM） */
static size_t s_dec_bytes = 0;

static int s_w = XIAOZHI_CAMVIEW_W; /* 当前画面尺寸（叠加 80x100 / 全屏 320x240） */
static int s_h = XIAOZHI_CAMVIEW_H;
static bool s_fullscreen = false;

static bool s_running = false;
static volatile bool s_visible = false;
static TaskHandle_t s_task = NULL;
static SemaphoreHandle_t s_task_done = NULL;

/* 最近一个统计窗口的实测采集帧率（×10，定点避免浮点格式化），供 /api/status 使用 */
static volatile uint32_t s_grab_fps_x10 = 0;

/* ---------------- 显示解码任务（2026-11-30 采集/显示解耦） ----------------
 * 实测：软件解码一帧 QVGA JPEG + 缩放 + 刷屏约 100~120ms。如果留在采集循环里，
 * 采集（也就是录像 tap、网页推流）会被一起压到 8fps 左右 —— 这就是监控模式
 * 录像只有 3~5fps 的根因。现在采集只把 JPEG 拷一份给本任务（~20KB memcpy），
 * 解码/缩放/刷屏全部在另一个核上做，显示慢了只影响画面，不影响录像与推流。 */
#define CAMVIEW_DISP_TASK_NAME "cam_disp"
#define CAMVIEW_DISP_TASK_CORE 1
#define CAMVIEW_DISP_BUF_MAX   (64 * 1024) /* QVGA JPEG 单帧上限（与录像池一致） */

static TaskHandle_t s_disp_task = NULL;
static SemaphoreHandle_t s_disp_lock = NULL; /* 保护 s_disp_buf（解码期间采集不得覆盖） */
static SemaphoreHandle_t s_disp_sem = NULL;  /* 有帧待显示 */
static SemaphoreHandle_t s_disp_done = NULL; /* 显示任务退出信号 */
static volatile bool s_disp_running = false;
static uint8_t *s_disp_buf = NULL;
static size_t s_disp_len = 0;
static int s_disp_w = 0;
static int s_disp_h = 0;

/* 帧订阅（M5 录像 / M6 网页流）：默认全空，零开销 */
static portMUX_TYPE s_tap_mux = portMUX_INITIALIZER_UNLOCKED;
static xiaozhi_camview_frame_cb_t s_tap_cb[XIAOZHI_CAMVIEW_TAP_SLOTS];
static void *s_tap_ctx[XIAOZHI_CAMVIEW_TAP_SLOTS];

static int s_xmap[XIAOZHI_CAMVIEW_MAX_W];
static int s_xmap_src_w = -1;
static int s_xmap_dst_w = -1;

/* -------------------------------------------------------------------------- */
/* 缓冲管理                                                                     */
/* -------------------------------------------------------------------------- */

static void *camview_calloc_psram(size_t bytes)
{
    void *p = heap_caps_calloc(1, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == NULL) {
        p = heap_caps_calloc(1, bytes, MALLOC_CAP_8BIT);
    }
    return p;
}

static void camview_free_pix(void)
{
    if (s_pix != NULL) {
        heap_caps_free(s_pix);
        s_pix = NULL;
    }
    s_pix_bytes = 0;
    s_xmap_src_w = -1;
    s_xmap_dst_w = -1;
}

static void camview_free_dec(void)
{
    if (s_dec != NULL) {
        heap_caps_free(s_dec);
        s_dec = NULL;
    }
    s_dec_bytes = 0;
}

static esp_err_t camview_ensure_pix_buf(int w, int h)
{
    size_t bytes = (size_t)w * (size_t)h * sizeof(uint16_t);
    if (s_pix != NULL && s_pix_bytes >= bytes) {
        return ESP_OK;
    }
    camview_free_pix();
    s_pix = camview_calloc_psram(bytes);
    if (s_pix == NULL) {
        ESP_LOGE(TAG, "alloc image buffer %u bytes failed", (unsigned)bytes);
        return ESP_ERR_NO_MEM;
    }
    s_pix_bytes = bytes;
    ESP_LOGI(TAG, "image buffer: %u bytes", (unsigned)bytes);
    return ESP_OK;
}

static esp_err_t camview_ensure_dec_buf(size_t bytes)
{
    if (s_dec != NULL && s_dec_bytes >= bytes) {
        return ESP_OK;
    }
    camview_free_dec();
    s_dec = camview_calloc_psram(bytes);
    if (s_dec == NULL) {
        ESP_LOGE(TAG, "alloc decode buffer %u bytes failed", (unsigned)bytes);
        return ESP_ERR_NO_MEM;
    }
    s_dec_bytes = bytes;
    ESP_LOGI(TAG, "decode buffer: %u bytes", (unsigned)bytes);
    return ESP_OK;
}

/* -------------------------------------------------------------------------- */
/* 缩放：最近邻（源 -> dst_w x dst_h），dst 由调用者按 dst_w*dst_h 分配          */
/* -------------------------------------------------------------------------- */

static void camview_scale(uint16_t *dst, const uint16_t *src, int src_w, int src_h, int dst_w, int dst_h,
                          bool swap_bytes)
{
    if (src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0 || dst_w > XIAOZHI_CAMVIEW_MAX_W) {
        return;
    }

    /* 1:1 且无需换字节：直接整帧拷贝（全屏 QVGA 常用路径，省一次逐点查表） */
    if (!swap_bytes && src_w == dst_w && src_h == dst_h) {
        memcpy(dst, src, (size_t)dst_w * (size_t)dst_h * sizeof(uint16_t));
        return;
    }

    if (src_w != s_xmap_src_w || dst_w != s_xmap_dst_w) {
        for (int x = 0; x < dst_w; x++) {
            int sx = (int)(((int64_t)x * src_w) / dst_w);
            if (sx >= src_w) {
                sx = src_w - 1;
            }
            s_xmap[x] = sx;
        }
        s_xmap_src_w = src_w;
        s_xmap_dst_w = dst_w;
    }

    for (int y = 0; y < dst_h; y++) {
        int sy = (int)(((int64_t)y * src_h) / dst_h);
        if (sy >= src_h) {
            sy = src_h - 1;
        }
        const uint16_t *row = src + (size_t)sy * (size_t)src_w;
        uint16_t *out = dst + (size_t)y * dst_w;
        if (swap_bytes) {
            for (int x = 0; x < dst_w; x++) {
                uint16_t v = row[s_xmap[x]];
                out[x] = (uint16_t)((v >> 8) | (v << 8));
            }
        } else {
            for (int x = 0; x < dst_w; x++) {
                out[x] = row[s_xmap[x]];
            }
        }
    }
}

/* -------------------------------------------------------------------------- */
/* 帧订阅分发（在预览任务上下文同步执行，订阅者必须快速返回）                     */
/* -------------------------------------------------------------------------- */

static bool camview_has_tap(void)
{
    bool any = false;
    taskENTER_CRITICAL(&s_tap_mux);
    for (int i = 0; i < XIAOZHI_CAMVIEW_TAP_SLOTS; i++) {
        if (s_tap_cb[i] != NULL) {
            any = true;
            break;
        }
    }
    taskEXIT_CRITICAL(&s_tap_mux);
    return any;
}

static void camview_dispatch_taps(const uint8_t *jpeg, size_t len, int w, int h)
{
    xiaozhi_camview_frame_cb_t cbs[XIAOZHI_CAMVIEW_TAP_SLOTS];
    void *ctxs[XIAOZHI_CAMVIEW_TAP_SLOTS];

    taskENTER_CRITICAL(&s_tap_mux);
    memcpy(cbs, s_tap_cb, sizeof(cbs));
    memcpy(ctxs, s_tap_ctx, sizeof(ctxs));
    taskEXIT_CRITICAL(&s_tap_mux);

    for (int i = 0; i < XIAOZHI_CAMVIEW_TAP_SLOTS; i++) {
        if (cbs[i] != NULL) {
            cbs[i](jpeg, len, w, h, ctxs[i]);
        }
    }
}

/* -------------------------------------------------------------------------- */
/* 预览任务                                                                     */
/* -------------------------------------------------------------------------- */

/* 一帧的绘制参数（交给 xiaozhi_lvgl 的视频视图在端口锁内回调） */
typedef struct {
    const uint16_t *src;
    int src_w;
    int src_h;
    int dst_w;
    int dst_h;
    bool swap_bytes;
} camview_paint_arg_t;

/* 由 xiaozhi_lvgl_video_update() 在持有 LVGL 端口锁的上下文里调用：
 * 只做像素写入，禁止在此加锁/阻塞/调用 LVGL 接口。 */
static void camview_paint(void *ctx)
{
    camview_paint_arg_t *a = (camview_paint_arg_t *)ctx;
    if (s_pix == NULL || a == NULL) {
        return;
    }
    camview_scale(s_pix, a->src, a->src_w, a->src_h, a->dst_w, a->dst_h, a->swap_bytes);
    /* 北京时间水印：直接画进像素缓冲，跟随帧刷新，不额外触发 LVGL 重绘 */
    xiaozhi_camstamp_draw(s_pix, a->dst_w, a->dst_h);
}

static void camview_task(void *arg)
{
    (void)arg;
    /* 几何参数在任务启动时固定下来，关闭过程中即使全局状态复位也不会错写缓冲 */
    const int dst_w = s_w;
    const int dst_h = s_h;
    const int fps = (s_fullscreen && XIAOZHI_CAMVIEW_FULL_FPS > 0) ? XIAOZHI_CAMVIEW_FULL_FPS
                     : (XIAOZHI_CAMVIEW_FPS > 0 ? XIAOZHI_CAMVIEW_FPS : 1);
    /* 2026-11-30 采集/显示解耦：
     * 原实现是"每抓一帧 → 解码 → 缩放 → 刷屏 → 固定 sleep 1/fps"，
     * 解码+刷屏本身要 100~200ms，于是整条链路（含录像/推流的 tap）都被拖到 3~5fps。
     * 现在采集按传感器节奏全速跑（tap 每帧都能拿到），显示只在距上次绘制超过
     * paint_gap_us 时才解码刷新；解不开/拿不到 LVGL 锁就跳过这一帧画面。 */
    const int64_t paint_gap_us = (fps > 0) ? (1000000 / fps) : 0;
    int64_t last_paint_us = 0;
    /* 采集限速：传感器真实输出 ~50fps，业务只要 24fps，按 XIAOZHI_CAM_FPS(30) 取帧。
     * 超出的帧不进应用，由 cam_hal 在 fb 队列里直接丢弃（不占 CPU/PSRAM 拷贝）。 */
    const int64_t grab_gap_us = (XIAOZHI_CAM_FPS > 0) ? (1000000 / XIAOZHI_CAM_FPS) : 0;
    int64_t next_grab_us = 0;
    uint32_t fail_count = 0;

    /* 每 5 s 打一行统计：区分"帧没来(grab)"、"帧来了但解不开(dec)"、"解开了但没画(show)"，
     * 出黑屏时看这一行就能定位卡在哪一环，不必再靠猜。
     * 采集帧率同时发布到 /api/status 的 cam_fps，方便上位机/网页直接读（不依赖日志级别）。 */
    int64_t stat_us = esp_timer_get_time();
    uint32_t stat_frames = 0, stat_grab = 0, stat_show = 0, stat_dec = 0;

    ESP_LOGI(TAG, "preview task start: %dx%d @ %d fps%s", dst_w, dst_h, fps, s_fullscreen ? " (fullscreen)" : "");

    while (s_running) {
        /* 到点才取帧：没到就等一小段，把采集速率压在 XIAOZHI_CAM_FPS */
        if (grab_gap_us > 0) {
            int64_t now_us = esp_timer_get_time();
            if (next_grab_us == 0) {
                next_grab_us = now_us;
            }
            if (now_us < next_grab_us) {
                int64_t wait_ms = (next_grab_us - now_us + 999) / 1000;
                vTaskDelay(pdMS_TO_TICKS(wait_ms > 0 ? wait_ms : 1));
                continue;
            }
            next_grab_us += grab_gap_us;
            if (next_grab_us <= now_us) {
                next_grab_us = now_us + grab_gap_us;
            }
        }

        camera_fb_t *fb = xiaozhi_camera_grab();
        if (fb == NULL) {
            fail_count++;
            stat_grab++;
            if (fail_count == 1 || (fail_count % 20) == 0) {
                ESP_LOGW(TAG, "grab failed (%u times)", (unsigned)fail_count);
            }
            /* 短等待，保证 close() 能尽快拿到任务退出信号 */
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        fail_count = 0;
        stat_frames++;

        /* M5/M6：把同一帧 JPEG 分发给订阅者（录像/网页流），不额外 grab 摄像头。
         * 没有订阅者时 camview_has_tap() 只是一次加锁查表，开销可忽略。 */
        if (fb->format == PIXFORMAT_JPEG && camview_has_tap()) {
            camview_dispatch_taps(fb->buf, fb->len, fb->width, fb->height);
        }

        /* 到绘制时刻了吗：到点就把这一帧 JPEG 拷给显示任务（约 20KB memcpy），
         * 解码/缩放/刷屏全在 cam_disp 任务里做，采集任务绝不等它。
         * 上一帧还没被取走（信号量仍为 1）就跳过，避免堆积延迟。 */
        int64_t now_us = esp_timer_get_time();
        const bool paint_due = (paint_gap_us <= 0) || (now_us - last_paint_us >= paint_gap_us);
        if (paint_due && s_visible && s_opened && fb->format == PIXFORMAT_JPEG &&
            s_disp_sem != NULL && s_disp_buf != NULL && s_disp_lock != NULL &&
            fb->len <= CAMVIEW_DISP_BUF_MAX && uxSemaphoreGetCount(s_disp_sem) == 0 &&
            xSemaphoreTake(s_disp_lock, 0) == pdTRUE) {
            /* 必须在锁内拷贝：显示任务正在解码时不能覆盖它的输入 */
            memcpy(s_disp_buf, fb->buf, fb->len);
            s_disp_len = fb->len;
            s_disp_w = fb->width;
            s_disp_h = fb->height;
            last_paint_us = now_us;
            xSemaphoreGive(s_disp_sem);
            xSemaphoreGive(s_disp_lock);
        }

        /* RGB565 直出（非监控模式的旧行为）：缩放本身就是 memcpy，留在采集任务即可 */
        if (paint_due && s_visible && s_opened && s_pix != NULL && fb->format != PIXFORMAT_JPEG) {
            camview_paint_arg_t paint = {
                .src = (const uint16_t *)fb->buf,
                .src_w = fb->width,
                .src_h = fb->height,
                .dst_w = dst_w,
                .dst_h = dst_h,
                .swap_bytes = XIAOZHI_CAMVIEW_SWAP_SRC_BYTES,
            };
            if (xiaozhi_lvgl_video_update(camview_paint, &paint, 0) == ESP_OK) {
                stat_show++;
            }
        }

        xiaozhi_camera_return(fb);

        /* 5 s 一次统计：show 为 0 且 grab 一直涨 = 摄像头没出帧（cam_hal 层面）；
         * grab 正常但 dec 在涨 = 解码失败；两者都正常但画面仍黑 = LVGL 侧问题。
         * grab 计数 = 实际采集帧率（录像/推流 tap 的上限）。 */
        int64_t stat_elapsed = esp_timer_get_time() - stat_us;
        if (stat_elapsed >= 5000000) {
            s_grab_fps_x10 = (uint32_t)((uint64_t)stat_frames * 10000000ULL / (uint64_t)stat_elapsed);
            ESP_LOGI(TAG, "stat: grab=%u show=%u grab_fail=%u dec_fail=%u", (unsigned)stat_frames,
                     (unsigned)stat_show, (unsigned)stat_grab, (unsigned)stat_dec);
            stat_us = esp_timer_get_time();
            stat_frames = 0;
            stat_show = 0;
            stat_grab = 0;
            stat_dec = 0;
        }

        /* 不再固定 sleep 到 1/fps：grab 通常能立刻拿到已缓存的帧（fb_count=3），
         * 只 yield 会把这个任务变成忙等，CPU0 的 IDLE 被饿死 → task_wdt 报
         * "IDLE0 ... CPU 0: cam_preview"。这里让出 1 个 tick（1ms）：
         * 对 25~30fps 的采集没有任何影响，但 idle 能拿到时间片。 */
        vTaskDelay(pdMS_TO_TICKS(1));
    }

    ESP_LOGI(TAG, "preview task stop");
    s_task = NULL;
    if (s_task_done != NULL) {
        xSemaphoreGive(s_task_done);
    }
    vTaskDelete(NULL);
}

/* 显示任务：等采集任务递来的 JPEG → 解码 → 缩放/水印 → 交给 LVGL 标脏重绘。
 * 单独成一个任务的原因：一帧 QVGA JPEG 软件解码要 100ms 量级，
 * 放在采集循环里会把录像/推流一起拖到 8fps（2026-11-30 实测）。 */
static void camview_disp_task(void *arg)
{
    (void)arg;
    const int dst_w = s_w;
    const int dst_h = s_h;

    while (s_disp_running) {
        if (xSemaphoreTake(s_disp_sem, pdMS_TO_TICKS(200)) != pdTRUE) {
            continue;
        }
        if (!s_disp_running) {
            break;
        }
        /* 解码期间持有 s_disp_lock：采集任务只在锁空闲时才覆盖输入缓冲，
         * 否则会把正在解码的 JPEG 改掉（实测表现为 esp_jpeg_decode 报错 2/6）。 */
        if (xSemaphoreTake(s_disp_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
            continue;
        }
        if (s_visible && s_opened && s_pix != NULL && s_disp_len != 0) {
            size_t need = (size_t)s_disp_w * (size_t)s_disp_h * sizeof(uint16_t);
            if (camview_ensure_dec_buf(need) == ESP_OK) {
                esp_jpeg_image_cfg_t cfg = {
                    .indata = s_disp_buf,
                    .indata_size = s_disp_len,
                    .outbuf = (uint8_t *)s_dec,
                    .outbuf_size = s_dec_bytes,
                    .out_format = JPEG_IMAGE_FORMAT_RGB565,
                    .out_scale = (XIAOZHI_CAMVIEW_JPEG_SCALE_DIV >= 8) ? JPEG_IMAGE_SCALE_1_8
                                 : (XIAOZHI_CAMVIEW_JPEG_SCALE_DIV >= 4) ? JPEG_IMAGE_SCALE_1_4
                                 : (XIAOZHI_CAMVIEW_JPEG_SCALE_DIV >= 2) ? JPEG_IMAGE_SCALE_1_2
                                                                        : JPEG_IMAGE_SCALE_0,
                    /* 必须给小端：LVGL 按本机字节序解释图像数据，大端由
                     * esp_lvgl_port 的 swap_bytes 在 flush 时统一转换 */
                    .flags = {.swap_color_bytes = XIAOZHI_CAMVIEW_JPEG_SWAP_BYTES},
                };
                esp_jpeg_image_output_t out = {0};
                if (esp_jpeg_decode(&cfg, &out) == ESP_OK) {
                    camview_paint_arg_t paint = {
                        .src = s_dec,
                        .src_w = out.width,
                        .src_h = out.height,
                        .dst_w = dst_w,
                        .dst_h = dst_h,
                        .swap_bytes = false,
                    };
                    /* 拿不到 LVGL 锁就直接放弃这一帧画面，绝不阻塞 */
                    (void)xiaozhi_lvgl_video_update(camview_paint, &paint, 0);
                } else {
                    ESP_LOGW(TAG, "disp: jpeg decode failed");
                }
            }
        }
        xSemaphoreGive(s_disp_lock);
    }

    ESP_LOGI(TAG, "disp task stop");
    s_disp_task = NULL;
    if (s_disp_done != NULL) {
        xSemaphoreGive(s_disp_done);
    }
    vTaskDelete(NULL);
}

/* 启动显示任务（幂等）：分配帧副本缓冲 + 信号量 + 建任务 */
static esp_err_t camview_disp_start(void)
{
    if (s_disp_sem == NULL) {
        s_disp_sem = xSemaphoreCreateBinary();
    }
    if (s_disp_lock == NULL) {
        s_disp_lock = xSemaphoreCreateMutex();
    }
    if (s_disp_done == NULL) {
        s_disp_done = xSemaphoreCreateBinary();
    }
    if (s_disp_buf == NULL) {
        s_disp_buf = (uint8_t *)heap_caps_malloc(CAMVIEW_DISP_BUF_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_disp_buf == NULL) {
            s_disp_buf = (uint8_t *)heap_caps_malloc(CAMVIEW_DISP_BUF_MAX, MALLOC_CAP_8BIT);
        }
    }
    if (s_disp_sem == NULL || s_disp_done == NULL || s_disp_lock == NULL || s_disp_buf == NULL) {
        ESP_LOGE(TAG, "disp: alloc failed");
        return ESP_ERR_NO_MEM;
    }
    if (s_disp_task != NULL) {
        return ESP_OK;
    }
    /* 清掉可能残留的信号 */
    while (xSemaphoreTake(s_disp_sem, 0) == pdTRUE) {
    }
    (void)xSemaphoreTake(s_disp_done, 0);
    s_disp_running = true;
    if (xiaozhi_task_create(camview_disp_task, CAMVIEW_DISP_TASK_NAME, XIAOZHI_STACK_8K, NULL,
                            XIAOZHI_PRIO_LOW, NULL, CAMVIEW_DISP_TASK_CORE) != pdPASS) {
        ESP_LOGE(TAG, "disp: create task failed");
        s_disp_running = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

/* 停显示任务（close 时调用；最多等 2 s） */
static void camview_disp_stop(void)
{
    if (s_disp_task == NULL) {
        s_disp_running = false;
        return;
    }
    s_disp_running = false;
    xSemaphoreGive(s_disp_sem); /* 唤醒可能在等帧的任务 */
    if (s_disp_done != NULL && xSemaphoreTake(s_disp_done, pdMS_TO_TICKS(CAMVIEW_STOP_WAIT_MS)) != pdTRUE) {
        ESP_LOGW(TAG, "disp: stop timeout");
    }
}

/* -------------------------------------------------------------------------- */
/* 模式钩子：只有监控模式持有摄像头，退出即释放                                  */
/* -------------------------------------------------------------------------- */

#if XIAOZHI_CAMVIEW_MODE_BIND

static void camview_mode_monitor_enter(xiaozhi_mode_t mode, xiaozhi_mode_src_t src, void *ctx)
{
    (void)mode;
    (void)ctx;
    ESP_LOGI(TAG, "monitor enter (src=%d): start camera + fullscreen view", (int)src);

    if (!xiaozhi_camera_ready()) {
        esp_err_t err = xiaozhi_camera_init(XIAOZHI_CAM_FMT_JPEG);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "camera init failed: %s", esp_err_to_name(err));
            return;
        }
    }

    esp_err_t err = xiaozhi_camview_open(true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "open fullscreen view failed: %s, camera will be released", esp_err_to_name(err));
        (void)xiaozhi_camview_close();
#if !XIAOZHI_CAM_KEEP_INIT
        (void)xiaozhi_camera_deinit();
#endif
    }
}

static void camview_mode_monitor_exit(xiaozhi_mode_t mode, void *ctx)
{
    (void)mode;
    (void)ctx;
    ESP_LOGI(TAG, "monitor exit: close view");
    (void)xiaozhi_camview_close();
#if !XIAOZHI_CAM_KEEP_INIT
    if (xiaozhi_camera_ready()) {
        (void)xiaozhi_camera_deinit();
    }
#else
    /* 本板 OV2640 无 PWDN/RESET 控制，deinit 后二次 init 会 SCCB 超时，
     * 因此保持摄像头初始化，只关闭预览视图（详见 xiaozhi_camera.h 的宏说明）。 */
    ESP_LOGI(TAG, "monitor exit: keep camera initialized (XIAOZHI_CAM_KEEP_INIT=1)");
#endif
}

#endif /* XIAOZHI_CAMVIEW_MODE_BIND */

/* -------------------------------------------------------------------------- */
/* 对外 API                                                                     */
/* -------------------------------------------------------------------------- */

esp_err_t xiaozhi_camview_init(void)
{
    if (s_task_done == NULL) {
        s_task_done = xSemaphoreCreateBinary();
        if (s_task_done == NULL) {
            ESP_LOGE(TAG, "create task-done semaphore failed");
            return ESP_ERR_NO_MEM;
        }
    }

#if XIAOZHI_CAMVIEW_MODE_BIND
    /* 默认路径：什么也不创建，只在监控模式进入时才启动摄像头与全屏预览 */
    xiaozhi_mode_ops_t ops = {
        .on_enter = camview_mode_monitor_enter,
        .on_exit = camview_mode_monitor_exit,
        .on_trigger = NULL,
        .ctx = NULL,
    };
    esp_err_t err = xiaozhi_appmode_register(XIAOZHI_MODE_MONITOR, &ops);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "register monitor hooks failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "mode-bound: camera runs only in MONITOR mode (fullscreen %dx%d @ %d fps)",
             XIAOZHI_CAMVIEW_FULL_W, XIAOZHI_CAMVIEW_FULL_H, XIAOZHI_CAMVIEW_FULL_FPS);
    return ESP_OK;
#else
    /* 旧行为：上电即右上角常驻叠加预览（需要摄像头已初始化） */
    return xiaozhi_camview_open(false);
#endif
}

esp_err_t xiaozhi_camview_open(bool fullscreen)
{
    if (!xiaozhi_camera_ready()) {
        ESP_LOGW(TAG, "open skipped: camera not ready");
        return ESP_ERR_INVALID_STATE;
    }

    const int w = fullscreen ? XIAOZHI_CAMVIEW_FULL_W : XIAOZHI_CAMVIEW_W;
    const int h = fullscreen ? XIAOZHI_CAMVIEW_FULL_H : XIAOZHI_CAMVIEW_H;

    if (s_opened) {
        if (w == s_w && h == s_h) {
            xiaozhi_camview_set_visible(true);
            s_running = true;
            /* 视图对象还在、但预览任务已经不存在（上次 close 等任务超时提前返回，
             * 或任务异常退出）时，必须补建任务；否则 is_open() 仍为 true、/stream 也能挂上，
             * 却永远没有帧（实机表现：已连上但一直黑屏 + cam_hal 报 EV-VSYNC-OVF）。 */
            if (s_task == NULL) {
                if (xiaozhi_task_create(camview_task, CAMVIEW_TASK_NAME, XIAOZHI_STACK_8K, NULL, XIAOZHI_PRIO_NORMAL,
                                        NULL, CAMVIEW_TASK_CORE) != pdPASS) {
                    ESP_LOGE(TAG, "reopen: recreate preview task failed");
                    s_running = false;
                    return ESP_ERR_NO_MEM;
                }
                ESP_LOGW(TAG, "reopen: preview task was missing, recreated");
            }
            if (s_disp_task == NULL) {
                (void)camview_disp_start();
            }
            return ESP_OK;
        }
        /* 尺寸/形态变化：整体重建，避免图像对象继续引用旧缓冲 */
        esp_err_t err = xiaozhi_camview_close();
        if (err != ESP_OK) {
            return err;
        }
    }

    esp_err_t err = camview_ensure_pix_buf(w, h);
    if (err != ESP_OK) {
        return err;
    }

    /* 建视图：LVGL 对象/样式/置顶/字节序都在 xiaozhi_lvgl 内部完成 */
    xiaozhi_lvgl_video_cfg_t cfg = {
        .rgb565 = s_pix,
        .w = w,
        .h = h,
        .fullscreen = fullscreen,
        .offset_x = XIAOZHI_CAMVIEW_OFFSET_X,
        .offset_y = XIAOZHI_CAMVIEW_OFFSET_Y,
    };
    err = xiaozhi_lvgl_video_open(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "video view open failed: %s", esp_err_to_name(err));
        camview_free_pix();
        return err;
    }
    s_opened = true;

    s_w = w;
    s_h = h;
    s_fullscreen = fullscreen;
    s_xmap_src_w = -1;
    s_xmap_dst_w = -1;
    s_visible = true;
    s_running = true;

    if (s_task == NULL) {
        if (xiaozhi_task_create(camview_task, CAMVIEW_TASK_NAME, XIAOZHI_STACK_8K, NULL, XIAOZHI_PRIO_NORMAL, NULL,
                                CAMVIEW_TASK_CORE) != pdPASS) {
            ESP_LOGE(TAG, "create preview task failed");
            s_running = false;
            s_visible = false;
            (void)xiaozhi_camview_close();
            return ESP_ERR_NO_MEM;
        }
    }
    /* 显示解码任务：必须在 s_w/s_h 赋值之后建（任务启动时快照目标尺寸） */
    esp_err_t derr = camview_disp_start();
    if (derr != ESP_OK) {
        ESP_LOGW(TAG, "display task unavailable: %s", esp_err_to_name(derr));
    }

    ESP_LOGI(TAG, "view open: %dx%d (%s), psram free: %u KB", w, h, fullscreen ? "fullscreen" : "overlay",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    return ESP_OK;
}

esp_err_t xiaozhi_camview_close(void)
{
    if (!s_opened && s_task == NULL) {
        s_visible = false;
        s_running = false;
        return ESP_OK;
    }

    s_visible = false;
    s_running = false;

    /* 0. 先停显示解码任务：它正在解码/写 s_pix，不能和后面的缓冲释放抢 */
    camview_disp_stop();

    /* 1. 先等预览任务退出（它可能正持有一帧或正在写像素缓冲），再动视图与缓冲 */
    if (s_task != NULL && s_task_done != NULL) {
        if (xSemaphoreTake(s_task_done, pdMS_TO_TICKS(CAMVIEW_STOP_WAIT_MS)) != pdTRUE) {
            ESP_LOGE(TAG, "close: wait preview task timeout, keep view/buffers");
            return ESP_ERR_TIMEOUT;
        }
    }

    /* 2. 销毁视图对象（此后 s_pix 不再被 LVGL 引用）。
     * 删对象/取锁都由 xiaozhi_lvgl 负责；取锁超时同样保留缓冲，等下次 open 自愈。 */
    if (s_opened) {
        esp_err_t verr = xiaozhi_lvgl_video_close();
        if (verr != ESP_OK) {
            ESP_LOGE(TAG, "close: video view close failed (%s), keep buffers", esp_err_to_name(verr));
            return verr;
        }
        s_opened = false;
    }

    /* 3. 归还 PSRAM */
    camview_free_pix();
    camview_free_dec();

    s_w = XIAOZHI_CAMVIEW_W;
    s_h = XIAOZHI_CAMVIEW_H;
    s_fullscreen = false;

    ESP_LOGI(TAG, "view closed, psram free: %u KB", (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    return ESP_OK;
}

bool xiaozhi_camview_is_open(void)
{
    return s_opened;
}

void xiaozhi_camview_set_visible(bool visible)
{
    s_visible = visible;
    /* 显示/隐藏（含置顶与重绘）由视频视图统一处理；视图未打开时只记状态 */
    if (s_opened) {
        xiaozhi_lvgl_video_set_visible(visible);
    }
}

bool xiaozhi_camview_is_visible(void)
{
    return s_visible;
}

void xiaozhi_camview_stop(void)
{
    (void)xiaozhi_camview_close();
}

uint32_t xiaozhi_camview_grab_fps_x10(void)
{
    return s_grab_fps_x10;
}

esp_err_t xiaozhi_camview_set_frame_tap(int slot, xiaozhi_camview_frame_cb_t cb, void *ctx)
{
    if (slot < 0 || slot >= XIAOZHI_CAMVIEW_TAP_SLOTS) {
        return ESP_ERR_INVALID_ARG;
    }
    taskENTER_CRITICAL(&s_tap_mux);
    s_tap_cb[slot] = cb;
    s_tap_ctx[slot] = ctx;
    taskEXIT_CRITICAL(&s_tap_mux);
    ESP_LOGI(TAG, "frame tap %d %s", slot, (cb != NULL) ? "attached" : "detached");
    return ESP_OK;
}

#else /* XIAOZHI_CAMVIEW_ENABLE == 0（或摄像头关闭）：空实现 */

esp_err_t xiaozhi_camview_init(void)
{
    return ESP_OK;
}
esp_err_t xiaozhi_camview_open(bool fullscreen)
{
    (void)fullscreen;
    return ESP_ERR_NOT_SUPPORTED;
}
esp_err_t xiaozhi_camview_close(void)
{
    return ESP_OK;
}
bool xiaozhi_camview_is_open(void)
{
    return false;
}
void xiaozhi_camview_set_visible(bool visible)
{
    (void)visible;
}
bool xiaozhi_camview_is_visible(void)
{
    return false;
}
void xiaozhi_camview_stop(void)
{
}
esp_err_t xiaozhi_camview_set_frame_tap(int slot, xiaozhi_camview_frame_cb_t cb, void *ctx)
{
    (void)slot;
    (void)cb;
    (void)ctx;
    return ESP_ERR_NOT_SUPPORTED;
}
uint32_t xiaozhi_camview_grab_fps_x10(void)
{
    return 0;
}

#endif
