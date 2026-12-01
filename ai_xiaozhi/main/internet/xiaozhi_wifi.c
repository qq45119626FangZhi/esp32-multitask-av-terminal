#include "xiaozhi_wifi.h"

#include <string.h>

#include "esp_wifi.h"
#include "esp_netif.h"

void xiaozhi_wifi_nvs_init(void);
static void event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data);
static void get_device_service_name(char *service_name, size_t max);
static void wifi_prov_print_qr(const char *name, const char *username, const char *pop, const char *transport);

static EventGroupHandle_t s_wifi_event_group;
static int s_retry_num = 0;
static int retries = 0;

#define TAG "xiaozhi_wifi"
#define WIFI_CONNECTED_BIT BIT0
#define PROV_QR_VERSION "v1"
#define PROV_TRANSPORT_BLE "ble"

/* 实验开关（2026-11-30 第 2 步 A/B）：1 = 尝试禁用 11b 速率。
 * 结论：本机 esp_wifi_config_11b_rate() 与 esp_wifi_set_protocol(G|N) 都返回
 * ESP_ERR_INVALID_STATE（err=258），速率集改不动，已置 0 回退，代码保留备查。 */
#define XIAOZHI_WIFI_DISABLE_11B 0

/* 实验开关（2026-11-30）：1 = 把 STA 带宽固定成 HT20。
 * 背景：AP（手机热点）只有 20 MHz，而本机 esp_wifi_get_bandwidth 读回 HT40，
 * 存在"按 40 MHz 配置、对 20 MHz 的 AP 反复协商失败"的可能。 */
#define XIAOZHI_WIFI_FORCE_HT20 1

/* 对照实验（2026-12-01）：开关宏在 xiaozhi_wifi.h（main.c 也要用）。
 * TEST=1 开 SoftAP，PURE=1 只开 AP 不连热点；两者任一置 0 即回退。
 * 目的：把"设备射频/天线"与"手机热点对 1x1 客户端的处理"分开——
 *   设备当 AP 仍只有 ~150KB/s → 设备射频是瓶颈；
 *   设备当 AP 能跑 1MB/s  → 瓶颈在手机热点那一侧。 */

/* SoftAP 参数（仅 SoftAP 实验用）：PC 连这个热点后访问 http://192.168.4.1/ */
#define XIAOZHI_SOFTAP_SSID "XZ_TEST"
#define XIAOZHI_SOFTAP_PASS "12345678"
#define XIAOZHI_SOFTAP_CH   6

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
#if XIAOZHI_WIFI_SOFTAP_TEST
  /* 对照实验：额外创建一个 AP 网口（自带 DHCP 服务器），默认网关 192.168.4.1 */
  (void)esp_netif_create_default_wifi_ap();
#endif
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
  // ! ------------------------------------- 一下是新增的代码 -------------------------------------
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
    ESP_LOGW(TAG, "Already provisioned, starting Wi-Fi STA (BLE not advertising)");
    // 清除之前的配网初始化相关数据
    wifi_prov_mgr_deinit();
  }

  // wifi_config_t wifi_config = {
  //     .sta = {
  //         .ssid = "闫志勇的iPhone",
  //         .password = "123yzy123",
  //         /* Authmode threshold resets to WPA2 as default if password matches WPA2 standards (password len => 8).
  //          * If you want to connect the device to deprecated WEP/WPA networks, Please set the threshold value
  //          * to WIFI_AUTH_WEP/WIFI_AUTH_WPA_PSK and set the password with length and format matching to
  //          * WIFI_AUTH_WEP/WIFI_AUTH_WPA_PSK standards.
  //          */
  //         .threshold.authmode = WIFI_AUTH_WPA2_PSK, // 要求密钥长度有限制 8 ~ 64位
  //         .sae_pwe_h2e = WPA3_SAE_PWE_BOTH,
  //         .sae_h2e_identifier = "",
  //     },
  // };
