#include "makerhub.h"
#include <assert.h>
#include <math.h>
#include <stdatomic.h>
#include <unistd.h>
#include "esp_timer.h"
#include "esp_netif_sntp.h"
#include "freertos/semphr.h"
#include "esp_sntp.h"
#include "esp_check.h"
#include "freertos/queue.h"

static const char *TAG = "makerhub";

static dev_comm_ctx_t g_comm_ctx = {
    .wifi_enabled     = MAKERHUB_WIFI_ENABLED,
    .wifi_connected   = false,
    .ip               = "0.0.0.0",
    .ssid             = {0},
    .pass             = {0},
    .last_status_ts_ms = 0,
    .last_scan_ts_ms   = 0,
    .wifi_ap_count     = 0,
    .last_rx_seq       = 0,
    .last_tx_seq       = 0,
    .makerhub_protocol = {
        .s_rx_state = RX_WAIT_HEADER_0,
        .s_rx_cmd = 0,
        .s_rx_len = 0,
        .s_rx_crc = 0,
        .s_rx_crc_calc = 0,
        .s_rx_data_index = 0,
    },
    .sta_netif = NULL,
    .slot1            = {0},
    .slot2            = {0},
    .slot3            = {0},
};

#if MAKERHUB_WIFI_ENABLED
static makerhub_wifi_event_callbacks_t g_wifi_callbacks = {0};
static atomic_bool g_wifi_auto_softap = true;
static atomic_uint g_wifi_max_failures = 3;
static atomic_bool g_wifi_softap = MAKERHUB_WIFI_MODE == MAKERHUB_WIFI_MODE_SOFTAP;
static _Atomic makerhub_wifi_state_t g_wifi_state = MAKERHUB_WIFI_STOPPED;
#endif
#if MAKERHUB_WIFI_ENABLED || MAKERHUB_NTP_ENABLED
static atomic_bool g_wifi_ready = false;
#endif
static SemaphoreHandle_t g_state_mutex;
static SemaphoreHandle_t g_config_mutex;
static SemaphoreHandle_t g_ntp_mutex;

typedef struct {
    char ssid[MAKERHUB_WIFI_SSID_MAX_LEN + 1];
    char pass[MAKERHUB_WIFI_PASS_MAX_LEN + 1];
    char slot1[MAKERHUB_SLOT_MAX_LEN + 1];
    char slot2[MAKERHUB_SLOT_MAX_LEN + 1];
    char slot3[MAKERHUB_SLOT_MAX_LEN + 1];
} saved_config_t;
static saved_config_t g_config;
#if MAKERHUB_NTP_ENABLED
static bool g_ntp_started = false;
static atomic_bool g_ntp_synced = false;
static atomic_int g_ntp_timezone_seconds = 8 * 3600;
static _Atomic makerhub_ntp_state_t g_ntp_state = MAKERHUB_NTP_STATE_STOPPED;

static const char *g_ntp_servers[] = {
    "ntp.aliyun.com",
    "time.google.com",
    "time.cloudflare.com",
    "pool.ntp.org",
};
#endif


/* CRC-16/Modbus:
 * poly 0xA001, init 0xFFFF, reflect in/out, no xorout，范围 CMD..DATA
 */
static uint16_t crc16_update(uint16_t crc, const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i];
        for (int j = 0; j < 8; j++) {
            if (crc & 0x0001) {
                crc >>= 1;
                crc ^= 0xA001;
            } else {
                crc >>= 1;
            }
        }
    }
    return crc;
}


// One versioned NVS value keeps a multi-field update together. Legacy keys are
// read for compatibility until the first successful write of config_v1.
static esp_err_t save_wifi_and_custom_to_nvs(const saved_config_t *config)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE_NETCFG, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(h, NVS_KEY_CONFIG, config, sizeof(*config));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

static esp_err_t read_config_from_nvs(saved_config_t *config)
{
    memset(config, 0, sizeof(*config));
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE_NETCFG, NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;
    saved_config_t next = {0};
    char *values[] = {next.ssid, next.pass, next.slot1, next.slot2, next.slot3};
    const size_t sizes[] = {sizeof(next.ssid), sizeof(next.pass), sizeof(next.slot1), sizeof(next.slot2), sizeof(next.slot3)};
    size_t size = sizeof(next);
    err = nvs_get_blob(h, NVS_KEY_CONFIG, &next, &size);
    if (err == ESP_OK) {
        if (size != sizeof(next)) err = ESP_ERR_INVALID_SIZE;
        for (size_t i = 0; i < 5 && err == ESP_OK; ++i) {
            if (!memchr(values[i], '\0', sizes[i])) err = ESP_ERR_INVALID_ARG;
        }
    } else if (err == ESP_ERR_NVS_NOT_FOUND) {
        const char *keys[] = {NVS_KEY_WIFI_SSID, NVS_KEY_WIFI_PASS, NVS_KEY_SLOT1, NVS_KEY_SLOT2, NVS_KEY_SLOT3};
        for (size_t i = 0; i < 5; ++i) {
            size_t len = sizes[i];
            err = nvs_get_str(h, keys[i], values[i], &len);
            if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
            if (err != ESP_OK) break;
        }
    }
    nvs_close(h);
    if (err == ESP_OK) *config = next;
    return err;
}

esp_err_t makerhub_nvs_has_config(bool *has_config)
{
    if (!has_config) return ESP_ERR_INVALID_ARG;
    *has_config = false;
    if (!g_config_mutex) return ESP_ERR_INVALID_STATE;
    saved_config_t config;
    xSemaphoreTake(g_config_mutex, portMAX_DELAY);
    esp_err_t err = read_config_from_nvs(&config);
    xSemaphoreGive(g_config_mutex);
    if (err == ESP_OK) {
        *has_config = config.ssid[0] || config.pass[0] || config.slot1[0] || config.slot2[0] || config.slot3[0];
    }
    return err;
}

esp_err_t makerhub_nvs_clear_config(void)
{
    if (!g_config_mutex) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(g_config_mutex, portMAX_DELAY);
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE_NETCFG, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_erase_all(h);
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err == ESP_OK) memset(&g_config, 0, sizeof(g_config));
    xSemaphoreGive(g_config_mutex);
    return err;
}

#if MAKERHUB_NTP_ENABLED

