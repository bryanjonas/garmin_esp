/* ESP32 <-> Garmin Forerunner 935 bridge: BLE central, Multi-Link GFDI, activity file sync.
 * Protocol knowledge derived from Gadgetbridge (AGPL-3.0). */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <ctype.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <dirent.h>
#include <unistd.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "nvs_flash.h"
#if CONFIG_IDF_TARGET_ESP32S3
#include "esp_partition.h"
#endif
#if CONFIG_IDF_TARGET_ESP32
#include "driver/uart.h"
#endif
#include "mbedtls/base64.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/ble_store.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "gfdi.h"
#include "app.h"
#include "wifi_mgr.h"
#include "webui.h"
#include "pbhttp.h"
#include "storage.h"
#include "display.h"
#include "upload.h"
#include "weather.h"
#include "led_strip.h"

#define STATUS_LED_GPIO 48

#define TAG "gc"
#define CFG_NAMESPACE "garmin_esp"
void ble_store_config_init(void);

#if CONFIG_IDF_TARGET_ESP32S3
/* Launcher uses apps_nvs, while a standalone flash uses nvs. Wi-Fi and
 * NimBLE call nvs_open themselves, so redirect that API at link time too. */
static const char *nvs_partition = "nvs";
esp_err_t __wrap_nvs_open(const char *namespace_name, nvs_open_mode_t mode,
                          nvs_handle_t *handle)
{
    return nvs_open_from_partition(nvs_partition, namespace_name, mode, handle);
}
#endif

/* ---------------------------------------------------------------- config */
static ble_addr_t target;            /* watch to bond with; set from the web UI / NVS */
static bool have_target;
static char target_str[18] = "";
static bool target_saved = true;
static bool target_configured;
static ble_addr_t target2;
static bool have_target2;
static char target2_str[18] = "";
static bool target2_saved = true;
static char watch_name[2][20];
static char watch_id[2][33];
static bool valid_watch_name(const char *name);
static bool generated_watch_id(const char *id);
static void ensure_watch_ids(void);
static int active_slot, scan_slot, connecting_slot;
static int64_t last_watch_sync_ms[2];
static uint32_t last_sync_unix2;
static int rotate_to = -1;
static int64_t rotate_after_ms;
static bool cfg_save_str(const char *key, const char *v);
static bool need_pin;
static uint32_t last_sync_unix;
typedef struct { ble_addr_t a; char name[24]; int8_t rssi; int64_t seen_ms; bool garmin; } near_t;
static near_t near_[8];
static volatile uint32_t disc_count;
static uint32_t unix_now(void);
static uint32_t tz_offset;
static void rescan(void);
static void pbtx_on_status(const uint8_t *q, size_t qn);
static int64_t last_rescan_ms;
static int64_t last_nearby_scan_ms;
static const uint8_t CAPS[15] = {0xff,0xff,0x3f,0xef,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0x00,0x03};
#define ML_CLIENT_ID 2ULL
#define SVC_GFDI 1
#define FSZ_MAX 2048
static bool cfg_archive = false;     /* mark files archived on the watch after a verified download */
static bool cfg_sleep = false;       /* include sleep FIT files without monitoring files */
#if CONFIG_IDF_TARGET_ESP32
static bool cfg_auto_dump = true;    /* classic ESP32 serial extraction */
#else
static bool cfg_auto_dump = false;   /* USB console has no file extractor */
#endif
static bool cfg_all_types = false;   /* also pull monitor/sleep/etc. */
#define AUTO_SYNC_PERIOD_MS (10 * 60 * 1000)
static int64_t auto_sync_at;         /* ms timestamp; 0 = none scheduled */
static bool resync_pending;
static bool force_sync_on_init;
static int64_t startup_radio_hold_until;
static bool ble_connecting;

static void cfg_load(void)
{
    nvs_handle_t h; uint8_t v;
    bool legacy = nvs_open(CFG_NAMESPACE, NVS_READONLY, &h) != ESP_OK;
    if (legacy && nvs_open("cfg", NVS_READONLY, &h) != ESP_OK) return;
    if (nvs_get_u8(h, "archive", &v) == ESP_OK) cfg_archive = v;
    if (nvs_get_u8(h, "sleep", &v) == ESP_OK) cfg_sleep = v;
    if (nvs_get_u8(h, "alltypes", &v) == ESP_OK) cfg_all_types = v;
    if (nvs_get_u8(h, "autodump", &v) == ESP_OK) cfg_auto_dump = v;
    size_t l = sizeof target_str;
    target_configured = nvs_get_str(h, "target", target_str, &l) == ESP_OK;
    if (!target_configured) target_str[0] = 0;
    l = sizeof target2_str;
    if (nvs_get_str(h, "target2", target2_str, &l) != ESP_OK) target2_str[0] = 0;
    l = sizeof watch_name[0];
    if (nvs_get_str(h, "name1", watch_name[0], &l) != ESP_OK) watch_name[0][0] = 0;
    l = sizeof watch_name[1];
    if (nvs_get_str(h, "name2", watch_name[1], &l) != ESP_OK) watch_name[1][0] = 0;
    l = sizeof watch_id[0];
    if (nvs_get_str(h, "id1", watch_id[0], &l) != ESP_OK) watch_id[0][0] = 0;
    l = sizeof watch_id[1];
    if (nvs_get_str(h, "id2", watch_id[1], &l) != ESP_OK) watch_id[1][0] = 0;
    if (!valid_watch_name(watch_name[0])) watch_name[0][0] = 0;
    if (!valid_watch_name(watch_name[1])) watch_name[1][0] = 0;
    if (!generated_watch_id(watch_id[0])) watch_id[0][0] = 0;
    if (!generated_watch_id(watch_id[1])) watch_id[1][0] = 0;
    uint32_t tz; if (nvs_get_u32(h, "tz", &tz) == ESP_OK) tz_offset = tz;
    nvs_close(h);
    if (legacy) {
        esp_err_t r = nvs_open(CFG_NAMESPACE, NVS_READWRITE, &h);
        if (r == ESP_OK) {
            if (target_str[0]) r = nvs_set_str(h, "target", target_str);
            if (r == ESP_OK) r = nvs_set_u8(h, "archive", cfg_archive);
            if (r == ESP_OK) r = nvs_set_u8(h, "alltypes", cfg_all_types);
            if (r == ESP_OK) r = nvs_set_u8(h, "autodump", cfg_auto_dump);
            if (r == ESP_OK) r = nvs_set_u32(h, "tz", tz_offset);
            if (r == ESP_OK) r = nvs_commit(h);
            nvs_close(h);
        }
        if (r != ESP_OK) printf("NVS config migration: %s\n", esp_err_to_name(r));
    }
}
static bool parse_addr(const char *s, ble_addr_t *a)
{
    if (strlen(s) != 17) return false;
    for (int i = 0; i < 17; i++) {
        if (i % 3 == 2) { if (s[i] != ':') return false; }
        else if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f') ||
                   (s[i] >= 'A' && s[i] <= 'F'))) return false;
    }
    unsigned b[6]; int used = 0;
    if (sscanf(s, "%2x:%2x:%2x:%2x:%2x:%2x%n", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5], &used) != 6 ||
        used != 17 || s[used]) return false;
    for (int i = 0; i < 6; i++) a->val[5 - i] = b[i];
    a->type = BLE_ADDR_RANDOM;
    return true;
}

static bool valid_watch_name(const char *name)
{
    size_t len = strlen(name);
    if (len > 19) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == ' ' || c == '-' ||
              c == ':' || c == '/' || c == '.' || c == '\'')) return false;
    }
    return true;
}

static bool generated_watch_id(const char *id)
{
    if (strlen(id) != 32) return false;
    for (int i = 0; i < 32; i++)
        if (!((id[i] >= '0' && id[i] <= '9') || (id[i] >= 'a' && id[i] <= 'f'))) return false;
    return true;
}

#if CONFIG_IDF_TARGET_ESP32S3
#define WATCH_FILE STORAGE_FILES_PATH "/watch.txt"
#define WATCH_FILE_TMP STORAGE_FILES_PATH "/watch.tmp"
#define WATCH2_FILE STORAGE_FILES_PATH "/watch2.txt"
#define WATCH2_FILE_TMP STORAGE_FILES_PATH "/watch2.tmp"

static bool sd_target_save_file(const char *path, const char *temp, const char *addr,
                                const char *name, const char *id)
{
    if (!storage_ready()) return false;
    FILE *f = fopen(temp, "w");
    if (!f) { printf("SD target: cannot open temporary file\n"); return false; }
    bool ok = fprintf(f, "%s\n%s\n%s\n", addr, name, id) >= 0 &&
              fflush(f) == 0 && fsync(fileno(f)) == 0;
    if (fclose(f) != 0) ok = false;
    if (!ok) { printf("SD target: write failed\n"); return false; }
    unlink(path);
    if (rename(temp, path) != 0) {
        printf("SD target: rename failed\n");
        return false;
    }
    return true;
}

static bool sd_target_load_file(const char *path, const char *temp, char *out, size_t out_size,
                                char *name, size_t name_size, char *id, size_t id_size)
{
    if (!storage_ready()) return false;
    FILE *f = fopen(path, "r");
    if (!f) f = fopen(temp, "r");
    if (!f) return false;
    char saved[64];
    bool ok = fgets(saved, sizeof saved, f) != NULL;
    char saved_name[64] = "";
    bool have_name = ok && fgets(saved_name, sizeof saved_name, f) != NULL;
    char saved_id[64] = "";
    bool have_id = have_name && fgets(saved_id, sizeof saved_id, f) != NULL;
    fclose(f);
    if (!ok) return false;
    saved[strcspn(saved, "\r\n")] = 0;
    ble_addr_t parsed;
    if (saved[0] && !parse_addr(saved, &parsed)) {
        printf("SD target: invalid address in %s\n", path);
        return false;
    }
    if (have_name) {
        saved_name[strcspn(saved_name, "\r\n")] = 0;
        if (!valid_watch_name(saved_name)) saved_name[0] = 0;
        strlcpy(name, saved_name, name_size);
    } else if (strcasecmp(out, saved)) {
        /* A legacy one-line file can borrow the NVS name only for the same watch. */
        name[0] = 0;
    }
    if (have_id) {
        saved_id[strcspn(saved_id, "\r\n")] = 0;
        strlcpy(id, generated_watch_id(saved_id) ? saved_id : "", id_size);
    } else if (strcasecmp(out, saved)) id[0] = 0;
    if (!saved[0]) { name[0] = 0; id[0] = 0; }
    strlcpy(out, saved, out_size);
    printf("SD target loaded: %s\n", out[0] ? out : "none");
    return true;
}
static bool sd_target_save(const char *addr) { return sd_target_save_file(WATCH_FILE, WATCH_FILE_TMP, addr, watch_name[0], watch_id[0]); }
static bool sd_target2_save(const char *addr) { return sd_target_save_file(WATCH2_FILE, WATCH2_FILE_TMP, addr, watch_name[1], watch_id[1]); }
static bool sd_target_load(void) { return sd_target_load_file(WATCH_FILE, WATCH_FILE_TMP, target_str, sizeof target_str, watch_name[0], sizeof watch_name[0], watch_id[0], sizeof watch_id[0]); }
static bool sd_target2_load(void) { return sd_target_load_file(WATCH2_FILE, WATCH2_FILE_TMP, target2_str, sizeof target2_str, watch_name[1], sizeof watch_name[1], watch_id[1], sizeof watch_id[1]); }
#else
static bool sd_target_save(const char *addr) { (void)addr; return false; }
static bool sd_target2_save(const char *addr) { (void)addr; return false; }
static bool sd_target_load(void) { return false; }
static bool sd_target2_load(void) { return false; }
#endif

