#pragma once

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "nvs_flash.h"

#include "lwip/err.h"
#include "lwip/sys.h"

#include <wifi_provisioning/scheme_ble.h>
#include <wifi_provisioning/manager.h>

#include "xiaozhi_lvgl.h"

/* ===== SoftAP 对照实验开关（2026-12-01，临时）=====
 * XIAOZHI_WIFI_SOFTAP_TEST=1 且 XIAOZHI_WIFI_SOFTAP_PURE=1 时设备只开 AP（不连热点），
 * 用于测“设备自己当 AP 能跑多快”。纯 AP 下没有外网，main.c 会跳过依赖外网的初始化。
 * 两个宏都置 0（或 TEST=0）重新编译即完全回退到原来的 STA 逻辑。 */
#define XIAOZHI_WIFI_SOFTAP_TEST 0
#define XIAOZHI_WIFI_SOFTAP_PURE 0

void xiaozhi_wifi_init(void);



/* 清除配网信息 */
void xiaozhi_wifi_reset(void);