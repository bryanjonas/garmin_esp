#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WEATHER_ZIP "SE10 8XJ"
#define WEATHER_LOCATION "Greenwich"
#define WEATHER_LAT 51.47790
#define WEATHER_LON 0.00150
#define WEATHER_HOURS 12
#define WEATHER_DAYS 5

typedef struct {
    uint32_t unix_time;
    float temp, feels, dew, wind, uv;
    int condition, wind_dir, precip, humidity, low, high;
} weather_point_t;

typedef struct {
    weather_point_t current;
    weather_point_t hours[WEATHER_HOURS];
    weather_point_t days[WEATHER_DAYS];
    int hour_count, day_count, utc_offset;
    uint32_t revision;
} weather_snapshot_t;

typedef struct {
    bool ready, fetching;
    uint32_t fetched_unix;
    uint32_t revision;
    int http_status;
    char error[96];
    char watch[80];
    int watch_slot;
    uint32_t sent_unix;
} weather_status_t;

void weather_start(void);
void weather_refresh(void);
void weather_set_radio_busy(bool busy);
bool weather_get(weather_snapshot_t *out);
void weather_get_status(weather_status_t *out);
void weather_watch_status(const char *message, int slot, uint32_t sent_unix);
size_t weather_fit_definitions(uint8_t *out, size_t cap);
size_t weather_fit_data(const weather_snapshot_t *snapshot, uint8_t *out, size_t cap);
