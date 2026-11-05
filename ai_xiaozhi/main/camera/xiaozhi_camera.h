#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_camera.h"

/* ==========================================================================
 * OV2640 摄像头（M2）
 *   1. DVP 12 脚初始化（引脚见 xiaozhi_camera_pins.h，SCCB 复用音频的 I2C 总线）
 *   2. 双像素格式：QVGA(320x240) JPEG（抓拍/录像）与 RGB565（直出画面）
 *      - JPEG 为默认格式：抓拍直接写文件，预览由 esp_jpeg 解码缩放
 *      - RGB565 更省 CPU，但无法直接落盘 JPEG
 *   3. xiaozhi_camera_snapshot() 把一帧 JPEG 写到 SD：
 *        /sdcard/DCIM/<YYYY-MM-DD>/SNAP_YYYYMMDD_HHMMSS.jpg （已授时）
 *        /sdcard/DCIM/BOOT/SNAP_BOOT_<开机秒>_<序号>.jpg    （未授时，绝不写 1970）
 *   4. 全部实现由 XIAOZHI_CAM_ENABLE 开关控制，=0 时退化为空实现
 *
 * 依赖与顺序（重要）：
 *   SCCB 复用 xiaozhi_audio_init() 创建的 I2C 总线，因此
 *   **必须在音频初始化之后**调用 xiaozhi_camera_init()。
 *   摄像头出图（DVP/JPEG）不占用 SCCB，运行期可自由抓帧；
 *   但修改传感器参数（切换像素格式/分辨率/亮度）需要 SCCB，同样只能在音频就绪后。
 * ========================================================================== */

/* ---------------- 编译期开关 ---------------- */

/* 摄像头总开关：0 = 全部接口为空实现（不初始化 DVP，不占用 PSRAM） */
#define XIAOZHI_CAM_ENABLE           1

/* XCLK 频率（OV2640 支持 6~27MHz，20MHz 为常用值） */
#define XIAOZHI_CAM_XCLK_HZ          (20 * 1000 * 1000)

/* 帧缓冲个数：2 个可边采集边处理（都放 PSRAM，QVGA RGB565 约 150KB/个） */
#define XIAOZHI_CAM_FB_COUNT         2

/* JPEG 压缩质量：0~63，数值越小画质越好、体积越大 */
#define XIAOZHI_CAM_JPEG_QUALITY     12

/* 上电抓拍张数（M2 验收项：上电抓 3 张 QVGA JPEG 到 SD） */
#define XIAOZHI_CAM_BOOT_SNAPSHOTS   3

/* 抓拍根目录（DCIM 由 xiaozhi_sdcard_init() 创建） */
#define XIAOZHI_CAM_SNAPSHOT_DIR     "/sdcard/DCIM"

/* ---------------- 对外 API ---------------- */

typedef enum {
    XIAOZHI_CAM_FMT_JPEG = 0, /* QVGA JPEG：抓拍/录像默认格式 */
    XIAOZHI_CAM_FMT_RGB565,   /* QVGA RGB565：直出，省解码 CPU */
} xiaozhi_cam_format_t;

/* 初始化（幂等）：app_main 中必须在 xiaozhi_audio_init() 之后调用 */
esp_err_t xiaozhi_camera_init(xiaozhi_cam_format_t fmt);

/* 运行期切换像素格式（内部 deinit + 重新 init，约 200ms，会短暂中断预览） */
esp_err_t xiaozhi_camera_set_format(xiaozhi_cam_format_t fmt);

/* 反初始化：释放帧缓冲、停止 XCLK（不删除共享 I2C 总线，音频不受影响） */
esp_err_t xiaozhi_camera_deinit(void);

/* 是否已就绪 */
bool xiaozhi_camera_ready(void);

/* 当前像素格式 */
xiaozhi_cam_format_t xiaozhi_camera_format(void);

/* 取一帧（阻塞直到有帧；未初始化返回 NULL）。用完必须 xiaozhi_camera_return() */
camera_fb_t *xiaozhi_camera_grab(void);

/* 归还帧缓冲（必须与 grab 成对） */
void xiaozhi_camera_return(camera_fb_t *fb);

/* 抓拍一张 JPEG 存 SD；tag 为文件名前缀（NULL 时用 "SNAP"）。
 * SD 未挂载或写失败时返回错误，不影响其它功能 */
esp_err_t xiaozhi_camera_snapshot(const char *tag);

/* 上电自检抓拍：连续抓 count 张 JPEG（间隔 200ms），返回成功张数 */
int xiaozhi_camera_boot_snapshots(int count);
