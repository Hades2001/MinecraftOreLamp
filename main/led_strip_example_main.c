/*
 * SPDX-FileCopyrightText: 2021-2024 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "esp_system.h"
#include "esp_log.h"
#include "esp_event.h"
#include "nvs_flash.h"

#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_mac.h"

#include "esp_http_server.h"

#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/rmt_tx.h"

#include "driver/uart.h"
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "cJSON.h"

#define RMT_LED_STRIP_RESOLUTION_HZ 10000000 // 10MHz resolution, 1 tick = 0.1us (led strip needs a high resolution)
#define RMT_LED_STRIP_GPIO_NUM      13

#define EXAMPLE_LED_NUMBERS         8

#define EXAMPLE_FRAME_DURATION_MS   20
#define EXAMPLE_ANGLE_INC_FRAME     0.02
#define EXAMPLE_ANGLE_INC_LED       0.3

#define STA_SSID              "CMCC-SORZ"
#define STA_PASS              "666999..."

/* ==== UART0 protocol config ==== */
#define UART_PORT              UART_NUM_0
#define UART_BAUD_RATE         115200
#define UART_RX_BUF_SIZE       2048
#define UART_FRAME_MAX_DATA    1024   // LENGTH 最大 1024 字节:contentReference[oaicite:3]{index=3}

/* Serial frame header & CMDs */
#define FRAME_HEADER_0         0xAA
#define FRAME_HEADER_1         0x55

#define CMD_CONFIG_UPDATE_PC2DEV   0x01
#define CMD_STATUS_REQUEST_PC2DEV  0x02
#define CMD_DEVICE_STATUS_DEV2PC   0x11
#define CMD_CONFIG_UPDATE_ACK_DEV2PC 0x12
#define CMD_ERROR_REPORT_DEV2PC    0x7F

/* NVS namespace & keys */
#define NVS_NAMESPACE_NETCFG   "netcfg"
#define NVS_KEY_WIFI_SSID      "wifi_ssid"
#define NVS_KEY_WIFI_PASS      "wifi_pass"
#define NVS_KEY_SLOT1          "slot1"
#define NVS_KEY_SLOT2          "slot2"
#define NVS_KEY_SLOT3          "slot3"

static esp_netif_t *s_sta_netif = NULL;


extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[]   asm("_binary_index_html_end");

extern const uint8_t diamond_png_start[]   asm("_binary_diamond_png_start");
extern const uint8_t diamond_png_end[]     asm("_binary_diamond_png_end");
extern const uint8_t redstone_png_start[]  asm("_binary_redstone_png_start");
extern const uint8_t redstone_png_end[]    asm("_binary_redstone_png_end");
extern const uint8_t iron_png_start[]      asm("_binary_iron_png_start");
extern const uint8_t iron_png_end[]        asm("_binary_iron_png_end");
extern const uint8_t gold_png_start[]      asm("_binary_gold_png_start");
extern const uint8_t gold_png_end[]        asm("_binary_gold_png_end");

static const char *TAG = "example";

static uint8_t led_strip_pixels[EXAMPLE_LED_NUMBERS * 4];

static const rmt_symbol_word_t ws2812_zero = {
    .level0 = 1,
    .duration0 = 0.3 * RMT_LED_STRIP_RESOLUTION_HZ / 1000000, // T0H=0.3us
    .level1 = 0,
    .duration1 = 0.9 * RMT_LED_STRIP_RESOLUTION_HZ / 1000000, // T0L=0.9us
};

static const rmt_symbol_word_t ws2812_one = {
    .level0 = 1,
    .duration0 = 0.9 * RMT_LED_STRIP_RESOLUTION_HZ / 1000000, // T1H=0.9us
    .level1 = 0,
    .duration1 = 0.3 * RMT_LED_STRIP_RESOLUTION_HZ / 1000000, // T1L=0.3us
};

//reset defaults to 50uS
static const rmt_symbol_word_t ws2812_reset = {
    .level0 = 1,
    .duration0 = RMT_LED_STRIP_RESOLUTION_HZ / 1000000 * 50 / 2,
    .level1 = 0,
    .duration1 = RMT_LED_STRIP_RESOLUTION_HZ / 1000000 * 50 / 2,
};

