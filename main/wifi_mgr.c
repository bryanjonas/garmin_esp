/* Wi-Fi manager: STA with saved credentials; falls back to an open provisioning AP with a captive-portal DNS. */
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <netdb.h>
#include "lwip/inet.h"
#include "lwip/dns.h"
#include "wifi_mgr.h"
#include "app.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_mac.h"
#include "esp_sntp.h"
#include "esp_system.h"
#include "nvs.h"
#include "lwip/sockets.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static const char *TAG = "wifi";
static esp_netif_t *sta_netif, *ap_netif;
static wifi_info_t info;
static SemaphoreHandle_t lock;
static char pend_ssid[33], pend_pass[65];
static bool pend_save;               /* credentials being tried are not yet in NVS */
static int fail_count;
static esp_timer_handle_t ap_off_timer, retry_timer;
static bool ap_forced;
static bool dns_running;
static int ignore_disc;
static int64_t ignore_disc_until_ms;
typedef struct {
    char ssid[33];
    esp_netif_ip_info_t ip;
    esp_ip4_addr_t dns;
} static_ipv4_t;
static static_ipv4_t static_ipv4;
static bool using_static_ipv4;

#ifdef CONFIG_LWIP_HOOK_DNS_EXT_RESOLVE_CUSTOM
typedef struct {
    char name[DNS_MAX_NAME_LENGTH];
    ip4_addr_t address;
} local_host_t;
static local_host_t local_host;

int lwip_hook_dns_external_resolve(const char *name, ip_addr_t *addr, dns_found_callback found,
                                   void *callback_arg, u8_t addrtype, err_t *err)
{
    if (!local_host.name[0] || addrtype == LWIP_DNS_ADDRTYPE_IPV6) return 0;
    size_t len = strlen(name);
    if (name[len - 1] == '.') len--;
    if (strlen(local_host.name) != len || strncasecmp(name, local_host.name, len)) return 0;
    ip_addr_copy_from_ip4(*addr, local_host.address);
    *err = ERR_OK;
    return 1;
}
#endif

/* ------------------------------------------------------------ NVS */
static bool nv_load(char *ssid, size_t sl, char *pass, size_t pl)
{
    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READONLY, &h) != ESP_OK) return false;
    bool ok = nvs_get_str(h, "ssid", ssid, &sl) == ESP_OK;
    if (ok && nvs_get_str(h, "pass", pass, &pl) != ESP_OK) pass[0] = 0;
    nvs_close(h);
    return ok && ssid[0];
}
static void nv_save(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_str(h, "ssid", ssid); nvs_set_str(h, "pass", pass); nvs_commit(h); nvs_close(h);
}
static void nv_erase(void)
{
    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_erase_all(h); nvs_commit(h); nvs_close(h);
}

static void set_ipv4_mode(const char *ssid)
{
    bool use_static = static_ipv4.ssid[0] && !strcmp(ssid, static_ipv4.ssid);
    if (use_static == using_static_ipv4) return;
    if (!use_static) {
        esp_err_t err = esp_netif_dhcpc_start(sta_netif);
        if (err == ESP_OK || err == ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) using_static_ipv4 = false;
        else printf("WIFI_DHCP_ERROR %s\n", esp_err_to_name(err));
        return;
    }

    esp_netif_dns_info_t dns = { .ip.type = ESP_IPADDR_TYPE_V4, .ip.u_addr.ip4 = static_ipv4.dns };
    esp_err_t err = esp_netif_dhcpc_stop(sta_netif);
    if (err == ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) err = ESP_OK;
    if (err == ESP_OK) err = esp_netif_set_ip_info(sta_netif, &static_ipv4.ip);
    if (err == ESP_OK) err = esp_netif_set_dns_info(sta_netif, ESP_NETIF_DNS_MAIN, &dns);
    if (err != ESP_OK) {
        printf("WIFI_STATIC_ERROR %s\n", esp_err_to_name(err));
        esp_netif_dhcpc_start(sta_netif);
        return;
    }
    using_static_ipv4 = true;
    printf("WIFI_STATIC_IP " IPSTR " mask=" IPSTR " gateway=" IPSTR " dns=" IPSTR "\n",
           IP2STR(&static_ipv4.ip.ip), IP2STR(&static_ipv4.ip.netmask),
           IP2STR(&static_ipv4.ip.gw), IP2STR(&static_ipv4.dns));
}

