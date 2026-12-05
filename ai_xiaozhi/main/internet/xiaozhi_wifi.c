#include "xiaozhi_wifi.h"

#include <string.h>

#include "esp_wifi.h"
#include "esp_netif.h"

#include "xiaozhi_appmode.h"

void xiaozhi_wifi_nvs_init(void);
static void event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data);
static void get_device_service_name(char *service_name, size_t max);
static void wifi_prov_print_qr(const char *name, const char *username, const char *pop, const char *transport);

static EventGroupHandle_t s_wifi_event_group;
static int s_retry_num = 0;
static int retries = 0;

/* 配网 / 联网状态（供 UI 与模式门控查询）：
 *   s_provisioning = true  → 未配网，BLE 广播等手机扫码，屏幕显示二维码
 *   s_connected    = true  → STA 已拿到 IP */
static volatile bool s_provisioning = false;
static volatile bool s_connected = false;

bool xiaozhi_wifi_is_provisioning(void)
{
  return s_provisioning;
}

bool xiaozhi_wifi_is_connected(void)
{
  return s_connected;
}

bool xiaozhi_wifi_is_ready(void)
{
  return (!s_provisioning && s_connected);
}

/* 主动重连（供 time_task 每 5s 巡检调用）。
 *   - 已拿到 IP 或正在配网：什么都不做；
 *   - 已关联 AP 但还在等 DHCP（get_ap_info 成功）：也不做，否则会打断 DHCP；
 *   - 其余情况发起 connect（驱动返回 ESP_ERR_WIFI_CONN 表示"正在连接"，视为正常）。
 * 返回值 true 仅代表本次确实发起了连接。不打印日志：这是低速巡检，避免刷屏。 */
bool xiaozhi_wifi_try_reconnect(void)
{
  if (s_connected || s_provisioning)
  {
    return false;
  }
  wifi_ap_record_t ap = {0};
  if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK)
  {
    return false;
  }
  return (esp_wifi_connect() == ESP_OK);
}

#define TAG "xiaozhi_wifi"
#define WIFI_CONNECTED_BIT BIT0
#define PROV_QR_VERSION "v1"
#define PROV_TRANSPORT_BLE "ble"

/* 带宽固定 HT20：与 AP 的 20 MHz 对齐（V6 冻结保留项） */
#define XIAOZHI_WIFI_FORCE_HT20 1