static void ntp_time_sync_notification_cb(struct timeval *tv)
{
    time_t now = 0;
    struct tm utc_time = {0};

    time(&now);
    gmtime_r(&now, &utc_time);

    g_ntp_synced = true;
    g_ntp_state = MAKERHUB_NTP_STATE_SYNCED;

    ESP_LOGI(TAG,
             "NTP time synced: %04d-%02d-%02d %02d:%02d:%02d UTC",
             utc_time.tm_year + 1900,
             utc_time.tm_mon + 1,
             utc_time.tm_mday,
             utc_time.tm_hour,
             utc_time.tm_min,
             utc_time.tm_sec);
}

esp_err_t makerhub_ntp_start(void)
{
    if (!g_ntp_mutex || !g_wifi_ready
#if MAKERHUB_WIFI_ENABLED
        || g_wifi_softap
#endif
    ) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(g_ntp_mutex, portMAX_DELAY);
    g_ntp_state = MAKERHUB_NTP_STATE_SYNCING;
    esp_err_t err;
    if (g_ntp_started) {
        err = esp_netif_sntp_start();
    } else {
        esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG(g_ntp_servers[0]);
        config.sync_cb = ntp_time_sync_notification_cb;
        config.num_of_servers = sizeof(g_ntp_servers) / sizeof(g_ntp_servers[0]);
        if (config.num_of_servers > CONFIG_LWIP_SNTP_MAX_SERVERS) {
            config.num_of_servers = CONFIG_LWIP_SNTP_MAX_SERVERS;
        }
        for (size_t i = 0; i < config.num_of_servers; ++i) config.servers[i] = g_ntp_servers[i];
        err = esp_netif_sntp_init(&config);
        g_ntp_started = err == ESP_OK;
        if (err == ESP_OK) esp_sntp_set_sync_interval(MAKERHUB_NTP_SYNC_INTERVAL_MS);
    }
    if (err != ESP_OK) g_ntp_state = MAKERHUB_NTP_STATE_FAILED;
    xSemaphoreGive(g_ntp_mutex);
    return err;
}

bool makerhub_ntp_is_synced(void)
{
    return g_ntp_synced;
}

makerhub_ntp_state_t makerhub_ntp_get_state(void)
{
    return g_ntp_state;
}

esp_err_t makerhub_ntp_set_timezone(double timezone_hours)
{
    if (!isfinite(timezone_hours) || timezone_hours < -12.0 || timezone_hours > 14.0) {
        return ESP_ERR_INVALID_ARG;
    }

    g_ntp_timezone_seconds = (int)lround(timezone_hours * 3600.0);
    ESP_LOGI(TAG, "NTP timezone set to UTC%+.2f", makerhub_ntp_get_timezone());
    return ESP_OK;
}

double makerhub_ntp_get_timezone(void)
{
    return g_ntp_timezone_seconds / 3600.0;
}

esp_err_t makerhub_ntp_get_time(time_t *now, struct tm *utc_time)
{
    if (!now && !utc_time) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!g_ntp_synced) {
        return ESP_ERR_INVALID_STATE;
    }

    time_t current = 0;
    time(&current);

    if (now) {
        *now = current;
    }
    if (utc_time) {
        gmtime_r(&current, utc_time);
    }

    return ESP_OK;
}

esp_err_t makerhub_ntp_get_local_time(time_t *now, struct tm *local_time)
{
    if (!now && !local_time) return ESP_ERR_INVALID_ARG;
    time_t utc_now = 0;
    esp_err_t err = makerhub_ntp_get_time(&utc_now, NULL);
    if (err != ESP_OK) {
        return err;
    }

    time_t local_now = utc_now + g_ntp_timezone_seconds;
    if (now) {
        *now = utc_now;
    }
    if (local_time) {
        gmtime_r(&local_now, local_time);
    }

    return ESP_OK;
}

#else

esp_err_t makerhub_ntp_start(void)
{
    return ESP_ERR_NOT_SUPPORTED;
}

bool makerhub_ntp_is_synced(void)
{
    return false;
}

makerhub_ntp_state_t makerhub_ntp_get_state(void)
{
    return MAKERHUB_NTP_STATE_STOPPED;
}

esp_err_t makerhub_ntp_set_timezone(double timezone_hours)
{
    return ESP_ERR_NOT_SUPPORTED;
}

double makerhub_ntp_get_timezone(void)
{
    return 0.0;
}