static bool target_save_ok(bool nvs_saved, bool sd_saved)
{
#if CONFIG_IDF_TARGET_ESP32S3
    return sd_saved || (!storage_ready() && nvs_saved);
#else
    (void)sd_saved;
    return nvs_saved;
#endif
}

static void target_load_after_storage(void)
{
    if (sd_target_load()) target_configured = true;
    else if (target_str[0]) sd_target_save(target_str);
    if (!sd_target2_load() && target2_str[0]) sd_target2_save(target2_str);
    have_target = target_str[0] && parse_addr(target_str, &target);
    have_target2 = target2_str[0] && parse_addr(target2_str, &target2);
    scan_slot = have_target ? 0 : 1;
}

static void recover_single_bond(void)
{
    if (have_target || have_target2 || target_configured) return;
    ble_addr_t peers[CONFIG_BT_NIMBLE_MAX_BONDS];
    int count = 0;
    if (ble_store_util_bonded_peers(peers, &count, CONFIG_BT_NIMBLE_MAX_BONDS) != 0 || count != 1)
        return;
    target = peers[0];
    have_target = true;
    const uint8_t *v = target.val;
    snprintf(target_str, sizeof target_str, "%02x:%02x:%02x:%02x:%02x:%02x",
             v[5], v[4], v[3], v[2], v[1], v[0]);
    bool nvs_saved = cfg_save_str("target", target_str);
    bool sd_saved = sd_target_save(target_str);
    target_saved = target_save_ok(nvs_saved, sd_saved);
    printf("Recovered saved bond target=%s\n", target_str);
}
static bool cfg_save_str(const char *key, const char *v)
{
    nvs_handle_t h;
    esp_err_t r = nvs_open(CFG_NAMESPACE, NVS_READWRITE, &h);
    if (r != ESP_OK) { printf("NVS target open: %s\n", esp_err_to_name(r)); return false; }
    r = nvs_set_str(h, key, v);
    if (r == ESP_OK) r = nvs_commit(h);
    nvs_close(h);
    if (r != ESP_OK) printf("NVS target save: %s\n", esp_err_to_name(r));
    return r == ESP_OK;
}
static bool cfg_save_watch(int slot, const char *addr)
{
    nvs_handle_t h;
    esp_err_t r = nvs_open(CFG_NAMESPACE, NVS_READWRITE, &h);
    if (r != ESP_OK) return false;
    r = nvs_set_str(h, slot ? "target2" : "target", addr);
    if (r == ESP_OK) r = nvs_set_str(h, slot ? "name2" : "name1", watch_name[slot]);
    if (r == ESP_OK) r = nvs_set_str(h, slot ? "id2" : "id1", watch_id[slot]);
    if (r == ESP_OK) r = nvs_commit(h);
    nvs_close(h);
    if (r != ESP_OK) printf("NVS watch save: %s\n", esp_err_to_name(r));
    return r == ESP_OK;
}

static bool new_watch_id(int slot, char out[33])
{
    static const char hex[] = "0123456789abcdef";
    uint8_t random[16];
    for (int attempt = 0; attempt < 64; attempt++) {
        esp_fill_random(random, sizeof random);
        for (int i = 0; i < 16; i++) {
            out[i * 2] = hex[random[i] >> 4];
            out[i * 2 + 1] = hex[random[i] & 15];
        }
        out[32] = 0;
        if (watch_id[slot ^ 1][0] && !strncmp(out, watch_id[slot ^ 1], 10)) continue;
        char prefix[11]; memcpy(prefix, out, 10); prefix[10] = 0;
        if (!upload_prefix_in_use(prefix)) return true;
    }
    out[0] = 0;
    return false;
}

static void ensure_watch_ids(void)
{
    if (watch_id[0][0] && watch_id[1][0] && !strncmp(watch_id[0], watch_id[1], 10)) {
        watch_id[1][0] = 0;
        printf("Watch ID prefix collision; regenerating watch 2 ID\n");
    }
    for (int slot = 0; slot < 2; slot++) {
        const char *addr = slot ? target2_str : target_str;
        if (!addr[0] || watch_id[slot][0]) continue;
        if (!new_watch_id(slot, watch_id[slot])) { printf("Watch ID generation failed for slot %d\n", slot + 1); continue; }
        bool nvs_saved = cfg_save_watch(slot, addr);
        bool sd_saved = slot ? sd_target2_save(addr) : sd_target_save(addr);
        bool saved = target_save_ok(nvs_saved, sd_saved);
        if (slot) target2_saved = saved; else target_saved = saved;
        if (!saved) { watch_id[slot][0] = 0; printf("Watch ID save failed for slot %d\n", slot + 1); }
    }
}
static void cfg_save_u32(const char *key, uint32_t v)
{
    nvs_handle_t h;
    if (nvs_open(CFG_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u32(h, key, v); nvs_commit(h); nvs_close(h);
}
static void cfg_save(const char *key, bool val)
{
    nvs_handle_t h;
    if (nvs_open(CFG_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, key, val); nvs_commit(h); nvs_close(h);
}

/* ---------------------------------------------------------------- state */
static uint8_t own_addr_type;
static uint16_t conn_h = BLE_HS_CONN_HANDLE_NONE;
static uint16_t mtu = 23;
static uint16_t h_rx, h_tx;           /* ML notify / write value handles */
static int gfdi_handle = -1;
static bool init_done;
typedef enum { WX_IDLE, WX_SETTINGS, WX_DEFINITIONS, WX_DATA } weather_stage_t;
static weather_stage_t weather_stage;
static weather_snapshot_t weather_to_send;
static uint32_t weather_sent_revision, weather_failed_revision;
static bool weather_requested;
static int64_t weather_stage_ms;
static bool weather_host;
static int weather_host_slot;
static uint16_t weather_host_type;
static uint8_t weather_host_payload[594];
static size_t weather_host_len;

typedef enum { EV_NOTIFY, EV_LINK_UP, EV_DISC, EV_CMD, EV_PBTX } ev_kind_t;
typedef struct { uint8_t kind; uint16_t len; uint8_t d[512]; } ev_t;
static QueueHandle_t evq;

static int64_t time_base_us;
static uint32_t time_base_unix;
static bool time_set;

/* ---------------------------------------------------------------- BLE write */
static void ml_write(const uint8_t *data, size_t n)
{
    for (int tries = 0; tries < 200; tries++) {
        int rc = ble_gattc_write_no_rsp_flat(conn_h, h_tx, data, n);
        if (rc == 0) return;
        if (rc == BLE_HS_ENOMEM || rc == BLE_HS_EBUSY) { vTaskDelay(pdMS_TO_TICKS(5)); continue; }
        printf("ml_write rc=%d\n", rc);
        return;
    }
    printf("ml_write gave up\n");
}

static void send_ml_ctl(uint8_t type, uint16_t svc, int arg, bool has_arg)
{
    uint8_t b[13] = {0, type};
    for (int i = 0; i < 8; i++) b[2 + i] = (ML_CLIENT_ID >> (8 * i)) & 0xff;
    if (type == 0 || type == 2) { b[10] = svc & 0xff; b[11] = svc >> 8; b[12] = has_arg ? arg : 0; }
    ml_write(b, 13);
}

static void send_gfdi(const uint8_t *frame, size_t n)
{
    static uint8_t enc[1400];
    if (gfdi_handle < 0 || n > 600) return;
    size_t en = gfdi_cobs_encode(frame, n, enc);
    size_t chunk = mtu - 3 - 1;
    for (size_t off = 0; off < en; off += chunk) {
        uint8_t pkt[520];
        size_t c = en - off < chunk ? en - off : chunk;
        pkt[0] = gfdi_handle;
        memcpy(pkt + 1, enc + off, c);
        ml_write(pkt, c + 1);
    }
}

static void send_ack(uint16_t orig, uint8_t status)
{
    uint8_t b[16]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_RESPONSE);
    gfdi_put16(&m, orig); gfdi_put8(&m, status);
    send_gfdi(b, gfdi_msg_finish(&m));
}

static void send_sysevent(uint8_t ev)
{
    uint8_t b[16]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_SYSTEM_EVENT);
    gfdi_put8(&m, ev); gfdi_put8(&m, 0);
    send_gfdi(b, gfdi_msg_finish(&m));
}

/* ---------------------------------------------------------------- storage */
static void dump_file(const char *name)
{
    char path[64]; snprintf(path, sizeof path, STORAGE_FILES_PATH "/%s", name);
    FILE *f = fopen(path, "rb");
    if (!f) { printf("dump: cannot open %s\n", name); return; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    printf("FILEBEGIN %s %ld\n", name, sz);
    uint8_t in[96]; unsigned char out[140]; uint16_t crc = 0; size_t n;
    while ((n = fread(in, 1, sizeof in, f)) > 0) {
        size_t ol; mbedtls_base64_encode(out, sizeof out - 1, &ol, in, n); out[ol] = 0;
        crc = gfdi_crc(crc, in, n);
        printf("FB64 %s\n", out);
    }
    fclose(f);
    printf("FILEEND %s crc=%04x\n", name, crc);
}

/* pull-based chunk read so the host can verify and retry: FDATA <name> <off> <len> <crc16> <b64> */
static void get_chunk(const char *args)
{
    char name[40]; unsigned off = 0, len = 0;
    if (sscanf(args, "%39s %u %u", name, &off, &len) != 3 || len == 0 || len > 192) { printf("FDATA_ERR bad args\n"); return; }
    char path[64]; snprintf(path, sizeof path, STORAGE_FILES_PATH "/%s", name);
    FILE *f = fopen(path, "rb");
    if (!f) { printf("FDATA_ERR %s nofile\n", name); return; }
    uint8_t in[192]; unsigned char out[280]; size_t ol = 0;
    fseek(f, off, SEEK_SET); size_t n = fread(in, 1, len, f); fclose(f);
    mbedtls_base64_encode(out, sizeof out - 1, &ol, in, n); out[ol] = 0;
    printf("FDATA %s %u %u %04x %s\n", name, off, (unsigned)n, gfdi_crc(0, in, n), out);
}

static void list_files(void)
{
    DIR *d = opendir(STORAGE_FILES_PATH);
    struct dirent *e;
    while (d && (e = readdir(d))) {
        char p[300]; struct stat st; snprintf(p, sizeof p, STORAGE_FILES_PATH "/%s", e->d_name);
        if (stat(p, &st) == 0) printf("FILE %s %ld\n", e->d_name, (long)st.st_size);
    }
    if (d) closedir(d);
    printf("LS_DONE\n");
}

static void remove_files(const char *which)
{
    int removed = 0;
    for (;;) {
        DIR *d = opendir(STORAGE_FILES_PATH); struct dirent *e; char names[32][40]; int n = 0;
        while (d && (e = readdir(d)) && n < 32) {
            size_t len = strlen(e->d_name);
            bool fit = len >= 4 && !strcmp(e->d_name + len - 4, ".fit");
            bool marker = len >= 7 && !strcmp(e->d_name + len - 7, ".fit.up");
            bool sidecar = (len >= 3 && !strcmp(e->d_name + len - 3, ".up")) ||
                           (len >= 4 && (!strcmp(e->d_name + len - 4, ".wid") ||
                                           !strcmp(e->d_name + len - 4, ".idt") ||
                                           !strcmp(e->d_name + len - 4, ".err") ||
                                           !strcmp(e->d_name + len - 4, ".ert") ||
                                           !strcmp(e->d_name + len - 4, ".upt")));
            if ((!strcmp(which, "all") && (fit || marker || sidecar)) ||
                (fit && !strcmp(which, e->d_name)) ||
                (marker && strlen(which) + 3 == len && !strncmp(which, e->d_name, strlen(which))))
                strlcpy(names[n++], e->d_name, 40);
        }
        if (d) closedir(d);
        int batch = 0;
        for (int i = 0; i < n; i++) {
            char p[64]; snprintf(p, sizeof p, STORAGE_FILES_PATH "/%s", names[i]);
            if (unlink(p) == 0) { removed++; batch++; if (strlen(names[i]) >= 4 && !strcmp(names[i] + strlen(names[i]) - 4, ".fit")) upload_file_remove_sidecars(names[i]); }
        }
        if (strcmp(which, "all") || n < 32 || !batch) break;
    }
    printf("RM %d files\n", removed);
}

/* ---------------------------------------------------------------- file sync */
typedef struct { uint16_t idx; uint8_t dtype, sub; uint32_t size, ts; } entry_t;
static entry_t queue_[128];
static int q_head, q_tail;
static struct {
    bool active, got_resp, is_dir;
    entry_t e;
    uint32_t size, off; uint16_t crc;
    FILE *f; uint8_t *dir; char name[40];
    char watch_id[33];
    int64_t last_ms;
} cur;
static bool sync_running;
static int stat_ok, stat_fail, stat_skip;
static int64_t post_sync_disconnect_at;
static int64_t sync_status_until;
static bool sync_status_error;
static bool system_fault;

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

static bool wanted(uint8_t dtype, uint8_t sub)
{
    if (dtype != 128) return false;
    if (sub == 4) return true;                     /* activity */
    if (sub == 49 && cfg_sleep) return true;       /* sleep */
    return cfg_all_types && (sub == 32 || sub == 49 || sub == 44 || sub == 41 || sub == 28 || sub == 15 || sub == 38);
}

static bool entry_name(const entry_t *e, char *out, size_t n)
{
    if (!generated_watch_id(watch_id[active_slot])) return false;
    char t = e->sub == 4 ? 'a' : e->sub == 32 ? 'm' : e->sub == 49 ? 's' : 'f';
    /* SPIFFS reserves one byte for the terminator and accepts at most 30
       visible characters with the current configuration. Keep the full watch
       ID and directory fields, omitting only the redundant leading "g". */
    return snprintf(out, n, "%.10s_%c_%08lx_%04x.fit", watch_id[active_slot], t,
                    (unsigned long)e->ts, e->idx) < n;
}

static void download_next(void);

static void sync_finish(const char *why)
{
    if (cur.f) { fclose(cur.f); cur.f = NULL; }
    free(cur.dir); cur.dir = NULL; cur.active = false;
    if (sync_running) {
        sync_running = false;
        printf("SYNC_END %s ok=%d fail=%d skip=%d\n", why, stat_ok, stat_fail, stat_skip);
        sync_status_error = strcmp(why, "done") != 0 || stat_fail != 0;
        sync_status_until = now_ms() + 5000;
        post_sync_disconnect_at = sync_status_until;
        upload_goal_refresh(watch_id[active_slot]);
        send_sysevent(SYSEV_SYNC_COMPLETE);
        uint32_t finished_at = time_set ? unix_now() : 0;
        last_watch_sync_ms[active_slot] = now_ms();
        if (active_slot == 1) last_sync_unix2 = finished_at;
        else last_sync_unix = finished_at;
        auto_sync_at = now_ms() + (resync_pending ? 1000 : AUTO_SYNC_PERIOD_MS);
        resync_pending = false;
        int other = active_slot ^ 1;
        if (((other == 0 && have_target) || (other == 1 && have_target2)) &&
            (!last_watch_sync_ms[other] || now_ms() - last_watch_sync_ms[other] > AUTO_SYNC_PERIOD_MS)) {
            rotate_to = other;
            weather_status_t wx; weather_get_status(&wx);
            wifi_info_t wifi; wifi_mgr_info(&wifi);
            rotate_after_ms = now_ms() + (!wx.ready && wifi.sta == WIFI_ST_CONNECTED ? 20000 : 5000);
        }
    }
}

static void request_download(uint16_t idx)
{
    uint8_t b[32]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_DOWNLOAD_REQUEST);
    gfdi_put16(&m, idx); gfdi_put32(&m, 0); gfdi_put8(&m, 1 /* NEW */); gfdi_put16(&m, 0); gfdi_put32(&m, 0); gfdi_put8(&m, 0);
    send_gfdi(b, gfdi_msg_finish(&m));
}

static void file_done(bool ok)
{
    if (cur.f) { if (fclose(cur.f) != 0) ok = false; cur.f = NULL; }
    if (!cur.is_dir) {
        char path[64]; snprintf(path, sizeof path, STORAGE_FILES_PATH "/%s", cur.name);
        if (!ok) { unlink(path); stat_fail++; printf("FILE_FAIL %s\n", cur.name); }
        else if (!upload_file_set_owner(cur.name, cur.watch_id)) {
            stat_fail++;
            printf("FILE_OWNER_SAVE_FAIL %s\n", cur.name);
        } else {
            stat_ok++; printf("FILE_OK %s size=%lu crc=%04x\n", cur.name, (unsigned long)cur.size, cur.crc);
            if (cfg_auto_dump) dump_file(cur.name);
            if (cfg_archive) {
                uint8_t b[16]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_SET_FILE_FLAG);
                gfdi_put16(&m, cur.e.idx); gfdi_put8(&m, 0x10);
                send_gfdi(b, gfdi_msg_finish(&m));
            }
        }
    }
    cur.active = false;
    download_next();
}

