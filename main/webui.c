/* Web UI + JSON API. Also serves the captive portal: any unknown URL on the AP redirects to the UI. */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include "webui.h"
#include "app.h"
#include "wifi_mgr.h"
#include "pbhttp.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "storage.h"
#include "upload.h"
#include "weather.h"
#include "esp_timer.h"
#include "cJSON.h"

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[]   asm("_binary_index_html_end");

#define FW_VERSION "0.7.1"

/* ------------------------------------------------------------ helpers */
static esp_err_t send_json(httpd_req_t *r, cJSON *j)
{
    char *s = cJSON_PrintUnformatted(j);
    cJSON_Delete(j);
    if (!s) return httpd_resp_send_500(r);
    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    esp_err_t e = httpd_resp_send(r, s, HTTPD_RESP_USE_STRLEN);
    free(s);
    return e;
}
static esp_err_t send_ok(httpd_req_t *r, bool ok, const char *msg)
{
    cJSON *j = cJSON_CreateObject();
    cJSON_AddBoolToObject(j, "ok", ok);
    if (msg) cJSON_AddStringToObject(j, "msg", msg);
    return send_json(r, j);
}
static cJSON *read_json(httpd_req_t *r)
{
    if (r->content_len == 0 || r->content_len > 1024) return NULL;
    char buf[1025]; int got = 0;
    while (got < (int)r->content_len) {
        int n = httpd_req_recv(r, buf + got, r->content_len - got);
        if (n <= 0) return NULL;
        got += n;
    }
    buf[got] = 0;
    return cJSON_Parse(buf);
}
static const char *jstr(cJSON *j, const char *k) { cJSON *v = cJSON_GetObjectItem(j, k); return cJSON_IsString(v) ? v->valuestring : ""; }
static double jnum(cJSON *j, const char *k, double d) { cJSON *v = cJSON_GetObjectItem(j, k); return cJSON_IsNumber(v) ? v->valuedouble : d; }
static bool jbool(cJSON *j, const char *k) { cJSON *v = cJSON_GetObjectItem(j, k); return cJSON_IsTrue(v) || (cJSON_IsNumber(v) && v->valuedouble != 0); }

static bool good_name(const char *n)
{
    if (!n[0] || strlen(n) > 31) return false;
    for (; *n; n++) if (!((*n >= 'a' && *n <= 'z') || (*n >= '0' && *n <= '9') || *n == '_' || *n == '.' || *n == '-')) return false;
    return true;
}

/* ------------------------------------------------------------ pages / captive portal */
static esp_err_t h_index(httpd_req_t *r)
{
    httpd_resp_set_type(r, "text/html");
    httpd_resp_set_hdr(r, "Cache-Control", "no-cache");
    return httpd_resp_send(r, index_html_start, index_html_end - index_html_start);
}

static esp_err_t h_fallback(httpd_req_t *r, httpd_err_code_t err)
{
    wifi_info_t w; wifi_mgr_info(&w);
    if (w.ap_active) {                      /* captive portal: send everything unknown to the UI */
        httpd_resp_set_status(r, "302 Found");
        httpd_resp_set_hdr(r, "Location", "http://192.168.4.1/");
        httpd_resp_set_hdr(r, "Cache-Control", "no-store");
        return httpd_resp_send(r, "Redirecting to setup", HTTPD_RESP_USE_STRLEN);
    }
    return httpd_resp_send_err(r, HTTPD_404_NOT_FOUND, "not found");
}

