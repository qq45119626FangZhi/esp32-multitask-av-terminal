#pragma once

#include "esp_vadn_models.h"
#include "esp_afe_sr_models.h"
#include "esp_afe_sr_iface.h"
#include "esp_log.h"

#include "xiaozhi_audio.h"
#include "xiaozhi_common.h"

void xiaozhi_sr_init(void);

/* 当前麦克风电平（0~100，约每 30ms 更新一次）：由 feed 任务按峰值计算，
 * 供首页语音波形使用。无锁读取，读到上一帧的值无影响。 */
uint8_t xiaozhi_sr_mic_level(void);