static void download_next(void)
{
    while (q_head != q_tail) {
        entry_t e = queue_[q_head++ % 128];
        char name[40];
        if (!entry_name(&e, name, sizeof name)) { stat_fail++; printf("FILE_NO_WATCH_ID idx=%u\n", e.idx); continue; }
        char path[64]; snprintf(path, sizeof path, STORAGE_FILES_PATH "/%s", name);
        struct stat st;
        if (stat(path, &st) == 0) {
            char owner[81];
            bool owned = upload_file_get_owner(name, owner, sizeof owner);
            if (owned && strcmp(owner, watch_id[active_slot])) {
                stat_fail++; printf("FILE_ID_COLLISION %s\n", name); continue;
            }
            if (owned && (uint32_t)st.st_size == e.size) {
                stat_skip++; printf("SKIP_HAVE %s\n", name); continue;
            }
            upload_file_remove_sidecars(name); /* a replacement needs a new receipt */
        }
        memset(&cur, 0, sizeof cur);
        cur.active = true; cur.e = e; cur.is_dir = false;
        strlcpy(cur.name, name, sizeof cur.name);
        strlcpy(cur.watch_id, watch_id[active_slot], sizeof cur.watch_id);
        cur.last_ms = now_ms();
        printf("DOWNLOAD idx=%u %s size=%lu\n", e.idx, name, (unsigned long)e.size);
        request_download(e.idx);
        return;
    }
    sync_finish("done");
}

static void start_sync(void)
{
    if (!storage_ready()) { printf("sync: storage unavailable\n"); return; }
    if (sync_running || !init_done) { printf("sync: %s\n", sync_running ? "already running" : "not initialised"); return; }
    int8_t rssi = -127;
    int rssi_rc = ble_gap_conn_rssi(conn_h, &rssi);
    if (conn_h == BLE_HS_CONN_HANDLE_NONE || rssi_rc != 0 || rssi < -60) {
        printf("sync: watch not near rssi=%d threshold=-60 rc=%d\n", rssi, rssi_rc);
        auto_sync_at = now_ms() + 5000;
        return;
    }
    if (!generated_watch_id(watch_id[active_slot])) { printf("sync: watch ID not saved\n"); return; }
    upload_set_radio_busy(true);
    weather_set_radio_busy(true);
    sync_running = true; q_head = q_tail = 0; stat_ok = stat_fail = stat_skip = 0;
    memset(&cur, 0, sizeof cur);
    cur.active = true; cur.is_dir = true; cur.last_ms = now_ms(); strcpy(cur.name, "DIRECTORY");
    printf("SYNC_START\n");
    request_download(0);
}

static void parse_directory(const uint8_t *d, size_t n)
{
    printf("DIRECTORY %u bytes, %u entries\n", (unsigned)n, (unsigned)(n / 16));
    for (size_t i = 0; i + 16 <= n; i += 16) {
        entry_t e = { .idx = rd16(d + i), .dtype = d[i + 2], .sub = d[i + 3], .size = rd32(d + i + 8), .ts = rd32(d + i + 12) };
        uint16_t number = rd16(d + i + 4); uint8_t sflags = d[i + 6], fflags = d[i + 7];
        bool w = wanted(e.dtype, e.sub);
        printf("DIRENT idx=%u type=%u/%u num=%u sflags=0x%02x fflags=0x%02x size=%lu ts=%lu%s\n", e.idx, e.dtype, e.sub, number, sflags, fflags,
               (unsigned long)e.size, (unsigned long)e.ts, w ? " *" : "");
        if (w && q_tail - q_head < 128) queue_[q_tail++ % 128] = e;
    }
}

static void on_download_response(const uint8_t *p, size_t n)
{
    /* p: status, dlstatus, size(4) */
    if (!cur.active) return;
    if (n < 2 || p[0] != ST_ACK || p[1] != 0 || n < 6) { printf("DOWNLOAD_REFUSED %s status=%d dl=%d\n", cur.name, n ? p[0] : -1, n > 1 ? p[1] : -1); file_done(false); return; }
    cur.size = rd32(p + 2); cur.off = 0; cur.crc = 0; cur.got_resp = true; cur.last_ms = now_ms();
    if (cur.is_dir) { cur.dir = malloc(cur.size ? cur.size : 1); if (!cur.dir) { sync_finish("oom"); return; } }
    else {
        char path[64]; snprintf(path, sizeof path, STORAGE_FILES_PATH "/%s", cur.name);
        errno = 0;
        cur.f = fopen(path, "wb");
        if (!cur.f) { printf("fopen failed %s errno=%d (%s)\n", path, errno, strerror(errno)); file_done(false); return; }
    }
    if (cur.size == 0) {
        if (cur.is_dir) { parse_directory(cur.dir, 0); cur.active = false; free(cur.dir); cur.dir = NULL; download_next(); }
        else file_done(true);
    }
}

