#pragma once

#include <stdbool.h>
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

void xiaozhi_wifi_init(void);

/* ---------------- 配网 / 联网状态查询（UI 与模式门控用） ---------------- */

/* 是否处于“等待扫码配网”状态：未配网，BLE 配网广播中（屏幕上显示二维码） */
bool xiaozhi_wifi_is_provisioning(void);

/* 是否已联网：STA 已拿到 IP */
bool xiaozhi_wifi_is_connected(void);

/* 是否已配网且已联网（业务可用的前提）：
 * 为 false 时禁止切换工作模式、打开设备详情页 */
bool xiaozhi_wifi_is_ready(void);

/* 主动重连（供低速巡检调用，例如 time_task 每 5s 一次）：
 *   - 已联网 / 正在配网 / 已关联 AP 等 DHCP 时直接返回 false，不打扰；
 *   - 只有"彻底掉线"才发起 esp_wifi_connect()。
 * 重复调用安全；返回值 true 仅表示本次发起了连接。 */
bool xiaozhi_wifi_try_reconnect(void);

/* 清除配网信息 */
void xiaozhi_wifi_reset(void);