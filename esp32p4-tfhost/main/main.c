/*
 * TF-card probe for Esp32p4-Aibox (ESP32-P4 NRW32 rev3.2)
 *
 * Schematic-verified microSD pins (SDMMC slot 1, 4-bit):
 *   CLK=GPIO43  CMD=GPIO44  D0=GPIO39  D1=GPIO40  D2=GPIO41  D3=GPIO42
 * The slot has no routed card-detect or write-protect line.
 *
 * ESP-IDF v6.1.1 + the software-CMD12 / drive-strength workaround from
 * ESP-IDF issue #19361.  Uploads use 512-byte single-block writes (see
 * tf_bridge.c); 4KB and 8MiB upload/download SHA-256 verified at 20MHz.
 */
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "driver/gpio.h"
#include "driver/sdmmc_host.h"
#include "sdmmc_cmd.h"
#include "tf_bridge.h"

static const char *TAG = "p4_tf";

#define MOUNT_POINT "/sdcard"
#define TF_CD_GPIO  -1
#define TF_WP_GPIO  -1

static void set_tf_drive_strength_weak(void)
{
    static const gpio_num_t pins[] = {
        GPIO_NUM_39, GPIO_NUM_40, GPIO_NUM_41, GPIO_NUM_42, GPIO_NUM_44,
    };
    for (size_t i = 0; i < sizeof(pins) / sizeof(pins[0]); ++i) {
        gpio_set_drive_capability(pins[i], GPIO_DRIVE_CAP_1);
    }
}

static void dump_partition_table(const uint8_t *sector0)
{
    for (int i = 0; i < 4; ++i) {
        const uint8_t *entry = sector0 + 446 + i * 16;
        uint8_t type = entry[4];
        if (type == 0) {
            continue;
        }
        uint32_t lba = (uint32_t)entry[8] | ((uint32_t)entry[9] << 8) |
                       ((uint32_t)entry[10] << 16) | ((uint32_t)entry[11] << 24);
        uint32_t count = (uint32_t)entry[12] | ((uint32_t)entry[13] << 8) |
                         ((uint32_t)entry[14] << 16) | ((uint32_t)entry[15] << 24);
        ESP_LOGI(TAG, "MBR partition %d: type=0x%02x start_lba=%lu sectors=%lu",
                 i + 1, type, (unsigned long)lba, (unsigned long)count);
    }
}

static void log_fat_boot_signature(const uint8_t *sector, const char *which)
{
    char label[9] = {0};
    memcpy(label, sector + 3, 8);
    ESP_LOGI(TAG, "%s first bytes: %02x %02x %02x %02x | %02x %02x %02x %02x | text@3='%s' text@82='%.8s'",
             which, sector[0], sector[1], sector[2], sector[3],
             sector[4], sector[5], sector[6], sector[7], label, (const char *)(sector + 82));
    ESP_LOGI(TAG, "%s signature@510: %02x %02x", which, sector[510], sector[511]);
}

static void probe_raw_card_after_mount_failure(void)
{
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_1;
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;
    host.unaligned_multi_block_rw_max_chunk_size = 16;

    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 4;
    slot.cd = TF_CD_GPIO;
    slot.wp = TF_WP_GPIO;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    sdmmc_card_t *card = calloc(1, sizeof(*card));
    if (!card) {
        ESP_LOGE(TAG, "raw probe: out of memory");
        return;
    }

    esp_err_t err = host.init();
    if (err == ESP_OK) {
        err = sdmmc_host_init_slot(host.slot, &slot);
    }
    if (err == ESP_OK) {
        err = sdmmc_card_init(&host, card);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "raw sdmmc_card_init failed: %s (0x%x)", esp_err_to_name(err), err);
        free(card);
        return;
    }

    ESP_LOGI(TAG, "RAW CARD INIT OK: mount failed only at filesystem layer");
    sdmmc_card_print_info(stdout, card);
    ESP_LOGI(TAG, "card: name=%s type=%s max_freq=%lu kHz real_freq=%d kHz UHS1=%d DDR=%d width=%d",
             card->cid.name, card->is_mmc ? "MMC" : "SD",
             (unsigned long)card->max_freq_khz, card->real_freq_khz,
             (int)card->is_uhs1, (int)card->is_ddr, (int)card->log_bus_width);

    uint8_t *sector = calloc(1, 512);
    if (!sector) {
        free(card);
        return;
    }
    err = sdmmc_read_sectors(card, sector, 0, 1);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "raw read sector 0 failed: %s", esp_err_to_name(err));
        free(sector);
        free(card);
        return;
    }
    log_fat_boot_signature(sector, "sector0");
    if (sector[510] == 0x55 && sector[511] == 0xAA) {
        dump_partition_table(sector);
        // Legacy FAT / exFAT volumes normally start at partition 1.
        const uint8_t *entry = sector + 446;
        uint32_t lba = (uint32_t)entry[8] | ((uint32_t)entry[9] << 8) |
                       ((uint32_t)entry[10] << 16) | ((uint32_t)entry[11] << 24);
        if (lba != 0) {
            err = sdmmc_read_sectors(card, sector, lba, 1);
            if (err == ESP_OK) {
                log_fat_boot_signature(sector, "partition1");
            } else {
                ESP_LOGE(TAG, "raw read partition1 sector failed: %s", esp_err_to_name(err));
            }
        }
    }

    // Benchmark a 4 MiB raw read to report the currently negotiated bus speed.
    const size_t bench_bytes = 4 * 1024 * 1024;
    uint8_t *bench = heap_caps_aligned_alloc(64, bench_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    if (bench) {
        int64_t start = esp_timer_get_time();
        err = sdmmc_read_sectors(card, bench, 4096, bench_bytes / 512);
        int64_t elapsed = esp_timer_get_time() - start;
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "raw read benchmark: %u bytes in %lld us = %.2f MB/s",
                     (unsigned)bench_bytes, (long long)elapsed,
                     elapsed > 0 ? (double)bench_bytes / (double)elapsed : 0.0);
        } else {
            ESP_LOGE(TAG, "raw read benchmark failed: %s", esp_err_to_name(err));
        }
        free(bench);
    }
    free(sector);
    free(card);
}

