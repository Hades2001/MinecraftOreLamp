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
#include "freertos/semphr.h"
#include "ore_tap.h"
#include "ore_tap_logic.h"
#include "esp_timer.h"
#include "yoke_rgbw.h"
#include "yoke_rad60.h"

#include "makerhub.h"
#include "ryzobee.h"

#define ORE_LED_COUNT 8
// Actual module rate, verified with checksummed status/version responses.
#ifndef ORE_RADAR_BAUD_RATE
#define ORE_RADAR_BAUD_RATE 115200
#endif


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

// Serialize HTTP and physical tap updates, including the RGBW write.
static SemaphoreHandle_t lamp_mutex;
static lamp_state_t lamp = {0, 255, 255, 0, 100, true};
static yoke_rgbw_handle_t rgbw;
static yoke_rad60_handle_t radar;

static esp_err_t lamp_apply(const lamp_state_t *next)
{
    unsigned scale = next->power ? next->brightness : 0;
    return yoke_rgbw_set_all(rgbw, (next->r * scale + 50) / 100, (next->g * scale + 50) / 100,
                       (next->b * scale + 50) / 100, (next->w * scale + 50) / 100);
}

static void lamp_tapped(void)
{
    xSemaphoreTake(lamp_mutex,portMAX_DELAY);
    lamp_state_t next=lamp;
    unsigned preset=ore_next_color(&next);
    esp_err_t err=lamp_apply(&next);
    if(err==ESP_OK)lamp=next;
    xSemaphoreGive(lamp_mutex);
    if(err==ESP_OK)ESP_LOGI(TAG,"Tap changed ore: %s",((const char *[]){"diamond","redstone","iron","gold"})[preset]);
    else ESP_LOGW(TAG,"Tap LED update failed: %s",esp_err_to_name(err));
}

static void led_strip_init(void)
{
    rgbw = yoke_rgbw_init(rootmaker_rs_port3, ORE_LED_COUNT);
    ESP_ERROR_CHECK(rgbw ? ESP_OK : ESP_FAIL);
    ESP_ERROR_CHECK(lamp_apply(&lamp));
    ESP_LOGI(TAG, "RGBW ready: RS-port3 GPIO%d, %d LEDs",
             rootmaker_rs_port3.pins[0], ORE_LED_COUNT);
}