esp_err_t makerhub_ntp_get_time(time_t *now, struct tm *utc_time)
{
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t makerhub_ntp_get_local_time(time_t *now, struct tm *local_time)
{
    return ESP_ERR_NOT_SUPPORTED;
}

#endif


#if MAKERHUB_WIFI_ENABLED

typedef struct {
    esp_event_base_t base;
    int32_t id;
    wifi_err_reason_t reason;
    esp_ip4_addr_t ip;
    uint8_t mac[6];
    uint16_t aid;
} wifi_message_t;
typedef struct {
    bool active;
    uint8_t mac[6];
    uint16_t aid;
    uint32_t ip;
    TickType_t last_operation;
} ap_client_t;
static QueueHandle_t g_wifi_events;
static esp_netif_t *g_ap_netif;
static ap_client_t g_ap_clients[4];
static SemaphoreHandle_t g_ap_clients_mutex;
static atomic_bool g_wifi_reconfigure;
static atomic_uint g_wifi_failures;
static bool g_wifi_started, g_wifi_starting, g_wifi_stopping, g_wifi_switch_pending, g_wifi_attempt;
static int64_t g_wifi_deadline, g_wifi_retry_at;
static int g_wifi_next_mode = MAKERHUB_WIFI_MODE;

void makerhub_wifi_set_auto_softap(bool enabled) { g_wifi_auto_softap = enabled; }
bool makerhub_wifi_get_auto_softap(void) { return g_wifi_auto_softap; }
esp_err_t makerhub_wifi_set_max_failures(unsigned count)
{
    if (!count || count > 255) return ESP_ERR_INVALID_ARG;
    g_wifi_max_failures = count;
    return ESP_OK;
}
unsigned makerhub_wifi_get_max_failures(void) { return g_wifi_max_failures; }
unsigned makerhub_wifi_get_failure_count(void) { return g_wifi_failures; }
makerhub_wifi_state_t makerhub_wifi_get_state(void) { return g_wifi_state; }
bool makerhub_wifi_is_softap(void) { return g_wifi_softap; }

static void wifi_set_state(makerhub_wifi_state_t state)
{
    g_wifi_state = state;
    ESP_LOGI(TAG, "Network state=%d failures=%u/%u", state,
             (unsigned)g_wifi_failures, (unsigned)g_wifi_max_failures);
}

void makerhub_wifi_note_activity(uint32_t ip)
{
    if (!g_ap_clients_mutex) return;
    xSemaphoreTake(g_ap_clients_mutex, portMAX_DELAY);
    for (size_t i = 0; i < 4; ++i) {
        if (g_ap_clients[i].active && g_ap_clients[i].ip == ip)
            g_ap_clients[i].last_operation = xTaskGetTickCount();
    }
    xSemaphoreGive(g_ap_clients_mutex);
}

static void wifi_clear_connection(void)
{
    g_wifi_ready = false;
    xSemaphoreTake(g_state_mutex, portMAX_DELAY);
    strcpy(g_comm_ctx.ip, "0.0.0.0");
    g_comm_ctx.ssid[0] = 0;
    xSemaphoreGive(g_state_mutex);
#if MAKERHUB_NTP_ENABLED
    xSemaphoreTake(g_ntp_mutex, portMAX_DELAY);
    if (g_ntp_started) { esp_netif_sntp_deinit(); g_ntp_started = false; }
    g_ntp_state = MAKERHUB_NTP_STATE_STOPPED;
    xSemaphoreGive(g_ntp_mutex);
#endif
}

// Driver callbacks only enqueue events. A single worker owns start/stop,
// retries and user callbacks; no blocking Wi-Fi work runs on the event loop.
static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    wifi_message_t message = {.base=base, .id=id};
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_STA_DISCONNECTED) {
            message.reason = ((wifi_event_sta_disconnected_t *)data)->reason;
        } else if (id == WIFI_EVENT_AP_STACONNECTED) {
            wifi_event_ap_staconnected_t *event = data;
            memcpy(message.mac, event->mac, 6); message.aid = event->aid;
        } else if (id == WIFI_EVENT_AP_STADISCONNECTED) {
            wifi_event_ap_stadisconnected_t *event = data;
            memcpy(message.mac, event->mac, 6);
        } else if (id != WIFI_EVENT_STA_START && id != WIFI_EVENT_STA_STOP &&
                   id != WIFI_EVENT_STA_CONNECTED && id != WIFI_EVENT_AP_START && id != WIFI_EVENT_AP_STOP) return;
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        message.ip = ((ip_event_got_ip_t *)data)->ip_info.ip;
    } else if (base == IP_EVENT && id == IP_EVENT_AP_STAIPASSIGNED) {
        ip_event_ap_staipassigned_t *event = data;
        memcpy(message.mac, event->mac, 6); message.ip = event->ip;
    } else if (base != IP_EVENT || id != IP_EVENT_STA_LOST_IP) return;
    // The worker never waits for the event loop; backpressure preserves STOP
    // ordering, so old disconnects cannot count against new credentials.
    xQueueSend(g_wifi_events, &message, portMAX_DELAY);
}

static esp_err_t wifi_start_mode(int mode)
{
    g_wifi_softap = mode == MAKERHUB_WIFI_MODE_SOFTAP;
    wifi_config_t config = {0};
    wifi_interface_t iface;
    if (g_wifi_softap) {
        iface = WIFI_IF_AP;
        uint8_t mac[6];
        ESP_RETURN_ON_ERROR(esp_wifi_get_mac(WIFI_IF_AP, mac), TAG, "AP MAC");
        snprintf((char *)config.ap.ssid, sizeof(config.ap.ssid),
                 MAKERHUB_SOFTAP_SSID_PREFIX "_%02X%02X", mac[4], mac[5]);
        config.ap.ssid_len = strlen((char *)config.ap.ssid);
        config.ap.channel = 1;
        config.ap.max_connection = 4;
        config.ap.authmode = WIFI_AUTH_OPEN;
        xSemaphoreTake(g_ap_clients_mutex, portMAX_DELAY);
        memset(g_ap_clients, 0, sizeof(g_ap_clients));
        xSemaphoreGive(g_ap_clients_mutex);
    } else {
        iface = WIFI_IF_STA;
        xSemaphoreTake(g_config_mutex, portMAX_DELAY);
        // Saved credentials win; keep compile-time defaults for legacy users.
        const char *ssid = g_config.ssid[0] ? g_config.ssid : STA_SSID;
        const char *pass = g_config.ssid[0] ? g_config.pass : STA_PASS;
        memcpy(config.sta.ssid, ssid, strnlen(ssid, sizeof(config.sta.ssid)));
        memcpy(config.sta.password, pass, strnlen(pass, sizeof(config.sta.password)));
        xSemaphoreGive(g_config_mutex);
        config.sta.threshold.authmode = config.sta.password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
        config.sta.pmf_cfg.capable = true;
        config.sta.failure_retry_cnt = 0; // One esp_wifi_connect call = one attempt.
    }
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(g_wifi_softap ? WIFI_MODE_AP : WIFI_MODE_STA), TAG, "mode");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(iface, &config), TAG, "config");
    wifi_set_state(MAKERHUB_WIFI_CONNECTING);
    esp_err_t err = esp_wifi_start();
    g_wifi_starting = err == ESP_OK;
    return err;
}

static void wifi_switch_mode(int mode)
{
    g_wifi_next_mode = mode;
    g_wifi_attempt = false;
    wifi_clear_connection();
    if (g_wifi_stopping) return; // The pending STOP will apply the newest request.
    if (g_wifi_starting) { g_wifi_switch_pending = true; return; }
    if (g_wifi_started) {
        g_wifi_stopping = true;
        esp_err_t err = esp_wifi_stop();
        if (err == ESP_OK) return; // Wait for STOP before applying the next config.
        g_wifi_stopping = false;
        ESP_LOGE(TAG, "Wi-Fi stop: %s", esp_err_to_name(err));
        wifi_set_state(MAKERHUB_WIFI_FAILED);
        return;
    }
    esp_err_t err = wifi_start_mode(mode);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi start: %s", esp_err_to_name(err));
        wifi_set_state(MAKERHUB_WIFI_FAILED);
    }
}

