/* Fixed-location forecast sent as Garmin FIT weather records. */
#include "weather.h"
#include "gfdi.h"
#include "wifi_mgr.h"
#include "esp_http_client.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "cJSON.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WEATHER_STRING_(value) #value
#define WEATHER_STRING(value) WEATHER_STRING_(value)
#define WEATHER_JSON_MAX 4096
#define WEATHER_TX_MAX 1024
#define WEATHER_REFRESH_MS (30 * 60 * 1000)
#define WEATHER_RETRY_MS (2 * 60 * 1000)
static const char forecast_url[] =
    /* This is public forecast data with no credentials. Cardputer ADV has no PSRAM;
     * a second TLS connection can exhaust heap while Garmin requests are active. */
    "http://api.open-meteo.com/v1/forecast?latitude=" WEATHER_STRING(WEATHER_LAT)
    "&longitude=" WEATHER_STRING(WEATHER_LON)
    "&current=temperature_2m,relative_humidity_2m,apparent_temperature,weather_code,wind_speed_10m,wind_direction_10m,dew_point_2m"
    "&hourly=temperature_2m,relative_humidity_2m,apparent_temperature,precipitation_probability,weather_code,wind_speed_10m,wind_direction_10m,dew_point_2m,uv_index"
    "&daily=temperature_2m_max,temperature_2m_min,precipitation_probability_max,weather_code"
    "&timezone=America%2FNew_York&timeformat=unixtime&forecast_hours=12&forecast_days=5&wind_speed_unit=ms";
_Static_assert(sizeof(forecast_url) + 32 < WEATHER_TX_MAX,
               "Weather request URL exceeds HTTP transmit buffer");

static SemaphoreHandle_t lock;
static TaskHandle_t worker;
static weather_snapshot_t snapshot;
static weather_status_t status;
static int64_t fetched_ms, attempt_ms;
static volatile bool radio_busy = true;

static double number(const cJSON *obj, const char *key, double fallback)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsNumber(v) ? v->valuedouble : fallback;
}
static double item(const cJSON *obj, const char *key, int index, double fallback)
{
    const cJSON *a = cJSON_GetObjectItemCaseSensitive(obj, key);
    const cJSON *v = cJSON_GetArrayItem(a, index);
    return cJSON_IsNumber(v) ? v->valuedouble : fallback;
}
static int array_len(const cJSON *obj, const char *key)
{
    return cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(obj, key));
}
static int int_or(double d, int fallback) { return isfinite(d) ? (int)lround(d) : fallback; }

static bool parse_forecast(const char *json, weather_snapshot_t *s)
{
    cJSON *root = cJSON_Parse(json);
    if (!root) return false;
    const cJSON *c = cJSON_GetObjectItemCaseSensitive(root, "current");
    const cJSON *h = cJSON_GetObjectItemCaseSensitive(root, "hourly");
    const cJSON *d = cJSON_GetObjectItemCaseSensitive(root, "daily");
    memset(s, 0, sizeof *s);
    s->utc_offset = int_or(number(root, "utc_offset_seconds", 0), 0);
    s->current.unix_time = (uint32_t)number(c, "time", 0);
    s->current.temp = number(c, "temperature_2m", NAN);
    s->current.feels = number(c, "apparent_temperature", NAN);
    s->current.dew = number(c, "dew_point_2m", NAN);
    s->current.wind = number(c, "wind_speed_10m", NAN);
    s->current.condition = int_or(number(c, "weather_code", NAN), -1);
    s->current.wind_dir = int_or(number(c, "wind_direction_10m", NAN), -1);
    s->current.humidity = int_or(number(c, "relative_humidity_2m", NAN), -1);
    int available_hours = array_len(h, "time");
    int hour_start = 0;
    while (hour_start + 1 < available_hours &&
           item(h, "time", hour_start + 1, 0) <= s->current.unix_time) hour_start++;
    s->current.precip = int_or(item(h, "precipitation_probability", hour_start, NAN), -1);
    s->current.uv = item(h, "uv_index", hour_start, NAN);
    int hn = available_hours - hour_start, dn = array_len(d, "time");
    if (hn > WEATHER_HOURS) hn = WEATHER_HOURS;
    if (dn > WEATHER_DAYS) dn = WEATHER_DAYS;
    s->hour_count = hn; s->day_count = dn;
    for (int i = 0; i < hn; i++) {
        weather_point_t *p = &s->hours[i];
        int at = hour_start + i;
        p->unix_time = (uint32_t)item(h, "time", at, 0);
        p->temp = item(h, "temperature_2m", at, NAN);
        p->feels = item(h, "apparent_temperature", at, NAN);
        p->dew = item(h, "dew_point_2m", at, NAN);
        p->wind = item(h, "wind_speed_10m", at, NAN);
        p->uv = item(h, "uv_index", at, NAN);
        p->condition = int_or(item(h, "weather_code", at, NAN), -1);
        p->wind_dir = int_or(item(h, "wind_direction_10m", at, NAN), -1);
        p->humidity = int_or(item(h, "relative_humidity_2m", at, NAN), -1);
        p->precip = int_or(item(h, "precipitation_probability", at, NAN), -1);
    }
    for (int i = 0; i < dn; i++) {
        weather_point_t *p = &s->days[i];
        p->unix_time = (uint32_t)item(d, "time", i, 0);
        p->low = int_or(item(d, "temperature_2m_min", i, NAN), 127);
        p->high = int_or(item(d, "temperature_2m_max", i, NAN), 127);
        p->condition = int_or(item(d, "weather_code", i, NAN), -1);
        p->precip = int_or(item(d, "precipitation_probability_max", i, NAN), -1);
    }
    if (dn) { s->current.low = s->days[0].low; s->current.high = s->days[0].high; }
    bool valid = s->current.unix_time > GARMIN_EPOCH && isfinite(s->current.temp) && hn > 0 && dn > 0;
    cJSON_Delete(root);
    return valid;
}