static void on_chunk(const uint8_t *p, size_t n)
{
    if (!cur.active || !cur.got_resp || n < 7) { printf("stray chunk\n"); return; }
    uint16_t crc = rd16(p + 1); uint32_t off = rd32(p + 3); const uint8_t *d = p + 7; size_t dl = n - 7;
    uint8_t status = 0; /* transfer status: OK */
    uint16_t calc = gfdi_crc(cur.crc, d, dl);
    if (off != cur.off) { printf("CHUNK offset mismatch got=%lu want=%lu\n", (unsigned long)off, (unsigned long)cur.off); status = 4; }
    else if (calc != crc) { printf("CHUNK crc mismatch off=%lu got=%04x calc=%04x\n", (unsigned long)off, crc, calc); status = 3; }
    else if (cur.off + dl > cur.size) { printf("CHUNK overflows file\n"); status = 2; }
    if (status) {
        uint8_t b[24]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_RESPONSE);
        gfdi_put16(&m, GFDI_FILE_TRANSFER_DATA); gfdi_put8(&m, ST_ACK); gfdi_put8(&m, status); gfdi_put32(&m, cur.off);
        send_gfdi(b, gfdi_msg_finish(&m));
        file_done(false);
        return;
    }
    cur.crc = calc;
    if (cur.is_dir) memcpy(cur.dir + cur.off, d, dl);
    else if (fwrite(d, 1, dl, cur.f) != dl) { printf("fwrite failed (storage full?)\n"); status = 2; }
    cur.off += dl; cur.last_ms = now_ms();
    uint8_t b[24]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_RESPONSE);
    gfdi_put16(&m, GFDI_FILE_TRANSFER_DATA); gfdi_put8(&m, ST_ACK); gfdi_put8(&m, status); gfdi_put32(&m, cur.off);
    send_gfdi(b, gfdi_msg_finish(&m));
    if (status) { file_done(false); return; }
    if (cur.off >= cur.size) {
        if (cur.is_dir) { parse_directory(cur.dir, cur.size); free(cur.dir); cur.dir = NULL; cur.active = false; download_next(); }
        else file_done(true);
    }
}

/* ---------------------------------------------------------------- GFDI dispatch */
static uint32_t unix_now(void)
{
    return time_base_unix + (uint32_t)((esp_timer_get_time() - time_base_us) / 1000000);
}

static void send_device_info_reply(uint16_t incoming_proto)
{
    uint8_t b[160]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_RESPONSE);
    gfdi_put16(&m, GFDI_DEVICE_INFORMATION); gfdi_put8(&m, ST_ACK);
    gfdi_put16(&m, 150); gfdi_put16(&m, 0xffff); gfdi_put32(&m, 0xffffffff);
    gfdi_put16(&m, 7791); gfdi_put16(&m, 0xffff);
    gfdi_putstr(&m, "esp-garmin"); gfdi_putstr(&m, "Espressif"); gfdi_putstr(&m, "esp32");
    gfdi_put8(&m, incoming_proto / 100 == 1 ? 1 : 0);
    send_gfdi(b, gfdi_msg_finish(&m));
}

static void after_init(void)
{
    if (init_done) return;
    init_done = true;
    printf("INIT_DONE\n");
    int64_t now = now_ms();
    int64_t elapsed = last_watch_sync_ms[active_slot] ? now - last_watch_sync_ms[active_slot] : INT64_MAX;
    bool due = force_sync_on_init || elapsed >= AUTO_SYNC_PERIOD_MS;
    force_sync_on_init = false;
    auto_sync_at = now + (due ? 3000 : AUTO_SYNC_PERIOD_MS - elapsed);
    printf("AUTO_SYNC_SCHEDULE slot=%d delay_ms=%lld due=%d\n", active_slot + 1,
           (long long)(auto_sync_at - now), due);
    if (!due) {
        /* The connected watch is idle until its next scheduled sync. */
        startup_radio_hold_until = 0;
        upload_set_radio_busy(false);
        weather_set_radio_busy(false);
    }
    uint8_t b[16]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_SUPPORTED_FILE_TYPES);
    send_gfdi(b, gfdi_msg_finish(&m));
    send_sysevent(SYSEV_SYNC_READY);
    if (time_set) send_sysevent(SYSEV_TIME_UPDATED);
}

static void weather_on_response(uint16_t orig, uint8_t code, int applied);

static void on_response(const uint8_t *p, size_t n)
{
    if (n < 3) return;
    uint16_t orig = rd16(p); const uint8_t *q = p + 2; size_t qn = n - 2;
    switch (orig) {
    case GFDI_DOWNLOAD_REQUEST: on_download_response(q, qn); break;
    case GFDI_SUPPORTED_FILE_TYPES:
        printf("SUPPORTED_TYPES status=%d count=%d\n", q[0], qn > 1 ? q[1] : -1);
        break;
    case GFDI_PROTOBUF_RESPONSE: pbtx_on_status(q, qn); break;
    case GFDI_DEVICE_SETTINGS:
    case GFDI_FIT_DEFINITION:
    case GFDI_FIT_DATA:
        if (weather_host)
            printf("WXHOST response step=%u status=%u applied=%d\n", orig, q[0], qn > 1 ? q[1] : -1);
        weather_on_response(orig, q[0], qn > 1 ? q[1] : -1);
        break;
    case GFDI_SET_FILE_FLAG: printf("SET_FILE_FLAG resp status=%d applied=%d\n", q[0], qn > 1 ? q[1] : -1); break;
    default: printf("RESPONSE to %u status=%d\n", orig, q[0]); break;
    }
}

/* ---------------------------------------------------------------- protobuf transport (GFDI 5043/5044) */
#define PB_MAX 6144
static struct { bool active; uint16_t req; uint32_t total, got; uint8_t *buf; } pbrx;

static void send_pb_status(uint16_t req, uint32_t off)
{
    uint8_t b[24]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_RESPONSE);
    gfdi_put16(&m, GFDI_PROTOBUF_REQUEST); gfdi_put8(&m, ST_ACK); gfdi_put16(&m, req); gfdi_put32(&m, off); gfdi_put8(&m, 0); gfdi_put8(&m, 0);
    send_gfdi(b, gfdi_msg_finish(&m));
}

static void pb_complete(uint16_t req, const uint8_t *d, size_t n)
{
    /* Smart messages can contain OAuth tokens and signatures. Log metadata only. */
    uint32_t tag = 0; int shift = 0;
    for (size_t i = 0; i < n && i < 5; i++) {
        tag |= (uint32_t)(d[i] & 0x7f) << shift;
        if (!(d[i] & 0x80)) break;
        shift += 7;
    }
    printf("PB req=%u len=%u service=%lu\n", req, (unsigned)n, (unsigned long)(tag >> 3));
    pbhttp_handle(req, d, n);
}

static void on_protobuf(const uint8_t *p, size_t n)
{
    if (n < 14) { send_ack(GFDI_PROTOBUF_REQUEST, ST_ACK); return; }
    uint16_t req = rd16(p); uint32_t off = rd32(p + 2), total = rd32(p + 6), clen = rd32(p + 10);
    const uint8_t *d = p + 14; if (clen > n - 14) clen = n - 14;
    if (off == 0 && clen == total) { send_ack(GFDI_PROTOBUF_REQUEST, ST_ACK); pb_complete(req, d, clen); return; }
    /* chunked */
    if (off == 0) { free(pbrx.buf); pbrx.buf = total <= PB_MAX ? malloc(total) : NULL; pbrx.active = pbrx.buf != NULL; pbrx.req = req; pbrx.total = total; pbrx.got = 0; }
    if (!pbrx.active || pbrx.req != req || off != pbrx.got || off + clen > pbrx.total) {
        uint8_t b[24]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_RESPONSE);
        gfdi_put16(&m, GFDI_PROTOBUF_REQUEST); gfdi_put8(&m, ST_ACK); gfdi_put16(&m, req); gfdi_put32(&m, off); gfdi_put8(&m, 1); gfdi_put8(&m, 102);
        send_gfdi(b, gfdi_msg_finish(&m));
        return;
    }
    memcpy(pbrx.buf + off, d, clen); pbrx.got += clen;
    send_pb_status(req, off);
    if (pbrx.got == pbrx.total) { pb_complete(req, pbrx.buf, pbrx.total); free(pbrx.buf); pbrx.buf = NULL; pbrx.active = false; }
}

/* ---- protobuf responses to the watch: sent in 375-byte chunks, next chunk after the watch's status */
#define PB_CHUNK 375
typedef struct { uint16_t req; uint8_t *buf; uint32_t total; } pbtx_item_t;
static struct { bool active; pbtx_item_t it; uint32_t off; int64_t last_ms; } pbtx;
static pbtx_item_t pbq[4]; static int pbq_n;

static void pbtx_chunk(void)
{
    uint32_t len = pbtx.it.total - pbtx.off; if (len > PB_CHUNK) len = PB_CHUNK;
    uint8_t b[PB_CHUNK + 24]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_PROTOBUF_RESPONSE);
    gfdi_put16(&m, pbtx.it.req); gfdi_put32(&m, pbtx.off); gfdi_put32(&m, pbtx.it.total); gfdi_put32(&m, len);
    gfdi_putbytes(&m, pbtx.it.buf + pbtx.off, len);
    pbtx.last_ms = now_ms();
    send_gfdi(b, gfdi_msg_finish(&m));
}
static void pbtx_start_next(void)
{
    if (pbtx.active || pbq_n == 0) return;
    pbtx.it = pbq[0]; memmove(pbq, pbq + 1, (--pbq_n) * sizeof pbq[0]);
    pbtx.active = true; pbtx.off = 0;
    printf("PBTX start req=%u total=%lu\n", pbtx.it.req, (unsigned long)pbtx.it.total);
    pbtx_chunk();
}
static void pbtx_done(const char *why)
{
    printf("PBTX end req=%u %s\n", pbtx.it.req, why);
    free(pbtx.it.buf); pbtx.active = false;
    pbtx_start_next();
}
static void pbtx_on_status(const uint8_t *q, size_t qn)   /* RESPONSE to 5044: status, reqId, offset, chunkStatus, code */
{
    if (qn < 9 || !pbtx.active) return;
    uint16_t req = rd16(q + 1); uint32_t off = rd32(q + 3);
    if (q[0] != ST_ACK || q[7] != 0 || q[8] != 0 || req != pbtx.it.req) { printf("PBTX status problem st=%u chunk=%u code=%u\n", q[0], q[7], q[8]); if (req == pbtx.it.req) pbtx_done("aborted"); return; }
    if (pbtx.it.total <= off + PB_CHUNK) { pbtx_done("complete"); return; }
    pbtx.off = off + PB_CHUNK; pbtx_chunk();
}
void gfdi_send_pb_response(uint16_t req, uint8_t *buf, size_t len)
{
    if (req >= 0xFF00) {                       /* self-test: dump instead of transmitting */
        printf("PBTEST_RESPONSE %u ", (unsigned)len);
        for (size_t i = 0; i < len; i++) printf("%02x", buf[i]);
        printf("\n"); free(buf); return;
    }
    pbtx_item_t it = { req, buf, len };
    ev_t e; e.kind = EV_PBTX; e.len = sizeof it; memcpy(e.d, &it, sizeof it);
    if (xQueueSend(evq, &e, pdMS_TO_TICKS(2000)) != pdTRUE) free(buf);
}

static void weather_send_settings(void)
{
    /* One Boolean setting: WEATHER_CONDITIONS_ENABLED. Leave all others untouched. */
    uint8_t b[16]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_DEVICE_SETTINGS);
    gfdi_put8(&m, 1); gfdi_put8(&m, 7); gfdi_put8(&m, 1); gfdi_put8(&m, 1);
    send_gfdi(b, gfdi_msg_finish(&m));
    weather_stage = WX_SETTINGS; weather_stage_ms = now_ms();
    weather_watch_status("Enabling weather on watch", active_slot + 1, 0);
}

