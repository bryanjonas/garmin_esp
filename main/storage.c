#include "storage.h"
#include <stdio.h>
#include <sys/stat.h>
#include "esp_err.h"
#if CONFIG_IDF_TARGET_ESP32S3 && CONFIG_ESPTOOLPY_FLASHSIZE_8MB
#include "driver/spi_master.h"
#include "driver/sdspi_host.h"
#include "driver/gpio.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#else
#include "esp_spiffs.h"
#endif

static bool mounted;

void storage_init(void)
{
#if CONFIG_IDF_TARGET_ESP32S3 && CONFIG_ESPTOOLPY_FLASHSIZE_8MB
    /* Cardputer ADV exposes GPIO5 as the shared expansion SPI chip select.
       Keep it inactive while accessing the on-board microSD card. */
    gpio_config_t cap_cs = { .pin_bit_mask = 1ULL << GPIO_NUM_5, .mode = GPIO_MODE_OUTPUT };
    esp_err_t r = gpio_config(&cap_cs);
    if (r != ESP_OK) { printf("Expansion CS init: %s\n", esp_err_to_name(r)); return; }
    gpio_set_level(GPIO_NUM_5, 1);
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    spi_bus_config_t bus = {
        .mosi_io_num = 14, .miso_io_num = 39, .sclk_io_num = 40,
        .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = 4096,
    };
    r = spi_bus_initialize(host.slot, &bus, SPI_DMA_CH_AUTO);
    if (r != ESP_OK) { printf("SD bus init: %s\n", esp_err_to_name(r)); return; }
    sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.gpio_cs = 12;
    slot.host_id = host.slot;
    esp_vfs_fat_mount_config_t cfg = {
        .format_if_mount_failed = false, .max_files = 8, .allocation_unit_size = 16 * 1024,
    };
    sdmmc_card_t *card;
    r = esp_vfs_fat_sdspi_mount("/spiffs", &host, &slot, &cfg, &card);
    mounted = r == ESP_OK;
    printf("SD mount=%s\n", esp_err_to_name(r));
    if (!mounted) spi_bus_free(host.slot);
    else if (mkdir(STORAGE_FILES_PATH, 0777) != 0) {
        struct stat st;
        if (stat(STORAGE_FILES_PATH, &st) != 0 || !S_ISDIR(st.st_mode)) {
            printf("SD: cannot create Garmin directory\n");
            mounted = false;
        }
    }
#else
    esp_vfs_spiffs_conf_t cfg = {
        .base_path = "/spiffs", .partition_label = "storage",
        .max_files = 8, .format_if_mount_failed = true,
    };
    esp_err_t r = esp_vfs_spiffs_register(&cfg);
    mounted = r == ESP_OK;
    printf("STORAGE mount=%s\n", esp_err_to_name(r));
#endif
}

bool storage_ready(void) { return mounted; }

void storage_info(uint64_t *total, uint64_t *used)
{
    *total = *used = 0;
    if (!mounted) return;
#if CONFIG_IDF_TARGET_ESP32S3 && CONFIG_ESPTOOLPY_FLASHSIZE_8MB
    uint64_t t = 0, free_bytes = 0;
    if (esp_vfs_fat_info("/spiffs", &t, &free_bytes) == ESP_OK) {
        *total = t;
        *used = t - free_bytes;
    }
#else
    size_t t = 0, u = 0;
    if (esp_spiffs_info("storage", &t, &u) == ESP_OK) {
        *total = t;
        *used = u;
    }
#endif
}
