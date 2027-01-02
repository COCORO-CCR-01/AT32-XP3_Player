#include "battery.h"

#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "battery";
static i2c_master_dev_handle_t s_dev;

#define AXP_ADDR 0x34

static esp_err_t rd(uint8_t reg, uint8_t *buf, size_t len)
{
    if (!s_dev) return ESP_ERR_INVALID_STATE;
    return i2c_master_transmit_receive(s_dev, &reg, 1, buf, len, 100);
}

static esp_err_t wr(uint8_t reg, uint8_t value)
{
    if (!s_dev) return ESP_ERR_INVALID_STATE;
    uint8_t buf[2] = { reg, value };
    return i2c_master_transmit(s_dev, buf, sizeof(buf), 100);
}

/* Open-circuit Li-ion voltage to remaining capacity, linearly interpolated. */
static int voltage_to_percent(int mv)
{
    static const int volts[] = { 4200, 4100, 4000, 3900, 3800, 3700, 3600, 3500, 3400, 3300, 3200 };
    static const int pct[]   = { 100,   90,   78,   65,   50,   32,   15,    7,    3,    1,    0 };
    if (mv >= volts[0]) return 100;
    if (mv <= volts[10]) return 0;
    for (int i = 1; i < 11; i++) {
        if (mv >= volts[i]) {
            int span = volts[i - 1] - volts[i];
            int part = mv - volts[i];
            return pct[i] + part * (pct[i - 1] - pct[i]) / span;
        }
    }
    return 0;
}

esp_err_t battery_init(i2c_master_bus_handle_t bus)
{
    if (!bus || s_dev) return ESP_ERR_INVALID_STATE;
    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = AXP_ADDR,
        .scl_speed_hz = 100000,
    };
    esp_err_t err = i2c_master_bus_add_device(bus, &cfg, &s_dev);
    if (err != ESP_OK) {
        s_dev = NULL;
        ESP_LOGW(TAG, "AXP2101 not available: %s", esp_err_to_name(err));
        return err;
    }
    uint8_t id = 0;
    if (rd(0x03, &id, 1) != ESP_OK || id != 0x4A) {
        ESP_LOGW(TAG, "unexpected PMU id 0x%02X", id);
        i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
        return ESP_ERR_NOT_FOUND;
    }
    uint8_t cfg16 = 0, cfg61 = 0, cfg62 = 0, cfg63 = 0, cfg64 = 0, cfg67 = 0, cfg18 = 0;
    rd(0x16, &cfg16, 1);
    rd(0x61, &cfg61, 1);
    rd(0x62, &cfg62, 1);
    rd(0x63, &cfg63, 1);
    rd(0x64, &cfg64, 1);
    rd(0x67, &cfg67, 1);
    rd(0x18, &cfg18, 1);
    ESP_LOGI(TAG, "charger cfg: vbuslim=0x%02X pre=0x%02X ichg=0x%02X iterm=0x%02X cv=0x%02X timeout=0x%02X wdt=0x%02X", cfg16, cfg61, cfg62, cfg63, cfg64, cfg67, cfg18);

    /* AXP2101 OTP defaults are only 300 mA (0x09) fast charge and 125 mA
     * termination. This pack is a single 12 Ah cell (still >11 Ah), so use the
     * charger's 1000 mA maximum, a 50 mA top-off threshold and the 20 h safety
     * timer. A 1 A full charge takes >12 h, so the default 12 h timer can stop
     * it early (observed around 79%). Keep the standard 4.2 V target. */
    if (cfg62 != 0xFF) wr(0x62, (cfg62 & 0xE0) | 0x10); /* 1000 mA (max) */
    if (cfg63 != 0xFF) wr(0x63, (cfg63 & 0xF0) | 0x02); /* 50 mA termination */
    if (cfg64 != 0xFF) wr(0x64, (cfg64 & 0xF8) | 0x03); /* 4.2 V */
    if (cfg16 != 0xFF) wr(0x16, (cfg16 & 0xF8) | 0x05); /* 2000 mA VBUS limit */
    if (cfg67 != 0xFF) wr(0x67, (cfg67 & 0xCF) | 0x30); /* 20 h safety timer */
    uint8_t new16 = 0, new62 = 0, new63 = 0, new64 = 0, new67 = 0;
    rd(0x16, &new16, 1);
    rd(0x62, &new62, 1);
    rd(0x63, &new63, 1);
    rd(0x64, &new64, 1);
    rd(0x67, &new67, 1);
    ESP_LOGI(TAG, "charger set: ichg=0x%02X (%d mA) iterm=0x%02X cv=0x%02X vbuslim=0x%02X timeout=0x%02X",
             new62, new62 == 0x10 ? 1000 : -1, new63, new64, new16, new67);
    uint8_t adc = 0;
    if (rd(0x30, &adc, 1) == ESP_OK) wr(0x30, adc | 0x0D); /* batt, vbus, system voltage */
    wr(0x93, 13); /* ALDO2 = 1.8V (C1V8) */
    wr(0x95, 28); /* ALDO4 = 3.3V (C3V3) */
    uint8_t ldo = 0, v2 = 0, v4 = 0;
    if (rd(0x90, &ldo, 1) == ESP_OK) {
        wr(0x90, ldo | 0x0A);
        ESP_LOGI(TAG, "AXP LDO onoff 0x%02X -> 0x%02X", ldo, ldo | 0x0A);
    }
    rd(0x93, &v2, 1);
    rd(0x95, &v4, 1);
    ESP_LOGI(TAG, "ALDO2 vol reg 0x%02X, ALDO4 vol reg 0x%02X", v2, v4);
    ESP_LOGI(TAG, "AXP2101 ready");
    return ESP_OK;
}

