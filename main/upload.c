#include "upload.h"
#include "storage.h"
#include "wifi_mgr.h"
#include "gfdi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <time.h>
#include "nvs.h"
#include "cJSON.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static upload_status_t state;
static SemaphoreHandle_t lock;
static TaskHandle_t worker;
static volatile bool radio_busy = true;
typedef struct { char name[32]; uint32_t hash; int64_t next_ms; uint8_t attempts; } retry_t;
static retry_t retry[128];
static bool retry_requested;

/* Goal state belongs to the physical watch ID, never to a BLE slot. */
typedef struct { char id[81], json[768], week_start[11]; int64_t fetched_ms; } goal_cache_t;
typedef struct { char id[81]; int64_t due_ms; uint8_t attempts; } goal_refresh_t;
typedef struct { char import_id[37], watch_id[81]; int64_t due_ms; uint8_t attempts; } import_poll_t;
static goal_cache_t goal_cache[2];
static goal_refresh_t goal_refresh[2];
static import_poll_t import_poll[16];
static bool import_reset;
static void import_error_set(const char *message);
static int64_t goal_clock(void) { return esp_timer_get_time() / 1000; }

static bool current_goal_week(const char *start)
{
    time_t now = time(NULL);
    if (now < 1577836800 || strlen(start) != 10) return false;
    struct tm utc;
    if (!gmtime_r(&now, &utc)) return false;
    now -= (time_t)utc.tm_wday * 86400;
    if (!gmtime_r(&now, &utc)) return false;
    char sunday[11];
    if (!strftime(sunday, sizeof sunday, "%Y-%m-%d", &utc)) return false;
    /* UTC invalidates a previous week early for US time zones, never late. */
    return strcmp(start, sunday) >= 0;
}

static goal_cache_t *cache_slot(const char *id)
{
    for (int i = 0; i < 2; i++) if (!strcmp(goal_cache[i].id, id)) return &goal_cache[i];
    return !goal_cache[0].id[0] || goal_cache[0].fetched_ms <= goal_cache[1].fetched_ms ?
           &goal_cache[0] : &goal_cache[1];
}

bool upload_goal_cache_store(const char *id, const char *json)
{
    if (!lock || !upload_watch_id_valid(id) || !json || strlen(json) >= sizeof goal_cache[0].json) return false;
    cJSON *root = cJSON_Parse(json);
    const cJSON *week = root ? cJSON_GetObjectItemCaseSensitive(root, "week_start") : NULL;
    const cJSON *distance = root ? cJSON_GetObjectItemCaseSensitive(root, "weekly_distance_m") : NULL;
    bool stored = false;
    if (cJSON_IsString(week) && week->valuestring && strlen(week->valuestring) == 10 &&
        cJSON_IsNumber(distance) && current_goal_week(week->valuestring)) {
        xSemaphoreTake(lock, portMAX_DELAY);
        goal_cache_t *entry = cache_slot(id);
        strlcpy(entry->id, id, sizeof entry->id);
        strlcpy(entry->json, json, sizeof entry->json);
        strlcpy(entry->week_start, week->valuestring, sizeof entry->week_start);
        entry->fetched_ms = goal_clock();
        state.goal_error[0] = 0;
        xSemaphoreGive(lock);
        stored = true;
    }
    cJSON_Delete(root);
    return stored;
}

bool upload_goal_cache_get(const char *id, char *json, size_t size)
{
    if (!lock || !id || !json || !size) return false;
    bool found = false;
    xSemaphoreTake(lock, portMAX_DELAY);
    for (int i = 0; i < 2; i++) {
        goal_cache_t *entry = &goal_cache[i];
        if (entry->json[0] && entry->fetched_ms > 0 && !strcmp(entry->id, id) &&
            goal_clock() - entry->fetched_ms < 10 * 60 * 1000 &&
            strlen(entry->json) < size && current_goal_week(entry->week_start)) {
            strlcpy(json, entry->json, size);
            found = true;
            break;
        }
    }
    xSemaphoreGive(lock);
    return found;
}

static void goal_schedule(const char *id, int64_t due_ms)
{
    if (!lock || !upload_watch_id_valid(id)) return;
    xSemaphoreTake(lock, portMAX_DELAY);
    int chosen = -1;
    for (int i = 0; i < 2; i++) if (!strcmp(goal_refresh[i].id, id)) { chosen = i; break; }
    if (chosen < 0) for (int i = 0; i < 2; i++) if (!goal_refresh[i].id[0]) { chosen = i; break; }
    if (chosen < 0) chosen = goal_refresh[0].due_ms <= goal_refresh[1].due_ms ? 0 : 1;
    goal_refresh_t *entry = &goal_refresh[chosen];
    strlcpy(entry->id, id, sizeof entry->id);
    entry->due_ms = due_ms;
    entry->attempts = 0;
    for (int i = 0; i < 2; i++) if (!strcmp(goal_cache[i].id, id)) goal_cache[i].fetched_ms = 0;
    xSemaphoreGive(lock);
    if (worker) xTaskNotifyGive(worker);
}

