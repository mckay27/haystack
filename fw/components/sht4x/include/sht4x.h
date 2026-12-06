/*
 * Minimal Sensirion SHT4x driver (single-shot, high repeatability).
 */
#pragma once

#include "driver/i2c_master.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SHT4X_I2C_ADDR_A 0x44 /* SHT41-AD1B */

typedef struct sht4x *sht4x_handle_t;

typedef struct {
    float temperature_c;
    float humidity_pct;
} sht4x_reading_t;

esp_err_t sht4x_init(i2c_master_bus_handle_t bus, uint16_t addr, uint32_t scl_hz, sht4x_handle_t *out);
esp_err_t sht4x_read_serial(sht4x_handle_t dev, uint32_t *serial);
/* Blocks for ~10 ms while the sensor converts. */
esp_err_t sht4x_measure(sht4x_handle_t dev, sht4x_reading_t *out);
esp_err_t sht4x_soft_reset(sht4x_handle_t dev);

#ifdef __cplusplus
}
#endif
