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
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/rmt_tx.h"

#include "makerhub.h"

#define RMT_LED_STRIP_RESOLUTION_HZ 10000000 // 10MHz resolution, 1 tick = 0.1us (led strip needs a high resolution)
#define RMT_LED_STRIP_GPIO_NUM      13

#define EXAMPLE_LED_NUMBERS         8

#define EXAMPLE_FRAME_DURATION_MS   20
#define EXAMPLE_ANGLE_INC_FRAME     0.02
#define EXAMPLE_ANGLE_INC_LED       0.3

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
    makerhub_init();

    led_strip_init();

    if (wifi_wait_connected(10000))
    {
        start_webserver();
    }
    
    while(1){
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