static size_t encoder_callback(const void *data, size_t data_size,
                               size_t symbols_written, size_t symbols_free,
                               rmt_symbol_word_t *symbols, bool *done, void *arg)
{
    // We need a minimum of 8 symbol spaces to encode a byte. We only
    // need one to encode a reset, but it's simpler to simply demand that
    // there are 8 symbol spaces free to write anything.
    if (symbols_free < 8) {
        return 0;
    }

    // We can calculate where in the data we are from the symbol pos.
    // Alternatively, we could use some counter referenced by the arg
    // parameter to keep track of this.
    size_t data_pos = symbols_written / 8;
    uint8_t *data_bytes = (uint8_t*)data;
    if (data_pos < data_size) {
        // Encode a byte
        size_t symbol_pos = 0;
        for (int bitmask = 0x80; bitmask != 0; bitmask >>= 1) {
            if (data_bytes[data_pos]&bitmask) {
                symbols[symbol_pos++] = ws2812_one;
            } else {
                symbols[symbol_pos++] = ws2812_zero;
            }
        }
        // We're done; we should have written 8 symbols.
        return symbol_pos;
    } else {
        //All bytes already are encoded.
        //Encode the reset, and we're done.
        symbols[0] = ws2812_reset;
        *done = 1; //Indicate end of the transaction.
        return 1; //we only wrote one symbol
    }
}

//static led_strip_handle_t g_strip = NULL;

rmt_channel_handle_t led_chan = NULL;
rmt_encoder_handle_t simple_encoder = NULL;
rmt_transmit_config_t tx_config;

static void ore_set_rgb(uint8_t r, uint8_t g, uint8_t b, uint8_t w)
{
    //if (!g_strip) {
    //    return;
    //}
    //led_strip_set_pixel(g_strip, 0, r, g, b);
    //led_strip_refresh(g_strip);
    ESP_LOGI(TAG, "Set RGBW: R=%u G=%u B=%u W=%u", r, g, b, w);
        for (int led = 0; led < EXAMPLE_LED_NUMBERS; led++) {
            led_strip_pixels[led * 4 + 0] = g;
            led_strip_pixels[led * 4 + 1] = r;
            led_strip_pixels[led * 4 + 2] = b;
            led_strip_pixels[led * 4 + 3] = w;
        }
        // Flush RGB values to LEDs
        ESP_ERROR_CHECK(rmt_transmit(led_chan, simple_encoder, led_strip_pixels, sizeof(led_strip_pixels), &tx_config));
        ESP_ERROR_CHECK(rmt_tx_wait_all_done(led_chan, portMAX_DELAY));
}

static void led_strip_init(void)
{
    ESP_LOGI(TAG, "Create RMT TX channel");
    
    rmt_tx_channel_config_t tx_chan_config = {
        .clk_src = RMT_CLK_SRC_DEFAULT, // select source clock
        .gpio_num = RMT_LED_STRIP_GPIO_NUM,
        .mem_block_symbols = 64, // increase the block size can make the LED less flickering
        .resolution_hz = RMT_LED_STRIP_RESOLUTION_HZ,
        .trans_queue_depth = 4, // set the number of transactions that can be pending in the background
    };
    ESP_ERROR_CHECK(rmt_new_tx_channel(&tx_chan_config, &led_chan));

    ESP_LOGI(TAG, "Create simple callback-based encoder");
    
    const rmt_simple_encoder_config_t simple_encoder_cfg = {
        .callback = encoder_callback
        //Note we don't set min_chunk_size here as the default of 64 is good enough.
    };
    ESP_ERROR_CHECK(rmt_new_simple_encoder(&simple_encoder_cfg, &simple_encoder));

    ESP_LOGI(TAG, "Enable RMT TX channel");
    ESP_ERROR_CHECK(rmt_enable(led_chan));

    ESP_LOGI(TAG, "Start LED rainbow chase");
    tx_config.loop_count = 0;

    // 默认上电显示钻石矿色 #00ffff
    ore_set_rgb(0x00, 0xff, 0xff, 0x00);
}

/* CRC-16/Modbus:
 * poly 0xA001, init 0xFFFF, reflect in/out, no xorout，范围 CMD..DATA:contentReference[oaicite:4]{index=4}
 */
