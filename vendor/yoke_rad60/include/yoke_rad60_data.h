#pragma once
#include <stdbool.h>
#include <stdint.h>

#define YOKE_RAD60_MAX_TARGETS 3

typedef struct {
    uint16_t range_val; /* Compatibility: distance in cm, truncated. */
    int16_t angle_val;
    int16_t velo_val;
    uint8_t objid; /* Index for HCI frames, which do not carry a target ID. */
    uint8_t reserved0;
    uint16_t range_mm;
    bool velocity_valid; /* HCI V1.0 velocity is reserved, not a measurement. */
} yoke_rad60_target_t;

typedef struct {
    uint8_t obj_num;
    uint8_t reserved[3];
    yoke_rad60_target_t obj[YOKE_RAD60_MAX_TARGETS];
} yoke_rad60_detection_t;

typedef struct {
    bool is_comm_ok;
    bool is_detected;
    yoke_rad60_detection_t radar_info;
    bool detection_valid;
    bool radar_enabled_valid;
    bool radar_enabled;
    uint8_t source; /* 0x30=query; 0/3/5/0x0a=report; 0xff=none. */
    uint8_t detection_flags;
    bool confidence_valid;
    uint8_t range_confidence;
    uint8_t angle_confidence;
    bool frame_index_valid;
    uint32_t frame_index;
    uint32_t age_ms;
    uint32_t received_frames;
    uint32_t detection_frames;
    uint32_t unsupported_frames;
    uint32_t invalid_payloads;
} yoke_rad60_radar_data_t;