#if XIAOZHI_WIFI_SOFTAP_TEST
  /* 对照实验：STA + AP 同时工作（APSTA 实测 AP 侧几乎不通，见 XIAOZHI_WIFI_SOFTAP_PURE
   * 的说明），这里支持切换成纯 AP。 */
#if XIAOZHI_WIFI_SOFTAP_PURE
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
#else
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
#endif
  {
    wifi_config_t ap_config = {0};
    snprintf((char *)ap_config.ap.ssid, sizeof(ap_config.ap.ssid), "%s", XIAOZHI_SOFTAP_SSID);
    ap_config.ap.ssid_len = (uint8_t)strlen(XIAOZHI_SOFTAP_SSID);
    snprintf((char *)ap_config.ap.password, sizeof(ap_config.ap.password), "%s", XIAOZHI_SOFTAP_PASS);
    ap_config.ap.channel = XIAOZHI_SOFTAP_CH;
    ap_config.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ap_config.ap.max_connection = 2;
    ap_config.ap.beacon_interval = 100;
    esp_err_t aerr = esp_wifi_set_config(WIFI_IF_AP, &ap_config);
    /* 注意：APSTA 下驱动会把 AP 信道拉到 STA 所在信道（手机热点那一路），
     * 这里配置的 CH6 只在 STA 未连接时生效。 */
    ESP_LOGW(TAG, "softap cfg -> err=%d ssid=%s pass=%s ch=%d (在 APSTA 下实际信道跟随 STA)",
             (int)aerr, XIAOZHI_SOFTAP_SSID, XIAOZHI_SOFTAP_PASS, XIAOZHI_SOFTAP_CH);
  }
#else
  // 设置模式为station
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
#endif
  // 让配置生效
  // ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
  // 启动wifi
  ESP_ERROR_CHECK(esp_wifi_start());

#if XIAOZHI_WIFI_SOFTAP_TEST
  /* 对照实验诊断：确认 AP 接口真的起来了，并打印 AP 的 IP / MAC / 实际信道 */
  {
    wifi_mode_t mode_now = WIFI_MODE_NULL;
    (void)esp_wifi_get_mode(&mode_now);
    uint8_t ap_mac[6] = {0};
    (void)esp_wifi_get_mac(WIFI_IF_AP, ap_mac);
    esp_netif_t *ap_netif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    esp_netif_ip_info_t ap_ip = {0};
    int ap_ip_ok = (ap_netif != NULL) ? (int)esp_netif_get_ip_info(ap_netif, &ap_ip) : -1;
    ESP_LOGW(TAG, "softap up: mode=%d netif=%p ip_ok=%d ip=" IPSTR " mac=%02x:%02x:%02x:%02x:%02x:%02x",
             (int)mode_now, (void *)ap_netif, ap_ip_ok, IP2STR(&ap_ip.ip),
             ap_mac[0], ap_mac[1], ap_mac[2], ap_mac[3], ap_mac[4], ap_mac[5]);
  }
#endif

#if XIAOZHI_WIFI_DISABLE_11B
  /* 去掉 11b 协议位（实验项）：只保留 11g + 11n。放在 start 之后、连接之前，
   * 避免"连上之后再改速率集"被驱动拒绝。
   * 注意：sdkconfig 未开 CONFIG_ESP_ERR_TO_NAME_LOOKUP，esp_err_to_name() 恒返回
   * "UNKNOWN ERROR"，所以这里直接打印原始错误码。 */
  {
    esp_err_t perr = esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N);
    uint8_t proto_now = 0;
    (void)esp_wifi_get_protocol(WIFI_IF_STA, &proto_now);
    ESP_LOGW(TAG, "protocol 11g+11n -> err=%d, proto=0x%x (expect 0x6)", (int)perr, (unsigned)proto_now);
  }
#endif

