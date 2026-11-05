#include "xiaozhi_camview.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "esp_lvgl_port.h"
#include "jpeg_decoder.h"
#include "xiaozhi_camera.h"

#define TAG "camview"

#if XIAOZHI_CAMVIEW_ENABLE && XIAOZHI_CAM_ENABLE

#define CAMVIEW_W      XIAOZHI_CAMVIEW_W
#define CAMVIEW_H      XIAOZHI_CAMVIEW_H
#define CAMVIEW_PIXELS (CAMVIEW_W * CAMVIEW_H)
#define CAMVIEW_BYTES  (CAMVIEW_PIXELS * sizeof(uint16_t))

/* 预览任务：core0 / 优先级 3（低于语音链路的 5，避免抢占 AFE/opus） */
#define CAMVIEW_TASK_STACK 8192
#define CAMVIEW_TASK_PRIO  3
#define CAMVIEW_TASK_CORE  0
#define CAMVIEW_TASK_NAME  "cam_preview"

static lv_obj_t *s_img = NULL;
static lv_image_dsc_t s_dsc;

static uint16_t *s_pix = NULL;    /* 给 LVGL 用的 80x100 图像缓冲（PSRAM） */
static uint16_t *s_dec = NULL;    /* JPEG 解码后的 RGB565 缓冲（PSRAM） */
static size_t s_dec_bytes = 0;

static bool s_running = false;
static volatile bool s_visible = true;
static bool s_task_created = false;

static int s_xmap[CAMVIEW_W];
static int s_xmap_src_w = -1;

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

