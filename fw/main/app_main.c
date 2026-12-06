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

static esp_err_t init_power_management(void)
{
    const esp_pm_config_t pm = {
        .max_freq_mhz       = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
        .min_freq_mhz       = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
        .light_sleep_enable = true,
    };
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
