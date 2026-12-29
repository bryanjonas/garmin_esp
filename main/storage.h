#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "sdkconfig.h"

#if CONFIG_IDF_TARGET_ESP32S3 && CONFIG_ESPTOOLPY_FLASHSIZE_8MB
#define STORAGE_FILES_PATH "/spiffs/garmin"
#else
#define STORAGE_FILES_PATH "/spiffs"
#endif

void storage_init(void);
bool storage_ready(void);
void storage_info(uint64_t *total, uint64_t *used);
