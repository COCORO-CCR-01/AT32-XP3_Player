/*
 * Private TF-card link for the ESP32-P4 AIBox.
 *
 * Transport: native USB-OTG (TinyUSB CDC-ACM).  This is NOT USB mass storage:
 * Windows sees a COM port, but nothing reads the card unless our host program
 * speaks the framed XTF protocol below.  The Serial/JTAG port (COM6) remains
 * the diagnostic console.
 *
 * Frame (little-endian):
 *   0..1  'X' 'T'
 *   2     version = 1
 *   3     command / response type
 *   4..5  sequence
 *   6..7  payload length
 *   8..   payload
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "driver/gpio.h"
#include "tinyusb.h"
#include "tinyusb_cdc_acm.h"
#include "tinyusb_default_config.h"
#include "tusb.h"
#include "tf_bridge.h"

#define TFH_MAGIC0 0x58u /* 'X' */
#define TFH_MAGIC1 0x54u /* 'T' */
#define TFH_VERSION 1u
#define TFH_MAX_PAYLOAD 32768u
#define TFH_FRAME_CAP (8u + TFH_MAX_PAYLOAD)
#define TFH_MOUNT_POINT "/sdcard"

enum {
    TFH_CMD_PING = 0x01,
    TFH_CMD_HELLO = 0x02,
    TFH_CMD_STAT = 0x03,
    TFH_CMD_LIST = 0x04,
    TFH_CMD_OPEN_READ = 0x10,
    TFH_CMD_READ = 0x11,
    TFH_CMD_CLOSE_READ = 0x12,
    TFH_CMD_OPEN_WRITE = 0x20,
    TFH_CMD_WRITE_DATA = 0x21,
    TFH_CMD_CLOSE_WRITE = 0x22,
    TFH_CMD_SELFTEST = 0x30,
    TFH_CMD_FORMAT_CARD = 0x31,
    TFH_CMD_SET_CLK = 0x32,
    TFH_RSP_FAIL = 0x7f,
    TFH_FLAG_RESPONSE = 0x80
};

typedef struct __attribute__((packed)) {
    char magic[8];               /* "P4TF0001" */
    uint32_t protocol_version;
    uint32_t mounted;
    uint64_t total_bytes;
    uint64_t free_bytes;
    char card_name[16];
    uint32_t max_freq_khz;
    uint32_t real_freq_khz;
    uint32_t bus_width;
    uint32_t reserved;
} tfh_hello_t;

typedef struct __attribute__((packed)) {
    uint64_t size;
    uint32_t is_dir;
    uint32_t reserved;
} tfh_stat_t;

static const char *TAG = "p4_bridge";
static sdmmc_card_t *s_card;
static int s_read_fd = -1;
static int s_write_fd = -1;
static uint64_t s_write_expected;
static uint64_t s_write_max;
static uint8_t s_frame[TFH_FRAME_CAP] __attribute__((aligned(64)));
/* FATFS may hand a sector-aligned write straight to SDMMC DMA.  P4 requires
 * the pointer to be cache-line aligned; s_frame's payload starts 16 bytes in. */