/* ------------------------------------------------------------ captive DNS: answer every A query with the AP address */
static void dns_task(void *arg)
{
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(53), .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) < 0) { ESP_LOGE(TAG, "dns bind failed"); dns_running = false; vTaskDelete(NULL); }
    struct timeval tv = { .tv_sec = 1 }; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    uint8_t buf[512];
    while (info.ap_active) {
        struct sockaddr_in from; socklen_t fl = sizeof from;
        int n = recvfrom(s, buf, sizeof buf - 16, 0, (struct sockaddr *)&from, &fl);
        if (n < 12 || (buf[2] & 0x80)) continue;                    /* too short or not a query */
        int qend = 12; while (qend < n && buf[qend]) qend += buf[qend] + 1;
        qend += 5;                                                   /* null + qtype + qclass */
        if (qend > n) continue;
        uint16_t qtype = (buf[qend - 4] << 8) | buf[qend - 3];
        buf[2] = 0x81; buf[3] = 0x80;                                /* response, recursion available */
        buf[6] = 0; buf[7] = (qtype == 1) ? 1 : 0;                   /* answer count: only for A */
        buf[8] = buf[9] = buf[10] = buf[11] = 0;
        int len = qend;
        if (qtype == 1) {
            static const uint8_t ans[] = { 0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 30, 0, 4, 192, 168, 4, 1 };
            memcpy(buf + len, ans, sizeof ans); len += sizeof ans;
        }
        sendto(s, buf, len, 0, (struct sockaddr *)&from, fl);
    }
    close(s); dns_running = false; vTaskDelete(NULL);
}

/* ------------------------------------------------------------ AP control */
static void ap_start(void)
{
    if (info.ap_active) return;
    uint8_t mac[6]; esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    wifi_config_t ap = { 0 };
    snprintf((char *)ap.ap.ssid, sizeof ap.ap.ssid, "GarminESP-%02X%02X", mac[4], mac[5]);
    ap.ap.ssid_len = strlen((char *)ap.ap.ssid);
    ap.ap.channel = 1; ap.ap.max_connection = 4; ap.ap.authmode = WIFI_AUTH_OPEN;
    strlcpy(info.ap_ssid, (char *)ap.ap.ssid, sizeof info.ap_ssid);
    esp_err_t mode_err = esp_wifi_set_mode(WIFI_MODE_APSTA);
    esp_err_t config_err = esp_wifi_set_config(WIFI_IF_AP, &ap);
    wifi_mode_t actual_mode = WIFI_MODE_NULL;
    esp_err_t get_mode_err = esp_wifi_get_mode(&actual_mode);
    printf("AP_CONFIG mode_rc=%s config_rc=%s get_mode_rc=%s mode=%d ssid=%s channel=%d auth=%d\n",
           esp_err_to_name(mode_err), esp_err_to_name(config_err),
           esp_err_to_name(get_mode_err), actual_mode, (char *)ap.ap.ssid,
           ap.ap.channel, ap.ap.authmode);
    if (mode_err != ESP_OK || config_err != ESP_OK || get_mode_err != ESP_OK ||
        (actual_mode != WIFI_MODE_AP && actual_mode != WIFI_MODE_APSTA)) {
        printf("AP_CONFIG failed; not advertising provisioning AP\n");
        return;
    }
    /* advertise the portal via DHCP option 114 so modern phones pop the sign-in page */
    static char uri[] = "http://192.168.4.1/";
    esp_netif_dhcps_stop(ap_netif);
    esp_netif_dhcps_option(ap_netif, ESP_NETIF_OP_SET, ESP_NETIF_CAPTIVEPORTAL_URI, uri, strlen(uri));
    esp_netif_dhcps_start(ap_netif);
    info.ap_active = true; strcpy(info.ap_ip, "192.168.4.1");
    if (!dns_running) { dns_running = true; xTaskCreate(dns_task, "dns", 3072, NULL, 4, NULL); }
    printf("AP_UP ssid=%s ip=192.168.4.1\n", info.ap_ssid);
    wifi_mgr_scan_start();                       /* have the network list ready before anyone asks */
}
static void ap_stop(void)
{
    if (!info.ap_active) return;
    info.ap_active = false;
    esp_wifi_set_mode(WIFI_MODE_STA);
    printf("AP_DOWN\n");
}
static void ap_off_cb(void *arg) { if (!ap_forced && info.sta == WIFI_ST_CONNECTED) ap_stop(); }
static void retry_cb(void *arg) { if (info.saved && info.sta != WIFI_ST_CONNECTED) { info.sta = WIFI_ST_CONNECTING; esp_wifi_connect(); } }

