/*
 * RGB status LED, common anode: a cathode pin driven low lights that color.
 * Pins are held high (off) with gpio_hold so they stay off through light sleep.
 */
#include "status_led.h"

#include "esp_check.h"
#include "esp_timer.h"

#include "board.h"

static const gpio_num_t s_pins[3] = {BOARD_LED_RED, BOARD_LED_GREEN, BOARD_LED_BLUE};

static esp_timer_handle_t s_blink_timer;
static led_color_t        s_blink_color;
static uint32_t           s_blink_on_ms;
static uint8_t            s_blink_remaining; /* half-periods left */

void status_led_set(led_color_t color)
{
    for (int i = 0; i < 3; i++) {
        bool on = color & (1 << i);
        gpio_hold_dis(s_pins[i]);
        gpio_set_level(s_pins[i], on ? 0 : 1);
        if (!on) {
            gpio_hold_en(s_pins[i]);
        }
    }
}

static void blink_step(void *arg)
{
    (void)arg;
    if (s_blink_remaining == 0) {
        status_led_set(LED_OFF);
        return;
    }
    /* Odd count remaining = LED on for this half-period. */
    status_led_set((s_blink_remaining & 1) ? s_blink_color : LED_OFF);
    s_blink_remaining--;
    esp_timer_start_once(s_blink_timer, (uint64_t)s_blink_on_ms * 1000);
}

void status_led_blink(led_color_t color, uint32_t on_ms, uint8_t count)
{
    if (!s_blink_timer) {
        return;
    }
    esp_timer_stop(s_blink_timer);
    if (count == 0) {
        /* Cancel any blink in progress. */
        status_led_set(LED_OFF);
        return;
    }
    s_blink_color     = color;
    s_blink_on_ms     = on_ms;
    s_blink_remaining = (uint8_t)(count * 2 - 1);
    blink_step(NULL);
}

esp_err_t status_led_init(void)
{
    const gpio_config_t io = {
        .pin_bit_mask = BIT64(BOARD_LED_RED) | BIT64(BOARD_LED_GREEN) | BIT64(BOARD_LED_BLUE),
        .mode         = GPIO_MODE_OUTPUT,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&io), "led", "gpio");
    status_led_set(LED_OFF);

    const esp_timer_create_args_t args = {
        .callback = blink_step,
        .name     = "led_blink",
    };
    return esp_timer_create(&args, &s_blink_timer);
}
