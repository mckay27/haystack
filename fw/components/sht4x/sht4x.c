/*
 * Minimal Sensirion SHT4x driver (single-shot, high repeatability).
 * Datasheet: Sensirion SHT4x, section 4 (commands) and 4.6 (conversion).
 */
#include "sht4x.h"

#include <stdlib.h>

#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define CMD_MEASURE_HIGH_PRECISION 0xFD
#define CMD_READ_SERIAL            0x89
#define CMD_SOFT_RESET             0x94

#define I2C_TIMEOUT_MS        50
#define MEASURE_HIGH_DELAY_MS 10 /* 8.3 ms max per datasheet */

static const char *TAG = "sht4x";

struct sht4x {
    i2c_master_dev_handle_t i2c;
};

static uint8_t crc8(const uint8_t *data, size_t len)
{
    uint8_t crc = 0xFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x31) : (uint8_t)(crc << 1);
        }
    }
    return crc;
}

/* Sends a command, waits, and reads two CRC-protected 16-bit words. */
static esp_err_t command_read_words(sht4x_handle_t dev, uint8_t cmd, uint32_t delay_ms, uint16_t words[2])
{
    uint8_t rx[6];

    ESP_RETURN_ON_ERROR(i2c_master_transmit(dev->i2c, &cmd, 1, I2C_TIMEOUT_MS), TAG, "cmd 0x%02x", cmd);
    vTaskDelay(pdMS_TO_TICKS(delay_ms));
    ESP_RETURN_ON_ERROR(i2c_master_receive(dev->i2c, rx, sizeof(rx), I2C_TIMEOUT_MS), TAG, "read 0x%02x", cmd);

    for (int i = 0; i < 2; i++) {
        const uint8_t *w = &rx[i * 3];
        ESP_RETURN_ON_FALSE(crc8(w, 2) == w[2], ESP_ERR_INVALID_CRC, TAG, "CRC mismatch");
        words[i] = (uint16_t)((w[0] << 8) | w[1]);
    }
    return ESP_OK;
}

esp_err_t sht4x_init(i2c_master_bus_handle_t bus, uint16_t addr, uint32_t scl_hz, sht4x_handle_t *out)
{
    ESP_RETURN_ON_FALSE(bus && out, ESP_ERR_INVALID_ARG, TAG, "invalid arg");

    sht4x_handle_t dev = calloc(1, sizeof(*dev));
    ESP_RETURN_ON_FALSE(dev, ESP_ERR_NO_MEM, TAG, "no mem");

    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = addr,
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

esp_err_t sht4x_read_serial(sht4x_handle_t dev, uint32_t *serial)
{
    uint16_t w[2];
    ESP_RETURN_ON_ERROR(command_read_words(dev, CMD_READ_SERIAL, 1, w), TAG, "serial");
    *serial = ((uint32_t)w[0] << 16) | w[1];
    return ESP_OK;
}

esp_err_t sht4x_measure(sht4x_handle_t dev, sht4x_reading_t *out)
{
    uint16_t w[2];
    ESP_RETURN_ON_ERROR(command_read_words(dev, CMD_MEASURE_HIGH_PRECISION, MEASURE_HIGH_DELAY_MS, w), TAG, "measure");

    out->temperature_c = -45.0f + 175.0f * (float)w[0] / 65535.0f;
    float rh           = -6.0f + 125.0f * (float)w[1] / 65535.0f;
    out->humidity_pct  = rh < 0.0f ? 0.0f : (rh > 100.0f ? 100.0f : rh);
    return ESP_OK;
}

esp_err_t sht4x_soft_reset(sht4x_handle_t dev)
{
    const uint8_t cmd = CMD_SOFT_RESET;
    ESP_RETURN_ON_ERROR(i2c_master_transmit(dev->i2c, &cmd, 1, I2C_TIMEOUT_MS), TAG, "reset");
    vTaskDelay(pdMS_TO_TICKS(2));
    return ESP_OK;
}
