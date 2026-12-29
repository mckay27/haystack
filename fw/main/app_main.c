/*
 * Haystack climate sensor firmware.
 * ESP32-H2 Zigbee sleepy end device reporting temperature, humidity and battery to ZHA.
 */
#include <inttypes.h>

#include "esp_app_desc.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs_flash.h"

#include "app.h"
#include "status_led.h"

static const char *TAG = "haystack";

static esp_err_t init_nvs(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS layout changed, erasing");
        ESP_RETURN_ON_ERROR(nvs_flash_erase(), TAG, "erase");
        err = nvs_flash_init();
    }
    return err;
}

#if !CONFIG_HAYSTACK_BENCH_NO_LIGHT_SLEEP
static esp_pm_lock_handle_t s_boot_awake_lock;

static void boot_awake_done(void *arg)
{
    (void)arg;
    esp_pm_lock_release(s_boot_awake_lock);
}

/*
 * Block light sleep for a while after boot. USB Serial/JTAG doesn't survive light
 * sleep, and CONFIG_USJ_NO_AUTO_LS_ON_CONNECTION only waits a few ms for USB traffic,
 * less than a host needs to re-enumerate the port after a reset. Once the host is
 * connected, that option keeps the chip awake.
 */
static esp_err_t hold_awake_after_boot(void)
{
    const esp_timer_create_args_t args = {
        .callback = boot_awake_done,
        .name     = "boot_awake",
    };
    esp_timer_handle_t timer;
    ESP_RETURN_ON_ERROR(esp_timer_create(&args, &timer), TAG, "boot awake timer");
    ESP_RETURN_ON_ERROR(esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "boot_awake", &s_boot_awake_lock), TAG,
                        "boot awake lock");
    ESP_RETURN_ON_ERROR(esp_pm_lock_acquire(s_boot_awake_lock), TAG, "boot awake acquire");
    return esp_timer_start_once(timer, (uint64_t)CONFIG_HAYSTACK_BOOT_AWAKE_S * 1000000);
}
#endif

static esp_err_t init_power_management(void)
{
    esp_pm_config_t pm = {
        .max_freq_mhz       = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
        .min_freq_mhz       = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
        .light_sleep_enable = true,
    };
#if CONFIG_HAYSTACK_BENCH_NO_LIGHT_SLEEP
    ESP_LOGW(TAG, "Bench build: light sleep is off. Don't use on battery or for sleep-current tests");
    pm.light_sleep_enable = false;
#else
    /* Before light sleep is enabled, so there is no gap. */
    ESP_RETURN_ON_ERROR(hold_awake_after_boot(), TAG, "boot awake");
#endif
    return esp_pm_configure(&pm);
}

void app_main(void)
{
    const esp_app_desc_t *app = esp_app_get_description();
    ESP_LOGI(TAG, "Haystack %s for board %s (OTA file version 0x%08" PRIx32 ", image type 0x%04x), reset reason %d",
             app->version, CONFIG_HAYSTACK_BOARD_NAME, (uint32_t)HAYSTACK_OTA_FILE_VERSION,
             CONFIG_HAYSTACK_OTA_IMAGE_TYPE, esp_reset_reason());

    ESP_ERROR_CHECK(init_nvs());
    ESP_ERROR_CHECK(init_power_management());
    ESP_ERROR_CHECK(status_led_init());
    ESP_ERROR_CHECK(sensors_init());
    ESP_ERROR_CHECK(button_init());
    ESP_ERROR_CHECK(zb_device_start());
    ESP_ERROR_CHECK(sensors_start());
}