void xiaozhi_wifi_init(void)
{
  // NVS初始化
  xiaozhi_wifi_nvs_init();

  // WIFI初始化
  // 创建事件标志组
  s_wifi_event_group = xEventGroupCreate();
  // net interface
  ESP_ERROR_CHECK(esp_netif_init());
  // 创建event loop的任务
  ESP_ERROR_CHECK(esp_event_loop_create_default());
  // 创建默认的sta接口
  esp_netif_create_default_wifi_sta();
  // wifi初始化配置生效
  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&cfg));

  esp_event_handler_instance_t instance_any_id;
  esp_event_handler_instance_t instance_got_ip;
  ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                      ESP_EVENT_ANY_ID,
                                                      &event_handler,
                                                      NULL,
                                                      &instance_any_id));
  ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                      IP_EVENT_STA_GOT_IP,
                                                      &event_handler,
                                                      NULL,
                                                      &instance_got_ip));
  ESP_ERROR_CHECK(esp_event_handler_register(WIFI_PROV_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL));
  ESP_ERROR_CHECK(esp_event_handler_register(PROTOCOMM_TRANSPORT_BLE_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL));
  ESP_ERROR_CHECK(esp_event_handler_register(PROTOCOMM_SECURITY_SESSION_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL));

  wifi_prov_mgr_config_t config = {
      .scheme = wifi_prov_scheme_ble,                                      // 声明使用BLE
      .scheme_event_handler = WIFI_PROV_SCHEME_BLE_EVENT_HANDLER_FREE_BTDM // 声明配网结束以后，清除和BLE相关的数据
  };
  // 配网的初始化配置生效
  esp_err_t prov_init_err = wifi_prov_mgr_init(config);
  if (prov_init_err != ESP_OK)
  {
    /* BLE 协议栈初始化失败（内存不足/控制器未使能等）时，后面画出来的二维码是废码：
     * 手机端根本扫不到设备 */
    ESP_LOGE(TAG, "wifi_prov_mgr_init failed: 0x%x -> BLE prov unavailable", (unsigned)prov_init_err);
  }

  bool provisioned = false;
  // 检查是否已经配网
  esp_err_t prov_st_err = wifi_prov_mgr_is_provisioned(&provisioned);
  if (prov_st_err != ESP_OK)
  {
    ESP_LOGE(TAG, "wifi_prov_mgr_is_provisioned failed: 0x%x, assume not provisioned", (unsigned)prov_st_err);
    provisioned = false;
  }

  // 没有配网
  if (!provisioned)
  {
    /* 标记“配网中”：标题固定为扫码提示，且禁止切换模式 / 打开详情页 */
    s_provisioning = true;
    s_connected = false;
    /* WARN 级别：日志编译级别为 WARN 时 INFO 会被裁掉，配网状态必须可见 */
    ESP_LOGW(TAG, "Starting provisioning (not provisioned)");

    char service_name[12]; // PROV_010203
    // 获取设备名称： MAC地址 PROV_010203
    get_device_service_name(service_name, sizeof(service_name));
    // 设置加密的版本是1， 对称加密
    wifi_prov_security_t security = WIFI_PROV_SECURITY_1;

    // 加密的密钥
    const char *pop = "abcd1234";
    wifi_prov_security1_params_t *sec_params = pop;

    const char *username = NULL;
    const char *service_key = NULL;

    uint8_t custom_service_uuid[] = {
        /* LSB <---------------------------------------
         * ---------------------------------------> MSB */
        0xb4,
        0xdf,
        0x5a,
        0x1c,
        0x3f,
        0x6b,
        0xf4,
        0xbf,
        0xea,
        0x4a,
        0x82,
        0x03,
        0x04,
        0x90,
        0x1a,
        0x02,
    };

    // 设置设备的UUID， UUID可以作为当前设备的唯一标识
    wifi_prov_scheme_ble_set_service_uuid(custom_service_uuid);
    // 开始配网
    /* 必须检查返回值：BLE/协议栈初始化失败时，这里返回错误，
     * 但二维码如果照样画出来，就会出现"屏幕有码、手机扫不到设备"的假象。 */
    esp_err_t prov_err = wifi_prov_mgr_start_provisioning(security, (const void *)sec_params,
                                                          service_name, service_key);
    if (prov_err != ESP_OK)
    {
      ESP_LOGE(TAG, "start provisioning failed: 0x%x -> BLE advertising NOT started", (unsigned)prov_err);
    }
    else
    {
      /* 用 WARN 级别：当前固件把日志编译级别降到了 WARN，INFO 会被裁掉，
       * 而配网是现场最需要看得见的一条状态 */
      ESP_LOGW(TAG, "provisioning started, BLE name=%s", service_name);
    }
    // 将二维码输出在控制台（返回值失败时二维码仍会显示，便于对照日志排查）
    wifi_prov_print_qr(service_name, username, pop, PROV_TRANSPORT_BLE);
  }
  // 已经配网
  else
  {
    s_provisioning = false;
    ESP_LOGW(TAG, "Already provisioned, starting Wi-Fi STA (BLE not advertising)");
    // 清除之前的配网初始化相关数据
    wifi_prov_mgr_deinit();
  }

  // 设置模式为station
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
  // 启动wifi
  ESP_ERROR_CHECK(esp_wifi_start());

#if XIAOZHI_WIFI_FORCE_HT20
  /* 带宽固定 HT20：与 AP 的 20 MHz 对齐。
   * 打印原始错误码（err=258 即 ESP_ERR_INVALID_STATE）。 */
  {
    esp_err_t berr = esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);
    wifi_bandwidth_t bw_now = WIFI_BW_HT40;
    (void)esp_wifi_get_bandwidth(WIFI_IF_STA, &bw_now);
    ESP_LOGW(TAG, "force HT20 -> err=%d, bw now=%d (1=20MHz 2=40MHz)", (int)berr, (int)bw_now);
  }
#endif

  /* 局域网大流量传输（HTTP 下载/上传、上位机 TCP 通道）必须关掉 WiFi 省电：
   * 默认 WIFI_PS_MIN_MODEM 会让空口按 DTIM 周期休眠，TCP 窗口频繁"停等"，
   * 实测上下行吞吐会被压到 1/3 以下且抖动明显。本机常电供电，代价可接受。
   * 失败不影响连接，只影响吞吐，所以按告警处理。 */
  esp_err_t ps_err = esp_wifi_set_ps(WIFI_PS_NONE);
  if (ps_err != ESP_OK)
  {
    ESP_LOGW(TAG, "esp_wifi_set_ps(NONE) failed: %s (throughput may drop)", esp_err_to_name(ps_err));
  }

  EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group,
                                         WIFI_CONNECTED_BIT,
                                         pdTRUE,
                                         pdFALSE,
                                         portMAX_DELAY);
  (void)bits;
}

