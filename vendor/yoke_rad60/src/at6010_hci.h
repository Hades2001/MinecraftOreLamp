#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "yoke_rad60_data.h"

/* Returns 0 for an incomplete header, SIZE_MAX for an invalid header. */
size_t at6010_hci_frame_size(const uint8_t *frame, size_t available);
bool at6010_hci_checksum_valid(const uint8_t *frame, size_t size);
typedef void (*at6010_hci_frame_cb)(const uint8_t *frame, size_t size, void *context);
/* Consume noise and complete frames; retain the trailing partial frame. */
size_t at6010_hci_consume(const uint8_t *data, size_t size, at6010_hci_frame_cb callback, void *context);
/* Returns 1 decoded, 0 unsupported, -1 malformed. Modifies output only on success.
 * Updates measurement fields only; link status/counters belong to the caller. */
int at6010_hci_decode(uint8_t source, const uint8_t *payload, size_t size,
                     yoke_rad60_radar_data_t *data);