/* ------------------------------------------------------------ status */
static esp_err_t h_status(httpd_req_t *r)
{
    app_status_t s; app_get_status(&s);
    wifi_info_t w; wifi_mgr_info(&w);
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "fw", FW_VERSION);
    cJSON_AddNumberToObject(j, "uptime", esp_timer_get_time() / 1000000);
    cJSON_AddNumberToObject(j, "heap", esp_get_free_heap_size());
    cJSON *wa = cJSON_AddObjectToObject(j, "watch");
    cJSON_AddBoolToObject(wa, "connected", s.ble_connected);
    cJSON_AddBoolToObject(wa, "ready", s.gfdi_ready && s.init_done);
    cJSON_AddBoolToObject(wa, "need_pin", s.need_pin);
    cJSON_AddBoolToObject(wa, "have_target", s.have_target);
    cJSON_AddStringToObject(wa, "target", s.target);
    cJSON_AddNumberToObject(wa, "mtu", s.mtu);
    cJSON_AddStringToObject(wa, "target2", s.target2);
    cJSON_AddStringToObject(wa, "name1", s.name1);
    cJSON_AddStringToObject(wa, "name2", s.name2);
    cJSON_AddStringToObject(wa, "id1", s.id1);
    cJSON_AddStringToObject(wa, "id2", s.id2);
    cJSON_AddNumberToObject(wa, "active", s.active_watch);
    cJSON_AddBoolToObject(wa, "target2_saved", s.target2_saved);
    cJSON *sy = cJSON_AddObjectToObject(j, "sync");
    cJSON_AddBoolToObject(sy, "running", s.sync_running);
    cJSON_AddNumberToObject(sy, "ok", s.stat_ok); cJSON_AddNumberToObject(sy, "fail", s.stat_fail); cJSON_AddNumberToObject(sy, "skip", s.stat_skip);
    cJSON_AddStringToObject(sy, "file", s.cur_file);
    cJSON_AddNumberToObject(sy, "off", s.cur_off); cJSON_AddNumberToObject(sy, "size", s.cur_size);
    cJSON_AddNumberToObject(sy, "last", s.last_sync_unix);
    cJSON_AddNumberToObject(sy, "last2", s.last_sync_unix2);
    cJSON *cf = cJSON_AddObjectToObject(j, "cfg");
    cJSON_AddBoolToObject(cf, "archive", s.cfg_archive); cJSON_AddBoolToObject(cf, "sleep", s.cfg_sleep); cJSON_AddBoolToObject(cf, "alltypes", s.cfg_all_types); cJSON_AddBoolToObject(cf, "autodump", s.cfg_auto_dump);
    cJSON *tm = cJSON_AddObjectToObject(j, "time");
    cJSON_AddBoolToObject(tm, "set", s.time_set); cJSON_AddNumberToObject(tm, "unix", s.unix_now); cJSON_AddNumberToObject(tm, "tz", (int32_t)s.tz_offset);
    cJSON *wf = cJSON_AddObjectToObject(j, "wifi");
    static const char *st[] = { "idle", "connecting", "connected", "failed" };
    cJSON_AddStringToObject(wf, "state", st[w.sta]); cJSON_AddStringToObject(wf, "ssid", w.ssid); cJSON_AddStringToObject(wf, "ip", w.ip);
    cJSON_AddNumberToObject(wf, "rssi", w.rssi); cJSON_AddNumberToObject(wf, "reason", w.fail_reason); cJSON_AddBoolToObject(wf, "saved", w.saved);
    cJSON_AddBoolToObject(wf, "ap", w.ap_active); cJSON_AddStringToObject(wf, "ap_ssid", w.ap_ssid); cJSON_AddNumberToObject(wf, "ap_clients", w.ap_clients);
    uint64_t total = 0, used = 0; storage_info(&total, &used);
    cJSON *sg = cJSON_AddObjectToObject(j, "storage");
    cJSON_AddNumberToObject(sg, "total", total); cJSON_AddNumberToObject(sg, "used", used);
    upload_status_t u; upload_get_status(&u);
    cJSON *up = cJSON_AddObjectToObject(j, "upload");
    cJSON_AddStringToObject(up, "post_url", u.post_url);
    cJSON_AddStringToObject(up, "webhook_url", u.webhook_url);
    cJSON_AddStringToObject(up, "last_file", u.last_file);
    cJSON_AddStringToObject(up, "error", u.last_error);
    cJSON_AddStringToObject(up, "import_error", u.import_error);
    cJSON_AddStringToObject(up, "goal_error", u.goal_error);
    cJSON_AddNumberToObject(up, "pending", u.pending);
    cJSON_AddNumberToObject(up, "delivered", u.delivered);
    cJSON_AddNumberToObject(up, "blocked", u.blocked);
    cJSON_AddNumberToObject(up, "unassigned", u.unassigned);
    cJSON_AddNumberToObject(up, "retrying", u.retrying);
    cJSON_AddNumberToObject(up, "held", u.held);
    cJSON_AddBoolToObject(up, "busy", u.busy);
    cJSON_AddBoolToObject(up, "token_set", u.token_set);
    weather_status_t ws; weather_get_status(&ws);
    cJSON *wx = cJSON_AddObjectToObject(j, "weather");
    cJSON_AddStringToObject(wx, "zip", WEATHER_ZIP);
    cJSON_AddBoolToObject(wx, "ready", ws.ready);
    cJSON_AddBoolToObject(wx, "fetching", ws.fetching);
    cJSON_AddNumberToObject(wx, "fetched", ws.fetched_unix);
    cJSON_AddNumberToObject(wx, "revision", ws.revision);
    cJSON_AddNumberToObject(wx, "http", ws.http_status);
    cJSON_AddStringToObject(wx, "error", ws.error);
    cJSON_AddStringToObject(wx, "watch", ws.watch);
    cJSON_AddNumberToObject(wx, "watch_slot", ws.watch_slot);
    cJSON_AddNumberToObject(wx, "sent", ws.sent_unix);
    cJSON_AddBoolToObject(wx, "auth1", pbhttp_auth_enabled(1));
    cJSON_AddBoolToObject(wx, "auth2", pbhttp_auth_enabled(2));
    return send_json(r, j);
}

