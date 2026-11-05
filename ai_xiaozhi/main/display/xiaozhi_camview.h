#pragma once

#include <stdbool.h>

#include "esp_err.h"

/* ==========================================================================
 * 摄像头叠加预览（M2）
 *   把摄像头画面缩放到 80x100，贴在屏幕右上角，叠加显示在 AI 小智界面之上
 *   （用 LVGL 图像对象实现，与既有 emoji/文本/标题互不影响）。
 *
 *   实现方式：
 *     1. 预览任务（core0 / prio3）周期性 xiaozhi_camera_grab() 取帧；
 *     2. JPEG 帧用 esp_jpeg 解码成 RGB565（PSRAM 缓冲），RGB565 帧直接取用；
 *     3. 最近邻缩放写入 LVGL 图像缓冲（80x100，PSRAM），持 LVGL 锁后 invalidate。
 *
 *   开关：XIAOZHI_CAMVIEW_ENABLE=0 时全部为空实现，不创建任务、不申请缓冲。
 * ========================================================================== */

/* 叠加预览总开关 */
#define XIAOZHI_CAMVIEW_ENABLE      1

/* 叠加画面尺寸（像素） */
#define XIAOZHI_CAMVIEW_W           80
#define XIAOZHI_CAMVIEW_H           100

/* 相对屏幕右上角的偏移（正值 = 向左/向下） */
#define XIAOZHI_CAMVIEW_OFFSET_X    0
#define XIAOZHI_CAMVIEW_OFFSET_Y    0

/* 预览刷新率（帧/秒）；QVGA JPEG 解码约 20~30ms，8fps 对语音链路影响很小 */
#define XIAOZHI_CAMVIEW_FPS         8

/* JPEG 解码降采样倍数：1 = 原分辨率解码后再缩放（画质最好），2/4 = 交给硬件降采样（省 CPU） */
#define XIAOZHI_CAMVIEW_JPEG_SCALE_DIV 1

/* 摄像头给的是 RGB565（高字节在前），LVGL 需要本机小端，1 = 转换字节序 */
#define XIAOZHI_CAMVIEW_SWAP_SRC_BYTES 1

/* ---------------- 对外 API ---------------- */

/* 创建叠加画面并启动预览任务（须在 xiaozhi_lvgl_init() 与 xiaozhi_camera_init() 之后调用） */
esp_err_t xiaozhi_camview_init(void);

/* 显示/隐藏叠加画面（不影响摄像头本身出帧） */
void xiaozhi_camview_set_visible(bool visible);
bool xiaozhi_camview_is_visible(void);

/* 停止预览任务并删除叠加对象（一般不需要调用） */
void xiaozhi_camview_stop(void);
