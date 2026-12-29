#include "sdkconfig.h"
#include "display.h"

#if CONFIG_IDF_TARGET_ESP32S3

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "app.h"
#include "keyboard.h"
#include "storage.h"
#include "wifi_mgr.h"

#define LCD_W 240
#define LCD_H 135
#define LINE_H 16

typedef struct { char c; uint8_t row[7]; } glyph_t;
static const glyph_t font[] = {
    {' ', {0,0,0,0,0,0,0}}, {'-', {0,0,0,31,0,0,0}},
    {':', {0,4,4,0,4,4,0}}, {'/', {1,1,2,4,8,16,16}},
    {'.', {0,0,0,0,0,12,12}}, {'\'', {4,4,2,0,0,0,0}},
    {'0', {14,17,19,21,25,17,14}}, {'1', {4,12,4,4,4,4,14}},
    {'2', {14,17,1,2,4,8,31}}, {'3', {30,1,1,14,1,1,30}},
    {'4', {2,6,10,18,31,2,2}}, {'5', {31,16,30,1,1,17,14}},
    {'6', {6,8,16,30,17,17,14}}, {'7', {31,1,2,4,8,8,8}},
    {'8', {14,17,17,14,17,17,14}}, {'9', {14,17,17,15,1,2,12}},
    {'A', {14,17,17,31,17,17,17}}, {'B', {30,17,17,30,17,17,30}},
    {'C', {14,17,16,16,16,17,14}}, {'D', {30,17,17,17,17,17,30}},
    {'E', {31,16,16,30,16,16,31}}, {'F', {31,16,16,30,16,16,16}},
    {'G', {14,17,16,23,17,17,14}}, {'H', {17,17,17,31,17,17,17}},
    {'I', {14,4,4,4,4,4,14}}, {'J', {7,2,2,2,18,18,12}},
    {'K', {17,18,20,24,20,18,17}}, {'L', {16,16,16,16,16,16,31}},
    {'M', {17,27,21,21,17,17,17}}, {'N', {17,25,21,19,17,17,17}},
    {'O', {14,17,17,17,17,17,14}}, {'P', {30,17,17,30,16,16,16}},
    {'Q', {14,17,17,17,21,18,13}}, {'R', {30,17,17,30,20,18,17}},
    {'S', {15,16,16,14,1,1,30}}, {'T', {31,4,4,4,4,4,4}},
    {'U', {17,17,17,17,17,17,14}}, {'V', {17,17,17,17,17,10,4}},
    {'W', {17,17,17,21,21,21,10}}, {'X', {17,17,10,4,10,17,17}},
    {'Y', {17,17,10,4,4,4,4}}, {'Z', {31,1,2,4,8,16,31}},
};

static esp_lcd_panel_handle_t panel;
static SemaphoreHandle_t transfer_done;
static uint16_t *line_pixels;
static bool keyboard_ready;
static RTC_NOINIT_ATTR uint32_t boot_magic;
static RTC_NOINIT_ATTR uint32_t boot_count;

static bool color_done(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *event, void *ctx)
{
    (void)io;
    (void)event;
    BaseType_t wake = pdFALSE;
    xSemaphoreGiveFromISR((SemaphoreHandle_t)ctx, &wake);
    return wake == pdTRUE;
}

static const uint8_t *glyph(char c)
{
    c = (char)toupper((unsigned char)c);
    for (size_t i = 0; i < sizeof font / sizeof font[0]; i++)
        if (font[i].c == c) return font[i].row;
    return font[0].row;
}