static esp_err_t h_weather_refresh(httpd_req_t *r)
{
    weather_refresh();
    return send_ok(r, true, NULL);
}

static esp_err_t h_weather_auth(httpd_req_t *r)
{
    cJSON *j = read_json(r);
    int slot = (int)jnum(j, "slot", 0);
    bool enabled = jbool(j, "enabled");
    cJSON_Delete(j);
    if (slot < 1 || slot > 2) return send_ok(r, false, "Choose watch 1 or 2");
    if (!pbhttp_auth_set(slot, enabled)) return send_ok(r, false, "Could not save authentication setting; check watch ID");
    return send_ok(r, true, enabled ? "Experimental authentication enabled. Reconnect this watch to try weather." : "Authentication disabled");
}

/* ------------------------------------------------------------ files */
static esp_err_t h_files(httpd_req_t *r)
{
    cJSON *arr = cJSON_CreateArray();
    DIR *d = opendir(STORAGE_FILES_PATH); struct dirent *e;
    while (d && (e = readdir(d))) {
        size_t nl = strlen(e->d_name);
        if (nl < 4 || strcmp(e->d_name + nl - 4, ".fit")) continue;
        char p[300]; struct stat st; snprintf(p, sizeof p, STORAGE_FILES_PATH "/%s", e->d_name);
        if (stat(p, &st) != 0) continue;
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", e->d_name); cJSON_AddNumberToObject(o, "size", st.st_size);
        char owner[81] = "";
        upload_file_get_owner(e->d_name, owner, sizeof owner);
        cJSON_AddStringToObject(o, "watch_id", owner);
        cJSON_AddNumberToObject(o, "blocked_http", upload_file_blocked_status(e->d_name));
        cJSON_AddItemToArray(arr, o);
    }
    if (d) closedir(d);
    return send_json(r, arr);
}

static esp_err_t h_file_get(httpd_req_t *r)
{
    const char *name = r->uri + strlen("/files/");
    char clean[40]; strlcpy(clean, name, sizeof clean);
    char *q = strchr(clean, '?'); if (q) *q = 0;
    if (!good_name(clean)) return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "bad name");
    char path[64]; snprintf(path, sizeof path, STORAGE_FILES_PATH "/%s", clean);
    FILE *f = fopen(path, "rb");
    if (!f) return httpd_resp_send_err(r, HTTPD_404_NOT_FOUND, "no such file");
    char hdr[80]; snprintf(hdr, sizeof hdr, "attachment; filename=\"%s\"", clean);
    httpd_resp_set_type(r, "application/octet-stream");
    httpd_resp_set_hdr(r, "Content-Disposition", hdr);
    char *buf = malloc(1024); size_t n;
    if (!buf) { fclose(f); return httpd_resp_send_500(r); }
    esp_err_t e = ESP_OK;
    while ((n = fread(buf, 1, 1024, f)) > 0) { e = httpd_resp_send_chunk(r, buf, n); if (e != ESP_OK) break; }
    free(buf); fclose(f);
    if (e == ESP_OK) httpd_resp_send_chunk(r, NULL, 0);
    return e;
}