static uint8_t s_write_buffer[TFH_MAX_PAYLOAD] __attribute__((aligned(64)));

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p)
{
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static void wr32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static bool usb_write_all(const uint8_t *data, size_t length)
{
    size_t sent = 0;
    int timeouts = 0;
    while (sent < length) {
        if (!tud_cdc_n_connected(TINYUSB_CDC_ACM_0)) {
            return false;
        }
        size_t queued = tinyusb_cdcacm_write_queue(TINYUSB_CDC_ACM_0, data + sent, length - sent);
        sent += queued;
        if (sent == length) {
            break;
        }
        if (queued == 0) {
            esp_err_t flush_err = tinyusb_cdcacm_write_flush(TINYUSB_CDC_ACM_0, pdMS_TO_TICKS(100));
            if (flush_err != ESP_OK) {
                if (++timeouts > 100) {
                    return false;
                }
            } else {
                timeouts = 0;
            }
        }
    }
    for (int i = 0; i < 100; ++i) {
        if (tinyusb_cdcacm_write_flush(TINYUSB_CDC_ACM_0, 0) == ESP_OK) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    return false;
}

static void send_frame(uint8_t type, uint16_t seq, const void *payload, size_t length)
{
    uint8_t header[8] = {
        TFH_MAGIC0, TFH_MAGIC1, TFH_VERSION, type,
        (uint8_t)seq, (uint8_t)(seq >> 8),
        (uint8_t)length, (uint8_t)(length >> 8),
    };
    if (length > TFH_MAX_PAYLOAD) {
        return;
    }
    if (!usb_write_all(header, sizeof(header))) {
        return;
    }
    if (length) {
        usb_write_all((const uint8_t *)payload, length);
    }
}

static void send_ok(uint8_t command, uint16_t seq, const void *payload, size_t length)
{
    send_frame((uint8_t)(command | TFH_FLAG_RESPONSE), seq, payload, length);
}

static void send_fail(uint16_t seq, int32_t status)
{
    uint8_t payload[4];
    wr32(payload, (uint32_t)status);
    send_frame(TFH_RSP_FAIL, seq, payload, sizeof(payload));
}

static bool make_full_path(const uint8_t *name, size_t name_length, char *out, size_t out_size)
{
    if (name_length == 0 || name_length >= out_size - (sizeof(TFH_MOUNT_POINT) + 1)) {
        return false;
    }
    out[0] = '\0';
    for (size_t i = 0; i < name_length; ++i) {
        char c = (char)name[i];
        if (c == '\0' || c == '\\' || c == ':') {
            return false;
        }
    }
    if (name[0] == '/') {
        return false;
    }
    for (size_t i = 0; i + 1 < name_length; ++i) {
        if (name[i] == '.' && name[i + 1] == '.') {
            return false;
        }
    }
    snprintf(out, out_size, "%s/%.*s", TFH_MOUNT_POINT, (int)name_length, (const char *)name);
    return true;
}

static void close_read_file(void)
{
    if (s_read_fd >= 0) {
        close(s_read_fd);
        s_read_fd = -1;
    }
}

static void close_write_file(void)
{
    if (s_write_fd >= 0) {
        close(s_write_fd);
        s_write_fd = -1;
    }
}

static void handle_selftest(uint16_t seq)
{
    static uint8_t buf[8192] __attribute__((aligned(64)));
    char text[1024];
    size_t used = 0;
    int n;

    for (size_t i = 0; i < sizeof(buf); ++i) {
        buf[i] = (uint8_t)(i * 37u + 11u);
    }
    n = snprintf(text + used, sizeof(text) - used, "align=%u ", (unsigned)((uintptr_t)buf & 63u));
    used += (n > 0) ? (size_t)n : 0;
    esp_err_t st = sdmmc_get_status(s_card);
    esp_err_t rd0 = sdmmc_read_sectors(s_card, buf, 0, 1);
    esp_err_t rd2048 = sdmmc_read_sectors(s_card, buf, 2048, 1);
    esp_err_t rd8192 = sdmmc_read_sectors(s_card, buf, 8192, 1);
    esp_err_t rd8192_8 = sdmmc_read_sectors(s_card, buf, 8192, 8);
    n = snprintf(text + used, sizeof(text) - used,
                 "status=%d rd0=%d rd2048=%d rd8192=%d rd8192x8=%d ",
                 (int)st, (int)rd0, (int)rd2048, (int)rd8192, (int)rd8192_8);
    used += (n > 0) ? (size_t)n : 0;

    uint32_t lba = s_card->csd.capacity > 16 ? (uint32_t)((s_card->csd.capacity / 2) & ~7u) : 0;
    esp_err_t raw_rd0 = sdmmc_read_sectors(s_card, buf, lba, 1);
    esp_err_t raw_rd8 = sdmmc_read_sectors(s_card, buf, lba, 8);
    memset(buf, 0xA5, 512);
    errno = 0;
    esp_err_t raw_wr = sdmmc_write_sectors(s_card, buf, lba, 1);
    memset(buf + 1024, 0, 512);
    esp_err_t raw_rd = sdmmc_read_sectors(s_card, buf + 1024, lba, 1);
    int same = (raw_wr == ESP_OK && raw_rd == ESP_OK && memcmp(buf, buf + 1024, 512) == 0);
    n = snprintf(text + used, sizeof(text) - used,
                 "lba=%lu rdmid1=%d rdmid8=%d wr1=%d rd1=%d same=%d ",
                 (unsigned long)lba, (int)raw_rd0, (int)raw_rd8, (int)raw_wr,
                 (int)raw_rd, same);
    used += (n > 0) ? (size_t)n : 0;

    for (size_t i = 0; i < 4096; ++i) {
        buf[i] = (uint8_t)(i * 13u + 7u);
    }
    esp_err_t wr8 = sdmmc_write_sectors(s_card, buf, lba, 8);
    memset(buf + 4096, 0, 4096);
    esp_err_t rd8back = sdmmc_read_sectors(s_card, buf + 4096, lba, 8);
    int same8 = (wr8 == ESP_OK && rd8back == ESP_OK && memcmp(buf, buf + 4096, 4096) == 0);
    n = snprintf(text + used, sizeof(text) - used, "wr8=%d rd8back=%d same8=%d ",
                 (int)wr8, (int)rd8back, same8);
    used += (n > 0) ? (size_t)n : 0;

    // If the first raw write already works, also try the VFS path now.
    if (raw_wr == ESP_OK && same) {
        int fd = open(TFH_MOUNT_POINT "/.xpk_selftest", O_WRONLY | O_CREAT | O_TRUNC, 0666);
        n = snprintf(text + used, sizeof(text) - used, "vfs_open=%d ", fd);
        used += (n > 0) ? (size_t)n : 0;
        if (fd >= 0) {
            errno = 0;
            ssize_t wr = write(fd, buf, 512);
            n = snprintf(text + used, sizeof(text) - used, "vfs_write512=%ld errno=%d ",
                         (long)wr, errno);
            used += (n > 0) ? (size_t)n : 0;
            close(fd);
        }
    }

    // Fresh-state signal-integrity sweep: D0..D3, CMD and CLK all on GPIO matrix.
    if (!(raw_wr == ESP_OK && same) && !(wr8 == ESP_OK && same8)) {
        static const int pins[] = {39, 40, 41, 42, 43, 44};
        gpio_drive_cap_t original[6] = {0};
        for (int i = 0; i < 6; ++i) {
            gpio_get_drive_capability(pins[i], &original[i]);
        }
        n = snprintf(text + used, sizeof(text) - used, "origcap=%d ", (int)original[0]);
        used += (n > 0) ? (size_t)n : 0;
        int found = -1;
        for (int cap = 0; cap <= 3 && found < 0; ++cap) {
            for (int i = 0; i < 6; ++i) {
                gpio_set_drive_capability(pins[i], (gpio_drive_cap_t)cap);
            }
            memset(buf, (uint8_t)(0x5A + cap), 512);
            esp_err_t w = sdmmc_write_sectors(s_card, buf, lba, 1);
            memset(buf + 512, 0, 512);
            esp_err_t r = sdmmc_read_sectors(s_card, buf + 512, lba, 1);
            int ok = (w == ESP_OK && r == ESP_OK && memcmp(buf, buf + 512, 512) == 0);
            n = snprintf(text + used, sizeof(text) - used, "cap%d:w%d/r%d/ok%d ",
                         cap, (int)w, (int)r, ok);
            used += (n > 0) ? (size_t)n : 0;
            if (ok) {
                found = cap;
            }
        }
        if (found >= 0) {
            n = snprintf(text + used, sizeof(text) - used, "kept_cap=%d ", found);
            used += (n > 0) ? (size_t)n : 0;
        } else {
            for (int i = 0; i < 6; ++i) {
                gpio_set_drive_capability(pins[i], original[i]);
            }
        }
    }

    if (used < sizeof(text)) {
        send_ok(TFH_CMD_SELFTEST, seq, text, used);
    } else {
        send_fail(seq, -EOVERFLOW);
    }
}

static void handle_frame(uint8_t type, uint16_t seq, const uint8_t *payload, uint16_t length)
{
    if (type == TFH_CMD_PING) {
        uint8_t pong[4];
        wr32(pong, TFH_VERSION);
        send_ok(type, seq, pong, sizeof(pong));
        return;
    }

    if (type == TFH_CMD_HELLO) {
        tfh_hello_t hello;
        memset(&hello, 0, sizeof(hello));
        memcpy(hello.magic, "P4TF0001", 8);
        hello.protocol_version = TFH_VERSION;
        hello.mounted = s_card != NULL ? 1 : 0;
        if (s_card) {
            uint64_t total = 0, free_bytes = 0;
            if (esp_vfs_fat_info(TFH_MOUNT_POINT, &total, &free_bytes) == ESP_OK) {
                hello.total_bytes = total;
                hello.free_bytes = free_bytes;
            }
            strlcpy(hello.card_name, s_card->cid.name, sizeof(hello.card_name));
            hello.max_freq_khz = s_card->max_freq_khz;
            hello.real_freq_khz = (uint32_t)s_card->real_freq_khz;
            hello.bus_width = s_card->log_bus_width <= 3 ? (1u << s_card->log_bus_width) : 0;
        }
        send_ok(type, seq, &hello, sizeof(hello));
        return;
    }

    if (type == TFH_CMD_STAT) {
        char path[512];
        if (!make_full_path(payload, length, path, sizeof(path))) {
            send_fail(seq, -EINVAL);
            return;
        }
        struct stat st;
        if (stat(path, &st) != 0) {
            send_fail(seq, -errno);
            return;
        }
        tfh_stat_t out = {
            .size = (uint64_t)st.st_size,
            .is_dir = S_ISDIR(st.st_mode) ? 1u : 0u,
            .reserved = 0,
        };
        send_ok(type, seq, &out, sizeof(out));
        return;
    }

    if (type == TFH_CMD_LIST) {
        static uint8_t out[TFH_MAX_PAYLOAD];
        size_t used = 4;
        uint32_t count = 0;
        char dir_path[512];
        if (length > 0) {
            if (!make_full_path(payload, length, dir_path, sizeof(dir_path))) {
                send_fail(seq, -EINVAL);
                return;
            }
        } else {
            snprintf(dir_path, sizeof(dir_path), "%s", TFH_MOUNT_POINT);
        }
        DIR *dir = opendir(dir_path);
        if (!dir) {
            send_fail(seq, -errno);
            return;
        }
        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL) {
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
                continue;
            }
            size_t name_len = strlen(entry->d_name);
            if (name_len > 255 || used + 14 + name_len > sizeof(out)) {
                break;
            }
            char full[1024];
            snprintf(full, sizeof(full), "%s/%s", dir_path, entry->d_name);
            struct stat st;
            uint8_t kind = 0;
            uint32_t file_size = 0;
            if (entry->d_type == DT_DIR) {
                kind = 1;
            } else if (entry->d_type == DT_REG || entry->d_type == DT_UNKNOWN) {
                kind = 2;
            }
            if (stat(full, &st) == 0) {
                kind = S_ISDIR(st.st_mode) ? 1 : 2;
                file_size = (uint32_t)st.st_size;
            }
            /* Keep stat-failed entries visible with kind=0/size=0 so the
             * host can show the directory name and we can diagnose LFN/path
             * issues instead of silently returning an empty listing. */
            out[used++] = kind;
            out[used++] = 0;
            out[used++] = 0;
            out[used++] = 0;
            wr32(out + used, file_size);
            used += 4;
            out[used++] = (uint8_t)name_len;
            out[used++] = (uint8_t)(name_len >> 8);
            out[used++] = 0;
            out[used++] = 0;
            memcpy(out + used, entry->d_name, name_len);
            used += name_len;
            count++;
        }
        closedir(dir);
        wr32(out, count);
        send_ok(type, seq, out, used);
        return;
    }

    if (type == TFH_CMD_OPEN_READ) {
        char path[512];
        if (!make_full_path(payload, length, path, sizeof(path))) {
            send_fail(seq, -EINVAL);
            return;
        }
        close_read_file();
        s_read_fd = open(path, O_RDONLY);
        if (s_read_fd < 0) {
            send_fail(seq, -errno);
            return;
        }
        struct stat st;
        if (fstat(s_read_fd, &st) != 0) {
            int err = errno;
            close_read_file();
            send_fail(seq, -err);
            return;
        }
        uint64_t size = (uint64_t)st.st_size;
        send_ok(type, seq, &size, sizeof(size));
        return;
    }

    if (type == TFH_CMD_READ) {
        if (length < 12 || s_read_fd < 0) {
            send_fail(seq, s_read_fd < 0 ? -EBADF : -EINVAL);
            return;
        }
        uint64_t offset = rd64(payload);
        uint32_t wanted = rd32(payload + 8);
        if (wanted > TFH_MAX_PAYLOAD) {
            send_fail(seq, -E2BIG);
            return;
        }
        if (lseek(s_read_fd, (off_t)offset, SEEK_SET) < 0) {
            send_fail(seq, -errno);
            return;
        }
        static uint8_t read_buf[TFH_MAX_PAYLOAD] __attribute__((aligned(64)));
        ssize_t got = read(s_read_fd, read_buf, wanted);
        if (got < 0) {
            send_fail(seq, -errno);
            return;
        }
        send_ok(type, seq, read_buf, (size_t)got);
        return;
    }

    if (type == TFH_CMD_CLOSE_READ) {
        close_read_file();
        send_ok(type, seq, NULL, 0);
        return;
    }

    if (type == TFH_CMD_OPEN_WRITE) {
        if (length < 12) {
            send_fail(seq, -EINVAL);
            return;
        }
        uint64_t expected = rd64(payload);
        uint32_t name_length = rd32(payload + 8);
        if (name_length > length - 12) {
            send_fail(seq, -EINVAL);
            return;
        }
        char path[512];
        if (!make_full_path(payload + 12, name_length, path, sizeof(path))) {
            send_fail(seq, -EINVAL);
            return;
        }
        close_read_file();
        close_write_file();
        s_write_fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (s_write_fd < 0) {
            send_fail(seq, -errno);
            return;
        }
        s_write_expected = expected;
        s_write_max = 0;
        ESP_LOGI(TAG, "upload open: '%s' expected=%llu bytes", path, (unsigned long long)expected);
        send_ok(type, seq, NULL, 0);
        return;
    }

    if (type == TFH_CMD_WRITE_DATA) {
        if (length < 8 || s_write_fd < 0) {
            send_fail(seq, s_write_fd < 0 ? -EBADF : -EINVAL);
            return;
        }
        uint64_t offset = rd64(payload);
        const uint8_t *data = payload + 8;
        size_t data_length = (size_t)length - 8;
        if (data_length > sizeof(s_write_buffer)) {
            send_fail(seq, -E2BIG);
            return;
        }
        memcpy(s_write_buffer, data, data_length);
        if (lseek(s_write_fd, (off_t)offset, SEEK_SET) < 0) {
            send_fail(seq, -(0x10000 + (errno & 0xFFFF)));
            return;
        }
        size_t written = 0;
        while (written < data_length) {
            /* Issue #19361 workaround part 2: single-block CMD24 writes were
             * reliable while CMD18/CMD25 multi-block could still wedge this
             * P4 SDMMC controller.  Split the upload into 512-byte slices. */
            size_t slice = data_length - written;
            if (slice > 512) {
                slice = 512;
            }
            ssize_t n = write(s_write_fd, s_write_buffer + written, slice);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                send_fail(seq, -(0x20000 + (errno & 0xFFFF)));
                return;
            }
            if (n == 0) {
                send_fail(seq, -0x30000);
                return;
            }
            written += (size_t)n;
        }
        if (offset + written > s_write_max) {
            s_write_max = offset + written;
        }
        uint64_t progress = s_write_max;
        send_ok(type, seq, &progress, sizeof(progress));
        return;
    }

    if (type == TFH_CMD_CLOSE_WRITE) {
        int fd = s_write_fd;
        s_write_fd = -1;
        if (fd < 0) {
            send_fail(seq, -EBADF);
            return;
        }
        if (close(fd) != 0) {
            send_fail(seq, -errno);
            return;
        }
        ESP_LOGI(TAG, "upload close: wrote=%llu expected=%llu",
                 (unsigned long long)s_write_max, (unsigned long long)s_write_expected);
        if (s_write_max != s_write_expected) {
            send_fail(seq, -EIO);
            return;
        }
        send_ok(type, seq, NULL, 0);
        return;
    }

    if (type == TFH_CMD_SELFTEST) {
        handle_selftest(seq);
        return;
    }

    if (type == TFH_CMD_FORMAT_CARD) {
        close_read_file();
        close_write_file();
        esp_vfs_fat_mount_config_t format_config = {
            .format_if_mount_failed = false,
            .max_files = 8,
            .allocation_unit_size = 4096,
            .disk_status_check_enable = false,
            .use_one_fat = false,
        };
        ESP_LOGW(TAG, "explicit FORMAT requested by host (authorized)");
        esp_err_t fmt_err = esp_vfs_fat_sdcard_format_cfg(TFH_MOUNT_POINT, s_card, &format_config);
        ESP_LOGI(TAG, "explicit FORMAT result: %s", esp_err_to_name(fmt_err));
        if (fmt_err != ESP_OK) {
            send_fail(seq, -(int)fmt_err);
            return;
        }
        send_ok(type, seq, NULL, 0);
        return;
    }

    if (type == TFH_CMD_SET_CLK) {
        if (length < 4 || s_card == NULL) {
            send_fail(seq, -EINVAL);
            return;
        }
        uint32_t requested_khz = rd32(payload);
        if (requested_khz < 400 || requested_khz > 40000) {
            send_fail(seq, -ERANGE);
            return;
        }
        esp_err_t clk_err = s_card->host.set_card_clk(s_card->host.slot, requested_khz);
        if (clk_err != ESP_OK) {
            send_fail(seq, -((int)clk_err & 0xFFFF));
            return;
        }
        int real_khz = 0;
        if (s_card->host.get_real_freq) {
            s_card->host.get_real_freq(s_card->host.slot, &real_khz);
            if (real_khz > 0) {
                s_card->real_freq_khz = real_khz;
            }
        }
        uint32_t reply[2] = {requested_khz, (uint32_t)(real_khz > 0 ? real_khz : requested_khz)};
        send_ok(type, seq, reply, sizeof(reply));
        return;
    }

    send_fail(seq, -ENOSYS);
}