void upload_goal_refresh(const char *id) { goal_schedule(id, goal_clock()); }

static bool valid_url(const char *s)
{
    if (!*s) return true;
    const char *host = !strncmp(s, "http://", 7) ? s + 7 : !strncmp(s, "https://", 8) ? s + 8 : NULL;
    if (!host || !*host || *host == '/') return false;
    for (const char *p = s; *p; p++) if ((unsigned char)*p <= 32) return false;
    return true;
}

static bool runclub_url(const char *url)
{
    const char *scheme = strstr(url, "://");
    const char *path = scheme ? strchr(scheme + 3, '/') : NULL;
    return path && !strcmp(path, "/api/v1/hub/activities");
}

static bool loopback_url(const char *url)
{
    const char *scheme = strstr(url, "://");
    const char *host = scheme ? scheme + 3 : url;
    return (!strncmp(host, "localhost", 9) && (host[9] == ':' || host[9] == '/' || !host[9])) ||
           (!strncmp(host, "127.0.0.1", 9) && (host[9] == ':' || host[9] == '/' || !host[9]));
}

static uint32_t config_hash(const upload_status_t *s)
{
    uint32_t h = 2166136261u;
    const char *parts[] = { s->post_url, s->webhook_url, s->token };
    for (int i = 0; i < 3; i++) {
        for (const unsigned char *p = (const unsigned char *)parts[i]; *p; p++) h = (h ^ *p) * 16777619u;
        h = (h ^ 0xff) * 16777619u;
    }
    return h;
}

static bool hex_n(const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return false;
    return true;
}

static bool fit_type(char c) { return c == 'a' || c == 'm' || c == 's' || c == 'f'; }

static bool new_fit_name(const char *s)
{
    size_t n = strlen(s);
    /* Compact form: full 10-character watch ID, then type/timestamp/index. */
    if (n == 30 && hex_n(s, 10) && s[10] == '_' && fit_type(s[11]) &&
        s[12] == '_' && hex_n(s + 13, 8) && s[21] == '_' &&
        hex_n(s + 22, 4) && !strcmp(s + 26, ".fit")) return true;
    /* Legacy form retained for files already stored on SPIFFS. */
    return n == 31 && s[0] == 'g' && hex_n(s + 1, 10) &&
           s[11] == '_' && fit_type(s[12]) && s[13] == '_' &&
           hex_n(s + 14, 8) && s[22] == '_' && hex_n(s + 23, 4) &&
           !strcmp(s + 27, ".fit");
}
static char fit_kind(const char *s)
{
    if (strlen(s) == 30 && new_fit_name(s)) return s[11];
    if (strlen(s) == 31 && new_fit_name(s)) return s[12];
    return !strncmp(s, "w2_", 3) ? s[3] : s[0];
}

static bool fit_name(const char *s)
{
    if (new_fit_name(s)) return true;
    if (!strncmp(s, "w2_", 3)) s += 3;
    return strlen(s) == 19 && fit_type(s[0]) && s[1] == '_' &&
           hex_n(s + 2, 8) && s[10] == '_' && hex_n(s + 11, 4) &&
           !strcmp(s + 15, ".fit");
}

