/* Opt-in on-device validation. No test key enters the production identity store. */
#include <assert.h>
#include <string.h>
#include "esp_log.h"
#include "ryzobee_ota.h"
#include "ryzobee_protocol.h"
#include "fixture.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

void __real_app_main(void);
void ryzobee_control_plane_selftest(void);

static void replace(cJSON *data, const char *field, const char *value)
{
    assert(cJSON_ReplaceItemInObjectCaseSensitive(data, field, cJSON_CreateString(value)));
}

static void validate(void *parent)
{
    ryzobee_ota_config_t cfg = {.model="ESP32-S3", .hardware_version="test-v1", .public_key=test_public_key};
    assert(ryzobee_ota_init(&cfg) == ESP_OK);
    assert(!strcmp(cfg.key_id, test_key_id));
    cJSON *data = ryzobee_parse(test_data, strlen(test_data));
    assert(data);
    assert(ryzobee_ota_validate(&cfg, data) == NULL);
    ESP_LOGI("ryzobee_test", "PASS: independent P-256 signature and SPKI key_id");
    replace(data, "version", "9.9.9");
    assert(!strcmp(ryzobee_ota_validate(&cfg, data), "invalid_signature"));
    replace(data, "version", "1.2.0");
    replace(data, "model", "ESP32-C3");
    assert(!strcmp(ryzobee_ota_validate(&cfg, data), "hardware_mismatch"));
    replace(data, "model", "ESP32-S3");
    replace(data, "url", "https://evil.example/device/image.bin");
    assert(!strcmp(ryzobee_ota_validate(&cfg, data), "untrusted_download_url"));
    replace(data, "url", "https://oss.ryzobee.com/device/fixture.bin");
    assert(cJSON_ReplaceItemInObjectCaseSensitive(data, "size", cJSON_CreateNumber(0x300001)));
    assert(!strcmp(ryzobee_ota_validate(&cfg, data), "invalid_image_size"));
    assert(cJSON_ReplaceItemInObjectCaseSensitive(data, "size", cJSON_CreateNumber(4096)));
    assert(cJSON_ReplaceItemInObjectCaseSensitive(data, "simulated", cJSON_CreateTrue()));
    assert(!strcmp(ryzobee_ota_validate(&cfg, data), "simulated_not_allowed"));
    assert(cJSON_ReplaceItemInObjectCaseSensitive(data, "simulated", cJSON_CreateFalse()));
    cJSON *envelope = cJSON_GetObjectItemCaseSensitive(data, "signed_manifest");
    replace(envelope, "signature_base64", "AAAA");
    assert(!strcmp(ryzobee_ota_validate(&cfg, data), "invalid_signature"));
    cfg.key_id[0] = 0;
    assert(!strcmp(ryzobee_ota_validate(&cfg, data), "signing_key_not_installed"));
    cJSON_Delete(data);
    ESP_LOGI("ryzobee_test", "PASS: changed metadata/signature, wrong chip, untrusted URL, oversize, simulated, missing key rejected");
    ryzobee_control_plane_selftest();
    xTaskNotifyGive((TaskHandle_t)parent);
    vTaskDelete(NULL);
}

void __wrap_app_main(void)
{
    assert(xTaskCreate(validate, "ota_validation", 16384, xTaskGetCurrentTaskHandle(), 4, NULL) == pdPASS);
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    __real_app_main();
}
