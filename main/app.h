/* Interface between the BLE/GFDI core (main.c) and the network side (wifi_mgr.c, webui.c). */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

typedef struct {
    bool ble_connected, gfdi_ready, init_done, sync_running, need_pin, have_target;
    uint16_t mtu;
    int stat_ok, stat_fail, stat_skip;
    char cur_file[40];
    uint32_t cur_off, cur_size;
    uint32_t last_sync_unix;
    bool cfg_archive, cfg_sleep, cfg_all_types, cfg_auto_dump;
    char target[18];
    bool time_set, target_saved;
    uint32_t unix_now, tz_offset;
    char target2[18];
    char name1[20], name2[20];
    char id1[33], id2[33];
    bool target2_saved;
    int active_watch;
    uint32_t last_sync_unix2;
} app_status_t;

typedef struct { char addr[18]; char name[24]; int rssi; uint32_t age_s; bool garmin; } app_near_t;

void app_get_status(app_status_t *s);
void app_command(const char *cmd);              /* same text commands as the serial console, run on the GFDI task */
bool app_sync_watch(int slot);                   /* 1 or 2; switch connection and sync when ready */
void app_enter_pin(uint32_t pin);
void app_disconnect(void);
void app_unbond(void);
void app_set_config(const char *key, bool value);   /* archive | alltypes | autodump */
bool app_set_target(const char *addr);               /* "aa:bb:cc:dd:ee:ff" or "" to clear */
bool app_add_target(const char *addr);
bool app_remove_target(int slot);
bool app_set_watch_name(int slot, const char *name);
int  app_nearby(app_near_t *out, int max);
void app_discover_nearby(void);
void app_set_time(uint32_t unix_utc, int32_t tz_offset_s, bool set_tz);