static uint16_t crc16_modbus(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFF;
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

static esp_err_t load_wifi_config_from_nvs(char *ssid, size_t ssid_size,
    char *pass, size_t pass_size,
    bool *has_config)
{
    *has_config = false;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE_NETCFG, NVS_READONLY, &h);
    if (err != ESP_OK) {
    return err;
    }

    size_t len_ssid = ssid_size;
    size_t len_pass = pass_size;
    err = nvs_get_str(h, NVS_KEY_WIFI_SSID, ssid, &len_ssid);
    if (err != ESP_OK) {
    nvs_close(h);
    return err;
    }
    err = nvs_get_str(h, NVS_KEY_WIFI_PASS, pass, &len_pass);
    if (err != ESP_OK) {
    nvs_close(h);
    return err;
    }

    nvs_close(h);
    if (ssid[0] != '\0') {
    *has_config = true;
    }
    return ESP_OK;
}

static esp_err_t save_wifi_and_custom_to_nvs(const char *ssid, const char *pass,
      const char *slot1,
      const char *slot2,
      const char *slot3)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE_NETCFG, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;

    if (ssid) {
    err = nvs_set_str(h, NVS_KEY_WIFI_SSID, ssid);
    if (err != ESP_OK) goto out;
    }
    if (pass) {
    err = nvs_set_str(h, NVS_KEY_WIFI_PASS, pass);
    if (err != ESP_OK) goto out;
    }
    if (slot1) {
    err = nvs_set_str(h, NVS_KEY_SLOT1, slot1);
    if (err != ESP_OK) goto out;
    }
    if (slot2) {
    err = nvs_set_str(h, NVS_KEY_SLOT2, slot2);
    if (err != ESP_OK) goto out;
    }
    if (slot3) {
    err = nvs_set_str(h, NVS_KEY_SLOT3, slot3);
    if (err != ESP_OK) goto out;
    }

    err = nvs_commit(h);
    out:
    nvs_close(h);
    return err;
}

static void wifi_reload_from_nvs_and_reconnect(void)
{
    char ssid[32] = {0};
    char pass[64] = {0};
    bool has_config = false;
    if (load_wifi_config_from_nvs(ssid, sizeof(ssid), pass, sizeof(pass), &has_config) != ESP_OK || !has_config) {
        ESP_LOGW(TAG, "No Wi-Fi config in NVS when reloading.");
        return;
    }

    wifi_config_t wifi_config = { 0 };
    strncpy((char *)wifi_config.sta.ssid, ssid, sizeof(wifi_config.sta.ssid));
    strncpy((char *)wifi_config.sta.password, pass, sizeof(wifi_config.sta.password));
    wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    wifi_config.sta.pmf_cfg = (wifi_pmf_config_t){
        .capable = true,
        .required = false,
    };

    ESP_LOGI(TAG, "Reload Wi-Fi from NVS: SSID=%s", ssid);
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    esp_wifi_disconnect();
    esp_wifi_connect();
}




/* ==== Wi-Fi 事件处理（STA 模式） ==== */
static void wifi_event_handler(void *arg,
                               esp_event_base_t event_base,
                               int32_t event_id,
                               void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
        ESP_LOGI(TAG, "Wi-Fi STA start, connecting...");
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "Disconnected, retrying...");
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
        ESP_LOGI(TAG, "Open http://" IPSTR " in your browser",
                 IP2STR(&event->ip_info.ip));
    }
}

static void wifi_init_sta(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    s_sta_netif = esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT,
        ESP_EVENT_ANY_ID,
        &wifi_event_handler,
        NULL,
        NULL));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT,
        IP_EVENT_STA_GOT_IP,
        &wifi_event_handler,
        NULL,
        NULL));

    // Try load Wi-Fi config from NVS first
    char ssid[32] = {0};
    char pass[64] = {0};
    bool has_config = false;
    load_wifi_config_from_nvs(ssid, sizeof(ssid), pass, sizeof(pass), &has_config);

    wifi_config_t wifi_config = { 0 };

    if (has_config) {
        strncpy((char *)wifi_config.sta.ssid, ssid, sizeof(wifi_config.sta.ssid));
        strncpy((char *)wifi_config.sta.password, pass, sizeof(wifi_config.sta.password));
        ESP_LOGI(TAG, "Using Wi-Fi config from NVS: SSID=%s", ssid);
    } else {
        // fallback to compile-time default
        strncpy((char *)wifi_config.sta.ssid, STA_SSID, sizeof(wifi_config.sta.ssid));
        strncpy((char *)wifi_config.sta.password, STA_PASS, sizeof(wifi_config.sta.password));
        ESP_LOGI(TAG, "Using default Wi-Fi: SSID=%s", STA_SSID);
    }

    wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    wifi_config.sta.pmf_cfg = (wifi_pmf_config_t){
        .capable = true,
        .required = false,
    };

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "Wi-Fi STA init done.");
}