static void weather_send_definitions(void)
{
    uint8_t b[200]; size_t n = weather_fit_definitions(b, sizeof b);
    if (!n) { weather_stage = WX_IDLE; return; }
    send_gfdi(b, n);
    weather_stage = WX_DEFINITIONS; weather_stage_ms = now_ms();
    weather_watch_status("Sending weather definitions", active_slot + 1, 0);
}

static void weather_send_data(void)
{
    uint8_t b[600]; size_t n = weather_fit_data(&weather_to_send, b, sizeof b);
    if (!n) { weather_stage = WX_IDLE; return; }
    send_gfdi(b, n);
    weather_stage = WX_DATA; weather_stage_ms = now_ms();
    weather_watch_status("Sending forecast to watch", active_slot + 1, 0);
}

static void weather_tick(void)
{
    if (weather_host) return;
    if (weather_stage != WX_IDLE) {
        if (now_ms() - weather_stage_ms > 10000) {
            printf("WEATHER watch response timeout stage=%d\n", weather_stage);
            weather_failed_revision = weather_to_send.revision;
            weather_stage = WX_IDLE;
            weather_watch_status("Watch did not acknowledge weather", active_slot + 1, 0);
        }
        return;
    }
    if (!init_done || sync_running || cur.active || pbtx.active ||
        (auto_sync_at && auto_sync_at - now_ms() < 6000 && auto_sync_at > now_ms())) return;
    weather_snapshot_t available;
    if (!weather_get(&available)) return;
    if (!weather_requested && (available.revision == weather_sent_revision ||
                               available.revision == weather_failed_revision)) return;
    weather_to_send = available;
    weather_requested = false;
    weather_send_settings();
}

static void weather_on_response(uint16_t orig, uint8_t code, int applied)
{
    weather_stage_t expected = orig == GFDI_DEVICE_SETTINGS ? WX_SETTINGS :
        orig == GFDI_FIT_DEFINITION ? WX_DEFINITIONS : WX_DATA;
    if (weather_stage != expected) return;
    printf("WEATHER response step=%u status=%u applied=%d\n", orig, code, applied);
    if (code != ST_ACK) {
        char message[80]; snprintf(message, sizeof message, "Watch rejected weather step %u (status %u)", orig, code);
        printf("WEATHER %s\n", message);
        weather_failed_revision = weather_to_send.revision;
        weather_stage = WX_IDLE;
        weather_watch_status(message, active_slot + 1, 0);
        return;
    }
    if (orig == GFDI_FIT_DATA && applied != 0) {
        char message[80]; snprintf(message, sizeof message, "Watch did not apply weather data (code %d)", applied);
        printf("WEATHER %s\n", message);
        weather_failed_revision = weather_to_send.revision;
        weather_stage = WX_IDLE;
        weather_watch_status(message, active_slot + 1, 0);
        return;
    }
    if (weather_stage == WX_SETTINGS) weather_send_definitions();
    else if (weather_stage == WX_DEFINITIONS) weather_send_data();
    else {
        weather_stage = WX_IDLE;
        weather_sent_revision = weather_to_send.revision;
        weather_failed_revision = 0;
        weather_requested = false;
        uint32_t sent = time_set ? unix_now() : weather_to_send.current.unix_time;
        printf("WEATHER transfer ACK from watch %d revision=%lu (display unverified)\n", active_slot + 1,
               (unsigned long)weather_sent_revision);
        weather_watch_status("Weather transfer acknowledged; display unverified", active_slot + 1, sent);
    }
}

static void on_frame(const uint8_t *frame, size_t len, void *ctx)
{
    const uint8_t *p; size_t n;
    int type = gfdi_parse(frame, len, &p, &n);
    if (type < 0) { printf("GFDI bad frame len=%u\n", (unsigned)len); return; }
    switch (type) {
    case GFDI_RESPONSE: on_response(p, n); break;
    case GFDI_FILE_TRANSFER_DATA: on_chunk(p, n); break;
    case GFDI_DEVICE_INFORMATION: {
        uint16_t proto = n >= 2 ? rd16(p) : 0;
        printf("DEVINFO proto=%u product=%u sw=%u maxpkt=%u\n", proto, n >= 4 ? rd16(p + 2) : 0, n >= 10 ? rd16(p + 8) : 0, n >= 12 ? rd16(p + 10) : 0);
        send_ack(type, ST_ACK);
        send_device_info_reply(proto);
        break;
    }
    case GFDI_CONFIGURATION: {
        printf("CONFIG from watch, %d cap bytes\n", n ? p[0] : 0);
        if (n >= 5 && p[0] >= 4)
            printf("CONFIG watch weather FIT capability=%d\n", !!(p[4] & (1 << 2)));
        send_ack(type, ST_ACK);
        uint8_t b[40]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_CONFIGURATION);
        gfdi_put8(&m, sizeof CAPS); gfdi_putbytes(&m, CAPS, sizeof CAPS);
        send_gfdi(b, gfdi_msg_finish(&m));
        after_init();
        break;
    }
    case GFDI_CURRENT_TIME_REQUEST: {
        uint32_t ref = n >= 4 ? rd32(p) : 0;
        printf("TIME_REQUEST ref=%lu time_set=%d\n", (unsigned long)ref, time_set);
        if (!time_set) { send_ack(type, ST_UNSUPPORTED); break; }
        uint8_t b[48]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_RESPONSE);
        gfdi_put16(&m, type); gfdi_put8(&m, ST_ACK); gfdi_put32(&m, ref);
        gfdi_put32(&m, unix_now() - GARMIN_EPOCH); gfdi_put32(&m, tz_offset); gfdi_put32(&m, 0); gfdi_put32(&m, 0);
        send_gfdi(b, gfdi_msg_finish(&m));
        break;
    }
    case GFDI_SYNCHRONIZATION:
        printf("SYNCHRONIZATION from watch\n");
        send_ack(type, ST_ACK);
        start_sync();
        break;
    case GFDI_FILE_AVAILABLE: {
        send_ack(type, ST_ACK);
        if (n >= 16) {
            entry_t e = { .idx = rd16(p), .dtype = p[2], .sub = p[3], .size = rd32(p + 8), .ts = rd32(p + 12) };
            printf("FILE_AVAILABLE idx=%u type=%u/%u size=%lu\n", e.idx, e.dtype, e.sub, (unsigned long)e.size);
            if (wanted(e.dtype, e.sub)) { if (sync_running) resync_pending = true; else auto_sync_at = now_ms() + 1000; }
        }
        break;
    }
    case GFDI_PROTOBUF_REQUEST: on_protobuf(p, n); break;
    case GFDI_WEATHER_REQUEST:
        printf("WEATHER_REQUEST format=%u hours=%u\n", n ? p[0] : 0, n >= 10 ? p[9] : 0);
        send_ack(type, ST_ACK);
        weather_requested = true;
        { weather_snapshot_t available; if (!weather_get(&available)) weather_refresh(); }
        weather_watch_status("Watch requested weather", active_slot + 1, 0);
        break;
    case GFDI_BATTERY_STATUS:
        send_ack(type, ST_ACK);
        break;
    default:
        printf("GFDI unhandled type %d (%u bytes) -> UNSUPPORTED\n", type, (unsigned)n);
        send_ack(type, ST_UNSUPPORTED);
        break;
    }
}

static uint8_t dec_buf[2048], dec_tmp[2048];
static gfdi_decoder_t decoder;

static void on_ml_packet(const uint8_t *d, size_t n)
{
    if (n < 1) return;
    if (d[0] == 0) { /* handle management */
        if (n < 10) return;
        uint8_t type = d[1];
        switch (type) {
        case 1: { /* REGISTER_ML_RESP: service u16, status u8, handle u8, reliable u8 */
            if (n < 14) return;
            uint16_t svc = rd16(d + 10); uint8_t st = d[12], h = d[13], rel = n > 14 ? d[14] : 0;
            printf("ML register resp svc=%u status=%u handle=%u reliable=%u\n", svc, st, h, rel);
            if (svc == SVC_GFDI && st == 0) { gfdi_handle = h; gfdi_decoder_reset(&decoder); printf("GFDI_READY\n"); }
            break;
        }
        case 6: /* CLOSE_ALL_RESP */
            printf("ML close-all resp, registering GFDI\n");
            send_ml_ctl(0, SVC_GFDI, 0, true);
            break;
        case 3: printf("ML close handle resp svc=%u\n", rd16(d + 10)); break;
        default: printf("ML ctl type=%u\n", type); break;
        }
        return;
    }
    if (d[0] == gfdi_handle) gfdi_decoder_feed(&decoder, d + 1, n - 1);
    else printf("ML data for unknown handle 0x%02x (%u bytes)\n", d[0], (unsigned)n);
}

static void reset_link_state(void)
{
    gfdi_handle = -1; init_done = false; auto_sync_at = 0; resync_pending = false;
    weather_stage = WX_IDLE; weather_sent_revision = weather_failed_revision = 0; weather_requested = false;
    if (pbtx.active) { free(pbtx.it.buf); pbtx.active = false; }
    while (pbq_n > 0) free(pbq[--pbq_n].buf);
    if (cur.f) { fclose(cur.f); cur.f = NULL; }
    if (cur.active && !cur.is_dir && cur.name[0]) { char p[64]; snprintf(p, sizeof p, STORAGE_FILES_PATH "/%s", cur.name); unlink(p); }
    free(cur.dir); memset(&cur, 0, sizeof cur);
    sync_running = false; q_head = q_tail = 0;
    gfdi_decoder_reset(&decoder);
}

static void weather_host_dump(const char *label, const uint8_t *frame, size_t len)
{
    if (len < 6) return;
    printf("WXHOST %s ", label);
    for (size_t i = 4; i < len - 2; i++) printf("%02x", frame[i]);
    printf("\n");
}