bool battery_available(void)
{
    return s_dev != NULL;
}

void battery_read(battery_state_t *out)
{
    memset(out, 0, sizeof(*out));
    out->millivolts = -1;
    out->vbus_mv = -1;
    out->sys_mv = -1;
    out->temp_c10 = -32768;
    if (!s_dev) return;
    uint8_t status0 = 0, status1 = 0, v[2] = { 0, 0 }, pct = 0;
    if (rd(0x00, &status0, 1) != ESP_OK) return;
    if (rd(0x01, &status1, 1) != ESP_OK) return;
    if (rd(0x34, v, 2) != ESP_OK) return;
    out->present = (status0 & 0x08) != 0;
    out->status0 = status0;
    {
        uint8_t ichg = 0;
        if (rd(0x62, &ichg, 1) == ESP_OK) out->ichg_reg = ichg;
        else out->ichg_reg = -1;
    }
    unsigned mv = ((unsigned)(v[0] & 0x3F) << 8) | v[1];
    out->millivolts = (int)mv;
    out->charge_state = status1 & 0x07;
    out->vbus_in = (status1 & 0x08) == 0 && (status0 & 0x20) != 0;
    out->full = out->vbus_in && out->charge_state == 0x04;
    out->charging = out->vbus_in && out->charge_state <= 0x04;
    if (out->vbus_in && rd(0x38, v, 2) == ESP_OK) {
        out->vbus_mv = (int)(((unsigned)(v[0] & 0x3F) << 8) | v[1]);
    }
    if (rd(0x3A, v, 2) == ESP_OK) out->sys_mv = (int)(((unsigned)(v[0] & 0x3F) << 8) | v[1]);
    if (rd(0x3C, v, 2) == ESP_OK) {
        unsigned raw = ((unsigned)(v[0] & 0x3F) << 8) | v[1];
        if (raw > 0 && raw < 16383) {
            float t = 22.0f + (7274.0f - (float)raw) / 20.0f;
            out->temp_c10 = (int)(t * 10.0f);
        }
    }
    if (rd(0xA4, &pct, 1) == ESP_OK && pct <= 100) out->percent = pct;
    else out->percent = voltage_to_percent((int)mv);
}

esp_err_t battery_power_off(void)
{
    if (!s_dev) return ESP_ERR_INVALID_STATE;
    /* AXP2101 soft power-off: PMU_OFF bit. */
    return wr(0x10, 0x01);
}