static void uart_send_frame(uint8_t cmd, const char *json_str)
{
    if (!json_str) return;
    uint16_t data_len = (uint16_t)strlen(json_str);

    if (data_len > UART_FRAME_MAX_DATA) {
        ESP_LOGW(TAG, "JSON too long, not sending");
        return;
    }

    uint8_t header[2] = { FRAME_HEADER_0, FRAME_HEADER_1 };
    uint8_t len_le[2] = { data_len & 0xFF, (data_len >> 8) & 0xFF };

    // CRC buffer: CMD + LENGTH(2B) + DATA
    uint8_t *crc_buf = malloc(1 + 2 + data_len);
    if (!crc_buf) return;
    crc_buf[0] = cmd;
    crc_buf[1] = len_le[0];
    crc_buf[2] = len_le[1];
    memcpy(&crc_buf[3], json_str, data_len);
    uint16_t crc = crc16_modbus(crc_buf, 3 + data_len);
    free(crc_buf);

    uint8_t crc_le[2] = { crc & 0xFF, (crc >> 8) & 0xFF };

    // 按帧格式发送:contentReference[oaicite:5]{index=5}
    uart_write_bytes(UART_PORT, (const char *)header, 2);
    uart_write_bytes(UART_PORT, (const char *)&cmd, 1);
    uart_write_bytes(UART_PORT, (const char *)len_le, 2);
    uart_write_bytes(UART_PORT, json_str, data_len);
    uart_write_bytes(UART_PORT, (const char *)crc_le, 2);
}

