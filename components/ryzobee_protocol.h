#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <time.h>
#include "cJSON.h"

#define RYZOBEE_PROTOCOL "ryzobee-ota-v1"
#define RYZOBEE_MAX_MESSAGE 65536

const char *ryzobee_string(const cJSON *object, const char *key);
bool ryzobee_uuid(const char *text);
bool ryzobee_hex256(const char *text);
bool ryzobee_token(const char *text, size_t max_length);
bool ryzobee_timestamp(const char *text, time_t *result);
bool ryzobee_download_url(const char *url);
/* Strict object JSON: no trailing bytes, embedded NUL, duplicate keys or deep trees. */
cJSON *ryzobee_parse(const char *text, size_t length);