void xiaozhi_wifi_nvs_init(void)
{
  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND)
  {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ret = nvs_flash_init();
  }
}

static void event_handler(void *arg, esp_event_base_t event_base,
                          int32_t event_id, void *event_data)
{
  // ! ---------------------- WIFI_EVENT ----------------------
  if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START)
  {
    // 发起链接
    esp_wifi_connect();
    // 标题栏 WiFi 标识：连接中
    xiaozhi_lvgl_set_wifi_state(XIAOZHI_WIFI_STATE_CONNECTING);
  }
  else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED)
  {
    s_connected = false;
    // 标题栏 WiFi 标识：失败/断开（重连成功后会由 GOT_IP 改回“已连接”）
    xiaozhi_lvgl_set_wifi_state(XIAOZHI_WIFI_STATE_FAILED);
    // 自动重连
    if (s_retry_num < 5)
    {
      esp_wifi_connect();
      s_retry_num++;
    }
  }
  // ! ---------------------- IP_EVENT ----------------------
  if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP)
  {
    s_connected = true;
    s_provisioning = false;
    // 标题栏 WiFi 标识：连接成功
    xiaozhi_lvgl_set_wifi_state(XIAOZHI_WIFI_STATE_CONNECTED);
    // ! 删除配网的二维码，并恢复首页正文（唤醒词提示）
    xiaozhi_lvgl_delete_qrcode();
    // 标题从“请扫描二维码配置WIFI”恢复为当前工作模式标题
    xiaozhi_appmode_refresh_ui();
    s_retry_num = 0;

    /* 省电模式在初始化阶段设置过一次，这里在拿到 IP 后再设一次并读回实际值：
     * 若驱动把它改回 MIN_MODEM，ACK 会被拖到 DTIM 周期，TCP 窗口就会"停等"，
     * 这正是大文件只有 1~2 Mbps 的典型表现。 */
    (void)esp_wifi_set_ps(WIFI_PS_NONE);
    wifi_ps_type_t ps_now = WIFI_PS_MIN_MODEM;
    if (esp_wifi_get_ps(&ps_now) == ESP_OK) {
        ESP_LOGW(TAG, "wifi ps now=%d (0=NONE 1=MIN_MODEM 2=MAX_MODEM)", (int)ps_now);
    }

    // 一旦获取到IP说明联网成功，主动修改事件标志组的对应的标志位
    xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
  }
  // ! ---------------------- WIFI_PROV_EVENT ----------------------
  if (event_base == WIFI_PROV_EVENT)
  {
    switch (event_id)
    {
    case WIFI_PROV_START:
      ESP_LOGI(TAG, "Provisioning started");
      break;
    case WIFI_PROV_CRED_RECV:
    {
      wifi_sta_config_t *wifi_sta_cfg = (wifi_sta_config_t *)event_data;
      ESP_LOGI(TAG, "Received Wi-Fi credentials"
                    "\n\tSSID     : %s\n\tPassword : %s",
               (const char *)wifi_sta_cfg->ssid,
               (const char *)wifi_sta_cfg->password);
      break;
    }
    case WIFI_PROV_CRED_FAIL:
    {
      wifi_prov_sta_fail_reason_t *reason = (wifi_prov_sta_fail_reason_t *)event_data;
      ESP_LOGE(TAG, "Provisioning failed!\n\tReason : %s"
                    "\n\tPlease reset to factory and retry provisioning",
               (*reason == WIFI_PROV_STA_AUTH_ERROR) ? "Wi-Fi station authentication failed" : "Wi-Fi access-point not found");
      retries++;
      if (retries >= 5)
      {
        ESP_LOGI(TAG, "Failed to connect with provisioned AP, resetting provisioned credentials");
        wifi_prov_mgr_reset_sm_state_on_failure();
        retries = 0;
      }
      break;
    }
    case WIFI_PROV_CRED_SUCCESS:
      ESP_LOGI(TAG, "Provisioning successful");
      retries = 0;
      break;
    case WIFI_PROV_END:
      /* De-initialize manager once provisioning is finished */
      wifi_prov_mgr_deinit();
      break;
    default:
      break;
    }
  }
  // ! ---------------------- PROTOCOMM_TRANSPORT_BLE_EVENT ----------------------
  if (event_base == PROTOCOMM_TRANSPORT_BLE_EVENT)
  {
    switch (event_id)
    {
    case PROTOCOMM_TRANSPORT_BLE_CONNECTED:
      ESP_LOGW(TAG, "BLE transport: Connected!");
      break;
    case PROTOCOMM_TRANSPORT_BLE_DISCONNECTED:
      ESP_LOGW(TAG, "BLE transport: Disconnected!");
      break;
    default:
      break;
    }
  }
  // ! ---------------------- PROTOCOMM_SECURITY_SESSION_EVENT ----------------------

  if (event_base == PROTOCOMM_SECURITY_SESSION_EVENT)
  {
    switch (event_id)
    {
    case PROTOCOMM_SECURITY_SESSION_SETUP_OK:
      ESP_LOGI(TAG, "Secured session established!");
      break;
    case PROTOCOMM_SECURITY_SESSION_INVALID_SECURITY_PARAMS:
      ESP_LOGE(TAG, "Received invalid security parameters for establishing secure session!");
      break;
    case PROTOCOMM_SECURITY_SESSION_CREDENTIALS_MISMATCH:
      ESP_LOGE(TAG, "Received incorrect username and/or PoP for establishing secure session!");
      break;
    default:
      break;
    }
  }
}