typedef struct { char *buf; size_t size; bool overflow; } http_body_t;
static esp_err_t http_event(esp_http_client_event_t *e)
{
    http_body_t *b = e->user_data;
    if (e->event_id == HTTP_EVENT_ON_DATA && !b->overflow) {
        if (b->size + e->data_len > WEATHER_JSON_MAX) { b->overflow = true; return ESP_OK; }
        memcpy(b->buf + b->size, e->data, e->data_len);
        b->size += e->data_len; b->buf[b->size] = 0;
    }
    return ESP_OK;
}

static void fetch_forecast(void)
{
    char *json = malloc(WEATHER_JSON_MAX + 1);
    if (!json) {
        xSemaphoreTake(lock, portMAX_DELAY);
        status.fetching = false;
        strlcpy(status.error, "Not enough memory to fetch forecast", sizeof status.error);
        xSemaphoreGive(lock);
        return;
    }
    http_body_t body = { .buf = json };
    esp_http_client_config_t config = { .url = forecast_url, .event_handler = http_event,
        .user_data = &body, .timeout_ms = 20000, .buffer_size = 1024,
        .buffer_size_tx = WEATHER_TX_MAX,
        .keep_alive_enable = false };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    int http = 0; esp_err_t err = ESP_FAIL;
    if (client) {
        err = esp_http_client_perform(client);
        http = esp_http_client_get_status_code(client);
        esp_http_client_cleanup(client);
    }
    weather_snapshot_t parsed;
    bool valid = err == ESP_OK && http == 200 && !body.overflow && parse_forecast(json, &parsed);
    uint32_t now_unix = valid ? parsed.current.unix_time : 0;
    xSemaphoreTake(lock, portMAX_DELAY);
    status.fetching = false; status.http_status = http;
    if (valid) {
        parsed.revision = snapshot.revision + 1;
        snapshot = parsed;
        status.ready = true; status.revision = parsed.revision;
        status.fetched_unix = now_unix; status.error[0] = 0;
        fetched_ms = esp_timer_get_time() / 1000;
        printf("WEATHER fetched zip=%s current=%ldC hours=%d days=%d\n", WEATHER_ZIP,
               lround(parsed.current.temp), parsed.hour_count, parsed.day_count);
    } else {
        if (body.overflow) strlcpy(status.error, "Forecast response too large", sizeof status.error);
        else if (err != ESP_OK) snprintf(status.error, sizeof status.error, "Forecast network error: %s", esp_err_to_name(err));
        else if (http != 200) snprintf(status.error, sizeof status.error, "Forecast HTTP %d", http);
        else strlcpy(status.error, "Invalid forecast response", sizeof status.error);
        printf("WEATHER %s\n", status.error);
    }
    xSemaphoreGive(lock);
    free(json);
}