bool upload_watch_id_valid(const char *id)
{
    if (!id) return false;
    size_t n = strlen(id);
    if (n < 6 || n > 80) return false;
    for (size_t i = 0; i < n; i++) {
        char c = id[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-')) return false;
    }
    return true;
}

static void sidecar_path(const char *name, const char *extension, char *out, size_t size)
{
    size_t n = strlen(name);
    snprintf(out, size, STORAGE_FILES_PATH "/%.*s%s", (int)(n - 4), name, extension);
}

static void marker_path(const char *name, char *out, size_t size)
{
    if (new_fit_name(name)) sidecar_path(name, ".up", out, size);
    else snprintf(out, size, STORAGE_FILES_PATH "/%s.up", name);
}

bool upload_prefix_in_use(const char *prefix)
{
    if (!prefix || strlen(prefix) != 10 || !hex_n(prefix, 10)) return true;
    DIR *d = opendir(STORAGE_FILES_PATH);
    if (!d) return false;
    struct dirent *e;
    bool found = false;
    while ((e = readdir(d))) {
        bool legacy = strlen(e->d_name) >= 12 && e->d_name[0] == 'g' &&
                      !strncmp(e->d_name + 1, prefix, 10) && e->d_name[11] == '_';
        bool compact = strlen(e->d_name) >= 11 && !strncmp(e->d_name, prefix, 10) &&
                       e->d_name[10] == '_';
        if (legacy || compact) {
            found = true;
            break;
        }
    }
    closedir(d);
    return found;
}

bool upload_file_get_owner(const char *name, char *id, size_t size)
{
    if (!fit_name(name) || !id || size == 0) return false;
    char path[80], saved[96];
    sidecar_path(name, ".wid", path, sizeof path);
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    bool ok = fgets(saved, sizeof saved, f) != NULL && fgetc(f) == EOF;
    fclose(f);
    if (!ok) return false;
    saved[strcspn(saved, "\r\n")] = 0;
    bool compact = strlen(name) == 30;
    if (!upload_watch_id_valid(saved) ||
        (new_fit_name(name) && strncmp(name + (compact ? 0 : 1), saved, 10))) return false;
    if (strlen(saved) >= size) return false;
    strlcpy(id, saved, size);
    return true;
}

bool upload_file_set_owner(const char *name, const char *id)
{
    bool compact = strlen(name) == 30;
    if (!fit_name(name) || !upload_watch_id_valid(id) ||
        (new_fit_name(name) && strncmp(name + (compact ? 0 : 1), id, 10))) return false;
    char fit_path[80], path[80], temp[80], old[81];
    snprintf(fit_path, sizeof fit_path, STORAGE_FILES_PATH "/%s", name);
    struct stat st;
    if (stat(fit_path, &st) || !S_ISREG(st.st_mode)) return false;
    sidecar_path(name, ".wid", path, sizeof path);
    if (stat(path, &st) == 0) return upload_file_get_owner(name, old, sizeof old) && !strcmp(old, id);
    sidecar_path(name, ".idt", temp, sizeof temp);
    FILE *f = fopen(temp, "wb");
    if (!f) return false;
    bool ok = fprintf(f, "%s\n", id) > 0 && fflush(f) == 0 && fsync(fileno(f)) == 0;
    if (fclose(f) != 0) ok = false;
    if (ok) ok = rename(temp, path) == 0;
    if (!ok) unlink(temp);
    else { char rejected[80]; sidecar_path(name, ".err", rejected, sizeof rejected); unlink(rejected); }
    return ok;
}

void upload_file_remove_sidecars(const char *name)
{
    if (!fit_name(name)) return;
    char path[80];
    sidecar_path(name, ".wid", path, sizeof path); unlink(path);
    sidecar_path(name, ".idt", path, sizeof path); unlink(path);
    sidecar_path(name, ".err", path, sizeof path); unlink(path);
    sidecar_path(name, ".ert", path, sizeof path); unlink(path);
    sidecar_path(name, ".upt", path, sizeof path); unlink(path);
    marker_path(name, path, sizeof path); unlink(path);
    snprintf(path, sizeof path, STORAGE_FILES_PATH "/%s.up", name); unlink(path);
}

/* A complete FIT has a matching declared length and file CRC. This also rejects
   a download interrupted by power loss before it can be sent to a server. */
static bool valid_fit(FILE *f, size_t size)
{
    uint8_t hdr[14];
    if (size < 14 || fread(hdr, 1, 12, f) != 12) return false;
    uint8_t hn = hdr[0];
    if ((hn != 12 && hn != 14) || memcmp(hdr + 8, ".FIT", 4)) return false;
    if (hn == 14 && (fread(hdr + 12, 1, 2, f) != 2 || gfdi_crc(0, hdr, 12) != rd16(hdr + 12))) return false;
    uint32_t data = rd32(hdr + 4);
    if ((uint64_t)hn + data + 2 != size) return false;
    rewind(f);
    uint8_t buf[512]; size_t left = size - 2;
    uint16_t crc = 0;
    while (left) {
        size_t n = left < sizeof buf ? left : sizeof buf;
        if (fread(buf, 1, n, f) != n) return false;
        crc = gfdi_crc(crc, buf, n);
        left -= n;
    }
    if (fread(buf, 1, 2, f) != 2) return false;
    rewind(f);
    return crc == rd16(buf);
}

static unsigned marker_read(const char *name, uint32_t hash)
{
    char p[80]; marker_path(name, p, sizeof p);
    FILE *f = fopen(p, "rb");
    unsigned long saved = 0; unsigned flags = 0;
    if (f) { if (fscanf(f, "%08lx %x", &saved, &flags) != 2) flags = 0; fclose(f); }
    return saved == hash ? flags : 0;
}

static bool marker_write(const char *name, uint32_t hash, unsigned flags)
{
    char p[80], temp[80]; marker_path(name, p, sizeof p);
    sidecar_path(name, ".upt", temp, sizeof temp);
    FILE *f = fopen(temp, "wb");
    if (!f) return false;
    bool ok = fprintf(f, "%08lx %x\n", (unsigned long)hash, flags) > 0 &&
              fflush(f) == 0 && fsync(fileno(f)) == 0;
    if (fclose(f) != 0) ok = false;
    if (ok) ok = rename(temp, p) == 0;
    if (!ok) unlink(temp);
    return ok;
}

static int error_read(const char *name, uint32_t hash)
{
    char path[80]; sidecar_path(name, ".err", path, sizeof path);
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    unsigned long saved = 0; int status = 0;
    bool ok = fscanf(f, "%08lx %d", &saved, &status) == 2;
    fclose(f);
    return ok && saved == hash && status >= 400 && status <= 599 ? status : 0;
}

static bool error_write(const char *name, uint32_t hash, int status)
{
    char path[80], temp[80];
    sidecar_path(name, ".err", path, sizeof path);
    sidecar_path(name, ".ert", temp, sizeof temp);
    FILE *f = fopen(temp, "wb");
    if (!f) return false;
    bool ok = fprintf(f, "%08lx %d\n", (unsigned long)hash, status) > 0 &&
              fflush(f) == 0 && fsync(fileno(f)) == 0;
    if (fclose(f) != 0) ok = false;
    if (ok) ok = rename(temp, path) == 0;
    if (!ok) unlink(temp);
    return ok;
}

static void error_clear(const char *name)
{
    char path[80]; sidecar_path(name, ".err", path, sizeof path); unlink(path);
}

int upload_file_blocked_status(const char *name)
{
    if (!fit_name(name) || !lock) return 0;
    upload_status_t cfg;
    xSemaphoreTake(lock, portMAX_DELAY); cfg = state; xSemaphoreGive(lock);
    return error_read(name, config_hash(&cfg));
}

static retry_t *retry_entry(const char *name, uint32_t hash, bool create)
{
    retry_t *empty = NULL, *oldest = &retry[0];
    for (size_t i = 0; i < sizeof retry / sizeof retry[0]; i++) {
        if (retry[i].name[0] && retry[i].hash == hash && !strcmp(retry[i].name, name)) return &retry[i];
        if (!retry[i].name[0] && !empty) empty = &retry[i];
        if (retry[i].next_ms < oldest->next_ms) oldest = &retry[i];
    }
    if (!create) return NULL;
    retry_t *entry = empty ? empty : oldest;
    memset(entry, 0, sizeof *entry);
    strlcpy(entry->name, name, sizeof entry->name);
    entry->hash = hash;
    return entry;
}

static bool retry_waiting(const char *name, uint32_t hash)
{
    retry_t *entry = retry_entry(name, hash, false);
    return entry && entry->next_ms > esp_timer_get_time() / 1000;
}

static void retry_schedule(const char *name, uint32_t hash)
{
    retry_t *entry = retry_entry(name, hash, true);
    if (entry->attempts < 5) entry->attempts++;
    uint32_t base = 30000u << (entry->attempts - 1);
    if (base > 600000) base = 600000;
    entry->next_ms = esp_timer_get_time() / 1000 + base + esp_random() % (base / 4 + 1);
}

static void retry_clear(const char *name, uint32_t hash)
{
    retry_t *entry = retry_entry(name, hash, false);
    if (entry) memset(entry, 0, sizeof *entry);
}

static int http_send(const char *url, const char *token, const char *name, const char *watch_id,
                     FILE *file, size_t size, bool webhook, char *reply, size_t reply_size)
{
    if (reply && reply_size) reply[0] = 0;
    esp_http_client_config_t cfg = { .url = url, .timeout_ms = 20000,
        .crt_bundle_attach = esp_crt_bundle_attach };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return 0;
    esp_http_client_set_method(c, HTTP_METHOD_POST);
    if (*token) { char auth[140]; snprintf(auth, sizeof auth, "Bearer %s", token); esp_http_client_set_header(c, "Authorization", auth); }
    char body[256];
    int length;
    if (webhook) {
        wifi_info_t w; wifi_mgr_info(&w);
        length = snprintf(body, sizeof body, "{\"name\":\"%s\",\"size\":%lu,\"url\":\"http://%s/files/%s\"}",
                          name, (unsigned long)size, w.ip, name);
        esp_http_client_set_header(c, "Content-Type", "application/json");
    } else {
        length = (int)size;
        esp_http_client_set_header(c, "Content-Type", "application/vnd.ant.fit");
        esp_http_client_set_header(c, "X-FIT-Filename", name);
        if (*watch_id) esp_http_client_set_header(c, "X-Watch-ID", watch_id);
    }
    esp_err_t open_err = esp_http_client_open(c, length);
    bool ok = open_err == ESP_OK;
    if (ok && webhook) {
        int off = 0;
        while (off < length) {
            int n = esp_http_client_write(c, body + off, length - off);
            if (n <= 0) { ok = false; break; }
            off += n;
        }
    }
    if (ok && !webhook) {
        uint8_t buf[512]; size_t n;
        rewind(file);
        while ((n = fread(buf, 1, sizeof buf, file)) > 0) {
            size_t off = 0;
            while (off < n) {
                int sent = esp_http_client_write(c, (const char *)buf + off, n - off);
                if (sent <= 0) { ok = false; break; }
                off += sent;
            }
            if (!ok) break;
        }
    }
    int status = 0;
    if (ok) {
        esp_http_client_fetch_headers(c);
        status = esp_http_client_get_status_code(c);
        if (reply && reply_size && (status == 200 || status == 202)) {
            int n = esp_http_client_read_response(c, reply, reply_size - 1);
            if (n > 0 && n < reply_size) reply[n] = 0;
            else reply[0] = 0;
        }
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    printf("FIT_DELIVERY file=%s webhook=%d open=%s http=%d body=%s\n",
           name, webhook, esp_err_to_name(open_err), status, ok ? "complete" : "incomplete");
    return status;
}

static bool import_id_valid(const char *id)
{
    if (!id || strlen(id) != 36) return false;
    for (int i = 0; i < 36; i++) {
        char c = id[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) { if (c != '-') return false; }
        else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

static void import_schedule(const char *body, const char *watch_id)
{
    cJSON *root = body && *body ? cJSON_Parse(body) : NULL;
    const cJSON *id = root ? cJSON_GetObjectItemCaseSensitive(root, "import_id") : NULL;
    const cJSON *status = root ? cJSON_GetObjectItemCaseSensitive(root, "status") : NULL;
    if (cJSON_IsString(id) && import_id_valid(id->valuestring) && upload_watch_id_valid(watch_id)) {
        if (cJSON_IsString(status) && !strcmp(status->valuestring, "ready")) {
            upload_goal_refresh(watch_id);
        } else {
            int chosen = -1;
            for (int i = 0; i < 16; i++) {
                if (!strcmp(import_poll[i].import_id, id->valuestring)) { chosen = i; break; }
                if (chosen < 0 && !import_poll[i].import_id[0]) chosen = i;
            }
            if (chosen >= 0) {
                import_poll_t *entry = &import_poll[chosen];
                strlcpy(entry->import_id, id->valuestring, sizeof entry->import_id);
                strlcpy(entry->watch_id, watch_id, sizeof entry->watch_id);
                entry->due_ms = goal_clock() + 3000;
                entry->attempts = 0;
            } else {
                xSemaphoreTake(lock, portMAX_DELAY);
                strlcpy(state.import_error, "Import queue full; goal refresh on next sync", sizeof state.import_error);
                xSemaphoreGive(lock);
            }
        }
    } else if (!(cJSON_IsString(status) && !strcmp(status->valuestring, "deleted"))) {
        import_error_set("RunClub receipt has no usable import ID; refresh on next sync");
    }
    cJSON_Delete(root);
}

static int hub_get(const char *post_url, const char *token, const char *path,
                   char *body, size_t size)
{
    body[0] = 0;
    const char *suffix = "/api/v1/hub/activities";
    size_t base = strlen(post_url) - strlen(suffix);
    char url[320], auth[140];
    int len = snprintf(url, sizeof url, "%.*s%s", (int)base, post_url, path);
    if (len < 0 || len >= sizeof url) return 0;
    esp_http_client_config_t cfg = { .url = url, .timeout_ms = 15000,
        .crt_bundle_attach = esp_crt_bundle_attach };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return 0;
    esp_http_client_set_method(c, HTTP_METHOD_GET);
    snprintf(auth, sizeof auth, "Bearer %s", token);
    esp_http_client_set_header(c, "Authorization", auth);
    memset(auth, 0, sizeof auth);
    int status = 0;
    if (esp_http_client_open(c, 0) == ESP_OK) {
        esp_http_client_fetch_headers(c);
        status = esp_http_client_get_status_code(c);
        if (status == 200) {
            int n = esp_http_client_read_response(c, body, size - 1);
            if (n > 0 && n < size) body[n] = 0;
            else { body[0] = 0; status = 0; }
        }
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return status;
}

static void import_error_set(const char *message)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    strlcpy(state.import_error, message, sizeof state.import_error);
    xSemaphoreGive(lock);
}

static void poll_one_import(const char *post_url, const char *token)
{
    int chosen = -1;
    for (int i = 0; i < 16; i++) if (import_poll[i].import_id[0] &&
        import_poll[i].due_ms <= goal_clock()) { chosen = i; break; }
    if (chosen < 0) return;
    import_poll_t *entry = &import_poll[chosen];
    char path[80], body[768];
    snprintf(path, sizeof path, "/api/v1/hub/imports/%s", entry->import_id);
    int code = hub_get(post_url, token, path, body, sizeof body);
    const char *result = "";
    char detail[80];
    cJSON *root = code == 200 ? cJSON_Parse(body) : NULL;
    const cJSON *id = root ? cJSON_GetObjectItemCaseSensitive(root, "import_id") : NULL;
    const cJSON *watch = root ? cJSON_GetObjectItemCaseSensitive(root, "watch_id") : NULL;
    const cJSON *status = root ? cJSON_GetObjectItemCaseSensitive(root, "status") : NULL;
    const cJSON *server_error = root ? cJSON_GetObjectItemCaseSensitive(root, "error") : NULL;
    printf("RUNCLUB_IMPORT %.8s http=%d status=%s\n", entry->import_id, code,
           cJSON_IsString(status) ? status->valuestring : "unknown");
    if (code == 200 && (!cJSON_IsString(id) || strcmp(id->valuestring, entry->import_id) ||
                        !cJSON_IsString(watch) || strcmp(watch->valuestring, entry->watch_id))) {
        result = "Import identity mismatch; goal unchanged";
    } else if (code == 200 && cJSON_IsString(status) && !strcmp(status->valuestring, "ready")) {
        upload_goal_refresh(entry->watch_id);
        entry->import_id[0] = 0;
    } else if (code == 200 && cJSON_IsString(status) && !strcmp(status->valuestring, "needs_review")) {
        if (cJSON_IsString(server_error) && server_error->valuestring && *server_error->valuestring)
            snprintf(detail, sizeof detail, "FIT needs review: %.58s", server_error->valuestring);
        else strlcpy(detail, "FIT import needs review in RunClub", sizeof detail);
        result = detail;
    } else if (code == 401) result = "RunClub hub token rejected during import check";
    else if (code == 404) result = "RunClub import unavailable for this hub";
    else if (code == 200 && (!cJSON_IsString(status) ||
             (strcmp(status->valuestring, "saved") && strcmp(status->valuestring, "processing")))) {
        result = "RunClub returned unknown import status";
    } else {
        entry->attempts++;
        if (entry->attempts >= 20) {
            if (!code) result = "RunClub import network error; refresh on next sync";
            else if (code == 429) result = "RunClub import rate limited; refresh on next sync";
            else if (code >= 500) result = "RunClub import server error; refresh on next sync";
            else result = "RunClub import still pending; refresh on next sync";
        }
        else {
            unsigned delay = 3000u << (entry->attempts < 5 ? entry->attempts : 5);
            if (delay > 60000) delay = 60000;
            entry->due_ms = goal_clock() + delay;
        }
    }
    if (*result) { import_error_set(result); entry->import_id[0] = 0; }
    cJSON_Delete(root);
}

static void refresh_one_goal(const char *post_url, const char *token)
{
    goal_refresh_t requested = {0}; int chosen = -1;
    xSemaphoreTake(lock, portMAX_DELAY);
    for (int i = 0; i < 2; i++) if (goal_refresh[i].id[0] &&
        goal_refresh[i].due_ms <= goal_clock()) {
        chosen = i; requested = goal_refresh[i]; goal_refresh[i].due_ms = INT64_MAX; break;
    }
    xSemaphoreGive(lock);
    if (chosen < 0) return;
    char path[180], body[768];
    snprintf(path, sizeof path, "/api/v1/hub/watches/%s/weekly-goal", requested.id);
    int code = hub_get(post_url, token, path, body, sizeof body);
    bool invalid = code == 200 && !upload_goal_cache_store(requested.id, body);
    if (invalid) code = 0;
    printf("RUNCLUB_GOAL %.10s http=%d\n", requested.id, code);
    xSemaphoreTake(lock, portMAX_DELAY);
    goal_refresh_t *entry = &goal_refresh[chosen];
    if (!strcmp(entry->id, requested.id) && entry->due_ms == INT64_MAX) {
        if (code == 200 || code == 401 || code == 409 || requested.attempts >= 4) {
            entry->id[0] = 0;
            if (code == 401) strlcpy(state.goal_error, "RunClub hub token rejected for goal", sizeof state.goal_error);
            else if (code == 409) strlcpy(state.goal_error, "Watch not assigned to a RunClub athlete", sizeof state.goal_error);
            else if (invalid) strlcpy(state.goal_error, "Invalid RunClub goal response; retry on next sync", sizeof state.goal_error);
            else if (!code) strlcpy(state.goal_error, "RunClub goal network error; retry on next sync", sizeof state.goal_error);
            else if (code != 200) snprintf(state.goal_error, sizeof state.goal_error,
                                           "RunClub goal HTTP %d; retry on next sync", code);
        } else {
            entry->attempts = requested.attempts + 1;
            entry->due_ms = goal_clock() + 30000u * entry->attempts;
        }
    }
    xSemaphoreGive(lock);
}

static void goal_work(void)
{
    if (radio_busy) return;
    char post_url[193], token[129];
    xSemaphoreTake(lock, portMAX_DELAY);
    bool reset = import_reset;
    import_reset = false;
    xSemaphoreGive(lock);
    if (reset) memset(import_poll, 0, sizeof import_poll);
    wifi_info_t wifi; wifi_mgr_info(&wifi);
    if (wifi.sta != WIFI_ST_CONNECTED ||
        !upload_get_hub_credentials(post_url, sizeof post_url, token, sizeof token)) return;
    poll_one_import(post_url, token);
    refresh_one_goal(post_url, token);
    memset(token, 0, sizeof token);
}

static void run_once(void)
{
    if (radio_busy) return;
    wifi_info_t wifi; wifi_mgr_info(&wifi);
    if (!storage_ready()) return;
    bool online = wifi.sta == WIFI_ST_CONNECTED;
    upload_status_t cfg;
    xSemaphoreTake(lock, portMAX_DELAY);
    cfg = state;
    bool retry_now = retry_requested;
    retry_requested = false;
    xSemaphoreGive(lock);
    if (!cfg.post_url[0] && !cfg.webhook_url[0]) return;
    bool runclub = runclub_url(cfg.post_url);
    uint32_t hash = config_hash(&cfg);
    DIR *d = opendir(STORAGE_FILES_PATH);
    if (!d) return;
    if (retry_now) memset(retry, 0, sizeof retry);
    struct dirent *e;
    int pending = 0, blocked = 0, unassigned = 0, retrying = 0, held = 0, delivered = 0;
    char error[80] = "";
    while ((e = readdir(d))) {
        if (!fit_name(e->d_name)) continue;
        char name[32]; strlcpy(name, e->d_name, sizeof name);
        char path[80]; snprintf(path, sizeof path, STORAGE_FILES_PATH "/%s", name);
        struct stat st;
        if (stat(path, &st) || !S_ISREG(st.st_mode)) continue;
        if (retry_now) error_clear(name);
        unsigned wanted = (cfg.post_url[0] ? 1 : 0) | (cfg.webhook_url[0] ? 2 : 0);
        unsigned flags = marker_read(name, hash);
        if ((flags & wanted) == wanted) continue;
        if (runclub && fit_kind(name) != 'a' && fit_kind(name) != 's') {
            held++;
            continue;
        }
        pending++;
        char owner[81] = "";
        bool has_owner = upload_file_get_owner(name, owner, sizeof owner);
        if (!has_owner && (new_fit_name(name) || (runclub && !(flags & 1)))) {
            unassigned++;
            if (!error[0]) snprintf(error, sizeof error, "Owner unknown: %s", name);
            continue;
        }
        int rejected = error_read(name, hash);
        if (rejected) {
            blocked++;
            if (!error[0]) snprintf(error, sizeof error, "HTTP %d rejected %s", rejected, name);
            continue;
        }
        if (retry_waiting(name, hash)) {
            retrying++;
            if (!error[0]) snprintf(error, sizeof error, "Waiting to retry %s", name);
            continue;
        }
        if (!online) continue;
        FILE *f = fopen(path, "rb");
        if (!f) {
            retry_schedule(name, hash); retrying++;
            if (!error[0]) snprintf(error, sizeof error, "Cannot open %s", name);
            continue;
        }
        if (!valid_fit(f, st.st_size)) {
            fclose(f);
            error_write(name, hash, 422); blocked++;
            if (!error[0]) snprintf(error, sizeof error, "Incomplete or invalid FIT: %s", name);
            continue;
        }
        xSemaphoreTake(lock, portMAX_DELAY);
        state.busy = true;
        strlcpy(state.last_file, name, sizeof state.last_file);
        xSemaphoreGive(lock);
        if ((wanted & 1) && !(flags & 1)) {
            char reply[512];
            int status = http_send(cfg.post_url, cfg.token, name, owner, f, st.st_size, false,
                                   runclub ? reply : NULL, runclub ? sizeof reply : 0);
            bool accepted = runclub ? (status == 200 || status == 202) : (status >= 200 && status < 300);
            if (accepted) {
                if (marker_write(name, hash, flags | 1)) {
                    flags |= 1; retry_clear(name, hash); error_clear(name);
                    if (runclub) import_schedule(reply, owner);
                }
                else { retry_schedule(name, hash); retrying++; if (!error[0]) strlcpy(error, "Could not save FIT delivery receipt", sizeof error); }
            } else if (status >= 400 && status < 500 && status != 408 && status != 429) {
                error_write(name, hash, status); blocked++;
                if (!error[0]) snprintf(error, sizeof error, "HTTP %d rejected %s", status, name);
            } else {
                retry_schedule(name, hash); retrying++;
                if (!error[0]) {
                    if (status) snprintf(error, sizeof error, "HTTP %d for %s", status, name);
                    else snprintf(error, sizeof error, "Network error for %s", name);
                }
            }
        }
        if ((wanted & 2) && !(flags & 2) && (!runclub || (flags & 1))) {
            int status = http_send(cfg.webhook_url, cfg.token, name, owner, f, st.st_size, true, NULL, 0);
            if (status >= 200 && status < 300) {
                if (marker_write(name, hash, flags | 2)) { flags |= 2; retry_clear(name, hash); }
                else { retry_schedule(name, hash); retrying++; if (!error[0]) strlcpy(error, "Could not save webhook receipt", sizeof error); }
            } else {
                retry_schedule(name, hash); retrying++;
                if (!error[0]) {
                    if (status) snprintf(error, sizeof error, "Webhook HTTP %d for %s", status, name);
                    else snprintf(error, sizeof error, "Webhook network error for %s", name);
                }
            }
        }
        fclose(f);
        xSemaphoreTake(lock, portMAX_DELAY);
        state.busy = false;
        xSemaphoreGive(lock);
        if ((flags & wanted) == wanted) { delivered++; pending--; }
    }
    closedir(d);
    xSemaphoreTake(lock, portMAX_DELAY);
    state.pending = pending;
    state.blocked = blocked;
    state.unassigned = unassigned;
    state.retrying = retrying;
    state.held = held;
    state.delivered += delivered;
    strlcpy(state.last_error, error, sizeof state.last_error);
    xSemaphoreGive(lock);
}

static void upload_task(void *arg)
{
    (void)arg;
    int64_t next_upload = 0;
    for (;;) {
        goal_work();
        if (goal_clock() >= next_upload) { run_once(); next_upload = goal_clock() + 30000; }
        if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5000))) next_upload = 0;
    }
}

void upload_start(void)
{
    lock = xSemaphoreCreateMutex();
    nvs_handle_t h;
    if (nvs_open("upload", NVS_READONLY, &h) == ESP_OK) {
        size_t n = sizeof state.post_url; nvs_get_str(h, "post", state.post_url, &n);
        n = sizeof state.webhook_url; nvs_get_str(h, "hook", state.webhook_url, &n);
        n = sizeof state.token; nvs_get_str(h, "token", state.token, &n);
        nvs_close(h);
    }
    xTaskCreate(upload_task, "upload", 6144, NULL, 3, &worker);
}

void upload_notify(void) { if (worker) xTaskNotifyGive(worker); }

void upload_set_radio_busy(bool busy)
{
    radio_busy = busy;
    if (!busy && worker) xTaskNotifyGive(worker);
}

void upload_get_status(upload_status_t *out)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    *out = state;
    out->token_set = state.token[0] != 0;
    memset(out->token, 0, sizeof out->token);
    xSemaphoreGive(lock);
}