static void wifi_attempt_failed(wifi_err_reason_t reason)
{
    g_wifi_attempt = false;
    ++g_wifi_failures;
    wifi_clear_connection();
    ESP_LOGW(TAG, "STA attempt failed: reason=%u (%u/%u)", reason,
             (unsigned)g_wifi_failures, (unsigned)g_wifi_max_failures);
    if (g_wifi_failures >= g_wifi_max_failures) {
        wifi_set_state(MAKERHUB_WIFI_FAILED);
        if (g_wifi_auto_softap) wifi_switch_mode(MAKERHUB_WIFI_MODE_SOFTAP);
    }
    g_wifi_retry_at = esp_timer_get_time()/1000 + 1000;
    if (g_wifi_callbacks.on_connect_failed)
        g_wifi_callbacks.on_connect_failed(reason, g_wifi_callbacks.user_ctx);
}

#if MAKERHUB_WIFI_MODE == MAKERHUB_WIFI_MODE_HOST
static esp_err_t wifi_reload_from_nvs_and_reconnect(void)
{
    // Durable config already updated. Worker applies it without blocking UART ACK.
    g_wifi_reconfigure = true;
    return ESP_OK;
}
#endif

#if MAKERHUB_WIFI_SCAN_ENABLED
static void wifi_scan_update_cache(void)
{
    wifi_scan_config_t config = {0};
    if (esp_wifi_scan_start(&config, true) != ESP_OK) return;
    wifi_ap_record_t records[MAX_SCAN_AP] = {0};
    uint16_t count = MAX_SCAN_AP;
    if (esp_wifi_scan_get_ap_records(&count, records) != ESP_OK) return;
    xSemaphoreTake(g_state_mutex, portMAX_DELAY);
    g_comm_ctx.wifi_ap_count = count;
    for (unsigned i=0; i<count; ++i) {
        memcpy(g_comm_ctx.wifi_scan_list[i].ssid, records[i].ssid, 32);
        g_comm_ctx.wifi_scan_list[i].ssid[32] = 0;
        g_comm_ctx.wifi_scan_list[i].rssi = records[i].rssi;
    }
    g_comm_ctx.last_scan_ts_ms = esp_timer_get_time()/1000;
    xSemaphoreGive(g_state_mutex);
}
#endif

static void wifi_process_event(const wifi_message_t *m)
{
    if (m->base == WIFI_EVENT && (m->id == WIFI_EVENT_STA_STOP || m->id == WIFI_EVENT_AP_STOP)) {
        g_wifi_started = false;
        if (g_wifi_stopping) {
            g_wifi_stopping = false;
            wifi_switch_mode(g_wifi_next_mode);
        }
        return;
    }
    if (g_wifi_stopping) return;
    if (m->base == WIFI_EVENT && (m->id == WIFI_EVENT_STA_START || m->id == WIFI_EVENT_AP_START)) {
        g_wifi_starting = false;
        g_wifi_started = true;
        if (g_wifi_switch_pending) {
            g_wifi_switch_pending = false;
            wifi_switch_mode(g_wifi_next_mode);
            return;
        }
    }
    if (m->base == WIFI_EVENT && m->id == WIFI_EVENT_STA_START && !g_wifi_softap) {
        g_wifi_started = true;
        g_wifi_retry_at = 0;
    } else if (m->base == WIFI_EVENT && m->id == WIFI_EVENT_STA_CONNECTED && g_wifi_attempt) {
        if (g_wifi_callbacks.on_connected) g_wifi_callbacks.on_connected(g_wifi_callbacks.user_ctx);
    } else if (m->base == WIFI_EVENT && m->id == WIFI_EVENT_STA_DISCONNECTED && !g_wifi_softap) {
        if (g_wifi_ready) {
            wifi_clear_connection();
            g_wifi_failures = 0;
            wifi_set_state(MAKERHUB_WIFI_CONNECTING);
            g_wifi_retry_at = esp_timer_get_time()/1000 + 1000;
            if (g_wifi_callbacks.on_disconnected) g_wifi_callbacks.on_disconnected(g_wifi_callbacks.user_ctx);
        } else if (g_wifi_attempt) wifi_attempt_failed(m->reason);
    } else if (m->base == IP_EVENT && m->id == IP_EVENT_STA_GOT_IP && !g_wifi_softap &&
               (g_wifi_attempt || g_wifi_ready)) {
        g_wifi_attempt = false;
        g_wifi_failures = 0;
        char ip[16];
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&m->ip));
        wifi_ap_record_t ap = {0};
        esp_wifi_sta_get_ap_info(&ap);
        xSemaphoreTake(g_state_mutex, portMAX_DELAY);
        strcpy(g_comm_ctx.ip, ip);
        memcpy(g_comm_ctx.ssid, ap.ssid, 32); g_comm_ctx.ssid[32] = 0;
        xSemaphoreGive(g_state_mutex);
        g_wifi_ready = true;
        wifi_set_state(MAKERHUB_WIFI_CONNECTED);
        ESP_LOGI(TAG, "Got IP: %s", ip);
        makerhub_ntp_start();
        if (g_wifi_callbacks.on_got_ip) g_wifi_callbacks.on_got_ip(ip, g_wifi_callbacks.user_ctx);
    } else if (m->base == IP_EVENT && m->id == IP_EVENT_STA_LOST_IP && !g_wifi_softap && g_wifi_ready) {
        g_wifi_failures = 0;
        wifi_set_state(MAKERHUB_WIFI_CONNECTING);
        wifi_switch_mode(MAKERHUB_WIFI_MODE_HOST);
        if (g_wifi_callbacks.on_disconnected) g_wifi_callbacks.on_disconnected(g_wifi_callbacks.user_ctx);
    } else if (m->base == WIFI_EVENT && m->id == WIFI_EVENT_AP_START && g_wifi_softap) {
        g_wifi_started = true;
        esp_netif_ip_info_t info;
        esp_netif_get_ip_info(g_ap_netif, &info);
        wifi_config_t config;
        esp_wifi_get_config(WIFI_IF_AP, &config);
        char ip[16];
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&info.ip));
        xSemaphoreTake(g_state_mutex, portMAX_DELAY);
        strcpy(g_comm_ctx.ip, ip);
        memcpy(g_comm_ctx.ssid, config.ap.ssid, 32); g_comm_ctx.ssid[32] = 0;
        xSemaphoreGive(g_state_mutex);
        g_wifi_ready = true;
        wifi_set_state(MAKERHUB_WIFI_SOFTAP_READY);
        ESP_LOGI(TAG, "SoftAP ready: SSID=%s, URL=http://%s", config.ap.ssid, ip);
        if (g_wifi_callbacks.on_connected) g_wifi_callbacks.on_connected(g_wifi_callbacks.user_ctx);
        if (g_wifi_callbacks.on_got_ip) g_wifi_callbacks.on_got_ip(ip, g_wifi_callbacks.user_ctx);
    } else if (g_wifi_softap) {
        xSemaphoreTake(g_ap_clients_mutex, portMAX_DELAY);
        for (unsigned i=0; i<4; ++i) {
            ap_client_t *client = &g_ap_clients[i];
            if (m->base == WIFI_EVENT && m->id == WIFI_EVENT_AP_STACONNECTED && !client->active) {
                *client = (ap_client_t){.active=true, .aid=m->aid, .last_operation=xTaskGetTickCount()};
                memcpy(client->mac, m->mac, 6); break;
            }
            if (client->active && memcmp(client->mac, m->mac, 6)==0) {
                if (m->base == IP_EVENT && m->id == IP_EVENT_AP_STAIPASSIGNED) client->ip = m->ip.addr;
                if (m->base == WIFI_EVENT && m->id == WIFI_EVENT_AP_STADISCONNECTED) client->active = false;
            }
        }
        xSemaphoreGive(g_ap_clients_mutex);
    }
}