/* ------------------------------------------------------------ events */
static void sntp_cb(struct timeval *tv) { app_set_time(tv->tv_sec, 0, false); }

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT) {
        switch (id) {
        case WIFI_EVENT_STA_START:
            if (info.saved) {
                set_ipv4_mode(info.ssid);
                info.sta = WIFI_ST_CONNECTING;
                esp_wifi_connect();
            }
            break;
        case WIFI_EVENT_STA_DISCONNECTED: {
            wifi_event_sta_disconnected_t *d = data;
            printf("WIFI_DISC_RAW reason=%d\n", d->reason);
            if (ignore_disc > 0 && esp_timer_get_time() / 1000 <= ignore_disc_until_ms) {
                ignore_disc = 0;
                ignore_disc_until_ms = 0;
                printf("WIFI_DISC_IGNORED intentional=1\n");
                break;
            }
            ignore_disc = 0;
            ignore_disc_until_ms = 0;
            if (info.sta == WIFI_ST_IDLE) break;
            info.fail_reason = d->reason; info.ip[0] = 0;
            fail_count++;
            printf("WIFI_DISC reason=%d count=%d\n", d->reason, fail_count);
            if (pend_save) {                                          /* the credentials the user just entered do not work */
                pend_save = false; info.sta = WIFI_ST_FAILED; ap_start();
                char s[33] = "", p[65] = "";
                if (nv_load(s, sizeof s, p, sizeof p)) {              /* go back to the saved network */
                    wifi_config_t c = { 0 }; strlcpy((char *)c.sta.ssid, s, 32); strlcpy((char *)c.sta.password, p, 64);
                    strlcpy(info.ssid, s, sizeof info.ssid);
                    set_ipv4_mode(s);
                    esp_wifi_set_config(WIFI_IF_STA, &c); esp_timer_start_once(retry_timer, 15 * 1000000LL);
                }
            } else if (fail_count >= 3) {                             /* saved network unreachable: open the portal, keep retrying */
                info.sta = WIFI_ST_FAILED; ap_start(); esp_timer_start_once(retry_timer, 30 * 1000000LL);
            } else { info.sta = WIFI_ST_CONNECTING; esp_wifi_connect(); }
            break;
        }
        case WIFI_EVENT_AP_STACONNECTED: info.ap_clients++; printf("AP_STA_JOIN clients=%d\n", info.ap_clients); break;
        case WIFI_EVENT_AP_STADISCONNECTED: { wifi_event_ap_stadisconnected_t *d = data; if (info.ap_clients > 0) info.ap_clients--; printf("AP_STA_LEAVE reason=%d clients=%d\n", d->reason, info.ap_clients); break; }
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = data;
        snprintf(info.ip, sizeof info.ip, IPSTR, IP2STR(&e->ip_info.ip));
        info.sta = WIFI_ST_CONNECTED; fail_count = 0;
        if (pend_save) { nv_save(pend_ssid, pend_pass); info.saved = true; pend_save = false; strlcpy(info.ssid, pend_ssid, sizeof info.ssid); }
        printf("WIFI_GOT_IP %s ssid=%s\n", info.ip, info.ssid);
        if (!esp_sntp_enabled()) { esp_sntp_setoperatingmode(SNTP_OPMODE_POLL); esp_sntp_setservername(0, "pool.ntp.org"); sntp_set_time_sync_notification_cb(sntp_cb); esp_sntp_init(); }
        if (info.ap_active && !ap_forced) esp_timer_start_once(ap_off_timer, 45 * 1000000LL);   /* grace so the phone can read the result */
    }
}