static esp_err_t h_file_delete(httpd_req_t *r)
{
    char q[80] = "", name[40] = "";
    if (httpd_req_get_url_query_str(r, q, sizeof q) == ESP_OK) httpd_query_key_value(q, "name", name, sizeof name);
    if (!strcmp(name, "all")) { app_command("rm all"); return send_ok(r, true, NULL); }
    if (!good_name(name)) return send_ok(r, false, "bad name");
    char path[64]; snprintf(path, sizeof path, STORAGE_FILES_PATH "/%s", name);
    bool ok = unlink(path) == 0;
    if (ok) upload_file_remove_sidecars(name);
    return send_ok(r, ok, NULL);
}

static esp_err_t h_file_owner(httpd_req_t *r)
{
    cJSON *j = read_json(r);
    if (!j) return send_ok(r, false, "bad json");
    char name[40], id[81];
    strlcpy(name, jstr(j, "name"), sizeof name);
    strlcpy(id, jstr(j, "watch_id"), sizeof id);
    cJSON_Delete(j);
    if (!good_name(name) || !upload_watch_id_valid(id)) return send_ok(r, false, "invalid file or watch ID");
    bool ok = upload_file_set_owner(name, id);
    if (ok) upload_notify();
    return send_ok(r, ok, ok ? NULL : "Could not save owner; existing owner cannot be changed");
}

/* ------------------------------------------------------------ watch control */
static esp_err_t h_sync(httpd_req_t *r)
{
    cJSON *j = read_json(r);
    int slot = (int)jnum(j, "slot", 0);
    cJSON_Delete(j);
    if (slot) {
        bool ok = app_sync_watch(slot);
        return send_ok(r, ok, ok ? NULL : "watch not saved");
    }
    app_command("sync");
    return send_ok(r, true, NULL);
}
static esp_err_t h_disc(httpd_req_t *r) { app_disconnect(); return send_ok(r, true, NULL); }
static esp_err_t h_unbond(httpd_req_t *r) { app_disconnect(); app_unbond(); return send_ok(r, true, NULL); }
static esp_err_t h_pin(httpd_req_t *r)
{
    cJSON *j = read_json(r);
    if (!j) return send_ok(r, false, "bad json");
    double pin = jnum(j, "pin", -1); cJSON_Delete(j);
    if (pin < 0 || pin > 999999) return send_ok(r, false, "PIN must be 0-999999");
    app_enter_pin((uint32_t)pin);
    return send_ok(r, true, NULL);
}
static esp_err_t h_nearby(httpd_req_t *r)
{
    app_discover_nearby();
    app_near_t n[8]; int c = app_nearby(n, 8);
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < c; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "addr", n[i].addr); cJSON_AddStringToObject(o, "name", n[i].name);
        cJSON_AddNumberToObject(o, "rssi", n[i].rssi); cJSON_AddNumberToObject(o, "age", n[i].age_s);
        cJSON_AddItemToArray(arr, o);
    }
    return send_json(r, arr);
}
static esp_err_t h_target(httpd_req_t *r)
{
    cJSON *j = read_json(r);
    if (!j) return send_ok(r, false, "bad json");
    const char *addr = jstr(j, "addr");
    bool ok = addr[0] ? app_add_target(addr) : app_remove_target(0);
    cJSON_Delete(j);
    return send_ok(r, ok, ok ? NULL : "invalid address, both slots full, or save failed");
}
static esp_err_t h_remove_target(httpd_req_t *r)
{
    cJSON *j = read_json(r);
    if (!j) return send_ok(r, false, "bad json");
    int slot = (int)jnum(j, "slot", -1);
    cJSON_Delete(j);
    return send_ok(r, app_remove_target(slot), NULL);
}
static esp_err_t h_watch_name(httpd_req_t *r)
{
    cJSON *j = read_json(r);
    if (!j) return send_ok(r, false, "bad json");
    int slot = (int)jnum(j, "slot", -1);
    const char *name = jstr(j, "name");
    bool ok = app_set_watch_name(slot, name);
    cJSON_Delete(j);
    return send_ok(r, ok, ok ? NULL : "Select a watch and use up to 19 letters, digits, spaces, - : / . or apostrophe");
}

