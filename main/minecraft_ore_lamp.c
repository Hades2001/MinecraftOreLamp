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
#include "esp_http_server.h"
#include "lwip/sockets.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/rmt_tx.h"

#include "makerhub.h"

#define RMT_LED_STRIP_RESOLUTION_HZ 10000000 // 10MHz resolution, 1 tick = 0.1us (led strip needs a high resolution)
#define RMT_LED_STRIP_GPIO_NUM      13

#define EXAMPLE_LED_NUMBERS         8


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

static const char *TAG = "ore_lamp";

// HTTP handlers run on one server task; initialize before starting that task.
typedef struct {
    uint8_t r, g, b, w;
    uint8_t brightness;
    bool power;
} lamp_state_t;
static lamp_state_t lamp = {0, 255, 255, 0, 100, true};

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

// RGBW strips require a low reset/latch interval (80 us).
static const rmt_symbol_word_t ws2812_reset = {
    .level0 = 0,
    .duration0 = RMT_LED_STRIP_RESOLUTION_HZ / 1000000 * 80 / 2,
    .level1 = 0,
    .duration1 = RMT_LED_STRIP_RESOLUTION_HZ / 1000000 * 80 / 2,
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

static rmt_channel_handle_t led_chan = NULL;
static rmt_encoder_handle_t simple_encoder = NULL;
static rmt_transmit_config_t tx_config;

static esp_err_t ore_set_rgb(uint8_t r, uint8_t g, uint8_t b, uint8_t w)
{
    for (int led = 0; led < EXAMPLE_LED_NUMBERS; led++) {
        led_strip_pixels[led * 4 + 0] = g;
        led_strip_pixels[led * 4 + 1] = r;
        led_strip_pixels[led * 4 + 2] = b;
        led_strip_pixels[led * 4 + 3] = w;
    }
    esp_err_t err = rmt_transmit(led_chan, simple_encoder, led_strip_pixels,
                               sizeof(led_strip_pixels), &tx_config);
    if (err != ESP_OK) return err;
    // Keep the buffer alive and unchanged until the encoder has consumed it.
    return rmt_tx_wait_all_done(led_chan, -1);
}

static esp_err_t lamp_apply(const lamp_state_t *next)
{
    unsigned scale = next->power ? next->brightness : 0;
    return ore_set_rgb((next->r * scale + 50) / 100, (next->g * scale + 50) / 100,
                       (next->b * scale + 50) / 100, (next->w * scale + 50) / 100);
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

    ESP_LOGI(TAG, "Initialize ore lamp");
    tx_config.loop_count = 0;

    // 默认上电显示钻石矿色 #00ffff
    ESP_ERROR_CHECK(lamp_apply(&lamp));
}

#if MAKERHUB_WIFI_ENABLED
/* ==== HTTP 处理函数 ==== */
static void note_web_activity(httpd_req_t *req)
{
    struct sockaddr_in peer;
    socklen_t length = sizeof(peer);
    if (getpeername(httpd_req_to_sockfd(req), (struct sockaddr *)&peer, &length) == 0 &&
        peer.sin_family == AF_INET) {
        makerhub_wifi_note_activity(peer.sin_addr.s_addr);
    }
}

static esp_err_t root_get_handler(httpd_req_t *req)
{
    note_web_activity(req);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, (const char *)index_html_start,
                           index_html_end - index_html_start);
}

static esp_err_t png_send(httpd_req_t *req,
                          const uint8_t *start,
                          const uint8_t *end)
{
    httpd_resp_set_type(req, "image/png");
    httpd_resp_set_hdr(req, "Cache-Control", "public, max-age=3600");
    return httpd_resp_send(req, (const char *)start, end - start);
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

static esp_err_t state_get_handler(httpd_req_t *req)
{
    char json[160];
    snprintf(json, sizeof(json),
             "{\"r\":%u,\"g\":%u,\"b\":%u,\"w\":%u,\"brightness\":%u,\"power\":%s}",
             lamp.r, lamp.g, lamp.b, lamp.w, lamp.brightness, lamp.power ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, json);
}

static bool query_uint(const char *query, const char *key, unsigned max,
                       bool required, uint8_t *value)
{
    char text[8];
    esp_err_t err = httpd_query_key_value(query, key, text, sizeof(text));
    if (err == ESP_ERR_NOT_FOUND && !required) return true;
    if (err != ESP_OK || !text[0]) return false;
    for (const char *p = text; *p; ++p) {
        if (*p < '0' || *p > '9') return false;
    }
    unsigned long number = strtoul(text, NULL, 10);
    if (number > max) return false;
    *value = (uint8_t)number;
    return true;
}

// Existing RGBW URLs remain supported. Optional brightness=0..100, power=0|1.
static esp_err_t color_get_handler(httpd_req_t *req)
{
    char query[128];
    lamp_state_t next = lamp;
    uint8_t power = lamp.power;
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        !query_uint(query, "r", 255, true, &next.r) ||
        !query_uint(query, "g", 255, true, &next.g) ||
        !query_uint(query, "b", 255, true, &next.b) ||
        !query_uint(query, "w", 255, true, &next.w) ||
        !query_uint(query, "brightness", 100, false, &next.brightness) ||
        !query_uint(query, "power", 1, false, &power)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Expected r,g,b,w=0..255; brightness=0..100; power=0|1");
    }
    next.power = power != 0;
    esp_err_t err = lamp_apply(&next);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "LED update failed: %s", esp_err_to_name(err));
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "LED update failed");
    }
    lamp = next;
    note_web_activity(req);
    return state_get_handler(req);
}

/* ==== 启动 HTTP Server ==== */
static httpd_handle_t start_webserver(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();   // 默认 80 端口
    config.lru_purge_enable = true;
    httpd_handle_t server = NULL;

    if (httpd_start(&server, &config) == ESP_OK) {
        httpd_uri_t root = {
            .uri      = "/",
            .method   = HTTP_GET,
            .handler  = root_get_handler,
            .user_ctx = NULL
        };
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &root));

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
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &diamond_png));
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &redstone_png));
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &iron_png));
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &gold_png));

        httpd_uri_t color_api = {
            .uri = "/api/color",
            .method = HTTP_GET,
            .handler = color_get_handler,
            .user_ctx = NULL
        };
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &color_api));

        httpd_uri_t state_api = {
            .uri = "/api/state", .method = HTTP_GET, .handler = state_get_handler,
        };
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &state_api));
        ESP_LOGI(TAG, "HTTP server started");
    } else {
        ESP_LOGE(TAG, "Error starting HTTP server!");
    }

    return server;
}


#endif

void app_main(void)
{
    makerhub_init();

    led_strip_init();

#if MAKERHUB_WIFI_ENABLED
    // Keep retrying: a router may become available long after boot.
    while (!wifi_wait_connected(10000)) {
        ESP_LOGI(TAG, "Waiting for network before starting HTTP server");
    }
    while (!start_webserver()) {
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
#endif
    
    while(1){
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