static void bridge_task(void *arg)
{
    (void)arg;
    size_t have = 0;
    uint8_t chunk[512];

    while (1) {
        size_t got = 0;
        esp_err_t err = tinyusb_cdcacm_read(TINYUSB_CDC_ACM_0, chunk, sizeof(chunk), &got);
        if (err != ESP_OK || got == 0) {
            vTaskDelay(pdMS_TO_TICKS(1));
            continue;
        }
        if (have + got > sizeof(s_frame)) {
            ESP_LOGW(TAG, "frame buffer overflow; resetting parser");
            have = 0;
        }
        memcpy(s_frame + have, chunk, got);
        have += got;

        while (have >= 8) {
            if (s_frame[0] != TFH_MAGIC0 || s_frame[1] != TFH_MAGIC1 || s_frame[2] != TFH_VERSION) {
                memmove(s_frame, s_frame + 1, have - 1);
                have--;
                continue;
            }
            uint16_t length = rd16(s_frame + 6);
            if (length > TFH_MAX_PAYLOAD) {
                memmove(s_frame, s_frame + 1, have - 1);
                have--;
                continue;
            }
            if (have < (size_t)8 + length) {
                break;
            }
            uint8_t type = s_frame[3];
            uint16_t seq = rd16(s_frame + 4);
            handle_frame(type, seq, s_frame + 8, length);
            size_t consumed = (size_t)8 + length;
            memmove(s_frame, s_frame + consumed, have - consumed);
            have -= consumed;
        }
    }
}

void tf_bridge_start(sdmmc_card_t *card)
{
    s_card = card;

    const tinyusb_config_t config = TINYUSB_DEFAULT_CONFIG();
    esp_err_t err = tinyusb_driver_install(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "TinyUSB install failed: %s", esp_err_to_name(err));
        return;
    }

    tinyusb_config_cdcacm_t acm_config = {
        .cdc_port = TINYUSB_CDC_ACM_0,
        .callback_rx = NULL,
        .callback_rx_wanted_char = NULL,
        .callback_line_state_changed = NULL,
        .callback_line_coding_changed = NULL,
    };
    err = tinyusb_cdcacm_init(&acm_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "TinyUSB CDC init failed: %s", esp_err_to_name(err));
        return;
    }

    xTaskCreatePinnedToCore(bridge_task, "tf_bridge", 16384, NULL, 5, NULL, 0);
    ESP_LOGI(TAG, "private TF bridge ready on native USB OTG (CDC-ACM)");
}
