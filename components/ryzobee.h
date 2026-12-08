#pragma once
#include "esp_err.h"

/* Call after local peripherals/configuration have passed initialization.
 * Cloud connectivity never blocks the local lamp or provisioning UI. */
esp_err_t ryzobee_start(void);
