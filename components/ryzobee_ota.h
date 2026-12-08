#pragma once
#include <time.h>
#include "cJSON.h"
#include "esp_err.h"
#include "esp_partition.h"

typedef struct {
    const char *model;
    const char *hardware_version;
    const char *public_key;
    char key_id[65];
} ryzobee_ota_config_t;

typedef esp_err_t (*ryzobee_ota_progress_fn)(const char *stage, int percent, void *context);

esp_err_t ryzobee_ota_init(ryzobee_ota_config_t *config);
/* NULL means accepted; errors are safe machine-readable strings, never URLs. */
const char *ryzobee_ota_validate(const ryzobee_ota_config_t *config, const cJSON *data);
/* Does not reboot. Caller persists rebooting and chooses the returned partition. */
const char *ryzobee_ota_download(const cJSON *data, time_t deadline,
    ryzobee_ota_progress_fn progress, void *context, const esp_partition_t **written);
