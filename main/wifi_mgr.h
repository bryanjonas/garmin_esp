#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_wifi_types.h"

typedef enum { WIFI_ST_IDLE, WIFI_ST_CONNECTING, WIFI_ST_CONNECTED, WIFI_ST_FAILED } wifi_st_t;

typedef struct {
    wifi_st_t sta;              /* station state */
    char ssid[33];              /* configured / connected SSID */
    char ip[16];
    int rssi;
    int fail_reason;            /* last disconnect reason when FAILED */
    bool saved;                 /* credentials stored in NVS */
    bool ap_active;
    char ap_ssid[33];
    char ap_ip[16];
    int ap_clients;
} wifi_info_t;

void wifi_mgr_start(void);
void wifi_mgr_info(wifi_info_t *out);
typedef struct { char ssid[33]; int8_t rssi; bool secure; } wifi_net_t;
/* Background scan, one channel at a time with gaps so the hotspot keeps beaconing (a normal scan drops phones).
 * Results are cached; a scan also runs automatically when the hotspot starts. */
void wifi_mgr_scan_start(void);
int  wifi_mgr_scan_results(wifi_net_t *out, int max, bool *scanning, uint32_t *age_s);
/* Blocking variant for the serial console. */
int  wifi_mgr_scan(wifi_ap_record_t *out, int max);
/* Try these credentials; saved to NVS only once an IP is obtained. */
void wifi_mgr_connect(const char *ssid, const char *pass);
void wifi_mgr_forget(void);
void wifi_mgr_ap(bool on);
void wifi_mgr_serial(const char *args);   /* "ap 1|0", "forget", "connect SSID PASS", "scan" */