/* ------------------------------------------------------------ public API */
void wifi_mgr_start(void)
{
#ifdef CONFIG_LWIP_HOOK_DNS_EXT_RESOLVE_CUSTOM
    nvs_handle_t hosts;
    if (nvs_open("wifi", NVS_READONLY, &hosts) == ESP_OK) {
        size_t size = sizeof local_host;
        if (nvs_get_blob(hosts, "local_host", &local_host, &size) != ESP_OK ||
            size != sizeof local_host || local_host.name[sizeof local_host.name - 1] ||
            !local_host.address.addr) memset(&local_host, 0, sizeof local_host);
        nvs_close(hosts);
    }
    if (local_host.name[0])
        printf("WIFI_LOCAL_HOST %s " IPSTR "\n", local_host.name, IP2STR(&local_host.address));
#endif
    lock = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    sta_netif = esp_netif_create_default_wifi_sta();
    ap_netif = esp_netif_create_default_wifi_ap();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL);
    esp_timer_create_args_t a1 = { .callback = ap_off_cb, .name = "apoff" }; esp_timer_create(&a1, &ap_off_timer);
    esp_timer_create_args_t a2 = { .callback = retry_cb, .name = "wretry" }; esp_timer_create(&a2, &retry_timer);
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    /* Preserve the known-stable STA mode. HTTP is deferred by the app while
       BLE is connecting or actively syncing, avoiding radio contention without
       risking a slower Wi-Fi reconnect path. */
    esp_wifi_set_ps(WIFI_PS_NONE);

    char s[33] = "", p[65] = "";
    info.saved = nv_load(s, sizeof s, p, sizeof p);
    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READONLY, &h) == ESP_OK) {
        size_t size = sizeof static_ipv4;
        if (nvs_get_blob(h, "static_ipv4", &static_ipv4, &size) != ESP_OK ||
            size != sizeof static_ipv4) memset(&static_ipv4, 0, sizeof static_ipv4);
        nvs_close(h);
    }
    wifi_config_t sc = { 0 };
    if (info.saved) { strlcpy((char *)sc.sta.ssid, s, 32); strlcpy((char *)sc.sta.password, p, 64); strlcpy(info.ssid, s, sizeof info.ssid); }
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_config(WIFI_IF_STA, &sc);
    ESP_ERROR_CHECK(esp_wifi_start());
    if (!info.saved) ap_start();            /* nothing saved: go straight to the provisioning portal */
    printf("WIFI_START saved=%d ssid=%s\n", info.saved, s);
}

void wifi_mgr_info(wifi_info_t *out)
{
    *out = info;
    out->rssi = 0;
    if (info.sta == WIFI_ST_CONNECTED) { wifi_ap_record_t r; if (esp_wifi_sta_get_ap_info(&r) == ESP_OK) out->rssi = r.rssi; }
}

/* ------------------------------------------------------------ scanning (gentle: one channel at a time) */
#define NET_MAX 24
static wifi_net_t cache[NET_MAX]; static int cache_n; static int64_t cache_ms; static volatile bool scanning;