static void weather_task(void *arg)
{
    for (;;) {
        wifi_info_t w; wifi_mgr_info(&w);
        int64_t ms = esp_timer_get_time() / 1000;
        bool needed;
        xSemaphoreTake(lock, portMAX_DELAY);
        needed = !radio_busy && w.sta == WIFI_ST_CONNECTED &&
            (attempt_ms == 0 || (ms - attempt_ms >= (status.ready ? WEATHER_REFRESH_MS : WEATHER_RETRY_MS)));
        if (needed) { attempt_ms = ms; status.fetching = true; }
        xSemaphoreGive(lock);
        if (needed) fetch_forecast();
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5000));
    }
}
void weather_start(void)
{
    lock = xSemaphoreCreateMutex();
    xTaskCreate(weather_task, "weather", 8192, NULL, 3, &worker);
}
void weather_refresh(void)
{
    xSemaphoreTake(lock, portMAX_DELAY); attempt_ms = 0; xSemaphoreGive(lock);
    if (worker) xTaskNotifyGive(worker);
}
void weather_set_radio_busy(bool busy)
{
    radio_busy = busy;
    if (!busy && worker) xTaskNotifyGive(worker);
}
bool weather_get(weather_snapshot_t *out)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    bool valid = status.ready && fetched_ms && esp_timer_get_time() / 1000 - fetched_ms < 3 * 60 * 60 * 1000;
    if (valid) *out = snapshot;
    xSemaphoreGive(lock);
    return valid;
}
void weather_get_status(weather_status_t *out)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    *out = status;
    if (fetched_ms && esp_timer_get_time() / 1000 - fetched_ms >= 3 * 60 * 60 * 1000)
        out->ready = false;
    xSemaphoreGive(lock);
}
void weather_watch_status(const char *message, int slot, uint32_t sent_unix)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    strlcpy(status.watch, message, sizeof status.watch);
    status.watch_slot = slot;
    if (sent_unix) status.sent_unix = sent_unix;
    xSemaphoreGive(lock);
}