static void weather_host_command(char *line)
{
    int slot = 0;
    if (sscanf(line, "wxhost on %d", &slot) == 1 && slot >= 1 && slot <= 2) {
        weather_host = true;
        weather_host_slot = slot;
        weather_stage = WX_IDLE;
        weather_host_type = 0;
        weather_host_len = 0;
        printf("WXHOST enabled target=%d\n", slot);
    } else if (!strcmp(line, "wxhost off")) {
        weather_host = false;
        weather_host_slot = 0;
        weather_requested = true;
        weather_host_type = 0;
        weather_host_len = 0;
        printf("WXHOST disabled\n");
    } else if (!strcmp(line, "wxstatus")) {
        printf("WXHOST status ready=%d active=%d target=%d enabled=%d buffered=%u\n",
               init_done && gfdi_handle >= 0 && !sync_running && !cur.active && !pbtx.active &&
                   (!auto_sync_at || auto_sync_at - now_ms() > 6000),
               init_done ? active_slot + 1 : 0,
               weather_host_slot, weather_host, (unsigned)weather_host_len);
    } else if (!strcmp(line, "wxdump")) {
        weather_snapshot_t snapshot;
        if (!weather_get(&snapshot)) { printf("WXHOST no forecast\n"); return; }
        uint8_t frame[600];
        size_t n = weather_fit_definitions(frame, sizeof frame);
        weather_host_dump("definition", frame, n);
        n = weather_fit_data(&snapshot, frame, sizeof frame);
        weather_host_dump("data", frame, n);
    } else if (!strncmp(line, "wxbegin ", 8)) {
        unsigned type = (unsigned)atoi(line + 8);
        if (!weather_host || (type != GFDI_DEVICE_SETTINGS && type != GFDI_FIT_DEFINITION && type != GFDI_FIT_DATA)) {
            printf("WXHOST invalid begin\n"); return;
        }
        weather_host_type = type;
        weather_host_len = 0;
        printf("WXHOST begin step=%u\n", type);
    } else if (!strncmp(line, "wxadd ", 6)) {
        const char *hex = line + 6;
        size_t chars = strlen(hex);
        if (!weather_host_type || !weather_host || !chars || (chars & 1) ||
            chars / 2 > sizeof weather_host_payload - weather_host_len) {
            printf("WXHOST invalid chunk\n"); return;
        }
        for (size_t i = 0; i < chars; i++) if (!isxdigit((unsigned char)hex[i])) {
            printf("WXHOST invalid hex\n"); return;
        }
        for (size_t i = 0; i < chars; i += 2) {
            char pair[3] = { hex[i], hex[i + 1], 0 };
            weather_host_payload[weather_host_len++] = (uint8_t)strtoul(pair, NULL, 16);
        }
        printf("WXHOST buffered=%u\n", (unsigned)weather_host_len);
    } else if (!strcmp(line, "wxsend")) {
        if (!weather_host || !weather_host_type || !weather_host_len || !init_done || gfdi_handle < 0) {
            printf("WXHOST not ready\n"); return;
        }
        if (active_slot + 1 != weather_host_slot) {
            printf("WXHOST wrong watch active=%d target=%d\n", active_slot + 1, weather_host_slot);
            return;
        }
        uint8_t frame[600]; gfdi_msg_t m;
        gfdi_msg_begin(&m, frame, sizeof frame, weather_host_type);
        gfdi_putbytes(&m, weather_host_payload, weather_host_len);
        size_t n = gfdi_msg_finish(&m);
        send_gfdi(frame, n);
        printf("WXHOST sent step=%u bytes=%u watch=%d\n", weather_host_type,
               (unsigned)weather_host_len, active_slot + 1);
        weather_host_type = 0;
        weather_host_len = 0;
    }
}

static void handle_cmd(char *line)
{
    if (!strncmp(line, "wx", 2)) weather_host_command(line);
    else if (!strcmp(line, "sync")) {
        if (init_done) start_sync();
        else { force_sync_on_init = true; auto_sync_at = now_ms() + 1000; }
    }
    else if (!strncmp(line, "sync ", 5)) {
        int slot = atoi(line + 5) - 1;
        if (slot < 0 || slot > 1 || !(slot ? have_target2 : have_target)) {
            printf("sync: watch not saved\n");
        } else if (conn_h != BLE_HS_CONN_HANDLE_NONE && active_slot == slot) {
            rotate_to = -1;
            if (sync_running) resync_pending = true;
            else if (init_done) { auto_sync_at = 0; start_sync(); }
            else { force_sync_on_init = true; auto_sync_at = now_ms() + 1000; }
        } else {
            rotate_to = slot; rotate_after_ms = now_ms();
            force_sync_on_init = true;
            if (!sync_running) auto_sync_at = 0;
            if (conn_h == BLE_HS_CONN_HANDLE_NONE) {
                scan_slot = slot; rotate_to = -1; rescan();
            }
            printf("SYNC_SELECT watch=%d\n", slot + 1);
        }
    }
    else if (!strcmp(line, "ls")) list_files();
    else if (!strncmp(line, "dump ", 5)) dump_file(line + 5);
    else if (!strncmp(line, "get ", 4)) get_chunk(line + 4);
    else if (!strncmp(line, "rm ", 3)) remove_files(line + 3);
    else if (!strncmp(line, "archive ", 8)) { cfg_archive = atoi(line + 8); cfg_save("archive", cfg_archive); printf("archive=%d\n", cfg_archive); }
    else if (!strncmp(line, "alltypes ", 9)) { cfg_all_types = atoi(line + 9); cfg_save("alltypes", cfg_all_types); printf("alltypes=%d\n", cfg_all_types); }
    else if (!strncmp(line, "autodump ", 9)) { cfg_auto_dump = atoi(line + 9); cfg_save("autodump", cfg_auto_dump); printf("autodump=%d\n", cfg_auto_dump); }
    else if (!strcmp(line, "status")) printf("STATUS conn=%d mtu=%u gfdi=%d init=%d sync=%d heap=%lu\n", conn_h != BLE_HS_CONN_HANDLE_NONE, mtu, gfdi_handle, init_done, sync_running, (unsigned long)esp_get_free_heap_size());
    else if (!strcmp(line, "time_update") && time_set && init_done) {
        printf("TIME_NOTIFY unix=%lu\n", (unsigned long)unix_now());
        send_sysevent(SYSEV_TIME_UPDATED);
    }
}

static void gfdi_task(void *arg)
{
    static ev_t ev;
    gfdi_decoder_init(&decoder, dec_buf, dec_tmp, sizeof dec_buf, on_frame, NULL);
    for (;;) {
        if (xQueueReceive(evq, &ev, pdMS_TO_TICKS(500)) != pdTRUE) {
            if (startup_radio_hold_until && now_ms() >= startup_radio_hold_until &&
                conn_h == BLE_HS_CONN_HANDLE_NONE && !ble_connecting) {
                startup_radio_hold_until = 0;
                upload_set_radio_busy(false);
                weather_set_radio_busy(false);
                printf("NET_RADIO_STARTUP_RELEASE\n");
            }
            if (post_sync_disconnect_at && now_ms() >= post_sync_disconnect_at &&
                !sync_running && !pbtx.active && weather_stage == WX_IDLE) {
                post_sync_disconnect_at = 0;
                if (rotate_to >= 0) {
                    scan_slot = rotate_to;
                    rotate_to = -1;
                }
                auto_sync_at = 0;
                printf("SYNC_DISCONNECT_AND_RESCAN slot=%d\n", scan_slot + 1);
                if (conn_h != BLE_HS_CONN_HANDLE_NONE)
                    ble_gap_terminate(conn_h, BLE_ERR_REM_USER_CONN_TERM);
                else
                    rescan();
            }
            if (conn_h == BLE_HS_CONN_HANDLE_NONE && now_ms() - last_rescan_ms > 15000) {
                if (have_target && have_target2) scan_slot ^= 1;
                else scan_slot = have_target ? 0 : 1;
                rescan();
            }
            if (pbtx.active && now_ms() - pbtx.last_ms > 10000) pbtx_done("timeout");
            weather_tick();
            if (rotate_to >= 0 && now_ms() >= rotate_after_ms && !sync_running && !pbtx.active && weather_stage == WX_IDLE &&
                (!auto_sync_at || auto_sync_at - now_ms() > 5000)) {
                scan_slot = rotate_to;
                rotate_to = -1;
                auto_sync_at = 0;
                if (conn_h != BLE_HS_CONN_HANDLE_NONE)
                    ble_gap_terminate(conn_h, BLE_ERR_REM_USER_CONN_TERM);
                else rescan();
            }
            if (auto_sync_at && init_done && !sync_running && now_ms() >= auto_sync_at) { auto_sync_at = 0; printf("AUTO_SYNC\n"); start_sync(); }
            if (cur.active && now_ms() - cur.last_ms > 30000) { printf("SYNC_TIMEOUT %s\n", cur.name); if (cur.is_dir) sync_finish("timeout"); else file_done(false); }
            continue;
        }
        switch (ev.kind) {
        case EV_NOTIFY: on_ml_packet(ev.d, ev.len); break;
        case EV_LINK_UP: printf("LINK_UP sending close-all\n"); send_ml_ctl(5, 0, 0, false); break;
        case EV_DISC: reset_link_state(); rescan(); break;
        case EV_PBTX: { pbtx_item_t it; memcpy(&it, ev.d, sizeof it);
            if (gfdi_handle < 0) { free(it.buf); break; }
            if (pbq_n < 4) { pbq[pbq_n++] = it; pbtx_start_next(); } else free(it.buf);
            break; }
        case EV_CMD: ev.d[ev.len] = 0; handle_cmd((char *)ev.d); break;
        }
    }
}

static void post(ev_kind_t k, const void *d, size_t n)
{
    ev_t t; t.kind = k; t.len = n > 511 ? 511 : n;
    if (n) memcpy(t.d, d, t.len);
    xQueueSend(evq, &t, pdMS_TO_TICKS(1000));
}

/* ---------------------------------------------------------------- BLE link */
#define MAX_SVC 12
static struct { uint16_t s, e; } svcs[MAX_SVC];
static int nsvc, cur_svc;
static bool have_rx, have_tx;
static int gap_event(struct ble_gap_event *ev, void *arg);

static int cccd_cb(uint16_t ch, const struct ble_gatt_error *e, struct ble_gatt_attr *a, void *arg)
{
    printf("CCCD write status=%d\n", e->status);
    if (e->status == 0) post(EV_LINK_UP, NULL, 0);
    return 0;
}

static void disc_next_chrs(uint16_t ch);
static int chr_cb(uint16_t ch, const struct ble_gatt_error *e, const struct ble_gatt_chr *c, void *arg)
{
    if (e->status == 0) {
        char s[BLE_UUID_STR_LEN]; ble_uuid_to_str(&c->uuid.u, s);
        if (!strcmp(s, "6a4e2810-667b-11e3-949a-0800200c9a66")) { h_rx = c->val_handle; have_rx = true; }
        if (!strcmp(s, "6a4e2820-667b-11e3-949a-0800200c9a66")) { h_tx = c->val_handle; have_tx = true; }
    } else if (e->status == BLE_HS_EDONE) { cur_svc++; disc_next_chrs(ch); }
    return 0;
}
static void disc_next_chrs(uint16_t ch)
{
    if (cur_svc >= nsvc) {
        printf("GATT_DONE rx=%u tx=%u\n", h_rx, h_tx);
        if (have_rx && have_tx) { uint8_t on[2] = {1, 0}; ble_gattc_write_flat(ch, h_rx + 1, on, 2, cccd_cb, NULL); }
        return;
    }
    ble_gattc_disc_all_chrs(ch, svcs[cur_svc].s, svcs[cur_svc].e, chr_cb, NULL);
}
static int svc_cb(uint16_t ch, const struct ble_gatt_error *e, const struct ble_gatt_svc *s, void *arg)
{
    if (e->status == 0) { if (nsvc < MAX_SVC) { svcs[nsvc].s = s->start_handle; svcs[nsvc].e = s->end_handle; nsvc++; } }
    else if (e->status == BLE_HS_EDONE) { cur_svc = 0; disc_next_chrs(ch); }
    return 0;
}

static void start_scan(void)
{
    wifi_info_t wi;
    wifi_mgr_info(&wi);
    if (wi.ap_active) {
        if (ble_gap_disc_active()) ble_gap_disc_cancel();
        return;
    }
    struct ble_gap_disc_params p = { .passive = 0, .filter_duplicates = 1 };
    int rc = ble_gap_disc(own_addr_type, BLE_HS_FOREVER, &p, gap_event, NULL);
    if (rc) printf("target scan rc=%d\n", rc);
}