static void merge(wifi_net_t *list, int *n, const wifi_ap_record_t *r)
{
    if (!r->ssid[0]) return;
    for (int i = 0; i < *n; i++) if (!strcmp(list[i].ssid, (const char *)r->ssid)) { if (r->rssi > list[i].rssi) list[i].rssi = r->rssi; return; }
    if (*n >= NET_MAX) return;
    strlcpy(list[*n].ssid, (const char *)r->ssid, sizeof list[*n].ssid); list[*n].rssi = r->rssi; list[*n].secure = r->authmode != WIFI_AUTH_OPEN; (*n)++;
}

static void scan_task(void *arg)
{
    static wifi_net_t tmp[NET_MAX]; int n = 0; bool ok = true;
    for (int ch = 1; ch <= 13 && ok; ch++) {
        wifi_scan_config_t sc = { .channel = ch, .show_hidden = false, .scan_type = WIFI_SCAN_TYPE_ACTIVE, .scan_time.active.min = 40, .scan_time.active.max = 80 };
        if (esp_wifi_scan_start(&sc, true) != ESP_OK) { ok = false; break; }
        wifi_ap_record_t rec[12]; uint16_t cnt = 12;
        if (esp_wifi_scan_get_ap_records(&cnt, rec) == ESP_OK) for (int i = 0; i < cnt; i++) merge(tmp, &n, &rec[i]);
        vTaskDelay(pdMS_TO_TICKS(150));            /* back on the AP channel: lets beacons and client traffic through */
    }
    if (ok || n) {
        for (int i = 1; i < n; i++) { wifi_net_t x = tmp[i]; int j = i - 1; while (j >= 0 && tmp[j].rssi < x.rssi) { tmp[j + 1] = tmp[j]; j--; } tmp[j + 1] = x; }
        xSemaphoreTake(lock, portMAX_DELAY); memcpy(cache, tmp, n * sizeof tmp[0]); cache_n = n; cache_ms = esp_timer_get_time() / 1000; xSemaphoreGive(lock);
    }
    printf("WIFI_SCAN_DONE %d networks%s\n", n, ok ? "" : " (interrupted)");
    scanning = false;
    vTaskDelete(NULL);
}

void wifi_mgr_scan_start(void)
{
    if (scanning) return;
    scanning = true;
    if (xTaskCreate(scan_task, "wscan", 4096, NULL, 3, NULL) != pdPASS) scanning = false;
}

int wifi_mgr_scan_results(wifi_net_t *out, int max, bool *is_scanning, uint32_t *age_s)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    int n = cache_n < max ? cache_n : max;
    memcpy(out, cache, n * sizeof cache[0]);
    *age_s = cache_ms ? (esp_timer_get_time() / 1000 - cache_ms) / 1000 : 0xffffffff;
    xSemaphoreGive(lock);
    *is_scanning = scanning;
    return n;
}

int wifi_mgr_scan(wifi_ap_record_t *out, int max)
{
    wifi_mgr_scan_start();
    while (scanning) vTaskDelay(pdMS_TO_TICKS(200));
    wifi_net_t l[NET_MAX]; bool sc; uint32_t age; int n = wifi_mgr_scan_results(l, NET_MAX, &sc, &age);
    if (n > max) n = max;
    for (int i = 0; i < n; i++) { memset(&out[i], 0, sizeof out[i]); strlcpy((char *)out[i].ssid, l[i].ssid, sizeof out[i].ssid); out[i].rssi = l[i].rssi; out[i].authmode = l[i].secure ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN; }
    return n;
}

void wifi_mgr_connect(const char *ssid, const char *pass)
{
    strlcpy(pend_ssid, ssid, sizeof pend_ssid); strlcpy(pend_pass, pass, sizeof pend_pass);
    pend_save = true; fail_count = 0;
    wifi_config_t c = { 0 };
    strlcpy((char *)c.sta.ssid, ssid, 32); strlcpy((char *)c.sta.password, pass, 64);
    c.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
    strlcpy(info.ssid, ssid, sizeof info.ssid);
    info.sta = WIFI_ST_CONNECTING; info.fail_reason = 0;
    esp_timer_stop(retry_timer);
    ignore_disc = 0;
    if (esp_wifi_disconnect() == ESP_OK) {
        ignore_disc = 1;
        ignore_disc_until_ms = esp_timer_get_time() / 1000 + 1500;
    }
    set_ipv4_mode(ssid);
    esp_wifi_set_config(WIFI_IF_STA, &c);
    esp_wifi_connect();
}