/* FIT data records use big endian, independent of the little endian GFDI envelope. */
typedef struct { uint8_t number, size, type; } fit_field_t;
static const fit_field_t today[] = {
    {0,1,0},{253,4,0x86},{9,4,0x86},{1,1,1},{14,1,1},{13,1,1},{2,1,0},
    {3,2,0x84},{5,1,2},{4,2,0x84},{6,1,1},{7,1,2},{10,4,0x85},{11,4,0x85},
    {17,1,0},{15,1,1},{8,15,7}
};
static const fit_field_t hourly[] = {
    {0,1,0},{253,4,0x86},{1,1,1},{2,1,0},{3,2,0x84},{4,2,0x84},
    {5,1,2},{6,1,1},{7,1,2},{15,1,1},{16,4,0x88},{17,1,0}
};
static const fit_field_t daily[] = {
    {0,1,0},{253,4,0x86},{14,1,1},{13,1,1},{2,1,0},{5,1,2},{12,1,0},{17,1,0}
};
static void be16(gfdi_msg_t *m, uint16_t n) { gfdi_put8(m, n >> 8); gfdi_put8(m, n); }
static void be32(gfdi_msg_t *m, uint32_t n) { be16(m, n >> 16); be16(m, n); }
static uint32_t fit_time(uint32_t unix_time) { return unix_time > GARMIN_EPOCH ? unix_time - GARMIN_EPOCH : 0xffffffffu; }
static uint8_t fit_condition(int wmo)
{
    if (wmo == 0) return 0;
    if (wmo == 1 || wmo == 2) return 1;
    if (wmo == 3) return 22;
    if (wmo == 45 || wmo == 48) return 8;
    if (wmo >= 51 && wmo <= 57) return 16;
    if (wmo == 61) return 16;
    if (wmo == 63) return 3;
    if (wmo == 65) return 17;
    if (wmo == 66 || wmo == 67) return 7;
    if (wmo == 71 || wmo == 77 || wmo == 85) return 18;
    if (wmo == 73) return 4;
    if (wmo == 75 || wmo == 86) return 19;
    if (wmo >= 80 && wmo <= 82) return 13;
    if (wmo == 95 || wmo == 96 || wmo == 99) return 6;
    return 0xff;
}
static uint8_t sint8(float v)
{
    if (!isfinite(v) || v < -128 || v > 126) return 0x7f;
    return (uint8_t)(int8_t)lroundf(v);
}
static uint8_t uint8(int v) { return v < 0 || v > 254 ? 0xff : v; }
static uint16_t uint16(int v) { return v < 0 || v > 65534 ? 0xffff : v; }
static uint32_t semicircle(double degrees) { return (uint32_t)(int32_t)llround(degrees * (2147483648.0 / 180.0)); }
static void definition(gfdi_msg_t *m, int local, const fit_field_t *fields, int count)
{
    gfdi_put8(m, 0x40 | local); gfdi_put8(m, 0); gfdi_put8(m, 1); be16(m, 128);
    gfdi_put8(m, count);
    for (int i = 0; i < count; i++) {
        gfdi_put8(m, fields[i].number); gfdi_put8(m, fields[i].size); gfdi_put8(m, fields[i].type);
    }
}
size_t weather_fit_definitions(uint8_t *out, size_t cap)
{
    if (cap < 160) return 0;
    gfdi_msg_t m; gfdi_msg_begin(&m, out, cap, GFDI_FIT_DEFINITION);
    definition(&m, 6, today, sizeof today / sizeof today[0]);
    definition(&m, 9, hourly, sizeof hourly / sizeof hourly[0]);
    definition(&m, 10, daily, sizeof daily / sizeof daily[0]);
    return gfdi_msg_finish(&m);
}
static void record(gfdi_msg_t *m, const fit_field_t *fields, int count,
                   const weather_point_t *p, int report, int utc_offset)
{
    gfdi_put8(m, report == 0 ? 6 : report == 1 ? 9 : 10);
    for (int i = 0; i < count; i++) {
        switch (fields[i].number) {
        case 0: gfdi_put8(m, report); break;
        case 253: case 9: be32(m, fit_time(p->unix_time)); break;
        case 1: gfdi_put8(m, sint8(p->temp)); break;
        case 2: gfdi_put8(m, fit_condition(p->condition)); break;
        case 3: be16(m, uint16(p->wind_dir)); break;
        case 4: be16(m, isfinite(p->wind) && p->wind >= 0 && p->wind < 219 ? (uint16_t)lroundf(p->wind * 298) : 0xffff); break;
        case 5: gfdi_put8(m, uint8(p->precip)); break;
        case 6: gfdi_put8(m, sint8(p->feels)); break;
        case 7: gfdi_put8(m, uint8(p->humidity)); break;
        case 8: { char location[15]; memset(location, 0, sizeof location); strlcpy(location, WEATHER_LOCATION, sizeof location); gfdi_putbytes(m, (uint8_t *)location, sizeof location); break; }
        case 10: be32(m, semicircle(WEATHER_LAT)); break;
        case 11: be32(m, semicircle(WEATHER_LON)); break;
        case 12: gfdi_put8(m, p->unix_time ? (uint8_t)(((p->unix_time + utc_offset) / 86400 + 4) % 7) : 0xff); break;
        case 13: gfdi_put8(m, p->high == 127 ? 0x7f : sint8(p->high)); break;
        case 14: gfdi_put8(m, p->low == 127 ? 0x7f : sint8(p->low)); break;
        case 15: gfdi_put8(m, sint8(p->dew)); break;
        case 16: { uint32_t bits = 0xffffffffu; if (isfinite(p->uv)) memcpy(&bits, &p->uv, 4); be32(m, bits); break; }
        case 17: gfdi_put8(m, 0xff); break;
        }
    }
}
size_t weather_fit_data(const weather_snapshot_t *s, uint8_t *out, size_t cap)
{
    if (cap < 550 || !s || s->hour_count < 1 || s->day_count < 1) return 0;
    gfdi_msg_t m; gfdi_msg_begin(&m, out, cap, GFDI_FIT_DATA);
    record(&m, today, sizeof today / sizeof today[0], &s->current, 0, s->utc_offset);
    for (int i = 0; i < s->hour_count; i++)
        record(&m, hourly, sizeof hourly / sizeof hourly[0], &s->hours[i], 1, s->utc_offset);
    for (int i = 0; i < s->day_count; i++)
        record(&m, daily, sizeof daily / sizeof daily[0], &s->days[i], 2, s->utc_offset);
    return gfdi_msg_finish(&m);
}