static esp_err_t h_upload_config(httpd_req_t *r)
{
    cJSON *j = read_json(r);
    if (!j) return send_ok(r, false, "bad json");
    char post_url[193], webhook_url[193], token[129];
    if (strlen(jstr(j, "post_url")) >= sizeof post_url ||
        strlen(jstr(j, "webhook_url")) >= sizeof webhook_url ||
        strlen(jstr(j, "token")) >= sizeof token) {
        cJSON_Delete(j);
        return send_ok(r, false, "URL or token too long");
    }
    strlcpy(post_url, jstr(j, "post_url"), sizeof post_url);
    strlcpy(webhook_url, jstr(j, "webhook_url"), sizeof webhook_url);
    strlcpy(token, jstr(j, "token"), sizeof token);
    cJSON_Delete(j);
    bool ok = upload_configure(post_url, webhook_url, token);
    return send_ok(r, ok, ok ? NULL : "Invalid URL or save failed. RunClub needs a token, a LAN address, and an empty webhook URL.");
}
static esp_err_t h_upload_retry(httpd_req_t *r) { upload_retry_blocked(); return send_ok(r, true, NULL); }
static esp_err_t h_config(httpd_req_t *r)
{
    cJSON *j = read_json(r);
    if (!j) return send_ok(r, false, "bad json");
    const char *k = jstr(j, "key");
    if (strcmp(k, "archive") && strcmp(k, "sleep") && strcmp(k, "alltypes") && strcmp(k, "autodump")) { cJSON_Delete(j); return send_ok(r, false, "unknown key"); }
    app_set_config(k, jbool(j, "value")); cJSON_Delete(j);
    return send_ok(r, true, NULL);
}
static esp_err_t h_time(httpd_req_t *r)
{
    cJSON *j = read_json(r);
    if (!j) return send_ok(r, false, "bad json");
    double u = jnum(j, "unix", 0), tz = jnum(j, "tz", 0); cJSON_Delete(j);
    if (u < 1.6e9) return send_ok(r, false, "bad time");
    app_set_time((uint32_t)u, (int32_t)tz, true);
    return send_ok(r, true, NULL);
}
static void reboot_cb(void *a) { esp_restart(); }
static esp_err_t h_reboot(httpd_req_t *r)
{
    esp_timer_handle_t t; esp_timer_create_args_t a = { .callback = reboot_cb, .name = "reboot" };
    esp_timer_create(&a, &t); esp_timer_start_once(t, 500000);
    return send_ok(r, true, NULL);
}

/* ------------------------------------------------------------ wifi */
static esp_err_t h_wifi_scan(httpd_req_t *r)
{
    char q[32] = "";
    if (httpd_req_get_url_query_str(r, q, sizeof q) == ESP_OK && strstr(q, "refresh=1")) wifi_mgr_scan_start();
    wifi_net_t n[24]; bool scanning; uint32_t age;
    int c = wifi_mgr_scan_results(n, 24, &scanning, &age);
    cJSON *j = cJSON_CreateObject();
    cJSON_AddBoolToObject(j, "scanning", scanning);
    cJSON_AddNumberToObject(j, "age", age == 0xffffffff ? -1 : (double)age);
    cJSON *arr = cJSON_AddArrayToObject(j, "networks");
    for (int i = 0; i < c; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "ssid", n[i].ssid); cJSON_AddNumberToObject(o, "rssi", n[i].rssi); cJSON_AddBoolToObject(o, "secure", n[i].secure);
        cJSON_AddItemToArray(arr, o);
    }
    return send_json(r, j);
}
static esp_err_t h_wifi_connect(httpd_req_t *r)
{
    cJSON *j = read_json(r);
    if (!j) return send_ok(r, false, "bad json");
    char ssid[33], pass[65];
    strlcpy(ssid, jstr(j, "ssid"), sizeof ssid); strlcpy(pass, jstr(j, "pass"), sizeof pass); cJSON_Delete(j);
    if (!ssid[0]) return send_ok(r, false, "SSID required");
    if (pass[0] && strlen(pass) < 8) return send_ok(r, false, "Password must be at least 8 characters");
    wifi_mgr_connect(ssid, pass);
    return send_ok(r, true, NULL);
}
static esp_err_t h_wifi_forget(httpd_req_t *r) { wifi_mgr_forget(); return send_ok(r, true, NULL); }