void wifi_mgr_forget(void)
{
    nv_erase(); info.saved = false; info.ssid[0] = 0; info.ip[0] = 0; pend_save = false;
    info.sta = WIFI_ST_IDLE;
    esp_timer_stop(retry_timer);
    esp_wifi_disconnect();
    memset(&static_ipv4, 0, sizeof static_ipv4);
    set_ipv4_mode("");
    ap_start();   /* IDLE state makes the resulting DISCONNECTED event harmless */
}

void wifi_mgr_ap(bool on)
{
    ap_forced = on;
    if (on) ap_start(); else if (info.sta == WIFI_ST_CONNECTED) ap_stop();
}

static bool wifi_arg(const char **cursor, char *out, size_t cap)
{
    const char *p = *cursor;
    while (*p == ' ' || *p == '\t') p++;
    char quote = (*p == '"' || *p == '\'') ? *p++ : 0;
    size_t n = 0;
    while (*p && (quote ? *p != quote : *p != ' ' && *p != '\t')) {
        if (*p == '\\' && p[1] && (p[1] == quote || p[1] == '\\')) p++;
        if (n + 1 >= cap) return false;
        out[n++] = *p++;
    }
    if (quote) {
        if (*p != quote) return false;
        p++;
    }
    out[n] = 0;
    *cursor = p;
    return n > 0;
}