#if XIAOZHI_WIFI_FORCE_HT20
  /* 带宽固定 HT20（实验项）：与 AP 的 20 MHz 对齐，避免 HT40 协商失败。
   * 同样打印原始错误码（err=258 即 ESP_ERR_INVALID_STATE）。 */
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
  else
  {
    ESP_LOGI(TAG, "wifi power save disabled (WIFI_PS_NONE)");
  }

  /* 曾经试过 esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_11N) 来避免速率
   * 掉到 11b/g：实测（2026-11-28）下载 142 KB/s → 104 KB/s，反而更差，
   * 说明瓶颈不在速率档位，已回退，保持 b/g/n 全开。 */

  ESP_LOGI(TAG, "wifi_init_sta finished");

#if XIAOZHI_WIFI_SOFTAP_TEST && XIAOZHI_WIFI_SOFTAP_PURE
  /* 纯 AP 模式没有 STA_GOT_IP 事件，主动置位，否则主任务会永久阻塞在这里 */
  ESP_LOGW(TAG, "pure softap mode: skip waiting for STA_GOT_IP");
  xiaozhi_lvgl_set_wifi_state(XIAOZHI_WIFI_STATE_CONNECTED);
  xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
#endif

  EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group,
                                         WIFI_CONNECTED_BIT,
                                         pdTRUE,
                                         pdFALSE,
                                         portMAX_DELAY);
  if (bits & WIFI_CONNECTED_BIT)
  {
    ESP_LOGI(TAG, "wifi connected...");
  }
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
    // 标题栏 WiFi 标识：失败/断开（重连成功后会由 GOT_IP 改回“已连接”）
    xiaozhi_lvgl_set_wifi_state(XIAOZHI_WIFI_STATE_FAILED);
    // 自动重连
    if (s_retry_num < 5)
    {
      esp_wifi_connect();
      s_retry_num++;
      ESP_LOGI(TAG, "retry to connect to the AP");
    }
  }
  // ! ---------------------- IP_EVENT ----------------------
  if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP)
  {
    ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
    ESP_LOGI(TAG, "got ip:" IPSTR, IP2STR(&event->ip_info.ip));
    // 标题栏 WiFi 标识：连接成功
    xiaozhi_lvgl_set_wifi_state(XIAOZHI_WIFI_STATE_CONNECTED);
    // ! 删除配网的二维码
    xiaozhi_lvgl_delete_qrcode();
    s_retry_num = 0;
    /* 实验（2026-11-30）：强制固定 802.11n MCS7 发送速率，用来判断"速率自适应选了低档"
     * 是不是大文件传输只有 ~100KB/s 的原因。若强制后吞吐明显上升就保留，
     * 否则回退（固定速率在弱信号下会加剧丢包）。 */
    /* 试过强制 esp_wifi_config_80211_tx_rate(MCS7_LGI)，本机返回错误（不支持），已移除 */

    /* 省电模式在初始化阶段设置过一次，这里在拿到 IP 后再设一次并读回实际值：
     * 若驱动把它改回 MIN_MODEM，ACK 会被拖到 DTIM 周期，TCP 窗口就会"停等"，
     * 这正是大文件只有 1~2 Mbps 的典型表现。 */
    (void)esp_wifi_set_ps(WIFI_PS_NONE);
    wifi_ps_type_t ps_now = WIFI_PS_MIN_MODEM;
    if (esp_wifi_get_ps(&ps_now) == ESP_OK) {
        ESP_LOGW(TAG, "wifi ps now=%d (0=NONE 1=MIN_MODEM 2=MAX_MODEM)", (int)ps_now);
    }

#if XIAOZHI_WIFI_DISABLE_11B
    /* 协议位在 esp_wifi_start() 之后已设置（见 xiaozhi_wifi_init），这里不再重复。
     * 若重连后速率集被复位，可在此处再设一次。 */
#endif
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
  // ! 提示用户扫码配网
  xiaozhi_lvgl_set_title("请扫码配网");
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