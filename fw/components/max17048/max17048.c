/*
 * Minimal Analog Devices MAX17048 single-cell fuel gauge driver.
 * Register map: MAX17048/MAX17049 datasheet, Table 2.
 */
#include "max17048.h"

#include <stdlib.h>

#include "esp_check.h"

#define REG_VCELL   0x02 /* 78.125 uV/LSB */
#define REG_SOC     0x04 /* 1/256 %/LSB */
#define REG_VERSION 0x08
#define REG_CONFIG  0x0C /* [15:8] RCOMP, [7] SLEEP, [6] ALSC, [5] ALRT, [4:0] ATHD */
#define REG_CRATE   0x16 /* signed, 0.208 %/hr per LSB */
#define REG_STATUS  0x1A /* [14] EnVr, [13:8] SC HD VR VL VH RI */

#define CONFIG_ALRT_BIT     (1u << 5)
#define CONFIG_ATHD_MASK    0x1Fu
#define STATUS_FLAGS_MASK   0x3F00u

#define I2C_TIMEOUT_MS 50

static const char *TAG = "max17048";

struct max17048 {
    i2c_master_dev_handle_t i2c;
};

static esp_err_t reg_read(max17048_handle_t dev, uint8_t reg, uint16_t *val)
{
    uint8_t rx[2];
    ESP_RETURN_ON_ERROR(i2c_master_transmit_receive(dev->i2c, &reg, 1, rx, 2, I2C_TIMEOUT_MS), TAG, "read 0x%02x", reg);
    *val = (uint16_t)((rx[0] << 8) | rx[1]);
    return ESP_OK;
}

static esp_err_t reg_write(max17048_handle_t dev, uint8_t reg, uint16_t val)
{
    const uint8_t tx[3] = {reg, (uint8_t)(val >> 8), (uint8_t)val};
    return i2c_master_transmit(dev->i2c, tx, sizeof(tx), I2C_TIMEOUT_MS);
}

esp_err_t max17048_init(i2c_master_bus_handle_t bus, uint32_t scl_hz, max17048_handle_t *out)
{
    ESP_RETURN_ON_FALSE(bus && out, ESP_ERR_INVALID_ARG, TAG, "invalid arg");

    max17048_handle_t dev = calloc(1, sizeof(*dev));
    ESP_RETURN_ON_FALSE(dev, ESP_ERR_NO_MEM, TAG, "no mem");

    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = MAX17048_I2C_ADDR,
        .scl_speed_hz    = scl_hz,
    };
    esp_err_t err = i2c_master_bus_add_device(bus, &cfg, &dev->i2c);
    if (err != ESP_OK) {
        free(dev);
        return err;
    }
    *out = dev;
    return ESP_OK;
}

esp_err_t max17048_get_version(max17048_handle_t dev, uint16_t *version)
{
    return reg_read(dev, REG_VERSION, version);
}

esp_err_t max17048_read(max17048_handle_t dev, max17048_reading_t *out)
{
    uint16_t vcell, soc, crate;
    ESP_RETURN_ON_ERROR(reg_read(dev, REG_VCELL, &vcell), TAG, "vcell");
    ESP_RETURN_ON_ERROR(reg_read(dev, REG_SOC, &soc), TAG, "soc");
    ESP_RETURN_ON_ERROR(reg_read(dev, REG_CRATE, &crate), TAG, "crate");

    out->cell_mv     = (uint16_t)(((uint32_t)vcell * 5u) / 64u); /* 78.125 uV = 5/64 mV */
    out->soc_pct     = (float)soc / 256.0f;
    out->crate_pct_h = (float)(int16_t)crate * 0.208f;
    return ESP_OK;
}

esp_err_t max17048_set_empty_alert(max17048_handle_t dev, uint8_t pct)
{
    ESP_RETURN_ON_FALSE(pct >= 1 && pct <= 32, ESP_ERR_INVALID_ARG, TAG, "alert threshold must be 1..32%%");
    uint16_t config;
    ESP_RETURN_ON_ERROR(reg_read(dev, REG_CONFIG, &config), TAG, "config");
    config = (uint16_t)((config & ~CONFIG_ATHD_MASK) | ((32u - pct) & CONFIG_ATHD_MASK));
    return reg_write(dev, REG_CONFIG, config);
}

esp_err_t max17048_clear_alert(max17048_handle_t dev, uint16_t *flags)
{
    uint16_t status, config;
    ESP_RETURN_ON_ERROR(reg_read(dev, REG_STATUS, &status), TAG, "status");
    ESP_RETURN_ON_ERROR(reg_read(dev, REG_CONFIG, &config), TAG, "config");

    if (flags) {
        *flags = status & STATUS_FLAGS_MASK;
    }
    /* Write only when something is set, so the usual case costs two reads. */
    if (status & STATUS_FLAGS_MASK) {
        ESP_RETURN_ON_ERROR(reg_write(dev, REG_STATUS, status & ~STATUS_FLAGS_MASK), TAG, "status");
    }
    if (config & CONFIG_ALRT_BIT) {
        ESP_RETURN_ON_ERROR(reg_write(dev, REG_CONFIG, config & ~CONFIG_ALRT_BIT), TAG, "config");
    }
    return ESP_OK;
}