static void radar_monitor_task(void *arg)
{
    (void)arg;
    while (true) {
        yoke_rad60_radar_data_t data = {0};
        esp_err_t err = yoke_rad60_get_radar_data(radar, &data);
        ESP_LOGI(TAG, "RAD60 sample: uptime_ms=%lld result=%s comm_ok=%d detected=%d targets=%u valid=%d source=0x%02x frames=%lu age_ms=%lu",
                 (long long)(esp_timer_get_time() / 1000), esp_err_to_name(err),
                 data.is_comm_ok, data.is_detected, data.radar_info.obj_num, data.detection_valid, data.source,
                 (unsigned long)data.detection_frames, (unsigned long)data.age_ms);
        if (err == ESP_OK && data.is_detected) {
            for (unsigned i = 0; i < data.radar_info.obj_num && i < YOKE_RAD60_MAX_TARGETS; ++i) {
                const yoke_rad60_target_t *obj = &data.radar_info.obj[i];
                ESP_LOGI(TAG, "RAD60 target: id=%u range_mm=%u angle_deg=%d confidence=%u/%u",
                         obj->objid, obj->range_mm, obj->angle_val, data.range_confidence, data.angle_confidence);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

static void radar_init(void)
{
    radar = yoke_rad60_init_with_baud(rootmaker_rs_port1, UART_NUM_1, ORE_RADAR_BAUD_RATE);
    if (!radar) {
        ESP_LOGE(TAG, "RAD60 initialization failed");
        return;
    }
    ESP_LOGI(TAG, "RAD60 initialized: RS-port1 TX=GPIO%d RX=GPIO%d UART1 %d",
             rootmaker_rs_port1.pins[0], rootmaker_rs_port1.pins[1], ORE_RADAR_BAUD_RATE);
    if (xTaskCreate(radar_monitor_task, "radar_monitor", 3072, NULL, 3, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Cannot create radar monitor task");
    }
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
    xSemaphoreTake(lamp_mutex,portMAX_DELAY);
    lamp_state_t snapshot=lamp;
    xSemaphoreGive(lamp_mutex);
    char json[160];
    snprintf(json, sizeof(json),
             "{\"r\":%u,\"g\":%u,\"b\":%u,\"w\":%u,\"brightness\":%u,\"power\":%s}",
             snapshot.r, snapshot.g, snapshot.b, snapshot.w, snapshot.brightness, snapshot.power ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, json);
}

static esp_err_t tap_get_handler(httpd_req_t *req)
{
    ore_tap_state_t t;ore_tap_get(&t);
    char json[512];
    snprintf(json,sizeof(json),"{\"ready\":%s,\"address\":%u,\"who_am_i\":%u,\"polls\":%lu,\"events\":%lu,\"accepted\":%lu,\"errors\":%lu,\"last_source\":%u,\"x_mg\":%ld,\"y_mg\":%ld,\"z_mg\":%ld,\"sensitivity\":%u,\"applied_sensitivity\":%u,\"threshold_mg\":%.1f,\"debounce_ms\":%u}",
        t.ready?"true":"false",t.address,t.who_am_i,(unsigned long)t.polls,(unsigned long)t.events,(unsigned long)t.accepted,(unsigned long)t.errors,t.last_source,(long)t.x_mg,(long)t.y_mg,(long)t.z_mg,t.sensitivity,t.applied_sensitivity,ore_tap_threshold(t.sensitivity)*62.5,t.debounce_ms);
    httpd_resp_set_type(req,"application/json");httpd_resp_set_hdr(req,"Cache-Control","no-store");
    return httpd_resp_sendstr(req,json);
}

static esp_err_t tap_config_handler(httpd_req_t *req)
{
    char body[64];size_t n=0;
    if(!req->content_len || req->content_len>=sizeof(body))
        return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"Invalid tap config size");
    while(n<req->content_len){
        int r=httpd_req_recv(req,body+n,req->content_len-n);
        if(r<=0)return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"Incomplete tap config");
        n+=r;
    }
    body[n]=0;
    cJSON *j=memchr(body,0,n)?NULL:cJSON_ParseWithOpts(body,NULL,true);
    const cJSON *level=j?cJSON_GetObjectItemCaseSensitive(j,"sensitivity"):NULL;
    const cJSON *delay=j?cJSON_GetObjectItemCaseSensitive(j,"debounce_ms"):NULL;
    double sensitivity=cJSON_IsNumber(level)?level->valuedouble:0;
    double debounce=cJSON_IsNumber(delay)?delay->valuedouble:0;
    bool valid=cJSON_IsObject(j) && (level||delay) && cJSON_GetArraySize(j)==(!!level+!!delay) &&
        (!level || (cJSON_IsNumber(level) && sensitivity>=1 && sensitivity<=ORE_TAP_MAX_SENSITIVITY && sensitivity==(int)sensitivity)) &&
        (!delay || (cJSON_IsNumber(delay) && debounce>=ORE_TAP_MIN_DEBOUNCE_MS && debounce<=ORE_TAP_MAX_DEBOUNCE_MS &&
                    debounce==(int)debounce && ore_tap_valid_debounce((uint16_t)debounce)));
    cJSON_Delete(j);
    if(!valid)return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"Expected sensitivity 1..10 and/or debounce_ms 50..1000 in steps of 10");
    if(ore_tap_set_config((uint8_t)sensitivity,(uint16_t)debounce)!=ESP_OK)
        return httpd_resp_send_err(req,HTTPD_500_INTERNAL_SERVER_ERROR,"Cannot save tap settings");
    note_web_activity(req);
    return tap_get_handler(req);
}

static esp_err_t radar_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    yoke_rad60_radar_data_t data = {0};
    esp_err_t err = radar ? yoke_rad60_get_radar_data(radar, &data) : ESP_ERR_INVALID_STATE;
    if (err != ESP_OK && err != ESP_ERR_NOT_SUPPORTED) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "{\"error\":\"radar unavailable\"}");
    }
    cJSON *json = cJSON_CreateObject();
    if (!json) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
    cJSON_AddNumberToObject(json, "uptime_ms", (double)(esp_timer_get_time() / 1000));
    cJSON_AddNumberToObject(json, "baud_rate", ORE_RADAR_BAUD_RATE);
    cJSON_AddBoolToObject(json, "comm_ok", data.is_comm_ok);
    cJSON_AddBoolToObject(json, "detection_valid", data.detection_valid);
    cJSON_AddBoolToObject(json, "detected", data.is_detected);
    if (data.radar_enabled_valid) cJSON_AddBoolToObject(json, "radar_enabled", data.radar_enabled);
    else cJSON_AddNullToObject(json, "radar_enabled");
    cJSON_AddNumberToObject(json, "source", data.source);
    cJSON_AddNumberToObject(json, "detection_flags", data.detection_flags);
    cJSON_AddNumberToObject(json, "received_frames", data.received_frames);
    cJSON_AddNumberToObject(json, "detection_frames", data.detection_frames);
    cJSON_AddNumberToObject(json, "unsupported_frames", data.unsupported_frames);
    cJSON_AddNumberToObject(json, "invalid_payloads", data.invalid_payloads);
    if (data.detection_frames) cJSON_AddNumberToObject(json, "age_ms", data.age_ms);
    else cJSON_AddNullToObject(json, "age_ms");
    if (data.frame_index_valid) cJSON_AddNumberToObject(json, "frame_index", data.frame_index);
    else cJSON_AddNullToObject(json, "frame_index");
    if (data.confidence_valid) {
        cJSON_AddNumberToObject(json, "range_confidence", data.range_confidence);
        cJSON_AddNumberToObject(json, "angle_confidence", data.angle_confidence);
    } else {
        cJSON_AddNullToObject(json, "range_confidence");
        cJSON_AddNullToObject(json, "angle_confidence");
    }
    unsigned count = data.detection_valid ? data.radar_info.obj_num : 0;
    if (count > YOKE_RAD60_MAX_TARGETS) count = YOKE_RAD60_MAX_TARGETS;
    cJSON_AddNumberToObject(json, "target_count", count);
    cJSON *targets = cJSON_AddArrayToObject(json, "targets");
    for (unsigned i = 0; targets && i < count; ++i) {
        const yoke_rad60_target_t *obj = &data.radar_info.obj[i];
        cJSON *target = cJSON_CreateObject();
        if (!target) {
            cJSON_Delete(json);
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
        }
        cJSON_AddNumberToObject(target, "id", obj->objid);
        cJSON_AddNumberToObject(target, "range_mm", obj->range_mm);
        cJSON_AddNumberToObject(target, "range_cm", obj->range_mm / 10.0);
        cJSON_AddNumberToObject(target, "angle_deg", obj->angle_val);
        if (obj->velocity_valid) cJSON_AddNumberToObject(target, "velocity_cm_s", obj->velo_val);
        else cJSON_AddNullToObject(target, "velocity_cm_s");
        cJSON_AddItemToArray(targets, target);
    }
    char *body = targets ? cJSON_PrintUnformatted(json) : NULL;
    cJSON_Delete(json);
    if (!body) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
    esp_err_t result = httpd_resp_sendstr(req, body);
    cJSON_free(body);
    return result;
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
    xSemaphoreTake(lamp_mutex,portMAX_DELAY);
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
        xSemaphoreGive(lamp_mutex);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Expected r,g,b,w=0..255; brightness=0..100; power=0|1");
    }
    next.power = power != 0;
    esp_err_t err = lamp_apply(&next);
    if (err != ESP_OK) {
        xSemaphoreGive(lamp_mutex);
        ESP_LOGE(TAG, "LED update failed: %s", esp_err_to_name(err));
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "LED update failed");
    }
    lamp = next;
    xSemaphoreGive(lamp_mutex);
    note_web_activity(req);
    return state_get_handler(req);
}

