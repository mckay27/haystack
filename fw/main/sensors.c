/*
 * Measurement loop: SHT41 climate + MAX17048 battery, every
 * CONFIG_HAYSTACK_MEASURE_INTERVAL_S seconds or on request.
 */
#include "esp_check.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "driver/i2c_master.h"
#include "driver/usb_serial_jtag.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "max17048.h"
#include "sht4x.h"

#include "app.h"
#include "board.h"
#include "status_led.h"

static const char *TAG = "sensors";

static i2c_master_bus_handle_t s_bus;
static sht4x_handle_t          s_sht;
static max17048_handle_t       s_gauge;
static TaskHandle_t            s_task;
static volatile bool          s_force_report;
static int                     s_low_readings;

/*
 * Below this the cell can't be powering the board, so the reading is wrong (a gauge
 * still settling after power-up, or a bus glitch) and is neither reported nor used
 * for the cutoff.
 */
#define CELL_PLAUSIBLE_MIN_MV 2500

/* Consecutive readings below the cutoff before shutting down. */
#define CUTOFF_READINGS 2

esp_err_t sensors_init(void)
{
    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port                     = -1,
        .sda_io_num                   = BOARD_I2C_SDA,
        .scl_io_num                   = BOARD_I2C_SCL,
        .clk_source                   = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt            = 7,
        .flags.enable_internal_pullup = false, /* R10/R11 on the main board */
#if CONFIG_PM_POWER_DOWN_PERIPHERAL_IN_LIGHT_SLEEP
        .flags.allow_pd = true, /* back up the I2C registers so the peripheral domain can power down */
#endif
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_cfg, &s_bus), TAG, "i2c bus");

#if BOARD_HAS_VBUS_SENSE
    /* Driven by the VBUS divider either way, so no pulls (they'd also load the divider). */
    const gpio_config_t vbus_io = {
        .pin_bit_mask = BIT64(BOARD_VBUS_SENSE),
        .mode         = GPIO_MODE_INPUT,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&vbus_io), TAG, "vbus sense");
#endif

    /* A missing device is logged, not fatal: the sensor board breaks away and the gauge needs a cell. */
    uint32_t serial = 0;
    if (sht4x_init(s_bus, SHT4X_I2C_ADDR_A, BOARD_I2C_FREQ_HZ, &s_sht) == ESP_OK &&
        sht4x_read_serial(s_sht, &serial) == ESP_OK) {
        ESP_LOGI(TAG, "SHT41 serial 0x%08lx", (unsigned long)serial);
    } else {
        ESP_LOGW(TAG, "SHT41 not responding; is the sensor board connected?");
    }

    uint16_t version = 0;
    if (max17048_init(s_bus, BOARD_I2C_FREQ_HZ, &s_gauge) == ESP_OK && max17048_get_version(s_gauge, &version) == ESP_OK) {
        ESP_LOGI(TAG, "MAX17048 version 0x%04x", version);
        max17048_set_empty_alert(s_gauge, CONFIG_HAYSTACK_BATTERY_EMPTY_ALERT_PCT);
        max17048_clear_alert(s_gauge, NULL); /* drops the power-on reset flag */
    } else {
        ESP_LOGW(TAG, "MAX17048 not responding; is a cell installed?");
    }
    return ESP_OK;
}

