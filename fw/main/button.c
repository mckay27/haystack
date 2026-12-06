/*
 * SW2 user button (active low).
 *   Short press: joined -> measure and report now, and poll fast for a minute;
 *                not joined -> start pairing.
 *   Hold 5 s:    factory reset (leave the network and forget it).
 *
 * The pin is a level-triggered interrupt and a light-sleep wake source. The ISR
 * disables the interrupt; the task re-enables it once the button is released.
 */
#include "esp_check.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "app.h"
#include "board.h"
#include "status_led.h"

static const char *TAG = "button";

#define DEBOUNCE_MS      30
#define SAMPLE_MS        50
#define FACTORY_RESET_MS 5000
/* After a short press, poll fast this long so ZHA's Reconfigure or attribute reads get through. */
#define PRESS_FAST_POLL_S 60

static TaskHandle_t s_task;

static void IRAM_ATTR button_isr(void *arg)
{
    (void)arg;
    BaseType_t woken = pdFALSE;
    gpio_intr_disable(BOARD_BUTTON);
    vTaskNotifyGiveFromISR(s_task, &woken);
    portYIELD_FROM_ISR(woken);
}

static void button_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        vTaskDelay(pdMS_TO_TICKS(DEBOUNCE_MS));

        uint32_t held_ms = 0;
        while (gpio_get_level(BOARD_BUTTON) == 0) {
            vTaskDelay(pdMS_TO_TICKS(SAMPLE_MS));
            held_ms += SAMPLE_MS;
            if (held_ms == FACTORY_RESET_MS) {
                zb_device_factory_reset();
            }
        }

        if (held_ms > 0 && held_ms < FACTORY_RESET_MS) {
            ESP_LOGI(TAG, "Short press (%lu ms)", (unsigned long)held_ms);
            if (zb_device_is_joined()) {
                status_led_blink(LED_GREEN, 100, 1);
                sensors_request_measurement(true);
                zb_device_fast_poll_for(PRESS_FAST_POLL_S);
            } else {
                zb_device_request_join();
            }
        }
        gpio_intr_enable(BOARD_BUTTON);
    }
}

esp_err_t button_init(void)
{
    BaseType_t ok = xTaskCreate(button_task, "button", 3072, NULL, 6, &s_task);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "task");

    const gpio_config_t io = {
        .pin_bit_mask = BIT64(BOARD_BUTTON),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE, /* external 10k pull-up */
        .intr_type    = GPIO_INTR_LOW_LEVEL,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&io), TAG, "gpio");
    ESP_RETURN_ON_ERROR(gpio_install_isr_service(0), TAG, "isr service");
    ESP_RETURN_ON_ERROR(gpio_isr_handler_add(BOARD_BUTTON, button_isr, NULL), TAG, "isr");

#if BOARD_BUTTON_LP_WAKE
    /*
     * GPIO9 is an LP GPIO: EXT1 wakes the chip from light sleep with the peripheral
     * power domain off, and from deep sleep. Once awake, the level interrupt above
     * sees the still-pressed button.
     */
    ESP_RETURN_ON_ERROR(esp_sleep_enable_ext1_wakeup_io(BIT64(BOARD_BUTTON), ESP_EXT1_WAKEUP_ANY_LOW), TAG,
                        "ext1 wakeup");
    /* As in Espressif's light-sleep example: also arm the pin's own GPIO wake. */
    ESP_RETURN_ON_ERROR(gpio_wakeup_enable(BOARD_BUTTON, GPIO_INTR_LOW_LEVEL), TAG, "wakeup");
#else
    /*
     * Rev 1: GPIO2 is not an LP GPIO, so this wake source only works while the peripheral
     * power domain stays on in light sleep (board.h refuses the other setting).
     */
    ESP_RETURN_ON_ERROR(gpio_wakeup_enable(BOARD_BUTTON, GPIO_INTR_LOW_LEVEL), TAG, "wakeup");
    ESP_RETURN_ON_ERROR(esp_sleep_enable_gpio_wakeup(), TAG, "gpio wakeup");
#endif
    return ESP_OK;
}