static void paint_line(int line, const char *s)
{
    memset(line_pixels, 0, LCD_W * LINE_H * sizeof *line_pixels);
    for (int n = 0; s[n] && n < 19; n++) {
        const uint8_t *g = glyph(s[n]);
        int x0 = 4 + n * 12;
        for (int y = 0; y < 7; y++) for (int x = 0; x < 5; x++) {
            if (!(g[y] & (1 << (4 - x)))) continue;
            for (int dy = 0; dy < 2; dy++) for (int dx = 0; dx < 2; dx++)
                line_pixels[(1 + y * 2 + dy) * LCD_W + x0 + x * 2 + dx] = 0xffff;
        }
    }
    if (esp_lcd_panel_draw_bitmap(panel, 0, line * LINE_H, LCD_W, (line + 1) * LINE_H, line_pixels) == ESP_OK)
        xSemaphoreTake(transfer_done, portMAX_DELAY);
}

static int count_fits(void)
{
    DIR *d = opendir(STORAGE_FILES_PATH);
    if (!d) return 0;
    int count = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        size_t n = strlen(e->d_name);
        if (n >= 4 && !strcasecmp(e->d_name + n - 4, ".fit")) count++;
    }
    closedir(d);
    return count;
}

typedef enum { UI_HOME, UI_WATCHES, UI_PIN, UI_UNPAIR } ui_mode_t;

static char digit_for_key(uint8_t key)
{
    static const uint8_t raw[] = {51, 5, 11, 15, 21, 25, 31, 35, 41, 45};
    for (int i = 0; i < 10; i++) if (key == raw[i]) return '0' + i;
    return 0;
}

static void set_line(char lines[8][24], int index, const char *value)
{
    snprintf(lines[index], sizeof lines[index], "%s", value);
}