static void handle_config_update(const uint8_t *data, uint16_t len)
{
    // JSON 字符串复制并补 '\0'
    char *json = malloc(len + 1);
    if (!json) return;
    memcpy(json, data, len);
    json[len] = '\0';

    int seq = 0;
    const char *wifi_ssid = NULL;
    const char *wifi_pass = NULL;
    const char *slot1 = NULL;
    const char *slot2 = NULL;
    const char *slot3 = NULL;

    cJSON *root = cJSON_Parse(json);
    if (!root) {
        ESP_LOGW(TAG, "config_update: invalid JSON");
        free(json);
        return;
    }

    cJSON *seq_item = cJSON_GetObjectItem(root, "seq");
    if (cJSON_IsNumber(seq_item)) {
        seq = seq_item->valueint;
    }

    cJSON *config = cJSON_GetObjectItem(root, "config");
    if (cJSON_IsObject(config)) {
        cJSON *wifi = cJSON_GetObjectItem(config, "wifi");
        if (cJSON_IsObject(wifi)) {
            cJSON *ssid = cJSON_GetObjectItem(wifi, "ssid");
            cJSON *pass = cJSON_GetObjectItem(wifi, "password");
            if (cJSON_IsString(ssid) && ssid->valuestring) wifi_ssid = ssid->valuestring;
            if (cJSON_IsString(pass) && pass->valuestring) wifi_pass = pass->valuestring;
        }

        cJSON *custom = cJSON_GetObjectItem(config, "custom_data");
        if (cJSON_IsObject(custom)) {
            cJSON *s1 = cJSON_GetObjectItem(custom, "slot1");
            cJSON *s2 = cJSON_GetObjectItem(custom, "slot2");
            cJSON *s3 = cJSON_GetObjectItem(custom, "slot3");
            if (cJSON_IsString(s1) && s1->valuestring) slot1 = s1->valuestring;
            if (cJSON_IsString(s2) && s2->valuestring) slot2 = s2->valuestring;
            if (cJSON_IsString(s3) && s3->valuestring) slot3 = s3->valuestring;
        }
    }

    esp_err_t err = save_wifi_and_custom_to_nvs(wifi_ssid, wifi_pass, slot1, slot2, slot3);
    if (err == ESP_OK && wifi_ssid && wifi_pass) {
        wifi_reload_from_nvs_and_reconnect();
    }

    // 构造 ack JSON（CMD = 0x12）:contentReference[oaicite:6]{index=6}
    cJSON *ack = cJSON_CreateObject();
    cJSON_AddNumberToObject(ack, "ver", 1);
    cJSON_AddStringToObject(ack, "msg_type", "config_update_ack");
    cJSON_AddNumberToObject(ack, "seq", seq);

    cJSON *result = cJSON_CreateObject();
    cJSON_AddStringToObject(result, "status", (err == ESP_OK) ? "ok" : "error");
    cJSON_AddNumberToObject(result, "error_code", (err == ESP_OK) ? 0 : (int)err);
    cJSON_AddStringToObject(result, "error_msg", (err == ESP_OK) ? "" : "nvs_save_failed");
    cJSON_AddItemToObject(ack, "result", result);

    char *ack_str = cJSON_PrintUnformatted(ack);
    if (ack_str) {
        uart_send_frame(CMD_CONFIG_UPDATE_ACK_DEV2PC, ack_str);
        cJSON_free(ack_str);
    }

    cJSON_Delete(ack);
    cJSON_Delete(root);
    free(json);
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

    size_t heap_free = esp_get_free_heap_size();
    size_t heap_total = heap_caps_get_total_size(MALLOC_CAP_DEFAULT);
    size_t heap_used = heap_total - heap_free;

    size_t psram_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    size_t psram_free  = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    size_t psram_used  = (psram_total > 0) ? (psram_total - psram_free) : 0;

    char ip_str[16] = "0.0.0.0";
    char ssid_str[33] = {0};
    const char *state_str = "disconnected";

    if (s_sta_netif) {
        esp_netif_ip_info_t ip_info;
        if (esp_netif_get_ip_info(s_sta_netif, &ip_info) == ESP_OK &&
            ip_info.ip.addr != 0) {
            snprintf(ip_str, sizeof(ip_str), IPSTR, IP2STR(&ip_info.ip));
            state_str = "connected";
        }
    }

    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        strncpy(ssid_str, (const char *)ap.ssid, sizeof(ssid_str) - 1);
    }

    // 构造 device_status JSON:contentReference[oaicite:7]{index=7}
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
    cJSON_AddNumberToObject(cpu, "usage_pct", 0.0); // 简化处理
    cJSON_AddItemToObject(data_obj, "cpu", cpu);

    cJSON *net = cJSON_CreateObject();
    cJSON_AddStringToObject(net, "state", state_str);
    cJSON_AddStringToObject(net, "ip", ip_str);
    cJSON_AddStringToObject(net, "ssid", ssid_str);
    cJSON_AddItemToObject(data_obj, "network", net);

    cJSON_AddItemToObject(obj, "data", data_obj);

    char *out = cJSON_PrintUnformatted(obj);
    if (out) {
        uart_send_frame(CMD_DEVICE_STATUS_DEV2PC, out);
        cJSON_free(out);
    }
    cJSON_Delete(obj);
}

typedef enum {
    RX_WAIT_HEADER_0 = 0,
    RX_WAIT_HEADER_1,
    RX_WAIT_CMD,
    RX_WAIT_LEN_L,
    RX_WAIT_LEN_H,
    RX_WAIT_DATA,
    RX_WAIT_CRC_L,
    RX_WAIT_CRC_H
} rx_state_t;

static rx_state_t   s_rx_state = RX_WAIT_HEADER_0;
static uint8_t      s_rx_cmd = 0;
static uint16_t     s_rx_len = 0;
static uint16_t     s_rx_crc = 0;
static uint16_t     s_rx_crc_calc = 0;
static uint16_t     s_rx_data_index = 0;
static uint8_t      s_rx_data_buf[UART_FRAME_MAX_DATA];