static void rescan(void)
{
    /* controller-side duplicate filtering hides devices already seen: restart the scan to see them again */
    if (conn_h != BLE_HS_CONN_HANDLE_NONE || !ble_hs_synced()) return;
    last_rescan_ms = now_ms();
    wifi_info_t wi;
    wifi_mgr_info(&wi);
    if (wi.ap_active) {
        if (ble_gap_disc_active()) ble_gap_disc_cancel();
        return;
    }
    if (ble_gap_disc_active()) ble_gap_disc_cancel();
    start_scan();
}

static int gap_event(struct ble_gap_event *ev, void *arg)
{
    switch (ev->type) {
    case BLE_GAP_EVENT_DISC: {
        disc_count++;
        struct ble_hs_adv_fields f;
        if (ble_hs_adv_parse_fields(&f, ev->disc.data, ev->disc.length_data) == 0) {
            char name[24] = "";
            if (f.name && f.name_len) { int n = f.name_len < 23 ? f.name_len : 23; memcpy(name, f.name, n); name[n] = 0; }
            bool garmin = (f.mfg_data_len >= 2 && f.mfg_data[0] == 0x87 && f.mfg_data[1] == 0x00) || strcasestr(name, "garmin") || strcasestr(name, "forerunner");
            int slot = -1, oldest = 0;
            for (int i = 0; i < 8; i++) {
                if (memcmp(near_[i].a.val, ev->disc.addr.val, 6) == 0 && near_[i].seen_ms) { slot = i; break; }
                if (near_[i].seen_ms < near_[oldest].seen_ms) oldest = i;
            }
            if (slot < 0 && garmin) slot = oldest;
            if (slot >= 0) {
                near_[slot].a = ev->disc.addr; near_[slot].rssi = ev->disc.rssi; near_[slot].seen_ms = now_ms(); near_[slot].garmin = garmin;
                if (name[0]) strlcpy(near_[slot].name, name, sizeof near_[slot].name);
            }
        }
        ble_addr_t *wanted_addr = scan_slot == 0 ? &target : &target2;
        bool selected = scan_slot == 0 ? have_target : have_target2;
        if (conn_h == BLE_HS_CONN_HANDLE_NONE && selected &&
            memcmp(ev->disc.addr.val, wanted_addr->val, 6) == 0) {
            if (ev->disc.rssi < -60) {
                printf("TARGET_TOO_FAR slot=%d rssi=%d threshold=-60\n", scan_slot + 1, ev->disc.rssi);
                break;
            }
            printf("FOUND target %d rssi=%d\n", scan_slot + 1, ev->disc.rssi);
            ble_gap_disc_cancel();
            upload_set_radio_busy(true);
            weather_set_radio_busy(true);
            connecting_slot = scan_slot;
            ble_connecting = true;
            int rc = ble_gap_connect(own_addr_type, &ev->disc.addr, 10000, NULL, gap_event, NULL);
            if (rc) {
                printf("connect rc=%d\n", rc);
                ble_connecting = false;
                upload_set_radio_busy(false);
                weather_set_radio_busy(false);
                start_scan();
            }
        }
        break;
    }
    case BLE_GAP_EVENT_CONNECT:
        printf("CONNECT status=%d\n", ev->connect.status);
        ble_connecting = false;
        if (ev->connect.status == 0) {
            startup_radio_hold_until = 0;
            active_slot = connecting_slot;
            conn_h = ev->connect.conn_handle; mtu = 23; have_rx = have_tx = false;
            printf("security_initiate rc=%d\n", ble_gap_security_initiate(conn_h));
        } else {
            upload_set_radio_busy(false);
            weather_set_radio_busy(false);
            start_scan();
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        printf("DISCONNECT reason=%d (0x%x)\n", ev->disconnect.reason, ev->disconnect.reason);
        conn_h = BLE_HS_CONN_HANDLE_NONE; need_pin = false;
        ble_connecting = false;
        if (rotate_to >= 0) { scan_slot = rotate_to; rotate_to = -1; }
        int64_t now = now_ms();
        bool next_saved = scan_slot == 0 ? have_target : have_target2;
        bool next_due = next_saved &&
            (!last_watch_sync_ms[scan_slot] || now - last_watch_sync_ms[scan_slot] >= AUTO_SYNC_PERIOD_MS);
        if (next_due) {
            startup_radio_hold_until = now + 30000;
            printf("NET_RADIO_HOLD next_sync_slot=%d\n", scan_slot + 1);
        } else {
            startup_radio_hold_until = 0;
            upload_set_radio_busy(false);
            weather_set_radio_busy(false);
        }
        post(EV_DISC, NULL, 0);
        break;
    case BLE_GAP_EVENT_PASSKEY_ACTION:
        printf("PASSKEY_ACTION action=%d\n", ev->passkey.params.action);
        if (ev->passkey.params.action == BLE_SM_IOACT_INPUT) { need_pin = true; printf("NEED_PIN\n"); }
        break;
    case BLE_GAP_EVENT_ENC_CHANGE:
        printf("ENC_CHANGE status=%d\n", ev->enc_change.status); need_pin = false;
        if (ev->enc_change.status == 0) {
            struct ble_gap_conn_desc d; ble_gap_conn_find(ev->enc_change.conn_handle, &d);
            printf("encrypted=%d authenticated=%d bonded=%d\n", d.sec_state.encrypted, d.sec_state.authenticated, d.sec_state.bonded);
            ble_gattc_exchange_mtu(ev->enc_change.conn_handle, NULL, NULL);
        }
        break;
    case BLE_GAP_EVENT_MTU:
        mtu = ev->mtu.value; printf("MTU %d\n", mtu);
        nsvc = 0; ble_gattc_disc_all_svcs(ev->mtu.conn_handle, svc_cb, NULL);
        break;
    case BLE_GAP_EVENT_NOTIFY_RX: {
        if (ev->notify_rx.attr_handle != h_rx) break;
        uint8_t buf[512]; uint16_t n = OS_MBUF_PKTLEN(ev->notify_rx.om);
        if (n > sizeof buf) n = sizeof buf;
        os_mbuf_copydata(ev->notify_rx.om, 0, n, buf);
        post(EV_NOTIFY, buf, n);
        break;
    }
    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        struct ble_gap_conn_desc d; ble_gap_conn_find(ev->repeat_pairing.conn_handle, &d);
        ble_store_util_delete_peer(&d.peer_id_addr);
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }
    default: break;
    }
    return 0;
}

static void on_sync(void)
{
    ble_hs_id_infer_auto(0, &own_addr_type);
    printf("SYNCED scanning for target\n");
    start_scan();
}
static void host_task(void *p) { nimble_port_run(); nimble_port_freertos_deinit(); }

static void status_led_task(void *arg)
{
    led_strip_handle_t strip = NULL;
    led_strip_config_t strip_config = {
        .strip_gpio_num = STATUS_LED_GPIO,
        .max_leds = 1,
        .led_model = LED_MODEL_WS2812,
        .led_pixel_format = LED_PIXEL_FORMAT_GRB,
    };
    led_strip_rmt_config_t rmt_config = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000,
        .mem_block_symbols = 64,
        .flags.with_dma = false,
    };
    esp_err_t err = led_strip_new_rmt_device(&strip_config, &rmt_config, &strip);
    if (err != ESP_OK) {
        printf("STATUS_LED init failed: %s\n", esp_err_to_name(err));
        vTaskDelete(NULL);
        return;
    }

    bool blink_on = false;
    for (;;) {
        uint8_t red = 0, green = 0, blue = 0;
        int64_t now = now_ms();
        if (system_fault) {
            blink_on = !blink_on;
            red = blink_on ? 8 : 0;
        } else if (sync_running) {
            blink_on = !blink_on;
            green = blink_on ? 8 : 0;
        } else if (post_sync_disconnect_at || now < sync_status_until) {
            if (sync_status_error) red = 8;
            else green = 8;
        } else {
            blue = 8;
        }
        led_strip_set_pixel(strip, 0, red, green, blue);
        led_strip_refresh(strip);
        vTaskDelay(pdMS_TO_TICKS(system_fault || sync_running ? 500 : 200));
    }
}

/* ---------------------------------------------------------------- serial commands */
static void cmd_task(void *p)
{
    char line[256]; int n = 0;
    for (;;) {
        uint8_t c;
#if CONFIG_IDF_TARGET_ESP32
        if (uart_read_bytes(UART_NUM_0, &c, 1, portMAX_DELAY) != 1) continue;
#else
        int ch = getchar();
        if (ch == EOF) { vTaskDelay(pdMS_TO_TICKS(100)); clearerr(stdin); continue; }
        c = (uint8_t)ch;
#endif
        if (c != '\n' && c != '\r') { if (n < sizeof line - 1) line[n++] = c; continue; }
        line[n] = 0; n = 0;
        if (!strncmp(line, "pin ", 4) && conn_h != BLE_HS_CONN_HANDLE_NONE) {
            struct ble_sm_io io = { .action = BLE_SM_IOACT_INPUT, .passkey = strtoul(line + 4, NULL, 10) };
            printf("inject pin rc=%d\n", ble_sm_inject_io(conn_h, &io));
        } else if (!strcmp(line, "unbond")) { ble_store_clear(); printf("bonds cleared\n"); }
        else if (!strcmp(line, "disc") && conn_h != BLE_HS_CONN_HANDLE_NONE) ble_gap_terminate(conn_h, BLE_ERR_REM_USER_CONN_TERM);
        else if (!strncmp(line, "pbtest ", 7)) { char u[200]; sscanf(line + 7, "%199s", u); pbhttp_selftest(u, strstr(line, " post") != NULL); }
        else if (!strncmp(line, "oauthtest ", 10)) { char e[80]; printf("oauthtest %s\n", pbhttp_oauth_submit(line + 10, e, sizeof e) ? "sent" : e); }
        else if (!strcmp(line, "near")) { app_near_t n[8]; int c = app_nearby(n, 8); for (int i = 0; i < c; i++) printf("NEAR %s '%s' rssi=%d age=%us\n", n[i].addr, n[i].name, n[i].rssi, (unsigned)n[i].age_s); printf("NEAR_DONE %d disc_events=%lu\n", c, (unsigned long)disc_count); }
        else if (!strncmp(line, "target ", 7)) printf("target %s\n", app_set_target(line + 7) ? "ok" : "invalid");
        else if (!strncmp(line, "add ", 4)) printf("add %s\n", app_add_target(line + 4) ? "ok" : "failed");
        else if (!strncmp(line, "remove ", 7)) printf("remove %s\n", app_remove_target(atoi(line + 7) - 1) ? "ok" : "failed");
        else if (!strncmp(line, "wifi ", 5)) {
            wifi_mgr_serial(line + 5);
        }
        else if (!strncmp(line, "time ", 5)) {
            unsigned long u = 0; long tz = 0; sscanf(line + 5, "%lu %ld", &u, &tz);
            app_set_time(u, tz, true);
        } else if (line[0]) post(EV_CMD, line, strlen(line));
    }
}