static void wifi_maintenance_task(void *arg)
{
    wifi_switch_mode(MAKERHUB_WIFI_MODE);
    for (;;) {
        wifi_message_t message;
        if (xQueueReceive(g_wifi_events, &message, pdMS_TO_TICKS(50))) wifi_process_event(&message);
        if (atomic_exchange(&g_wifi_reconfigure, false)) {
            g_wifi_failures = 0;
            wifi_set_state(MAKERHUB_WIFI_CONNECTING);
            wifi_switch_mode(MAKERHUB_WIFI_MODE_HOST);
        }
        int64_t now = esp_timer_get_time()/1000;
        if (!g_wifi_stopping && g_wifi_started && !g_wifi_softap && !g_wifi_ready) {
            if (g_wifi_state == MAKERHUB_WIFI_FAILED) {
                // Enabling fallback later also releases a previously failed STA.
                if (g_wifi_auto_softap) wifi_switch_mode(MAKERHUB_WIFI_MODE_SOFTAP);
            } else if (g_wifi_attempt && now >= g_wifi_deadline) {
                wifi_attempt_failed(WIFI_REASON_CONNECTION_FAIL);
                // Stop/start is also the event fence for a DHCP timeout.
                if (!g_wifi_stopping && g_wifi_state != MAKERHUB_WIFI_FAILED)
                    wifi_switch_mode(MAKERHUB_WIFI_MODE_HOST);
                else if (!g_wifi_stopping) esp_wifi_disconnect();
            } else if (!g_wifi_attempt && g_wifi_failures >= g_wifi_max_failures) {
                // A reduced runtime budget also applies before the next attempt.
                wifi_set_state(MAKERHUB_WIFI_FAILED);
                if (g_wifi_auto_softap) wifi_switch_mode(MAKERHUB_WIFI_MODE_SOFTAP);
            } else if (!g_wifi_attempt && now >= g_wifi_retry_at) {
#if MAKERHUB_WIFI_SCAN_ENABLED
                if (now - g_comm_ctx.last_scan_ts_ms >= MAKERHUB_WIFI_SCAN_INTERVAL_MS)
                    wifi_scan_update_cache();
#endif
                g_wifi_attempt = true;
                g_wifi_deadline = esp_timer_get_time()/1000 + 30000; // Includes DHCP.
                if (g_wifi_callbacks.on_connecting) g_wifi_callbacks.on_connecting(g_wifi_callbacks.user_ctx);
                esp_err_t err = esp_wifi_connect();
                if (err != ESP_OK) wifi_attempt_failed(WIFI_REASON_CONNECTION_FAIL);
            }
        }
#if MAKERHUB_SOFTAP_IDLE_MS > 0
        if (g_wifi_softap && g_wifi_ready) {
            xSemaphoreTake(g_ap_clients_mutex, portMAX_DELAY);
            for (unsigned i=0; i<4; ++i) {
                ap_client_t *client=&g_ap_clients[i];
                if (client->active && (TickType_t)(xTaskGetTickCount()-client->last_operation)>=pdMS_TO_TICKS(MAKERHUB_SOFTAP_IDLE_MS)) {
                    if (esp_wifi_deauth_sta(client->aid)==ESP_OK) client->active=false;
                }
            }
            xSemaphoreGive(g_ap_clients_mutex);
        }
#endif
    }
}

static void wifi_init(void)
{
    g_wifi_events = xQueueCreate(32, sizeof(wifi_message_t));
    g_ap_clients_mutex = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(g_wifi_events && g_ap_clients_mutex ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    g_comm_ctx.sta_netif = esp_netif_create_default_wifi_sta();
    g_ap_netif = esp_netif_create_default_wifi_ap();
    ESP_ERROR_CHECK(g_comm_ctx.sta_netif && g_ap_netif ? ESP_OK : ESP_ERR_NO_MEM);
    // Default AP netif provides DHCP at 192.168.4.1/24.
    wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&config));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(xTaskCreate(wifi_maintenance_task, "wifi_maintenance", 6144, NULL, 4, NULL)==pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
}

