#include "sdkconfig.h"
#include "keyboard.h"

#if CONFIG_IDF_TARGET_ESP32S3

#include <stdio.h>
#include "driver/i2c_master.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define KEYBOARD_ADDR 0x34
#define REG_CONFIG 0x01
#define REG_INT_STATUS 0x02
#define REG_EVENT_COUNT 0x03
#define REG_EVENT 0x04
#define REG_KEYPAD_ROWS 0x1d
#define REG_KEYPAD_COLS 0x1e

static i2c_master_dev_handle_t keyboard_dev;
static uint8_t last_event;
static uint32_t read_errors;

static esp_err_t write_reg(uint8_t reg, uint8_t value)
{
    uint8_t data[2] = {reg, value};
    return i2c_master_transmit(keyboard_dev, data, sizeof data, 100);
}

static esp_err_t read_reg(uint8_t reg, uint8_t *value)
{
    return i2c_master_transmit_receive(keyboard_dev, &reg, 1, value, 1, 100);
}

bool keyboard_init(void)
{
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = 8,
        .scl_io_num = 9,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    i2c_master_bus_handle_t bus;
    esp_err_t r = i2c_new_master_bus(&bus_cfg, &bus);
    if (r != ESP_OK) { printf("Keyboard bus: %s\n", esp_err_to_name(r)); return false; }
    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = KEYBOARD_ADDR,
        .scl_speed_hz = 100000,
    };
    r = i2c_master_bus_add_device(bus, &dev_cfg, &keyboard_dev);
    if (r != ESP_OK) { printf("Keyboard device: %s\n", esp_err_to_name(r)); return false; }
    vTaskDelay(pdMS_TO_TICKS(100));

    /* Configure the TCA8418's 7 x 8 matrix and clear old FIFO events. */
    const struct { uint8_t reg, value; } init[] = {
        {0x23, 0}, {0x24, 0}, {0x25, 0},
        {0x20, 0xff}, {0x21, 0xff}, {0x22, 0xff},
        {0x26, 0}, {0x27, 0}, {0x28, 0},
        {0x1a, 0xff}, {0x1b, 0xff}, {0x1c, 0xff},
        {REG_KEYPAD_ROWS, 0x7f}, {REG_KEYPAD_COLS, 0xff}, {0x1f, 0},
        {0x29, 0}, {0x2a, 0}, {0x2b, 0},
    };
    for (size_t i = 0; i < sizeof init / sizeof init[0]; i++) {
        r = write_reg(init[i].reg, init[i].value);
        if (r != ESP_OK) { printf("Keyboard init: %s\n", esp_err_to_name(r)); return false; }
    }
    uint8_t count;
    if (read_reg(REG_EVENT_COUNT, &count) != ESP_OK) return false;
    for (unsigned i = 0; i < (count & 0x0f); i++) {
        uint8_t unused;
        if (read_reg(REG_EVENT, &unused) != ESP_OK) break;
    }
    if (write_reg(REG_INT_STATUS, 0x03) != ESP_OK || write_reg(REG_CONFIG, 0x03) != ESP_OK)
        return false;
    uint8_t rows, cols, cfg;
    if (read_reg(REG_KEYPAD_ROWS, &rows) != ESP_OK ||
        read_reg(REG_KEYPAD_COLS, &cols) != ESP_OK ||
        read_reg(REG_CONFIG, &cfg) != ESP_OK ||
        rows != 0x7f || cols != 0xff || (cfg & 0x01) == 0) {
        printf("Keyboard register verification failed\n");
        return false;
    }
    printf("Keyboard ready\n");
    return true;
}

uint8_t keyboard_next_press(void)
{
    if (!keyboard_dev) return 0;
    uint8_t count;
    if (read_reg(REG_EVENT_COUNT, &count) != ESP_OK) {
        read_errors++;
        return 0;
    }
    if (!(count & 0x0f)) return 0;
    for (unsigned i = 0; i < (count & 0x0f); i++) {
        uint8_t event;
        if (read_reg(REG_EVENT, &event) != ESP_OK) { read_errors++; break; }
        last_event = event;
        if ((event & 0x80) && (event & 0x7f) >= 1 && (event & 0x7f) <= 68) {
            printf("KEY press raw=%u\n", (unsigned)(event & 0x7f));
            return event & 0x7f;
        }
    }
    /* Clear the interrupt only after the queued events have been read. */
    if (read_reg(REG_EVENT_COUNT, &count) == ESP_OK && !(count & 0x0f))
        write_reg(REG_INT_STATUS, 0x03);
    return 0;
}

uint8_t keyboard_last_event(void) { return last_event; }
uint32_t keyboard_read_errors(void) { return read_errors; }

#else

bool keyboard_init(void) { return false; }
uint8_t keyboard_next_press(void) { return 0; }
uint8_t keyboard_last_event(void) { return 0; }
uint32_t keyboard_read_errors(void) { return 0; }

#endif