static esp_err_t camview_ensure_dec_buf(size_t bytes)
{
    if (s_dec != NULL && s_dec_bytes >= bytes) {
        return ESP_OK;
    }
    if (s_dec != NULL) {
        heap_caps_free(s_dec);
        s_dec = NULL;
        s_dec_bytes = 0;
    }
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
/* 缩放：最近邻（QVGA 320x240 -> 80x100），要求 dst 已按 CAMVIEW_W*CAMVIEW_H 分配 */
/* -------------------------------------------------------------------------- */
static void camview_scale(uint16_t *dst, const uint16_t *src, int src_w, int src_h, bool swap_bytes)
{
    if (src_w <= 0 || src_h <= 0) {
        return;
    }

    if (src_w != s_xmap_src_w) {
        for (int x = 0; x < CAMVIEW_W; x++) {
            s_xmap[x] = (int)(((int64_t)x * src_w) / CAMVIEW_W);
            if (s_xmap[x] >= src_w) {
                s_xmap[x] = src_w - 1;
            }
        }
        s_xmap_src_w = src_w;
    }

    for (int y = 0; y < CAMVIEW_H; y++) {
        int sy = (int)(((int64_t)y * src_h) / CAMVIEW_H);
        if (sy >= src_h) {
            sy = src_h - 1;
        }
        const uint16_t *row = src + (size_t)sy * (size_t)src_w;
        uint16_t *out = dst + (size_t)y * CAMVIEW_W;
        if (swap_bytes) {
            for (int x = 0; x < CAMVIEW_W; x++) {
                uint16_t v = row[s_xmap[x]];
                out[x] = (uint16_t)((v >> 8) | (v << 8));
            }
        } else {
            for (int x = 0; x < CAMVIEW_W; x++) {
                out[x] = row[s_xmap[x]];
            }
        }
    }
}

/* -------------------------------------------------------------------------- */
/* 预览任务                                                                     */
/* -------------------------------------------------------------------------- */
static void camview_task(void *arg)
{
    (void)arg;
    const TickType_t idle_ticks = pdMS_TO_TICKS(1000 / XIAOZHI_CAMVIEW_FPS);
    uint32_t fail_count = 0;

    ESP_LOGI(TAG, "preview task start: %dx%d @ %d fps", CAMVIEW_W, CAMVIEW_H, XIAOZHI_CAMVIEW_FPS);

    while (s_running) {
        camera_fb_t *fb = xiaozhi_camera_grab();
        if (fb == NULL) {
            fail_count++;
            if (fail_count == 1 || (fail_count % 20) == 0) {
                ESP_LOGW(TAG, "grab failed (%u times)", (unsigned)fail_count);
            }
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        fail_count = 0;

        const uint16_t *src = NULL;
        int src_w = 0;
        int src_h = 0;
        bool swap_bytes = false;

        if (fb->format == PIXFORMAT_JPEG) {
            size_t need = (size_t)fb->width * fb->height * sizeof(uint16_t);
            if (camview_ensure_dec_buf(need) == ESP_OK) {
                esp_jpeg_image_cfg_t cfg = {
                    .indata = fb->buf,
                    .indata_size = fb->len,
                    .outbuf = (uint8_t *)s_dec,
                    .outbuf_size = s_dec_bytes,
                    .out_format = JPEG_IMAGE_FORMAT_RGB565,
                    .out_scale = (XIAOZHI_CAMVIEW_JPEG_SCALE_DIV >= 8) ? JPEG_IMAGE_SCALE_1_8
                                 : (XIAOZHI_CAMVIEW_JPEG_SCALE_DIV >= 4) ? JPEG_IMAGE_SCALE_1_4
                                 : (XIAOZHI_CAMVIEW_JPEG_SCALE_DIV >= 2) ? JPEG_IMAGE_SCALE_1_2
                                                                        : JPEG_IMAGE_SCALE_0,
                    .flags = {.swap_color_bytes = 1},
                };
                esp_jpeg_image_output_t out = {0};
                esp_err_t err = esp_jpeg_decode(&cfg, &out);
                if (err == ESP_OK) {
                    src = s_dec;
                    src_w = out.width;
                    src_h = out.height;
                    swap_bytes = false; /* 解码已转成本机小端 */
                } else {
                    ESP_LOGW(TAG, "jpeg decode failed: %s", esp_err_to_name(err));
                }
            }
        } else {
            src = (const uint16_t *)fb->buf;
            src_w = fb->width;
            src_h = fb->height;
            swap_bytes = XIAOZHI_CAMVIEW_SWAP_SRC_BYTES;
        }

        if (src != NULL && s_visible && s_img != NULL) {
            /* 持 LVGL 锁写入图像缓冲，避免与渲染任务同时访问 */
            if (lvgl_port_lock(50)) {
                camview_scale(s_pix, src, src_w, src_h, swap_bytes);
                lv_obj_invalidate(s_img);
                lvgl_port_unlock();
            }
        }

        xiaozhi_camera_return(fb);
        vTaskDelay(idle_ticks);
    }

    ESP_LOGI(TAG, "preview task stop");
    s_task_created = false;
    vTaskDelete(NULL);
}

/* -------------------------------------------------------------------------- */
/* 对外 API                                                                     */
/* -------------------------------------------------------------------------- */
esp_err_t xiaozhi_camview_init(void)
{
    if (s_img != NULL) {
        return ESP_OK;
    }
    if (!xiaozhi_camera_ready()) {
        ESP_LOGW(TAG, "camera not ready, overlay skipped");
        return ESP_ERR_INVALID_STATE;
    }

    if (s_pix == NULL) {
        s_pix = camview_calloc_psram(CAMVIEW_BYTES);
        if (s_pix == NULL) {
            ESP_LOGE(TAG, "alloc image buffer %u bytes failed", (unsigned)CAMVIEW_BYTES);
            return ESP_ERR_NO_MEM;
        }
    }

    memset(&s_dsc, 0, sizeof(s_dsc));
    s_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s_dsc.header.w = CAMVIEW_W;
    s_dsc.header.h = CAMVIEW_H;
    s_dsc.header.stride = CAMVIEW_W * (int)sizeof(uint16_t);
    s_dsc.data_size = CAMVIEW_BYTES;
    s_dsc.data = (const uint8_t *)s_pix;

    if (!lvgl_port_lock(1000)) {
        ESP_LOGE(TAG, "lvgl lock failed");
        return ESP_ERR_TIMEOUT;
    }
    lv_obj_t *screen = lv_screen_active();
    s_img = lv_image_create(screen);
    lv_image_set_src(s_img, &s_dsc);
    lv_obj_set_size(s_img, CAMVIEW_W, CAMVIEW_H);
    lv_obj_align(s_img, LV_ALIGN_TOP_RIGHT, -XIAOZHI_CAMVIEW_OFFSET_X, XIAOZHI_CAMVIEW_OFFSET_Y);
    lv_obj_remove_flag(s_img, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_radius(s_img, 0, 0);
    lv_obj_set_style_pad_all(s_img, 0, 0);
    lv_obj_set_style_border_width(s_img, 1, 0);
    lv_obj_set_style_border_color(s_img, lv_color_hex(0x303030), 0);
    /* 叠到最上层，保证显示在 AI 小智界面（标题/emoji/文本）之上 */
    lv_obj_move_foreground(s_img);
    lvgl_port_unlock();

    s_visible = true;
    s_running = true;

    if (!s_task_created) {
        BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(camview_task, CAMVIEW_TASK_NAME, CAMVIEW_TASK_STACK,
                                                       NULL, CAMVIEW_TASK_PRIO, NULL, CAMVIEW_TASK_CORE,
                                                       MALLOC_CAP_SPIRAM);
        if (ok != pdPASS) {
            ESP_LOGE(TAG, "create preview task failed");
            s_running = false;
            return ESP_ERR_NO_MEM;
        }
        s_task_created = true;
    }

    ESP_LOGI(TAG, "overlay ready: %dx%d at top-right", CAMVIEW_W, CAMVIEW_H);
    return ESP_OK;
}

void xiaozhi_camview_set_visible(bool visible)
{
    if (s_img == NULL) {
        return;
    }
    s_visible = visible;
    if (lvgl_port_lock(100)) {
        if (visible) {
            lv_obj_remove_flag(s_img, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(s_img);
            lv_obj_invalidate(s_img);
        } else {
            lv_obj_add_flag(s_img, LV_OBJ_FLAG_HIDDEN);
        }
        lvgl_port_unlock();
    }
}

bool xiaozhi_camview_is_visible(void)
{
    return s_visible;
}

void xiaozhi_camview_stop(void)
{
    s_running = false;
    /* 任务自行退出并释放自身；这里只负责关掉叠加对象的显示 */
    xiaozhi_camview_set_visible(false);
}

#else /* XIAOZHI_CAMVIEW_ENABLE == 0（或摄像头关闭）：空实现 */

esp_err_t xiaozhi_camview_init(void)
{
    return ESP_OK;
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

#endif