void makerhub_wifi_set_event_callbacks(const makerhub_wifi_event_callbacks_t *callbacks)
{
    g_wifi_callbacks = callbacks ? *callbacks : (makerhub_wifi_event_callbacks_t){0};
}
bool wifi_is_connected(void) { return g_wifi_ready; }
bool wifi_wait_connected(int timeout_ms)
{
    TickType_t start = xTaskGetTickCount();
    while (!g_wifi_ready) {
        if (timeout_ms >= 0 && (TickType_t)(xTaskGetTickCount()-start)>=pdMS_TO_TICKS(timeout_ms)) return false;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return true;
}
void wifi_get_ip(char *ip, size_t size)
{
    if (!ip || !size) return;
    if (!g_state_mutex) { snprintf(ip, size, "0.0.0.0"); return; }
    xSemaphoreTake(g_state_mutex, portMAX_DELAY);
    snprintf(ip, size, "%s", g_comm_ctx.ip);
    xSemaphoreGive(g_state_mutex);
}
#endif

static void uart_send_json_line(char *json_str)
{
    if (!json_str || !json_str[0]) return;
    size_t len = strlen(json_str);
    // cJSON owns len+1 writable bytes. Send one complete line through the same
    // VFS write lock as console logs, otherwise logs can split a JSON response.
    json_str[len] = '\n';
#if defined(CONFIG_ESP_CONSOLE_UART_NUM)
    if (CONFIG_ESP_CONSOLE_UART_NUM == UART_PORT) {
        write(fileno(stdout), json_str, len + 1);
    } else
#endif
    {
        uart_write_bytes(UART_PORT, json_str, len + 1);
    }
    json_str[len] = '\0';
}

static void send_config_ack(int seq, esp_err_t err, const char *message)
{
    cJSON *ack = cJSON_CreateObject();
    if (!ack) return;
    cJSON_AddNumberToObject(ack, "ver", 1);
    cJSON_AddStringToObject(ack, "msg_type", "config_update_ack");
    cJSON_AddNumberToObject(ack, "seq", seq);
    cJSON *result = cJSON_AddObjectToObject(ack, "result");
    if (!result) { cJSON_Delete(ack); return; }
    cJSON_AddStringToObject(result, "status", err == ESP_OK ? "ok" : "error");
    cJSON_AddNumberToObject(result, "error_code", err);
    cJSON_AddStringToObject(result, "error_msg", message);
    char *json = cJSON_PrintUnformatted(ack);
    if (json) { uart_send_json_line(json); cJSON_free(json); }
    cJSON_Delete(ack);
}

static bool copy_config_string(const cJSON *object, const char *key, char *dest, size_t capacity)
{
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!value) return true; // Missing fields preserve their saved values.
    if (!cJSON_IsString(value) || strlen(value->valuestring) >= capacity) return false;
    memset(dest, 0, capacity);
    strcpy(dest, value->valuestring);
    return true;
}

static bool valid_wifi_password(const char *password)
{
    size_t len = strlen(password);
    if (len == 0 || (len >= 8 && len <= 63)) return true;
    if (len != 64) return false;
    for (size_t i = 0; i < len; ++i) {
        if (!((password[i] >= '0' && password[i] <= '9') ||
              (password[i] >= 'a' && password[i] <= 'f') ||
              (password[i] >= 'A' && password[i] <= 'F'))) return false;
    }
    return true;
}

static void handle_config_update(const uint8_t *data, uint16_t len)
{
    // Require one complete JSON object; reject trailing garbage and embedded NULs.
    char *json = malloc((size_t)len + 1);
    if (!json) { send_config_ack(0, ESP_ERR_NO_MEM, "out_of_memory"); return; }
    memcpy(json, data, len); json[len] = '\0';
    const char *end = NULL;
    cJSON *root = cJSON_ParseWithLengthOpts(json, (size_t)len + 1, &end, true);
    if (!cJSON_IsObject(root) || end != json + len) {
        cJSON_Delete(root); free(json);
        send_config_ack(0, ESP_ERR_INVALID_ARG, "invalid_json"); return;
    }
    int seq = 0;
    cJSON *seq_item = cJSON_GetObjectItemCaseSensitive(root, "seq");
    if (cJSON_IsNumber(seq_item)) seq = seq_item->valueint;
    cJSON *config = cJSON_GetObjectItemCaseSensitive(root, "config");
    cJSON *wifi = cJSON_GetObjectItemCaseSensitive(config, "wifi");
    cJSON *custom = cJSON_GetObjectItemCaseSensitive(config, "custom_data");
    xSemaphoreTake(g_config_mutex, portMAX_DELAY);
    saved_config_t next = g_config;
    bool valid = cJSON_IsObject(config) && (wifi || custom) &&
                 (!wifi || cJSON_IsObject(wifi)) && (!custom || cJSON_IsObject(custom));
    if (valid && wifi) {
        valid = copy_config_string(wifi, "ssid", next.ssid, sizeof(next.ssid)) &&
                copy_config_string(wifi, "password", next.pass, sizeof(next.pass)) &&
                next.ssid[0] && valid_wifi_password(next.pass);
    }
    if (valid && custom) {
        valid = copy_config_string(custom, "slot1", next.slot1, sizeof(next.slot1)) &&
                copy_config_string(custom, "slot2", next.slot2, sizeof(next.slot2)) &&
                copy_config_string(custom, "slot3", next.slot3, sizeof(next.slot3));
    }
    bool wifi_changed = strcmp(next.ssid, g_config.ssid) || strcmp(next.pass, g_config.pass);
    esp_err_t err = valid ? ESP_OK : ESP_ERR_INVALID_ARG;
    if (valid && memcmp(&next, &g_config, sizeof(next)) != 0) {
        err = save_wifi_and_custom_to_nvs(&next);
        if (err == ESP_OK) g_config = next;
    }
    xSemaphoreGive(g_config_mutex);
    const char *message = err == ESP_OK ? "" : (valid ? "nvs_save_failed" : "invalid_config");
#if MAKERHUB_WIFI_ENABLED && MAKERHUB_WIFI_MODE == MAKERHUB_WIFI_MODE_HOST
    if (err == ESP_OK && wifi && (wifi_changed || g_wifi_state == MAKERHUB_WIFI_FAILED || g_wifi_softap)) {
        err = wifi_reload_from_nvs_and_reconnect();
        if (err != ESP_OK) message = "saved_but_wifi_apply_failed";
    }
#else
    (void)wifi_changed;
#endif
    send_config_ack(seq, err, message);
    cJSON_Delete(root); free(json);
}