static void protocol_reset_state(void)
{
    s_rx_state = RX_WAIT_HEADER_0;
    s_rx_cmd = 0;
    s_rx_len = 0;
    s_rx_crc = 0;
    s_rx_crc_calc = 0;
    s_rx_data_index = 0;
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
    switch (s_rx_state) {
    case RX_WAIT_HEADER_0:
        if (byte == FRAME_HEADER_0) {
            s_rx_state = RX_WAIT_HEADER_1;
        }
        break;
    case RX_WAIT_HEADER_1:
        if (byte == FRAME_HEADER_1) {
            s_rx_state = RX_WAIT_CMD;
        } else {
            s_rx_state = RX_WAIT_HEADER_0;
        }
        break;
    case RX_WAIT_CMD:
        s_rx_cmd = byte;
        s_rx_state = RX_WAIT_LEN_L;
        break;
    case RX_WAIT_LEN_L:
        s_rx_len = byte;
        s_rx_state = RX_WAIT_LEN_H;
        break;
    case RX_WAIT_LEN_H:
        s_rx_len |= ((uint16_t)byte << 8);
        if (s_rx_len > UART_FRAME_MAX_DATA) {
            ESP_LOGW(TAG, "Frame data too long: %u", s_rx_len);
            protocol_reset_state();
        } else {
            s_rx_data_index = 0;
            s_rx_state = (s_rx_len == 0) ? RX_WAIT_CRC_L : RX_WAIT_DATA;
        }
        break;
    case RX_WAIT_DATA:
        s_rx_data_buf[s_rx_data_index++] = byte;
        if (s_rx_data_index >= s_rx_len) {
            s_rx_state = RX_WAIT_CRC_L;
        }
        break;
    case RX_WAIT_CRC_L:
        s_rx_crc = byte;
        s_rx_state = RX_WAIT_CRC_H;
        break;
    case RX_WAIT_CRC_H:
        s_rx_crc |= ((uint16_t)byte << 8);

        // 计算 CRC: CMD + LEN_L + LEN_H + DATA
        {
            uint8_t *crc_buf = malloc(3 + s_rx_len);
            if (crc_buf) {
                crc_buf[0] = s_rx_cmd;
                crc_buf[1] = s_rx_len & 0xFF;
                crc_buf[2] = (s_rx_len >> 8) & 0xFF;
                memcpy(&crc_buf[3], s_rx_data_buf, s_rx_len);
                s_rx_crc_calc = crc16_modbus(crc_buf, 3 + s_rx_len);
                free(crc_buf);
            } else {
                s_rx_crc_calc = 0;
            }
        }

        if (s_rx_crc_calc == s_rx_crc) {
            protocol_handle_frame(s_rx_cmd, s_rx_data_buf, s_rx_len);
        } else {
            ESP_LOGW(TAG, "CRC error: recv=0x%04X calc=0x%04X", s_rx_crc, s_rx_crc_calc);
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

    while (1) {
        int len = uart_read_bytes(UART_PORT, buf, sizeof(buf), pdMS_TO_TICKS(100));
        if (len > 0) {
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
    uart_param_config(UART_PORT, &uart_config);
    // 使用芯片默认 UART0 引脚；若需要自定义，可 uart_set_pin().
    uart_driver_install(UART_PORT, UART_RX_BUF_SIZE, 0, 0, NULL, 0);

    protocol_reset_state();
    xTaskCreate(uart_protocol_task, "uart_protocol_task", 4096, NULL, 5, NULL);
    ESP_LOGI(TAG, "UART protocol on UART0 @ %d 8N1 ready", UART_BAUD_RATE);
}


/* ==== HTTP 处理函数 ==== */
static esp_err_t root_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req,
                    (const char *)index_html_start,
                    index_html_end - index_html_start);
    return ESP_OK;
}

static esp_err_t png_send(httpd_req_t *req,
                          const uint8_t *start,
                          const uint8_t *end)
{
    httpd_resp_set_type(req, "image/png");
    httpd_resp_set_hdr(req, "Cache-Control", "public, max-age=3600");
    httpd_resp_send(req, (const char *)start, end - start);
    return ESP_OK;
}

static esp_err_t diamond_png_handler(httpd_req_t *req)
{
    return png_send(req, diamond_png_start, diamond_png_end);
}
static esp_err_t redstone_png_handler(httpd_req_t *req)
{
    return png_send(req, redstone_png_start, redstone_png_end);
}
static esp_err_t iron_png_handler(httpd_req_t *req)
{
    return png_send(req, iron_png_start, iron_png_end);
}
static esp_err_t gold_png_handler(httpd_req_t *req)
{
    return png_send(req, gold_png_start, gold_png_end);
}

/* 统一颜色接口：/api/color?r=..&g=..&b=..  */
static esp_err_t color_get_handler(httpd_req_t *req)
{
    char query[64];
    uint8_t r = 0, g = 0, b = 0, w = 0;
    char buf[8];

    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        if (httpd_query_key_value(query, "r", buf, sizeof(buf)) == ESP_OK) {
            r = (uint8_t)atoi(buf);
        }
        if (httpd_query_key_value(query, "g", buf, sizeof(buf)) == ESP_OK) {
            g = (uint8_t)atoi(buf);
        }
        if (httpd_query_key_value(query, "b", buf, sizeof(buf)) == ESP_OK) {
            b = (uint8_t)atoi(buf);
        }
        if (httpd_query_key_value(query, "w", buf, sizeof(buf)) == ESP_OK) {
            w = (uint8_t)atoi(buf);
        }
        ore_set_rgb(r, g, b, w);
    } else {
        ESP_LOGW(TAG, "No query string for /api/color");
    }

    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req, "OK");
    return ESP_OK;
}


