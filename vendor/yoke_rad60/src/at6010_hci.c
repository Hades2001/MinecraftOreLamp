/* AT6010 SOC HCI V1.0: sections 2, 3.2.6, 3.4.1, 3.4.4, 3.4.6.
 * Decode bytes explicitly; wire fields are little endian, not native structs.
 */
#include "at6010_hci.h"
#include <string.h>

static uint16_t le16(const uint8_t *p) { return (uint16_t)p[0] | (uint16_t)p[1] << 8; }
static int16_t sle16(const uint8_t *p) {
    uint16_t v = le16(p);
    return (int16_t)(v < 0x8000U ? (int32_t)v : (int32_t)v - 65536);
}
static uint32_t le32(const uint8_t *p) { return (uint32_t)le16(p) | (uint32_t)le16(p + 2) << 16; }

size_t at6010_hci_frame_size(const uint8_t *p, size_t n) {
    if (!p || !n) return 0;
    if (p[0] == 0x59) return n < 3 ? 0 : (size_t)p[2] + 5;
    if (p[0] == 0x5a) return n < 2 ? 0 : p[1] ? (size_t)p[1] + 3 : SIZE_MAX;
    return SIZE_MAX;
}

bool at6010_hci_checksum_valid(const uint8_t *p, size_t n) {
    size_t expected = at6010_hci_frame_size(p, n);
    if (expected == 0 || expected == SIZE_MAX || expected != n) return false;
    size_t check_bytes = p[0] == 0x59 ? 2 : 1;
    uint16_t sum = 0;
    for (size_t i = 0; i < n - check_bytes; ++i) sum += p[i];
    return check_bytes == 2 ? sum == le16(p + n - 2) : (uint8_t)sum == p[n - 1];
}

size_t at6010_hci_consume(const uint8_t *data, size_t size, at6010_hci_frame_cb callback, void *context) {
    size_t used = 0;
    while (used < size) {
        size_t length = at6010_hci_frame_size(data + used, size - used);
        if (length == SIZE_MAX) { ++used; continue; }
        if (!length || length > size - used) break;
        if (!at6010_hci_checksum_valid(data + used, length)) { ++used; continue; }
        if (callback) callback(data + used, length, context);
        used += length;
    }
    return used;
}

int at6010_hci_decode(uint8_t source, const uint8_t *p, size_t n, yoke_rad60_radar_data_t *out) {
    if (!out || !p) return -1;
    yoke_rad60_radar_data_t d = *out;
    memset(&d.radar_info, 0, sizeof(d.radar_info));
    d.source = source;
    d.is_detected = false;
    d.detection_valid = true;
    d.detection_flags = 0;
    d.confidence_valid = false;
    d.range_confidence = d.angle_confidence = 0;
    d.frame_index_valid = false;
    d.frame_index = 0;
    if (source == 0x30 || source == 0 || source == 3) {
        if (n != (source == 3 ? 8U : 20U) || p[0] > 1) return -1;
        d.is_detected = p[0] != 0;
        d.detection_flags = p[1];
        if (source != 3) {
            d.confidence_valid = true;
            d.range_confidence = p[14];
            d.angle_confidence = p[15];
            d.frame_index_valid = true;
            d.frame_index = le32(p + 16);
        }
        if (d.is_detected) {
            d.radar_info.obj_num = 1;
            d.radar_info.obj[0].range_mm = le16(p + 2);
            d.radar_info.obj[0].range_val = le16(p + 2) / 10;
            d.radar_info.obj[0].angle_val = sle16(p + 4);
            // p[6..7] is reserved velocity in V1.0, deliberately not published.
        }
    } else if (source == 5) {
        if (n != 16 || le32(p) > 3) return -1;
        d.radar_info.obj_num = le32(p);
        d.is_detected = d.radar_info.obj_num > 0;
        for (unsigned i = 0; i < d.radar_info.obj_num; ++i) {
            yoke_rad60_target_t *t = &d.radar_info.obj[i];
            t->objid = i;
            t->range_mm = le16(p + 4 + 4 * i);
            t->range_val = t->range_mm / 10;
            t->angle_val = sle16(p + 6 + 4 * i);
        }
    } else if (source == 0x0a) {
        // Preserve support for the original Yoke firmware's compact format.
        if (n < 4 || p[0] > 2 || n < 4U + 4U * p[0]) return -1;
        d.radar_info.obj_num = p[0];
        d.is_detected = p[0] > 0;
        for (unsigned i = 0; i < p[0]; ++i) {
            const uint8_t *obj = p + 4 + 4 * i;
            yoke_rad60_target_t *t = &d.radar_info.obj[i];
            t->range_val = obj[0] < 32 ? obj[0] * 625U / 100U : obj[0] * 685U / 100U;
            t->range_mm = t->range_val * 10;
            t->angle_val = obj[1] < 128 ? obj[1] : (int)obj[1] - 256;
            t->velo_val = (obj[2] < 128 ? (int)obj[2] : (int)obj[2] - 256) / 32;
            t->velocity_valid = true;
            t->objid = obj[3];
        }
    } else return 0;
    *out = d;
    return 1;
}