static void save_ipv4_mode(const char *args)
{
    static_ipv4_t config = { 0 };
    if (args) {
        char ip[16], mask[16], gateway[16], dns[16], extra;
        if (!info.saved || pend_save ||
            sscanf(args, "%15s %15s %15s %15s %c", ip, mask, gateway, dns, &extra) != 4 ||
            inet_pton(AF_INET, ip, &config.ip.ip.addr) != 1 ||
            inet_pton(AF_INET, mask, &config.ip.netmask.addr) != 1 ||
            inet_pton(AF_INET, gateway, &config.ip.gw.addr) != 1 ||
            inet_pton(AF_INET, dns, &config.dns.addr) != 1 || !config.dns.addr) {
            printf("WIFI_IPV4_ERROR save Wi-Fi first; use wifi static IP NETMASK GATEWAY DNS\n");
            return;
        }
        uint32_t bits = ntohl(config.ip.netmask.addr);
        uint32_t host_mask = ~bits;
        uint32_t address = ntohl(config.ip.ip.addr), router = ntohl(config.ip.gw.addr);
        if (!bits || (host_mask & (host_mask + 1)) || ((address ^ router) & bits) ||
            address == router || !(address & host_mask) || (address & host_mask) == host_mask ||
            !(router & host_mask) || (router & host_mask) == host_mask) {
            printf("WIFI_IPV4_ERROR invalid netmask, address or gateway\n");
            return;
        }
        strlcpy(config.ssid, info.ssid, sizeof config.ssid);
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open("wifi", NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = args ? nvs_set_blob(h, "static_ipv4", &config, sizeof config)
                   : nvs_erase_key(h, "static_ipv4");
        if (!args && err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) {
        printf("WIFI_IPV4_ERROR %s\n", esp_err_to_name(err));
        return;
    }
    printf("WIFI_IPV4_SAVED mode=%s; restarting\n", args ? "static" : "dhcp");
    fflush(stdout);
    esp_restart();
}

#ifdef CONFIG_LWIP_HOOK_DNS_EXT_RESOLVE_CUSTOM
static void save_local_host(const char *args)
{
    local_host_t host = { 0 };
    if (args) {
        char address[16], extra;
        if (!wifi_arg(&args, host.name, sizeof host.name) ||
            sscanf(args, " %15s %c", address, &extra) != 1 ||
            strspn(host.name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-.") != strlen(host.name) ||
            !strchr(host.name, '.') || host.name[strlen(host.name) - 1] == '.' ||
            inet_pton(AF_INET, address, &host.address.addr) != 1 || !host.address.addr) {
            printf("WIFI_LOCAL_HOST_ERROR use wifi host HOSTNAME IP or wifi host clear\n");
            return;
        }
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open("wifi", NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = args ? nvs_set_blob(h, "local_host", &host, sizeof host) : nvs_erase_key(h, "local_host");
        if (!args && err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) {
        printf("WIFI_LOCAL_HOST_ERROR %s\n", esp_err_to_name(err));
        return;
    }
    printf("WIFI_LOCAL_HOST_SAVED; restarting\n");
    fflush(stdout);
    esp_restart();
}
#endif

void wifi_mgr_serial(const char *args)
{
    if (!strncmp(args, "ap ", 3)) wifi_mgr_ap(args[3] == '1');
    else if (!strcmp(args, "forget")) wifi_mgr_forget();
    else if (!strncmp(args, "static ", 7)) save_ipv4_mode(args + 7);
    else if (!strcmp(args, "dhcp")) save_ipv4_mode(NULL);
#ifdef CONFIG_LWIP_HOOK_DNS_EXT_RESOLVE_CUSTOM
    else if (!strcmp(args, "host clear")) save_local_host(NULL);
    else if (!strncmp(args, "host ", 5)) save_local_host(args + 5);
#endif
    else if (!strncmp(args, "connect ", 8)) {
        char ssid[33] = "", pass[65] = "";
        const char *p = args + 8;
        if (wifi_arg(&p, ssid, sizeof ssid) &&
            wifi_arg(&p, pass, sizeof pass)) {
            while (*p == ' ' || *p == '\t') p++;
            if (!*p) wifi_mgr_connect(ssid, pass);
            else printf("WIFI_CONNECT_ERR unexpected trailing data\n");
        } else printf("WIFI_CONNECT_ERR expected SSID and password\n");
    } else if (!strcmp(args, "scan")) {
        static wifi_ap_record_t r[20]; int n = wifi_mgr_scan(r, 20);
        for (int i = 0; i < n; i++) printf("WIFI_AP %s rssi=%d auth=%d\n", r[i].ssid, r[i].rssi, r[i].authmode);
        printf("WIFI_SCAN_DONE %d\n", n);
    } else if (!strncmp(args, "dnscheck ", 9)) {
        const char *host = args + 9;
        struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
        struct addrinfo *res = NULL;
        int rc = getaddrinfo(host, NULL, &hints, &res);
        if (rc != 0 || !res) {
            printf("WIFI_DNSCHECK host=%s rc=%d\n", host, rc);
        } else {
            char addr[48] = "unknown";
            esp_ip4addr_ntoa((const esp_ip4_addr_t *)&((struct sockaddr_in *)res->ai_addr)->sin_addr, addr, sizeof addr);
            printf("WIFI_DNSCHECK host=%s rc=0 addr=%s\n", host, addr);
            freeaddrinfo(res);
        }
    } else if (!strncmp(args, "tcpcheck ", 9)) {
        char ip[24] = "";
        unsigned port = 0;
        if (sscanf(args + 9, "%23s %u", ip, &port) != 2 || port == 0 || port > 65535) {
            printf("WIFI_TCPCHECK expected IPv4 port\n");
        } else {
            int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
            struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
            addr.sin_addr.s_addr = inet_addr(ip);
            int rc = fd < 0 ? -1 : connect(fd, (struct sockaddr *)&addr, sizeof addr);
            int err = errno;
            if (fd >= 0) close(fd);
            printf("WIFI_TCPCHECK ip=%s port=%u rc=%d errno=%d\n", ip, port, rc, err);
        }
    } else if (!strncmp(args, "dnswire ", 8)) {
        const char *host = args + 8;
        uint8_t q[128] = { 0x47, 0x45, 0x01, 0x00, 0x00, 0x01 };
        size_t at = 12;
        const char *label = host;
        while (*label && at < sizeof q - 6) {
            const char *dot = strchr(label, '.');
            size_t len = dot ? (size_t)(dot - label) : strlen(label);
            if (!len || len > 63 || at + len + 5 >= sizeof q) break;
            q[at++] = (uint8_t)len;
            memcpy(q + at, label, len); at += len;
            if (!dot) { label += len; break; }
            label = dot + 1;
        }
        q[at++] = 0; q[at++] = 0; q[at++] = 1; q[at++] = 0; q[at++] = 1;
        esp_netif_dns_info_t dns = { 0 };
        esp_err_t dr = sta_netif ? esp_netif_get_dns_info(sta_netif, ESP_NETIF_DNS_MAIN, &dns) : ESP_ERR_INVALID_STATE;
        int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        struct sockaddr_in server = { .sin_family = AF_INET, .sin_port = htons(53) };
        server.sin_addr.s_addr = dr == ESP_OK ? dns.ip.u_addr.ip4.addr : 0;
        struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
        if (fd >= 0) setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        int sent = fd < 0 ? -1 : sendto(fd, q, at, 0, (struct sockaddr *)&server, sizeof server);
        int got = sent < 0 ? -1 : recvfrom(fd, q, sizeof q, 0, NULL, NULL);
        if (fd >= 0) close(fd);
        if (got < 12) printf("WIFI_DNSWIRE host=%s dns_rc=%s sent=%d got=%d errno=%d\n",
                             host, esp_err_to_name(dr), sent, got, errno);
        else printf("WIFI_DNSWIRE host=%s rcode=%u answers=%u flags=0x%02x%02x\n",
                    host, q[3] & 0x0f, ((unsigned)q[6] << 8) | q[7], q[2], q[3]);
    } else if (!strcmp(args, "info")) {
        wifi_info_t i; wifi_mgr_info(&i);
        printf("WIFI_INFO sta=%d ssid=%s ip=%s ap=%d ap_ssid=%s clients=%d reason=%d\n", i.sta, i.ssid, i.ip, i.ap_active, i.ap_ssid, i.ap_clients, i.fail_reason);
        esp_netif_dns_info_t dns = { 0 };
        char dns_addr[48] = "unavailable";
        esp_err_t dns_rc = sta_netif ? esp_netif_get_dns_info(sta_netif, ESP_NETIF_DNS_MAIN, &dns) : ESP_ERR_INVALID_STATE;
        if (dns_rc == ESP_OK && dns.ip.type == ESP_IPADDR_TYPE_V4)
            esp_ip4addr_ntoa(&dns.ip.u_addr.ip4, dns_addr, sizeof dns_addr);
        printf("WIFI_DNS rc=%s main=%s\n", esp_err_to_name(dns_rc), dns_addr);
        esp_netif_dhcp_status_t dhcp;
        if (esp_netif_dhcpc_get_status(sta_netif, &dhcp) == ESP_OK)
            printf("WIFI_IPV4 mode=%s dhcp=%d\n", using_static_ipv4 ? "static" : "dhcp", dhcp);
        wifi_mode_t mode = WIFI_MODE_NULL;
        wifi_config_t ap = { 0 };
        esp_err_t mr = esp_wifi_get_mode(&mode);
        esp_err_t cr = esp_wifi_get_config(WIFI_IF_AP, &ap);
        wifi_sta_list_t stations = { 0 };
        esp_err_t sr = esp_wifi_ap_get_sta_list(&stations);
        printf("WIFI_DRIVER mode_rc=%s mode=%d config_rc=%s ap_ssid=%s channel=%d auth=%d stations_rc=%s stations=%u\n",
               esp_err_to_name(mr), mode, esp_err_to_name(cr), (char *)ap.ap.ssid,
               ap.ap.channel, ap.ap.authmode, esp_err_to_name(sr),
               (unsigned)stations.num);
    }
}
