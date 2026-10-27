/* Optional test firmware: run before app_main, then release every resource.
 * Not included in normal builds. No Wi-Fi or NVS configuration is changed.
 */
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "yoke_rgbw.h"

void __real_app_main(void);

void __wrap_app_main(void)
{
    const char *tag = "ore_diagnostics";
    yoke_rgbw_handle_t strip = yoke_rgbw_init(rootmaker_rs_port3, 8);
    ESP_ERROR_CHECK(strip ? ESP_OK : ESP_FAIL);
    const uint8_t colors[][4] = {
        {255,0,0,0}, {0,255,0,0}, {0,0,255,0}, {0,0,0,255},
        {0,255,255,0}, {255,136,0,0}, {0,0,0,0}, {1,1,1,1},
    };
    for (unsigned i = 0; i < sizeof(colors) / sizeof(colors[0]); ++i) {
        ESP_ERROR_CHECK(yoke_rgbw_set_all(strip, colors[i][0], colors[i][1], colors[i][2], colors[i][3]));
        ESP_LOGI(tag, "RGBW color %u transmit PASS", i);
        vTaskDelay(pdMS_TO_TICKS(250));
    }
    ESP_ERROR_CHECK(yoke_rgbw_set_pixel(strip, 0, 255, 0, 0, 0));
    ESP_ERROR_CHECK(yoke_rgbw_set_pixel(strip, 7, 0, 0, 0, 255));
    ESP_ERROR_CHECK(yoke_rgbw_set_pixel(strip, 8, 0, 0, 0, 0) == ESP_ERR_INVALID_ARG ? ESP_OK : ESP_FAIL);
    ESP_ERROR_CHECK(yoke_rgbw_set_all(strip, 0, 0, 0, 0));
    ESP_ERROR_CHECK(yoke_rgbw_deinit(strip));
    ESP_LOGI(tag, "RGBW pixel bounds and cleanup PASS");

    // Raw UART capture distinguishes no incoming bytes from a decoding problem.
    // Use the documented pins/rate only. 0xD0 queries status without reconfiguring the module.
    uart_config_t config = {
        .baud_rate = 921600, .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE, .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
    };
    ESP_ERROR_CHECK(uart_param_config(UART_NUM_1, &config));
    ESP_ERROR_CHECK(uart_set_pin(UART_NUM_1, 15, 16, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
    ESP_ERROR_CHECK(uart_driver_install(UART_NUM_1, 2048, 0, 0, NULL, 0));
    const uint8_t query[] = {0x58, 0xd0, 0x00, 0x28, 0x01};
    unsigned total = 0;
    for (unsigned i = 0; i < 5; ++i) {
        int written = uart_write_bytes(UART_NUM_1, query, sizeof(query));
        ESP_ERROR_CHECK(written == sizeof(query) ? ESP_OK : ESP_FAIL);
        int64_t deadline = esp_timer_get_time() + 1000000;
        while (esp_timer_get_time() < deadline) {
            uint8_t bytes[128];
            int count = uart_read_bytes(UART_NUM_1, bytes, sizeof(bytes), pdMS_TO_TICKS(100));
            if (count > 0) {
                if (total < 128) ESP_LOG_BUFFER_HEX(tag, bytes, count);
                total += count;
            }
        }
    }
    ESP_ERROR_CHECK(uart_driver_delete(UART_NUM_1));
    ESP_LOGI(tag, "RAD60 raw RX: %u bytes in 5 seconds after 5 status queries", total);
    // Disconnect MCU TX and passively listen on both connector signals. This
    // does not send configuration commands or drive a possible module TX pin.
    ESP_ERROR_CHECK(gpio_reset_pin(GPIO_NUM_15));
    ESP_ERROR_CHECK(gpio_reset_pin(GPIO_NUM_16));
    const int baud_rates[] = {921600, 115200, 256000, 230400, 460800, 9600};
    for (int pin = 15; pin <= 16; ++pin) {
        for (unsigned b = 0; b < sizeof(baud_rates) / sizeof(baud_rates[0]); ++b) {
            config.baud_rate = baud_rates[b];
            ESP_ERROR_CHECK(uart_param_config(UART_NUM_1, &config));
            ESP_ERROR_CHECK(uart_set_pin(UART_NUM_1, UART_PIN_NO_CHANGE, pin, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
            ESP_ERROR_CHECK(uart_driver_install(UART_NUM_1, 2048, 0, 0, NULL, 0));
            // Discard transitions caused by remapping/reconfiguring the UART.
            vTaskDelay(pdMS_TO_TICKS(100));
            ESP_ERROR_CHECK(uart_flush_input(UART_NUM_1));
            unsigned received = 0;
            int64_t deadline = esp_timer_get_time() + 1000000;
            while (esp_timer_get_time() < deadline) {
                uint8_t bytes[128];
                int count = uart_read_bytes(UART_NUM_1, bytes, sizeof(bytes), pdMS_TO_TICKS(100));
                if (count > 0) {
                    if (received == 0) ESP_LOG_BUFFER_HEX(tag, bytes, count);
                    received += count;
                }
            }
            ESP_LOGI(tag, "Passive RX GPIO%d baud=%d level=%d bytes=%u",
                     pin, baud_rates[b], gpio_get_level(pin), received);
            ESP_ERROR_CHECK(uart_driver_delete(UART_NUM_1));
            ESP_ERROR_CHECK(gpio_reset_pin(pin));
        }
    }
    // A module may have a saved non-default baud rate and no active reports.
    // Query only the documented RX pin; never reverse push-pull TX blindly.
    const uint8_t version_query[] = {0x58, 0xfe, 0x00, 0x56, 0x01};
    for (unsigned b = 0; b < sizeof(baud_rates) / sizeof(baud_rates[0]); ++b) {
        config.baud_rate = baud_rates[b];
        ESP_ERROR_CHECK(uart_param_config(UART_NUM_1, &config));
        ESP_ERROR_CHECK(uart_set_pin(UART_NUM_1, 15, 16, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
        ESP_ERROR_CHECK(uart_driver_install(UART_NUM_1, 2048, 0, 0, NULL, 0));
        vTaskDelay(pdMS_TO_TICKS(100));
        ESP_ERROR_CHECK(uart_flush_input(UART_NUM_1));
        unsigned received = 0;
        for (unsigned q = 0; q < 2; ++q) {
            const uint8_t *command = q ? version_query : query;
            ESP_ERROR_CHECK(uart_write_bytes(UART_NUM_1, command, 5) == 5 ? ESP_OK : ESP_FAIL);
            ESP_ERROR_CHECK(uart_wait_tx_done(UART_NUM_1, pdMS_TO_TICKS(100)));
            uint8_t bytes[128];
            int count = uart_read_bytes(UART_NUM_1, bytes, sizeof(bytes), pdMS_TO_TICKS(500));
            if (count > 0) {
                ESP_LOG_BUFFER_HEX(tag, bytes, count);
                received += count;
            }
        }
        ESP_LOGI(tag, "RAD60 status/version query baud=%d bytes=%u", baud_rates[b], received);
        ESP_ERROR_CHECK(uart_driver_delete(UART_NUM_1));
        ESP_ERROR_CHECK(gpio_reset_pin(GPIO_NUM_15));
        ESP_ERROR_CHECK(gpio_reset_pin(GPIO_NUM_16));
    }
    // PDF section 3.2.6: poll complete detection data, not just link status.
    config.baud_rate = 115200;
    ESP_ERROR_CHECK(uart_param_config(UART_NUM_1, &config));
    ESP_ERROR_CHECK(uart_set_pin(UART_NUM_1, 15, 16, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
    ESP_ERROR_CHECK(uart_driver_install(UART_NUM_1, 2048, 0, 0, NULL, 0));
    vTaskDelay(pdMS_TO_TICKS(100));
    ESP_ERROR_CHECK(uart_flush_input(UART_NUM_1));
    const uint8_t detection_query[] = {0x58, 0x30, 0x00, 0x88, 0x00};
    for (unsigned q = 0; q < 20; ++q) {
        ESP_ERROR_CHECK(uart_write_bytes(UART_NUM_1, detection_query, sizeof(detection_query)) == sizeof(detection_query) ? ESP_OK : ESP_FAIL);
        uint8_t bytes[256];
        int count = uart_read_bytes(UART_NUM_1, bytes, sizeof(bytes), pdMS_TO_TICKS(500));
        ESP_LOGI(tag, "HCI detection query 0x30 sample=%u bytes=%d", q, count);
        if (count > 0) ESP_LOG_BUFFER_HEX(tag, bytes, count);
    }
    ESP_ERROR_CHECK(uart_driver_delete(UART_NUM_1));
    ESP_LOGI(tag, "Diagnostics complete; starting normal application");
    __real_app_main();
}