/* ==== 启动 HTTP Server ==== */
static httpd_handle_t start_webserver(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();   // 默认 80 端口
    httpd_handle_t server = NULL;

    if (httpd_start(&server, &config) == ESP_OK) {
        httpd_uri_t root = {
            .uri      = "/",
            .method   = HTTP_GET,
            .handler  = root_get_handler,
            .user_ctx = NULL
        };
        httpd_register_uri_handler(server, &root);

        httpd_uri_t diamond_png = {
            .uri = "/diamond.png",
            .method = HTTP_GET,
            .handler = diamond_png_handler,
            .user_ctx = NULL
        };
        httpd_uri_t redstone_png = {
            .uri = "/redstone.png",
            .method = HTTP_GET,
            .handler = redstone_png_handler,
            .user_ctx = NULL
        };
        httpd_uri_t iron_png = {
            .uri = "/iron.png",
            .method = HTTP_GET,
            .handler = iron_png_handler,
            .user_ctx = NULL
        };
        httpd_uri_t gold_png = {
            .uri = "/gold.png",
            .method = HTTP_GET,
            .handler = gold_png_handler,
            .user_ctx = NULL
        };
        httpd_register_uri_handler(server, &diamond_png);
        httpd_register_uri_handler(server, &redstone_png);
        httpd_register_uri_handler(server, &iron_png);
        httpd_register_uri_handler(server, &gold_png);

        httpd_uri_t color_api = {
            .uri = "/api/color",
            .method = HTTP_GET,
            .handler = color_get_handler,
            .user_ctx = NULL
        };
        httpd_register_uri_handler(server, &color_api);

        ESP_LOGI(TAG, "HTTP server started");
    } else {
        ESP_LOGE(TAG, "Error starting HTTP server!");
    }

    return server;
}

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);


    wifi_init_sta();
    led_strip_init();
    start_webserver();

    uart_protocol_init();
    //float offset = 0;
    //while (1) {
    //    for (int led = 0; led < EXAMPLE_LED_NUMBERS; led++) {
    //        // Build RGB pixels. Each color is an offset sine, which gives a
    //        // hue-like effect.
    //        //float angle = offset + (led * EXAMPLE_ANGLE_INC_LED);
    //        //const float color_off = (M_PI * 2) / 3;
    //        //led_strip_pixels[led * 3 + 0] = sin(angle + color_off * 0) * 127 + 128;
    //        //led_strip_pixels[led * 3 + 1] = sin(angle + color_off * 1) * 127 + 128;
    //        //led_strip_pixels[led * 3 + 2] = sin(angle + color_off * 2) * 117 + 128;;
    //        led_strip_pixels[led * 4 + 0] = 0;
    //        led_strip_pixels[led * 4 + 1] = 255;
    //        led_strip_pixels[led * 4 + 2] = 0;
    //        led_strip_pixels[led * 4 + 3] = 0;
    //    }
    //    // Flush RGB values to LEDs
    //    ESP_ERROR_CHECK(rmt_transmit(led_chan, simple_encoder, led_strip_pixels, sizeof(led_strip_pixels), &tx_config));
    //    ESP_ERROR_CHECK(rmt_tx_wait_all_done(led_chan, portMAX_DELAY));
    //    vTaskDelay(pdMS_TO_TICKS(EXAMPLE_FRAME_DURATION_MS));
    //    //Increase offset to shift pattern
    //    offset += EXAMPLE_ANGLE_INC_FRAME;
    //    if (offset > 2 * M_PI) {
    //        offset -= 2 * M_PI;
    //    }
    //}
}