static void log_root_files(void)
{
    DIR *dir = opendir(MOUNT_POINT);
    if (!dir) {
        ESP_LOGE(TAG, "opendir(%s) failed: errno=%d (%s)", MOUNT_POINT, errno, strerror(errno));
        return;
    }

    int count = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", MOUNT_POINT, entry->d_name);
        struct stat st;
        if (stat(path, &st) != 0) {
            ESP_LOGW(TAG, "root entry: %s (stat failed)", entry->d_name);
            continue;
        }
        if (count < 40) {
            ESP_LOGI(TAG, "root entry: %s %s  size=%lld bytes",
                     S_ISDIR(st.st_mode) ? "[DIR]" : "[FILE]", entry->d_name,
                     (long long)st.st_size);
        }
        count++;
    }
    closedir(dir);
    ESP_LOGI(TAG, "root listing complete: %d entries (printed first 40)", count);
}

static void try_mount_tf(void)
{
    ESP_LOGI(TAG, "TF probe start: SDMMC slot1 / 4-bit / GPIO43 CLK, 44 CMD, 39..42 D0..D3");

    // ESP-IDF issue #19361: the P4 SDMMC write failure is tied to the
    // controller-generated auto-stop CMD12 and to signal ringing.  The
    // software-CMD12 patch is in components/{sdmmc,esp_driver_sdmmc}; here we
    // restore SDMMC and lower D0..D3/CMD drive strength after card init.
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_1;
    host.max_freq_khz = SDMMC_FREQ_DEFAULT;   // 20 MHz first; runtime SET_CLK can tune it
    host.unaligned_multi_block_rw_max_chunk_size = 16;

    sdmmc_slot_config_t slot_config = SDMMC_SLOT_CONFIG_DEFAULT();
    slot_config.width = 4;
    slot_config.cd = TF_CD_GPIO;
    slot_config.wp = TF_WP_GPIO;
    slot_config.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        // User explicitly authorized formatting the inserted TF card.
        .format_if_mount_failed = true,
        .max_files = 8,
        .allocation_unit_size = 16 * 1024,
        .disk_status_check_enable = false,
        .use_one_fat = false,
    };

    sdmmc_card_t *card = NULL;
    esp_err_t err = esp_vfs_fat_sdmmc_mount(MOUNT_POINT, &host, &slot_config,
                                           &mount_config, &card);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_vfs_fat_sdmmc_mount failed: %s (0x%x)", esp_err_to_name(err), err);
        ESP_LOGE(TAG, "Card is not formatted and automatic formatting also failed.");
        return;
    }
    // Card init widens the bus and resets D3 drive strength; apply the
    // workaround after init so subsequent multi-block transfers see CAP_1.
    set_tf_drive_strength_weak();

    ESP_LOGI(TAG, "TF mounted at %s", MOUNT_POINT);
    sdmmc_card_print_info(stdout, card);
    ESP_LOGI(TAG, "card: name=%s type=%s max_freq=%lu kHz real_freq=%d kHz UHS1=%d DDR=%d width=%d",
             card->cid.name,
             card->is_mmc ? "MMC" : "SD",
             (unsigned long)card->max_freq_khz,
             card->real_freq_khz,
             (int)card->is_uhs1, (int)card->is_ddr, (int)card->log_bus_width);

    uint64_t total = 0, free_bytes = 0;
    if (esp_vfs_fat_info(MOUNT_POINT, &total, &free_bytes) == ESP_OK) {
        ESP_LOGI(TAG, "FAT space: total=%llu MiB free=%llu MiB",
                 (unsigned long long)(total >> 20), (unsigned long long)(free_bytes >> 20));
    }
    log_root_files();

    const size_t bench_bytes = 2 * 1024 * 1024;
    uint8_t *bench = heap_caps_aligned_alloc(64, bench_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    if (bench) {
        int64_t start = esp_timer_get_time();
        esp_err_t bench_err = sdmmc_read_sectors(card, bench, 8192, bench_bytes / 512);
        int64_t elapsed = esp_timer_get_time() - start;
        if (bench_err == ESP_OK) {
            ESP_LOGI(TAG, "mounted-card raw benchmark: %u bytes in %lld us = %.2f MB/s",
                     (unsigned)bench_bytes, (long long)elapsed,
                     elapsed > 0 ? (double)bench_bytes / (double)elapsed : 0.0);
        } else {
            ESP_LOGE(TAG, "mounted-card raw benchmark failed: %s", esp_err_to_name(bench_err));
        }
        free(bench);
    }

    tf_bridge_start(card);
}

void app_main(void)
{
    ESP_LOGI(TAG, "ESP32-P4 TF private-link bring-up (SDMMC single-block upload)");
    try_mount_tf();
    ESP_LOGI(TAG, "TF private-link init finished");
}
