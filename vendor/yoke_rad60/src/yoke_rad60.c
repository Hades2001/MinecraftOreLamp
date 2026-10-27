/** @file yoke_rad60.c */
#include "yoke_rad60.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "yoke_rad60_protocol.h"
#include "at6010_hci.h"


struct yoke_rad60 {
    SemaphoreHandle_t mutex;
    TaskHandle_t task;
    TickType_t rx_tick;
    TickType_t detection_tick;
    rootmaker_port_t port;
    gpio_num_t pins[2];
    yoke_rad60_radar_data_t data;
    yoke_rad60_protocol_handle_t protocol;
    SemaphoreHandle_t stopped;
    atomic_bool stopping;
};

/* Lifecycle calls are serialized by the application. */
static yoke_rad60_handle_t s_failed_init;

static void yoke_rad60_task(void *arg);

static void yoke_rad60_task(void *arg) {
    yoke_rad60_handle_t radar = arg;
    TickType_t last_poll = xTaskGetTickCount() - pdMS_TO_TICKS(200);
    TickType_t last_status = last_poll - pdMS_TO_TICKS(1000);
    vTaskDelay(pdMS_TO_TICKS(100));
    yoke_rad60_protocol_write_bytes(radar->protocol, 0xfe, NULL, 0);
    while (!atomic_load(&radar->stopping)) {
        uart_frame_t frame;
        for (unsigned i = 0; i < UART_QUEUE_LENGTH && !atomic_load(&radar->stopping) &&
             yoke_rad60_protocol_recv_frame(radar->protocol, &frame, i ? 0 : 20); ++i) {
            if (xSemaphoreTake(radar->mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                bool report = frame.frame_type == FRAME_TYPE_REPORT;
                uint8_t kind = report ? frame.report.type : frame.response.cmd;
                const uint8_t *payload = report ? frame.report.buffer : frame.response.buffer;
                size_t length = report ? frame.report.len - 1U : frame.response.len;
                int decoded = 0;
                bool valid = true;
                radar->data.received_frames++;
                if (report || kind == 0x30) {
                    decoded = report && kind == 0x30 ? 0 : at6010_hci_decode(kind, payload, length, &radar->data);
                    if (decoded == 1) {
                        radar->data.detection_frames++;
                        radar->detection_tick = xTaskGetTickCount();
                        if (radar->data.detection_frames == 1) {
                            ESP_LOGI("yoke_rad60", "HCI first detection frame: %s 0x%02x, payload=%u",
                                     report ? "report" : "response", kind, (unsigned)length);
                            ESP_LOG_BUFFER_HEX("yoke_rad60", payload, length);
                        }
                    } else if (decoded < 0) {
                        valid = false;
                        if (radar->data.invalid_payloads++ == 0) {
                            ESP_LOGW("yoke_rad60", "Invalid HCI payload: kind=0x%02x len=%u", kind, (unsigned)length);
                            if (payload) ESP_LOG_BUFFER_HEX("yoke_rad60", payload, length);
                        }
                    } else {
                        if (radar->data.unsupported_frames++ == 0)
                            ESP_LOGW("yoke_rad60", "Unsupported report: type=0x%02x len=%u", kind, (unsigned)length);
                    }
                } else if (kind == 0xd0) {
                    valid = length == 1 && payload && payload[0] <= 1;
                    if (valid) {
                        radar->data.radar_enabled_valid = true;
                        radar->data.radar_enabled = payload[0] != 0;
                    } else radar->data.invalid_payloads++;
                } else if (kind == 0xfe) {
                    valid = length == 8 && payload;
                    if (valid) ESP_LOGI("yoke_rad60", "AT6010 SDK %u.%u.%u hardware %u.%u",
                                       payload[0], payload[1], payload[2], payload[5], payload[6]);
                    else radar->data.invalid_payloads++;
                } else {
                    radar->data.unsupported_frames++;
                }
                if (valid) {
                    radar->rx_tick = xTaskGetTickCount();
                    radar->data.is_comm_ok = true;
                }
                xSemaphoreGive(radar->mutex);
            }
            yoke_rad60_protocol_free_frame_buffer(&frame);
        }
        TickType_t now = xTaskGetTickCount();
        // Explicit read-only polling also reports "no target"; a status ACK
        // alone must not make an old detection snapshot appear fresh.
        if (now - last_poll >= pdMS_TO_TICKS(200)) {
            yoke_rad60_protocol_write_bytes(radar->protocol, 0x30, NULL, 0);
            last_poll = now;
        }
        if (now - last_status >= pdMS_TO_TICKS(1000)) {
            yoke_rad60_protocol_write_bytes(radar->protocol, 0xd0, NULL, 0);
            last_status = now;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    xSemaphoreGive(radar->stopped);
    vTaskSuspend(NULL);
}

yoke_rad60_handle_t yoke_rad60_init(rootmaker_port_t port, uart_port_t uart_num) {
    return yoke_rad60_init_with_baud(port, uart_num, 921600);
}

yoke_rad60_handle_t yoke_rad60_init_with_baud(rootmaker_port_t port, uart_port_t uart_num, int baud_rate) {
    if (baud_rate <= 0) return NULL;
    if (s_failed_init != NULL) {
        esp_err_t ret = yoke_rad60_deinit(s_failed_init);
        if (ret != ESP_OK) {
            ESP_LOGE("yoke_rad60", "previous initialization cleanup still failing: %s", esp_err_to_name(ret));
            return NULL;
        }
        s_failed_init = NULL;
    }
    gpio_num_t tx, rx;
    if (uart_num < UART_NUM_0 || uart_num >= UART_NUM_MAX || rootmaker_get_port_pins(&port, &tx, &rx) != ESP_OK || tx == rx ||
        uart_is_driver_installed(uart_num))
        return NULL;
    yoke_rad60_handle_t radar = calloc(1, sizeof(*radar));
    if (radar == NULL)
        return NULL;
    radar->pins[0] = tx;
    radar->pins[1] = rx;
    radar->port = (rootmaker_port_t){ .type = port.type, .pin_num = 2, .pins = radar->pins };
    atomic_init(&radar->stopping, false);
    esp_err_t ret = rootmaker_use_port(&radar->port);
    if (ret != ESP_OK) {
        free(radar);
        return NULL;
    }
    radar->mutex = xSemaphoreCreateMutex();
    radar->stopped = xSemaphoreCreateBinary();
    if (radar->mutex == NULL || radar->stopped == NULL) {
        ret = ESP_ERR_NO_MEM;
        goto fail;
    }
    radar->data.source = 0xff;
    ret = yoke_rad60_protocol_init(uart_num, tx, rx, baud_rate, &radar->protocol);
    if (ret != ESP_OK)
        goto fail;
    if (xTaskCreate(yoke_rad60_task, "yoke_rad60", 3 * 1024, radar, 9, &radar->task) != pdPASS) {
        ret = ESP_ERR_NO_MEM;
        goto fail;
    }
    return radar;
fail:
    ESP_LOGE("yoke_rad60", "initialization failed: %s", esp_err_to_name(ret));
    ret = yoke_rad60_deinit(radar);
    if (ret != ESP_OK) {
        s_failed_init = radar;
        ESP_LOGE("yoke_rad60", "initialization cleanup failed: %s; next init will retry cleanup", esp_err_to_name(ret));
    }
    return NULL;
}

esp_err_t yoke_rad60_deinit(yoke_rad60_handle_t radar) {
    if (radar == NULL)
        return ESP_ERR_INVALID_ARG;
    atomic_store(&radar->stopping, true);
    if (radar->task != NULL) {
        xSemaphoreTake(radar->stopped, portMAX_DELAY);
        vTaskDelete(radar->task);
        radar->task = NULL;
    }
    if (radar->protocol != NULL) {
        esp_err_t ret = yoke_rad60_protocol_deinit(radar->protocol);
        if (ret != ESP_OK)
            return ret;
        radar->protocol = NULL;
    }
    esp_err_t ret = rootmaker_release_port(&radar->port);
    if (ret != ESP_OK)
        return ret;
    if (radar->mutex != NULL)
        vSemaphoreDelete(radar->mutex);
    if (radar->stopped != NULL)
        vSemaphoreDelete(radar->stopped);
    free(radar);
    return ESP_OK;
}

esp_err_t yoke_rad60_get_radar_data(yoke_rad60_handle_t radar, yoke_rad60_radar_data_t *data) {
    if (radar == NULL || data == NULL)
        return ESP_ERR_INVALID_ARG;
    if (atomic_load(&radar->stopping))
        return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(radar->mutex, pdMS_TO_TICKS(100)) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    *data = radar->data;
    TickType_t now = xTaskGetTickCount();
    data->is_comm_ok = data->is_comm_ok && now - radar->rx_tick <= pdMS_TO_TICKS(2000);
    data->age_ms = data->detection_frames ? (now - radar->detection_tick) * portTICK_PERIOD_MS : UINT32_MAX;
    data->detection_valid = data->detection_valid && data->is_comm_ok && data->age_ms <= 1500 &&
                           (!data->radar_enabled_valid || data->radar_enabled);
    if (!data->detection_valid) {
        data->is_detected = false;
        memset(&data->radar_info, 0, sizeof(data->radar_info));
    }
    xSemaphoreGive(radar->mutex);
    return data->is_comm_ok ? ESP_OK : ESP_ERR_NOT_SUPPORTED;
}