/* ==== 启动 HTTP Server ==== */
static httpd_handle_t start_webserver(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();   // 默认 80 端口
    config.lru_purge_enable = true;
    config.max_uri_handlers = 10;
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
        httpd_uri_t radar_api = {
            .uri = "/api/radar", .method = HTTP_GET, .handler = radar_get_handler,
        };
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &radar_api));
        httpd_uri_t tap_api={.uri="/api/tap",.method=HTTP_GET,.handler=tap_get_handler};
        ESP_ERROR_CHECK(httpd_register_uri_handler(server,&tap_api));
        httpd_uri_t tap_config={.uri="/api/tap/config",.method=HTTP_POST,.handler=tap_config_handler};
        ESP_ERROR_CHECK(httpd_register_uri_handler(server,&tap_config));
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

    lamp_mutex=xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(lamp_mutex?ESP_OK:ESP_ERR_NO_MEM);
    led_strip_init();
    ESP_ERROR_CHECK(ore_tap_start(lamp_tapped));
    radar_init();
    esp_err_t cloud_err = ryzobee_start();
    if (cloud_err != ESP_OK) ESP_LOGE(TAG, "Ryzobee start: %s", esp_err_to_name(cloud_err));

#if MAKERHUB_WIFI_ENABLED
    // Ready when STA gets an IP or the fallback SoftAP starts.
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