bool upload_get_hub_credentials(char *post_url, size_t url_size, char *token, size_t token_size)
{
    if (!post_url || !token || !url_size || !token_size) return false;
    xSemaphoreTake(lock, portMAX_DELAY);
    bool ready = runclub_url(state.post_url) && state.token[0] &&
                 strlen(state.post_url) < url_size && strlen(state.token) < token_size;
    if (ready) {
        strlcpy(post_url, state.post_url, url_size);
        strlcpy(token, state.token, token_size);
    } else {
        post_url[0] = 0;
        token[0] = 0;
    }
    xSemaphoreGive(lock);
    return ready;
}

bool upload_configure(const char *post_url, const char *webhook_url, const char *token)
{
    if (strlen(post_url) >= sizeof state.post_url || strlen(webhook_url) >= sizeof state.webhook_url ||
        strlen(token) >= sizeof state.token || !valid_url(post_url) || !valid_url(webhook_url)) return false;
    for (const unsigned char *p = (const unsigned char *)token; *p; p++)
        if (*p <= 32 || *p >= 127) return false;
    char saved_token[sizeof state.token];
    xSemaphoreTake(lock, portMAX_DELAY);
    strlcpy(saved_token, *token ? token : state.token, sizeof saved_token);
    xSemaphoreGive(lock);
    if (runclub_url(post_url) && (!saved_token[0] || webhook_url[0] || loopback_url(post_url))) return false;
    nvs_handle_t h;
    if (nvs_open("upload", NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t r = nvs_set_str(h, "post", post_url);
    if (r == ESP_OK) r = nvs_set_str(h, "hook", webhook_url);
    if (r == ESP_OK) r = nvs_set_str(h, "token", saved_token);
    if (r == ESP_OK) r = nvs_commit(h);
    nvs_close(h);
    if (r != ESP_OK) return false;
    xSemaphoreTake(lock, portMAX_DELAY);
    strlcpy(state.post_url, post_url, sizeof state.post_url);
    strlcpy(state.webhook_url, webhook_url, sizeof state.webhook_url);
    strlcpy(state.token, saved_token, sizeof state.token);
    memset(goal_cache, 0, sizeof goal_cache);
    memset(goal_refresh, 0, sizeof goal_refresh);
    import_reset = true;
    state.import_error[0] = 0;
    state.goal_error[0] = 0;
    state.pending = state.blocked = state.unassigned = state.retrying = state.held = 0;
    state.last_error[0] = 0;
    xSemaphoreGive(lock);
    upload_notify();
    return true;
}

void upload_retry_blocked(void)
{
    if (!lock) return;
    xSemaphoreTake(lock, portMAX_DELAY);
    retry_requested = true;
    xSemaphoreGive(lock);
    upload_notify();
}