static void get_device_service_name(char *service_name, size_t max)
{
  uint8_t eth_mac[6] = {0};
  const char *ssid_prefix = "PROV_";
  esp_err_t mac_err = esp_wifi_get_mac(WIFI_IF_STA, eth_mac); // PROV_010203
  if (mac_err != ESP_OK)
  {
    /* MAC 读不到时广播名会变成 PROV_000000，手机端仍然能看到设备，
     * 但名字对不上二维码/日志，会误判成"没广播" */
    ESP_LOGE(TAG, "esp_wifi_get_mac failed: 0x%x", (unsigned)mac_err);
  }
  snprintf(service_name, max, "%s%02X%02X%02X",
           ssid_prefix, eth_mac[3], eth_mac[4], eth_mac[5]);
}

static void wifi_prov_print_qr(const char *name, const char *username, const char *pop, const char *transport)
{
  if (!name || !transport)
  {
    ESP_LOGW(TAG, "Cannot generate QR code payload. Data missing.");
    return;
  }
  char payload[150] = {0};
  if (pop)
  {
    snprintf(payload, sizeof(payload), "{\"ver\":\"%s\",\"name\":\"%s\""
                                       ",\"pop\":\"%s\",\"transport\":\"%s\"}",
             PROV_QR_VERSION, name, pop, transport);
  }
  else
  {
    snprintf(payload, sizeof(payload), "{\"ver\":\"%s\",\"name\":\"%s\""
                                       ",\"transport\":\"%s\"}",
             PROV_QR_VERSION, name, transport);
  }

  ESP_LOGI(TAG, "Scan this QR code from the provisioning application for Provisioning.");
  // ! 提示用户扫码配网（首次启动 / SW3 长按重置后都走这里，文案统一）
  xiaozhi_lvgl_set_title((char *)XIAOZHI_LVGL_PROV_TITLE);
  // ! 显示二维码至LCD屏幕
  xiaozhi_lvgl_show_qrcode(payload);
}

/* 清除配网信息 */
void xiaozhi_wifi_reset(void)
{
  ESP_LOGW(TAG, "resetting provisioning info ...");
  /* 注意：esp_wifi_restore() 只清 WiFi 驱动自己的 NVS(nvs.net80211)，
   * 配网管理器的 "provisioned" 标记存在 wifi_prov 命名空间里，
   * 只调 esp_wifi_restore() 会出现"以为重置了，重启却直接进 STA 不再广播"的情况。 */
  nvs_handle_t prov_handle;
  esp_err_t err = nvs_open("wifi_prov", NVS_READWRITE, &prov_handle);
  if (err == ESP_OK)
  {
    ESP_ERROR_CHECK(nvs_erase_all(prov_handle));
    ESP_ERROR_CHECK(nvs_commit(prov_handle));
    nvs_close(prov_handle);
    ESP_LOGW(TAG, "wifi_prov namespace erased (provisioned flag cleared)");
  }
  else
  {
    ESP_LOGE(TAG, "nvs_open(wifi_prov) failed: 0x%x", (unsigned)err);
  }
  // 清除 WiFi 配置（SSID/密码）
  esp_wifi_restore();
  // 重启整个程序
  esp_restart();
}