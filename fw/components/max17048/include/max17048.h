/*
 * Minimal Analog Devices MAX17048 single-cell fuel gauge driver.
 */
#pragma once

#include "driver/i2c_master.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MAX17048_I2C_ADDR 0x36

typedef struct max17048 *max17048_handle_t;

typedef struct {
    uint16_t cell_mv;     /* Cell voltage, millivolts */
    float    soc_pct;     /* State of charge, percent (may exceed 100 briefly after a full charge) */
    float    crate_pct_h; /* Charge/discharge rate, %/hour (negative = discharging) */
} max17048_reading_t;

esp_err_t max17048_init(i2c_master_bus_handle_t bus, uint32_t scl_hz, max17048_handle_t *out);
esp_err_t max17048_read(max17048_handle_t dev, max17048_reading_t *out);
/* Version register (0x08); 0x001x on MAX17048/49. */
esp_err_t max17048_get_version(max17048_handle_t dev, uint16_t *version);
/* Set the empty-alert threshold, percent (1..32). Asserts ALRT when SOC drops below it. */
esp_err_t max17048_set_empty_alert(max17048_handle_t dev, uint8_t pct);
/* STATUS flags (bits of the STATUS register), as returned by max17048_clear_alert(). */
#define MAX17048_STATUS_RI (1u << 8)  /* reset indicator: gauge powered up or reset */
#define MAX17048_STATUS_VH (1u << 9)  /* voltage high */
#define MAX17048_STATUS_VL (1u << 10) /* voltage low */
#define MAX17048_STATUS_VR (1u << 11) /* voltage reset */
#define MAX17048_STATUS_HD (1u << 12) /* SOC low (empty alert threshold crossed) */
#define MAX17048_STATUS_SC (1u << 13) /* SOC changed by 1% */

/*
 * Clear STATUS flags and the ALRT bit in CONFIG so ~ALERT releases. ~ALERT is
 * open drain into a pull-up, so it draws current for as long as it is asserted:
 * call this after every read. `flags` (optional) receives the flags that were set.
 */
esp_err_t max17048_clear_alert(max17048_handle_t dev, uint16_t *flags);

#ifdef __cplusplus
}
#endif