static void screen_task(void *arg)
{
    app_status_t s;
    app_near_t nearby[8];
    char shown[8][24] = {{0}};
    ui_mode_t mode = UI_HOME;
    int selected = 0, near_count = 0;
    char pin[7] = {0};
    int pin_len = 0;
    bool pin_seen = false, pin_sent = false;
    int fit_files = count_fits(), fit_check = 0;
    uint8_t last_key = 0;
    for (;;) {
        app_get_status(&s);
        wifi_info_t wifi;
        wifi_mgr_info(&wifi);
        if (s.need_pin && !pin_seen) {
            mode = UI_PIN;
            pin_len = 0;
            pin[0] = 0;
            pin_sent = false;
        } else if (!s.need_pin && pin_seen && mode == UI_PIN) {
            mode = UI_HOME;
        }
        pin_seen = s.need_pin;
        near_count = app_nearby(nearby, 8);
        if (selected >= near_count) selected = near_count > 0 ? near_count - 1 : 0;

        if (keyboard_ready) {
            uint8_t key;
            while ((key = keyboard_next_press()) != 0) {
                last_key = key;
                if (mode == UI_HOME) {
                    if (key == 52) { mode = UI_WATCHES; selected = 0; }       /* P */
                    else if (key == 17) app_command("sync");                  /* S */
                    else if (key == 36) mode = UI_UNPAIR;                     /* U */
                } else if (mode == UI_WATCHES) {
                    if (key == 1) mode = UI_HOME;                             /* Esc */
                    else if ((key == 44 || key == 58 || key == 64) && near_count)
                        selected = (selected + 1) % near_count;               /* N, down, right */
                    else if ((key == 52 || key == 57 || key == 54) && near_count)
                        selected = (selected + near_count - 1) % near_count;  /* P, up, left */
                    else if (key == 67 && near_count) {                       /* Enter */
                        app_add_target(nearby[selected].addr);
                        mode = UI_HOME;
                    }
                } else if (mode == UI_PIN) {
                    char digit = digit_for_key(key);
                    if (digit && pin_len < 6 && !pin_sent) {
                        pin[pin_len++] = digit;
                        pin[pin_len] = 0;
                    } else if (key == 65 && pin_len && !pin_sent) {           /* Del */
                        pin[--pin_len] = 0;
                    } else if (key == 67 && pin_len == 6 && !pin_sent) {     /* Enter */
                        app_enter_pin((uint32_t)strtoul(pin, NULL, 10));
                        pin_sent = true;
                    } else if (key == 1) {                                    /* Esc */
                        app_disconnect();
                        mode = UI_HOME;
                    }
                } else if (mode == UI_UNPAIR) {
                    if (key == 67) { app_unbond(); app_remove_target(0); app_remove_target(1); mode = UI_HOME; }
                    else if (key == 1) mode = UI_HOME;
                }
            }
        }
        if (mode == UI_WATCHES) app_discover_nearby();

        char lines[8][24] = {{0}};
        if (mode == UI_HOME) {
            snprintf(lines[0], sizeof lines[0], "GARMIN ESP B%lu", (unsigned long)boot_count);
            set_line(lines, 1, storage_ready() ? "SD READY" : "SD MISSING");
            if (!s.have_target) set_line(lines, 2, "WATCH: NO TARGET");
            else if (!s.target_saved) set_line(lines, 2, "WATCH: SAVE FAILED");
            else if (s.need_pin) set_line(lines, 2, "WATCH: ENTER PIN");
            else if (s.init_done) set_line(lines, 2, "WATCH: PAIRED");
            else if (s.ble_connected) set_line(lines, 2, "WATCH: CONNECTED");
            else set_line(lines, 2, "WATCH: SCANNING");
            if (s.active_watch == 2)
                set_line(lines, 3, s.name2[0] ? s.name2 : s.target2);
            else if (s.target[0])
                set_line(lines, 3, s.name1[0] ? s.name1 : s.target);
            else if (s.target2[0])
                set_line(lines, 3, s.name2[0] ? s.name2 : s.target2);
            else set_line(lines, 3, "NO WATCH SELECTED");
            set_line(lines, 4, s.sync_running ? "SYNC: RUNNING" : "SYNC: IDLE");
            if (++fit_check >= 10) { fit_files = count_fits(); fit_check = 0; }
            snprintf(lines[5], sizeof lines[5], "FIT FILES: %d", fit_files);
            set_line(lines, 6, keyboard_ready ? "P PAIR  S SYNC" : "USB FOR PAIRING");
            if (wifi.sta == WIFI_ST_CONNECTED)
                snprintf(lines[7], sizeof lines[7], "IP %s", wifi.ip);
            else if (wifi.ap_active)
                snprintf(lines[7], sizeof lines[7], "AP %.19s", wifi.ap_ssid);
            else if (keyboard_read_errors())
                snprintf(lines[7], sizeof lines[7], "KBD ERR %lu", (unsigned long)keyboard_read_errors());
            else if (keyboard_ready)
                snprintf(lines[7], sizeof lines[7], "U UNPAIR KEY %u", last_key);
            else snprintf(lines[7], sizeof lines[7], "OK %d FAIL %d", s.stat_ok, s.stat_fail);
        } else if (mode == UI_WATCHES) {
            set_line(lines, 0, "SELECT WATCH");
            if (near_count) {
                snprintf(lines[1], sizeof lines[1], "WATCH %d OF %d", selected + 1, near_count);
                set_line(lines, 2, nearby[selected].name[0] ? nearby[selected].name : "GARMIN WATCH");
                set_line(lines, 3, nearby[selected].addr);
                snprintf(lines[4], sizeof lines[4], "RSSI %d", nearby[selected].rssi);
            } else {
                set_line(lines, 2, "NO WATCHES FOUND");
                set_line(lines, 3, "PAIR PHONE ON WATCH");
            }
            set_line(lines, 5, "N NEXT  P PREV");
            set_line(lines, 6, "ENTER SELECT");
            set_line(lines, 7, "ESC BACK");
        } else if (mode == UI_PIN) {
            set_line(lines, 0, "ENTER WATCH PIN");
            set_line(lines, 1, s.active_watch == 2 ?
                     (s.name2[0] ? s.name2 : s.target2) :
                     (s.name1[0] ? s.name1 : s.target));
            set_line(lines, 2, s.active_watch == 2 ? s.target2 : s.target);
            if (pin_sent) set_line(lines, 3, "PIN SENT  WAITING");
            else {
                char masked[7] = "------";
                for (int i = 0; i < pin_len; i++) masked[i] = pin[i];
                set_line(lines, 3, masked);
            }
            set_line(lines, 4, "TYPE 6 DIGITS");
            set_line(lines, 5, "ENTER TO PAIR");
            set_line(lines, 6, "DEL BACKSPACE");
            set_line(lines, 7, "ESC CANCEL");
        } else {
            set_line(lines, 0, "CLEAR ALL PAIRINGS");
            set_line(lines, 2, "BOTH WATCHES");
            set_line(lines, 4, "REMOVE STORED BOND");
            set_line(lines, 6, "ENTER CONFIRM");
            set_line(lines, 7, "ESC CANCEL");
        }
        for (int i = 0; i < 8; i++) {
            if (strcmp(shown[i], lines[i])) {
                paint_line(i, lines[i]);
                memcpy(shown[i], lines[i], sizeof shown[i]);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

void display_start(void)
{
    if (boot_magic != 0x47524d4e) { boot_magic = 0x47524d4e; boot_count = 0; }
    boot_count++;
    printf("Cardputer boot %lu\n", (unsigned long)boot_count);
    line_pixels = heap_caps_malloc(LCD_W * LINE_H * sizeof *line_pixels, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    transfer_done = xSemaphoreCreateBinary();
    if (!line_pixels || !transfer_done) { printf("LCD: no memory\n"); return; }
    gpio_config_t backlight = { .pin_bit_mask = 1ULL << 38, .mode = GPIO_MODE_OUTPUT };
    if (gpio_config(&backlight) != ESP_OK) return;
    gpio_set_level(38, 0);
    spi_bus_config_t bus = {
        .mosi_io_num = 35, .miso_io_num = -1, .sclk_io_num = 36,
        .quadwp_io_num = -1, .quadhd_io_num = -1,
        .max_transfer_sz = LCD_W * LINE_H * sizeof *line_pixels,
    };
    esp_err_t r = spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_CH_AUTO);
    if (r != ESP_OK) { printf("LCD SPI: %s\n", esp_err_to_name(r)); return; }
    esp_lcd_panel_io_spi_config_t io_cfg = {
        .dc_gpio_num = 34, .cs_gpio_num = 37, .pclk_hz = 20000000,
        .lcd_cmd_bits = 8, .lcd_param_bits = 8, .spi_mode = 0,
        .trans_queue_depth = 1, .on_color_trans_done = color_done,
        .user_ctx = transfer_done,
    };
    esp_lcd_panel_io_handle_t io;
    r = esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)SPI3_HOST, &io_cfg, &io);
    if (r != ESP_OK) { printf("LCD IO: %s\n", esp_err_to_name(r)); return; }
    esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = 33, .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    r = esp_lcd_new_panel_st7789(io, &panel_cfg, &panel);
    if (r != ESP_OK) { printf("LCD panel: %s\n", esp_err_to_name(r)); return; }
    esp_lcd_panel_reset(panel);
    esp_lcd_panel_init(panel);
    esp_lcd_panel_invert_color(panel, true);
    esp_lcd_panel_swap_xy(panel, true);
    /* Swap both mirror axes to turn the landscape UI 180 degrees. */
    esp_lcd_panel_mirror(panel, true, false);
    esp_lcd_panel_set_gap(panel, 40, 52);
    esp_lcd_panel_disp_on_off(panel, true);
    memset(line_pixels, 0, LCD_W * LINE_H * sizeof *line_pixels);
    if (esp_lcd_panel_draw_bitmap(panel, 0, 128, LCD_W, LCD_H, line_pixels) == ESP_OK)
        xSemaphoreTake(transfer_done, portMAX_DELAY);
    gpio_set_level(38, 1);
    keyboard_ready = keyboard_init();
    if (xTaskCreate(screen_task, "screen", 8192, NULL, 2, NULL) != pdPASS)
        printf("LCD: task creation failed\n");
}

#else

void display_start(void) {}

#endif