static void handle_status_request(const uint8_t *data, uint16_t len)
{
    int seq = 0;
    char *json = malloc(len + 1);
    if (!json) return;
    memcpy(json, data, len);
    json[len] = '\0';

    cJSON *root = cJSON_Parse(json);
    if (root) {
        cJSON *seq_item = cJSON_GetObjectItem(root, "seq");
        if (cJSON_IsNumber(seq_item)) seq = seq_item->valueint;
        cJSON_Delete(root);
    }
    free(json);

    size_t heap_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t heap_total = heap_caps_get_total_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t heap_used = heap_total - heap_free;

    size_t psram_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    size_t psram_free  = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    size_t psram_used  = (psram_total > 0) ? (psram_total - psram_free) : 0;

    // 构造 device_status JSON
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddNumberToObject(obj, "ver", 1);
    cJSON_AddStringToObject(obj, "msg_type", "device_status");
    cJSON_AddNumberToObject(obj, "seq", seq);

    cJSON *data_obj = cJSON_CreateObject();

    cJSON *ram = cJSON_CreateObject();
    cJSON_AddNumberToObject(ram, "total", (double)heap_total);
    cJSON_AddNumberToObject(ram, "free",  (double)heap_free);
    cJSON_AddNumberToObject(ram, "used",  (double)heap_used);
    cJSON_AddStringToObject(ram, "unit", "bytes");
    cJSON_AddItemToObject(data_obj, "ram", ram);

    cJSON *psram = cJSON_CreateObject();
    cJSON_AddNumberToObject(psram, "total", (double)psram_total);
    cJSON_AddNumberToObject(psram, "free",  (double)psram_free);
    cJSON_AddNumberToObject(psram, "used",  (double)psram_used);
    cJSON_AddStringToObject(psram, "unit", "bytes");
    cJSON_AddItemToObject(data_obj, "psram", psram);

    cJSON *cpu = cJSON_CreateObject();
    // Protocol requires a numeric value. CPU sampling is intentionally disabled.
    cJSON_AddNumberToObject(cpu, "usage_pct", 0);
    cJSON_AddBoolToObject(cpu, "available", false);
    cJSON_AddItemToObject(data_obj, "cpu", cpu);

    cJSON *net = cJSON_CreateObject();
    xSemaphoreTake(g_state_mutex, portMAX_DELAY);
#if MAKERHUB_WIFI_ENABLED
    cJSON_AddStringToObject(net,
                            "state",
                            g_wifi_ready ? "connected" : "disconnected");
    cJSON_AddStringToObject(net, "mode", g_wifi_softap ? "softap" : "sta");
    cJSON_AddNumberToObject(net, "connection_state", g_wifi_state);
    cJSON_AddNumberToObject(net, "failures", g_wifi_failures);
    cJSON_AddNumberToObject(net, "max_failures", g_wifi_max_failures);
    cJSON_AddBoolToObject(net, "auto_softap", g_wifi_auto_softap);
    cJSON_AddStringToObject(net, "ip",   g_comm_ctx.ip);
    cJSON_AddStringToObject(net, "ssid", g_comm_ctx.ssid);

  #if MAKERHUB_WIFI_SCAN_ENABLED
    // 使用异步任务维护的缓存
    cJSON *scan_arr = cJSON_CreateArray();
    for (int i = 0; i < g_comm_ctx.wifi_ap_count && i < MAX_SCAN_AP; ++i) {
        cJSON *ap = cJSON_CreateObject();
        cJSON_AddStringToObject(ap, "ssid", g_comm_ctx.wifi_scan_list[i].ssid);
        cJSON_AddNumberToObject(ap, "rssi", g_comm_ctx.wifi_scan_list[i].rssi);
        cJSON_AddItemToArray(scan_arr, ap);
    }
    cJSON_AddItemToObject(net, "scan_list", scan_arr);
  #else
    // 扫描功能关闭时，scan_list 为空数组
    cJSON_AddItemToObject(net, "scan_list", cJSON_CreateArray());
  #endif

#else
    // WiFi 总开关关闭时
    cJSON_AddStringToObject(net, "state", "disabled");
    cJSON_AddStringToObject(net, "ip",   "0.0.0.0");
    cJSON_AddStringToObject(net, "ssid", "");
    cJSON_AddItemToObject(net, "scan_list", cJSON_CreateArray());
#endif


    xSemaphoreGive(g_state_mutex);
    cJSON_AddItemToObject(data_obj, "network", net);
    cJSON *custom = cJSON_AddObjectToObject(data_obj, "custom_data");
    xSemaphoreTake(g_config_mutex, portMAX_DELAY);
    cJSON_AddStringToObject(custom, "slot1", g_config.slot1);
    cJSON_AddStringToObject(custom, "slot2", g_config.slot2);
    cJSON_AddStringToObject(custom, "slot3", g_config.slot3);
    xSemaphoreGive(g_config_mutex);
    cJSON_AddNumberToObject(data_obj, "uptime_ms", (double)(esp_timer_get_time() / 1000));
    cJSON_AddBoolToObject(data_obj, "ntp_synced", makerhub_ntp_is_synced());
    cJSON_AddItemToObject(obj, "data", data_obj);

    char *out = cJSON_PrintUnformatted(obj);
    if (out) {
        // Device -> PC: JSON + '\n'
        uart_send_json_line(out);
        cJSON_free(out);
    }
    cJSON_Delete(obj);
}

static void protocol_reset_state(void)
{
    g_comm_ctx.makerhub_protocol.s_rx_state = RX_WAIT_HEADER_0;
    g_comm_ctx.makerhub_protocol.s_rx_cmd = 0;
    g_comm_ctx.makerhub_protocol.s_rx_len = 0;
    g_comm_ctx.makerhub_protocol.s_rx_crc = 0;
    g_comm_ctx.makerhub_protocol.s_rx_crc_calc = 0;
    g_comm_ctx.makerhub_protocol.s_rx_data_index = 0;
}

static void protocol_handle_frame(uint8_t cmd, const uint8_t *data, uint16_t len)
{
    switch (cmd) {
    case CMD_CONFIG_UPDATE_PC2DEV:
        handle_config_update(data, len);
        break;
    case CMD_STATUS_REQUEST_PC2DEV:
        handle_status_request(data, len);
        break;
    default:
        ESP_LOGW(TAG, "Unknown CMD: 0x%02X", cmd);
        break;
    }
}

