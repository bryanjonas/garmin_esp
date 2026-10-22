/* Garmin Connect IQ "JSON" binary encoding used for web request headers/bodies (derived from Gadgetbridge). */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "cJSON.h"

/* Encode a cJSON tree. Returns malloc'ed buffer (caller frees) or NULL. */
uint8_t *garmin_json_encode(const cJSON *root, size_t *out_len);
/* Decode; returns a new cJSON tree (caller cJSON_Delete) or NULL. */
cJSON *garmin_json_decode(const uint8_t *buf, size_t len);