/* ------------------------------------------------------------ web-request proxy */
static esp_err_t h_proxy_get(httpd_req_t *r)
{
    cJSON *j = cJSON_CreateObject();
    pbh_log_t lg[8]; int n = pbhttp_get_log(lg, 8);
    cJSON *arr = cJSON_AddArrayToObject(j, "log");
    for (int i = 0; i < n; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "t", lg[i].uptime_s); cJSON_AddStringToObject(o, "url", lg[i].url);
        cJSON_AddNumberToObject(o, "status", lg[i].status); cJSON_AddNumberToObject(o, "http", lg[i].http);
        cJSON_AddNumberToObject(o, "ms", lg[i].ms); cJSON_AddNumberToObject(o, "bytes", lg[i].bytes);
        cJSON_AddItemToArray(arr, o);
    }
    cJSON_AddNumberToObject(j, "now", esp_timer_get_time() / 1000000);
    return send_json(r, j);
}

/* ------------------------------------------------------------ OAuth sign-in relay */
static esp_err_t h_oauth_get(httpd_req_t *r)
{
    static pbh_oauth_t o;
    pbhttp_oauth_get(&o);
    cJSON *j = cJSON_CreateObject();
    cJSON_AddBoolToObject(j, "pending", o.pending);
    cJSON_AddStringToObject(j, "app", o.app); cJSON_AddStringToObject(j, "url", o.url);
    cJSON_AddStringToObject(j, "keys", o.keys); cJSON_AddNumberToObject(j, "age", o.age_s);
    return send_json(r, j);
}
static esp_err_t h_oauth_post(httpd_req_t *r)
{
    cJSON *j = read_json(r);
    if (!j) return send_ok(r, false, "bad json");
    char err[80] = "";
    bool ok = pbhttp_oauth_submit(jstr(j, "result"), err, sizeof err); cJSON_Delete(j);
    return send_ok(r, ok, ok ? NULL : err);
}

/* ------------------------------------------------------------ start */
#define ROUTE(u, m, h) { httpd_uri_t x = { .uri = u, .method = m, .handler = h }; httpd_register_uri_handler(srv, &x); }

void webui_start(void)
{
    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    c.max_uri_handlers = 32; c.stack_size = 9216; c.lru_purge_enable = true; c.max_open_sockets = 7;
    c.uri_match_fn = httpd_uri_match_wildcard;
    httpd_handle_t srv;
    if (httpd_start(&srv, &c) != ESP_OK) { printf("WEB_FAIL\n"); return; }
    ROUTE("/", HTTP_GET, h_index);
    ROUTE("/api/status", HTTP_GET, h_status);
    ROUTE("/api/files", HTTP_GET, h_files);
    ROUTE("/api/files", HTTP_DELETE, h_file_delete);
    ROUTE("/api/files/owner", HTTP_POST, h_file_owner);
    ROUTE("/files/*", HTTP_GET, h_file_get);
    ROUTE("/api/sync", HTTP_POST, h_sync);
    ROUTE("/api/pin", HTTP_POST, h_pin);
    ROUTE("/api/watch/nearby", HTTP_GET, h_nearby);
    ROUTE("/api/watch/target", HTTP_POST, h_target);
    ROUTE("/api/watch/remove", HTTP_POST, h_remove_target);
    ROUTE("/api/watch/name", HTTP_POST, h_watch_name);
    ROUTE("/api/watch/disconnect", HTTP_POST, h_disc);
    ROUTE("/api/watch/unbond", HTTP_POST, h_unbond);
    ROUTE("/api/config", HTTP_POST, h_config);
    ROUTE("/api/upload/config", HTTP_POST, h_upload_config);
    ROUTE("/api/upload/retry", HTTP_POST, h_upload_retry);
    ROUTE("/api/time", HTTP_POST, h_time);
    ROUTE("/api/weather/refresh", HTTP_POST, h_weather_refresh);
    ROUTE("/api/weather/auth", HTTP_POST, h_weather_auth);
    ROUTE("/api/reboot", HTTP_POST, h_reboot);
    ROUTE("/api/oauth", HTTP_GET, h_oauth_get);
    ROUTE("/api/oauth", HTTP_POST, h_oauth_post);
    ROUTE("/api/proxy", HTTP_GET, h_proxy_get);
    ROUTE("/api/wifi/scan", HTTP_GET, h_wifi_scan);
    ROUTE("/api/wifi/connect", HTTP_POST, h_wifi_connect);
    ROUTE("/api/wifi/forget", HTTP_POST, h_wifi_forget);
    httpd_register_err_handler(srv, HTTPD_404_NOT_FOUND, h_fallback);
    printf("WEB_UP port=80\n");
}