static void protocol_feed_byte(uint8_t byte)
{
    switch (g_comm_ctx.makerhub_protocol.s_rx_state) {
    case RX_WAIT_HEADER_0:
        if (byte == FRAME_HEADER_0) {
            g_comm_ctx.makerhub_protocol.s_rx_state = RX_WAIT_HEADER_1;
        }
        break;
    case RX_WAIT_HEADER_1:
        if (byte == FRAME_HEADER_1) {
            g_comm_ctx.makerhub_protocol.s_rx_state = RX_WAIT_CMD;
        } else {
            g_comm_ctx.makerhub_protocol.s_rx_state = byte == FRAME_HEADER_0 ? RX_WAIT_HEADER_1 : RX_WAIT_HEADER_0;
        }
        break;
    case RX_WAIT_CMD:
        g_comm_ctx.makerhub_protocol.s_rx_cmd = byte;
        g_comm_ctx.makerhub_protocol.s_rx_state = RX_WAIT_LEN_L;
        break;
    case RX_WAIT_LEN_L:
        g_comm_ctx.makerhub_protocol.s_rx_len = byte;
        g_comm_ctx.makerhub_protocol.s_rx_state = RX_WAIT_LEN_H;
        break;
    case RX_WAIT_LEN_H:
        g_comm_ctx.makerhub_protocol.s_rx_len |= ((uint16_t)byte << 8);
        if (g_comm_ctx.makerhub_protocol.s_rx_len > UART_FRAME_MAX_DATA) {
            ESP_LOGW(TAG, "Frame data too long: %u", g_comm_ctx.makerhub_protocol.s_rx_len);
            protocol_reset_state();
        } else {
            g_comm_ctx.makerhub_protocol.s_rx_data_index = 0;
            g_comm_ctx.makerhub_protocol.s_rx_state = (g_comm_ctx.makerhub_protocol.s_rx_len == 0) ? RX_WAIT_CRC_L : RX_WAIT_DATA;
        }
        break;
    case RX_WAIT_DATA:
        g_comm_ctx.makerhub_protocol.s_rx_data_buf[g_comm_ctx.makerhub_protocol.s_rx_data_index++] = byte;
        if (g_comm_ctx.makerhub_protocol.s_rx_data_index >= g_comm_ctx.makerhub_protocol.s_rx_len) {
            g_comm_ctx.makerhub_protocol.s_rx_state = RX_WAIT_CRC_L;
        }
        break;
    case RX_WAIT_CRC_L:
        g_comm_ctx.makerhub_protocol.s_rx_crc = byte;
        g_comm_ctx.makerhub_protocol.s_rx_state = RX_WAIT_CRC_H;
        break;
    case RX_WAIT_CRC_H:
        g_comm_ctx.makerhub_protocol.s_rx_crc |= ((uint16_t)byte << 8);

        // 计算 CRC: CMD + LEN_L + LEN_H + DATA
        {
            uint8_t header[] = {g_comm_ctx.makerhub_protocol.s_rx_cmd,
                g_comm_ctx.makerhub_protocol.s_rx_len & 0xff,
                g_comm_ctx.makerhub_protocol.s_rx_len >> 8};
            uint16_t crc = crc16_update(0xffff, header, sizeof(header));
            g_comm_ctx.makerhub_protocol.s_rx_crc_calc = crc16_update(crc,
                g_comm_ctx.makerhub_protocol.s_rx_data_buf, g_comm_ctx.makerhub_protocol.s_rx_len);
        }

        if (g_comm_ctx.makerhub_protocol.s_rx_crc_calc == g_comm_ctx.makerhub_protocol.s_rx_crc) {
            protocol_handle_frame(g_comm_ctx.makerhub_protocol.s_rx_cmd, g_comm_ctx.makerhub_protocol.s_rx_data_buf, g_comm_ctx.makerhub_protocol.s_rx_len);
        } else {
            ESP_LOGW(TAG, "CRC error: recv=0x%04X calc=0x%04X", g_comm_ctx.makerhub_protocol.s_rx_crc, g_comm_ctx.makerhub_protocol.s_rx_crc_calc);
        }
        protocol_reset_state();
        break;
    default:
        protocol_reset_state();
        break;
    }
}

static void uart_protocol_task(void *arg)
{
    uint8_t buf[128];
    TickType_t last_rx = xTaskGetTickCount();

    while (1) {
        int len = uart_read_bytes(UART_PORT, buf, sizeof(buf), pdMS_TO_TICKS(100));
        if ((TickType_t)(xTaskGetTickCount() - last_rx) >= pdMS_TO_TICKS(1000)) protocol_reset_state();
        if (len > 0) {
            last_rx = xTaskGetTickCount();
            for (int i = 0; i < len; i++) {
                protocol_feed_byte(buf[i]);
            }
        }
    }
}

static void uart_protocol_init(void)
{
    uart_config_t uart_config = {
        .baud_rate = UART_BAUD_RATE,
        .data_bits = UART_DATA_8_BITS,
        .parity    = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_param_config(UART_PORT, &uart_config));
    // 使用芯片默认 UART0 引脚；若需要自定义，可 uart_set_pin().
    ESP_ERROR_CHECK(uart_driver_install(UART_PORT, UART_RX_BUF_SIZE, 0, 0, NULL, 0));

    protocol_reset_state();
    BaseType_t ret = xTaskCreate(uart_protocol_task, "uart_protocol_task", 6144, NULL, 5, NULL);
    ESP_ERROR_CHECK(ret == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_LOGI(TAG, "UART protocol on UART0 @ %d 8N1 ready", UART_BAUD_RATE);
}


void makerhub_init(void)
{
    static bool initialized = false;
    if (initialized) return;
    g_state_mutex = xSemaphoreCreateMutex();
    g_config_mutex = xSemaphoreCreateMutex();
    g_ntp_mutex = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(g_state_mutex && g_config_mutex && g_ntp_mutex ? ESP_OK : ESP_ERR_NO_MEM);
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    ret = read_config_from_nvs(&g_config);
    if (ret != ESP_OK) ESP_LOGW(TAG, "Config load failed: %s", esp_err_to_name(ret));

    uart_protocol_init(); // Device information stays available before networking starts.
#if MAKERHUB_WIFI_ENABLED
    wifi_init();
#endif
    initialized = true;
}

#if !MAKERHUB_WIFI_ENABLED
void makerhub_wifi_note_activity(uint32_t ip)
{
    (void)ip;
}
#endif