/* ---------------------------------------------------------------- app.h API */
void app_get_status(app_status_t *s)
{
    memset(s, 0, sizeof *s);
    s->ble_connected = conn_h != BLE_HS_CONN_HANDLE_NONE; s->gfdi_ready = gfdi_handle >= 0; s->init_done = init_done;
    s->sync_running = sync_running; s->need_pin = need_pin; s->have_target = have_target || have_target2; s->mtu = mtu;
    s->stat_ok = stat_ok; s->stat_fail = stat_fail; s->stat_skip = stat_skip;
    if (cur.active) { strlcpy(s->cur_file, cur.name, sizeof s->cur_file); s->cur_off = cur.off; s->cur_size = cur.size; }
    s->last_sync_unix = last_sync_unix;
    s->last_sync_unix2 = last_sync_unix2;
    s->cfg_archive = cfg_archive; s->cfg_sleep = cfg_sleep; s->cfg_all_types = cfg_all_types; s->cfg_auto_dump = cfg_auto_dump;
    strlcpy(s->target, target_str, sizeof s->target);
    strlcpy(s->target2, target2_str, sizeof s->target2);
    strlcpy(s->name1, watch_name[0], sizeof s->name1);
    strlcpy(s->name2, watch_name[1], sizeof s->name2);
    strlcpy(s->id1, watch_id[0], sizeof s->id1);
    strlcpy(s->id2, watch_id[1], sizeof s->id2);
    s->target2_saved = target2_saved;
    s->active_watch = conn_h != BLE_HS_CONN_HANDLE_NONE ? active_slot + 1 : 0;
    s->time_set = time_set; s->unix_now = time_set ? unix_now() : 0; s->tz_offset = tz_offset;
    s->target_saved = target_saved;
}
void app_command(const char *cmd) { post(EV_CMD, cmd, strlen(cmd)); }
bool app_sync_watch(int slot)
{
    if (slot < 1 || slot > 2 || !(slot == 1 ? have_target : have_target2)) return false;
    char command[8]; snprintf(command, sizeof command, "sync %d", slot);
    app_command(command);
    return true;
}
void app_enter_pin(uint32_t pin)
{
    if (conn_h == BLE_HS_CONN_HANDLE_NONE) return;
    struct ble_sm_io io = { .action = BLE_SM_IOACT_INPUT, .passkey = pin };
    printf("inject pin rc=%d\n", ble_sm_inject_io(conn_h, &io));
}
void app_disconnect(void) { if (conn_h != BLE_HS_CONN_HANDLE_NONE) ble_gap_terminate(conn_h, BLE_ERR_REM_USER_CONN_TERM); }
void app_unbond(void) { ble_store_clear(); printf("bonds cleared\n"); }
static void forget_target_bond(const ble_addr_t *addr)
{
    ble_addr_t peers[CONFIG_BT_NIMBLE_MAX_BONDS]; int count = 0;
    if (ble_store_util_bonded_peers(peers, &count, CONFIG_BT_NIMBLE_MAX_BONDS) != 0) return;
    for (int i = 0; i < count; i++)
        if (!memcmp(peers[i].val, addr->val, sizeof addr->val)) ble_store_util_delete_peer(&peers[i]);
}
void app_set_config(const char *key, bool v)
{
    if (!strcmp(key, "archive")) cfg_archive = v;
    else if (!strcmp(key, "sleep")) cfg_sleep = v;
    else if (!strcmp(key, "alltypes")) cfg_all_types = v;
    else if (!strcmp(key, "autodump")) cfg_auto_dump = v;
    else return;
    cfg_save(key, v);
}
bool app_set_target(const char *addr)
{
    ble_addr_t a;
    if (addr[0] && !parse_addr(addr, &a)) return false;
    if (addr[0] && have_target2 && !strcasecmp(addr, target2_str)) return false;
    if (addr[0] && have_target && !strcasecmp(addr, target_str)) {
        ensure_watch_ids();
        return generated_watch_id(watch_id[0]);
    }
    char new_id[33] = "";
    if (addr[0] && !new_watch_id(0, new_id)) return false;
    watch_name[0][0] = 0;
    strlcpy(watch_id[0], new_id, sizeof watch_id[0]);
    app_disconnect();
    if (have_target) forget_target_bond(&target);
    if (!addr[0]) have_target = false; else { target = a; have_target = true; }
    rotate_to = -1;
    scan_slot = have_target ? 0 : 1;
    strlcpy(target_str, addr, sizeof target_str);
    target_configured = true;
    bool nvs_saved = cfg_save_watch(0, target_str);
    bool sd_saved = sd_target_save(target_str);
    target_saved = target_save_ok(nvs_saved, sd_saved);
    if (!target_saved) { watch_id[0][0] = 0; printf("Target is active but could not be saved\n"); }
    printf("target=%s\n", target_str);
    rescan();
    return target_saved;
}
bool app_add_target(const char *addr)
{
    ble_addr_t a;
    if (!addr[0] || !parse_addr(addr, &a)) return false;
    if (have_target && !strcasecmp(addr, target_str)) return true;
    if (have_target2 && !strcasecmp(addr, target2_str)) return true;
    if (!have_target) return app_set_target(addr);
    if (have_target2) return false;
    char new_id[33];
    if (!new_watch_id(1, new_id)) return false;
    target2 = a; have_target2 = true;
    strlcpy(target2_str, addr, sizeof target2_str);
    watch_name[1][0] = 0;
    strlcpy(watch_id[1], new_id, sizeof watch_id[1]);
    bool nvs_saved = cfg_save_watch(1, target2_str);
    bool sd_saved = sd_target2_save(target2_str);
    target2_saved = target_save_ok(nvs_saved, sd_saved);
    if (!target2_saved) watch_id[1][0] = 0;
    printf("target2=%s saved=%d\n", target2_str, target2_saved);
    if (conn_h == BLE_HS_CONN_HANDLE_NONE) { scan_slot = 1; rescan(); }
    else { rotate_to = 1; rotate_after_ms = now_ms() + 5000; }
    return target2_saved;
}
bool app_remove_target(int slot)
{
    if (slot == 0) return app_set_target("");
    if (slot != 1) return false;
    if (active_slot == 1) app_disconnect();
    if (have_target2) forget_target_bond(&target2);
    have_target2 = false; target2_str[0] = 0; watch_name[1][0] = 0; watch_id[1][0] = 0;
    rotate_to = -1;
    bool nvs_saved = cfg_save_watch(1, "");
    bool sd_saved = sd_target2_save("");
    target2_saved = target_save_ok(nvs_saved, sd_saved);
    scan_slot = 0; rescan();
    return target2_saved;
}
bool app_set_watch_name(int slot, const char *name)
{
    if (slot < 0 || slot > 1 || !name ||
        !(slot ? have_target2 : have_target) || !valid_watch_name(name)) return false;
    strlcpy(watch_name[slot], name, sizeof watch_name[slot]);
    bool nvs_saved = cfg_save_str(slot ? "name2" : "name1", watch_name[slot]);
    bool sd_saved = slot ? sd_target2_save(target2_str) : sd_target_save(target_str);
    return target_save_ok(nvs_saved, sd_saved);
}
int app_nearby(app_near_t *out, int max)
{
    int n = 0;
    for (int i = 0; i < 8 && n < max; i++) {
        if (!near_[i].seen_ms || now_ms() - near_[i].seen_ms > 120000) continue;
        const uint8_t *v = near_[i].a.val;
        snprintf(out[n].addr, sizeof out[n].addr, "%02x:%02x:%02x:%02x:%02x:%02x", v[5], v[4], v[3], v[2], v[1], v[0]);
        strlcpy(out[n].name, near_[i].name, sizeof out[n].name);
        out[n].rssi = near_[i].rssi; out[n].age_s = (now_ms() - near_[i].seen_ms) / 1000; out[n].garmin = near_[i].garmin;
        n++;
    }
    return n;
}
void app_discover_nearby(void)
{
    /* A saved watch can stay connected while the user looks for another one.
       Scan briefly on demand; do not try to open a second BLE connection. */
    wifi_info_t wi;
    wifi_mgr_info(&wi);
    if (wi.ap_active || conn_h == BLE_HS_CONN_HANDLE_NONE ||
        !ble_hs_synced() || ble_gap_disc_active()) return;
    int64_t ms = now_ms();
    if (last_nearby_scan_ms && ms - last_nearby_scan_ms < 12000) return;
    struct ble_gap_disc_params p = { .passive = 0, .filter_duplicates = 1 };
    int rc = ble_gap_disc(own_addr_type, 6000, &p, gap_event, NULL);
    if (rc == 0) last_nearby_scan_ms = ms;
    else printf("nearby scan rc=%d\n", rc);
}
void app_set_time(uint32_t unix_utc, int32_t tz, bool set_tz)
{
    bool changed = !time_set || unix_utc > unix_now() + 2 || unix_utc + 2 < unix_now() ||
                   (set_tz && tz_offset != (uint32_t)tz);
    time_base_unix = unix_utc; time_base_us = esp_timer_get_time(); time_set = true;
    if (set_tz && tz_offset != (uint32_t)tz) { tz_offset = (uint32_t)tz; cfg_save_u32("tz", tz_offset); }
    printf("time set unix=%lu tz=%ld\n", (unsigned long)unix_utc, (long)tz_offset);
    if (changed && evq) app_command("time_update");
}

void app_main(void)
{
#if CONFIG_IDF_TARGET_ESP32S3
    if (!esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                  ESP_PARTITION_SUBTYPE_DATA_NVS, "nvs") &&
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                 ESP_PARTITION_SUBTYPE_DATA_NVS, "apps_nvs")) {
        nvs_partition = "apps_nvs";
    }
    esp_err_t r = nvs_flash_init_partition(nvs_partition);
    printf("NVS partition=%s init=%s\n", nvs_partition, esp_err_to_name(r));
    system_fault = r != ESP_OK;
    /* Launcher shares this partition with other apps. Never erase it. */
#else
    esp_err_t r = nvs_flash_init();
    if (r == ESP_ERR_NVS_NO_FREE_PAGES || r == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
#endif
#if CONFIG_IDF_TARGET_ESP32
    uart_driver_install(UART_NUM_0, 1024, 0, 0, NULL, 0);
#endif
    evq = xQueueCreate(10, sizeof(ev_t));
    cfg_load();
    pbhttp_load();
    storage_init();
    if (!storage_ready()) system_fault = true;
    xTaskCreate(status_led_task, "status_led", 3072, NULL, 1, NULL);
    upload_start();
    target_load_after_storage();
    ensure_watch_ids();
    r = nimble_port_init();
    if (r != ESP_OK) {
        system_fault = true;
        printf("NimBLE init failed: %s\n", esp_err_to_name(r));
        for (;;) vTaskDelay(pdMS_TO_TICKS(1000));
    }
    ble_att_set_preferred_mtu(512);
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_KEYBOARD_ONLY;
    ble_hs_cfg.sm_bonding = 1; ble_hs_cfg.sm_mitm = 1; ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_store_config_init();
    ble_svc_gap_device_name_set("esp-garmin");
    recover_single_bond();
    ensure_watch_ids();
#if !CONFIG_IDF_TARGET_ESP32S3 || CONFIG_ESPTOOLPY_FLASHSIZE_8MB
    display_start();
#endif
    nimble_port_freertos_init(host_task);
    startup_radio_hold_until = now_ms() + 30000;
    upload_set_radio_busy(true);
    weather_set_radio_busy(true);
    wifi_mgr_start();
    weather_start();
    webui_start();
    xTaskCreate(gfdi_task, "gfdi", 8192, NULL, 5, NULL);
    xTaskCreate(cmd_task, "cmd", 4096, NULL, 5, NULL);
}
