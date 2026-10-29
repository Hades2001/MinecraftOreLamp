#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
typedef struct {
    bool ready;
    uint8_t address,who_am_i,last_source;
    uint8_t sensitivity,applied_sensitivity;
    uint16_t debounce_ms;
    uint32_t polls,events,accepted,errors;
    int32_t x_mg,y_mg,z_mg;
} ore_tap_state_t;
esp_err_t ore_tap_start(void (*on_tap)(void));
void ore_tap_get(ore_tap_state_t *out);
/* Commit to NVS; worker applies and reads back all hardware settings asynchronously. */
/* A zero argument preserves that field; supplied nonzero fields are validated. */
esp_err_t ore_tap_set_config(uint8_t sensitivity,uint16_t debounce_ms);