static void measure(app_measurement_t *m)
{
    sht4x_reading_t climate;
    if (s_sht && sht4x_measure(s_sht, &climate) == ESP_OK) {
        m->climate_valid = true;
        m->temperature_c = climate.temperature_c;
        m->humidity_pct  = climate.humidity_pct;
    }

    max17048_reading_t batt;
    if (s_gauge && max17048_read(s_gauge, &batt) == ESP_OK) {
        m->battery_valid = batt.cell_mv >= CELL_PLAUSIBLE_MIN_MV;
        m->cell_mv       = batt.cell_mv;
        m->soc_pct       = batt.soc_pct;
        if (!m->battery_valid) {
            ESP_LOGW(TAG, "Ignoring implausible cell reading %umV", batt.cell_mv);
        }

        /*
         * Release ~ALERT every cycle. It is open drain into R17, so left asserted it
         * draws ~330 uA on rev 1 (10k) or ~33 uA with 100k, more than the board draws asleep.
         */
        uint16_t flags = 0;
        if (max17048_clear_alert(s_gauge, &flags) == ESP_OK && flags) {
            if (flags & MAX17048_STATUS_HD) {
                ESP_LOGW(TAG, "Gauge: SOC below %d%%", CONFIG_HAYSTACK_BATTERY_EMPTY_ALERT_PCT);
            }
            if (flags & MAX17048_STATUS_RI) {
                /* The gauge restarted, so this reading may predate its first conversion. */
                ESP_LOGW(TAG, "Gauge: reset since last read (cell reconnected?); ignoring this reading");
                m->battery_valid = false;
            }
            ESP_LOGD(TAG, "Gauge status flags 0x%04x cleared", flags);
        }
    }

    ESP_LOGI(TAG, "T=%.2fC RH=%.1f%% | cell=%umV SOC=%.1f%%", m->climate_valid ? m->temperature_c : 0.0f,
             m->climate_valid ? m->humidity_pct : 0.0f, m->battery_valid ? m->cell_mv : 0,
             m->battery_valid ? m->soc_pct : 0.0f);
}

/* True when the 3.3 V rail runs from USB (the TPS2116 prefers VBUS over the cell). */
static bool on_usb_power(void)
{
#if BOARD_HAS_VBUS_SENSE
    return gpio_get_level(BOARD_VBUS_SENSE) == 1;
#else
    /* Rev 1 has no VBUS sense: a USB host is the best hint. Misses USB wall chargers. */
    return usb_serial_jtag_is_connected();
#endif
}

/*
 * Protect the cell: shut down before the DW01A over-discharge trip. It takes
 * CUTOFF_READINGS low readings in a row, so one bad reading can't put the board
 * into a deep sleep only a reset ends.
 */
static void check_cutoff(const app_measurement_t *m)
{
    if (!m->battery_valid) {
        return; /* neither confirms nor clears a low reading */
    }
    if (m->cell_mv >= CONFIG_HAYSTACK_BATTERY_CUTOFF_MV) {
        s_low_readings = 0;
        return;
    }
    if (on_usb_power()) {
        ESP_LOGW(TAG, "Cell %umV below cutoff, but on USB power: staying up", m->cell_mv);
        s_low_readings = 0;
        return;
    }
    if (++s_low_readings < CUTOFF_READINGS) {
        ESP_LOGW(TAG, "Cell %umV below cutoff (%d of %d readings)", m->cell_mv, s_low_readings, CUTOFF_READINGS);
        return;
    }
    ESP_LOGE(TAG, "Cell %umV below cutoff %dmV: shutting down until reset", m->cell_mv, CONFIG_HAYSTACK_BATTERY_CUTOFF_MV);
    status_led_blink(LED_RED, 200, 5);
    vTaskDelay(pdMS_TO_TICKS(2000));
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    esp_deep_sleep_start();
}

static void sensor_task(void *arg)
{
    (void)arg;
    for (;;) {
        app_measurement_t m = {0};
        bool              force = s_force_report;
        s_force_report          = false;
        measure(&m);
        check_cutoff(&m);
        zb_device_publish(&m, force);
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS((uint32_t)CONFIG_HAYSTACK_MEASURE_INTERVAL_S * 1000));
    }
}

esp_err_t sensors_start(void)
{
    BaseType_t ok = xTaskCreate(sensor_task, "sensors", 4096, NULL, 4, &s_task);
    return ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

void sensors_request_measurement(bool force_report)
{
    if (force_report) {
        s_force_report = true;
    }
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
}
