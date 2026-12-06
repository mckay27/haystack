#pragma once

#include <stdint.h>

#include "esp_err.h"

typedef enum {
    LED_OFF     = 0,
    LED_RED     = 1 << 0,
    LED_GREEN   = 1 << 1,
    LED_BLUE    = 1 << 2,
    LED_YELLOW  = LED_RED | LED_GREEN,
    LED_CYAN    = LED_GREEN | LED_BLUE,
    LED_MAGENTA = LED_RED | LED_BLUE,
    LED_WHITE   = LED_RED | LED_GREEN | LED_BLUE,
} led_color_t;

esp_err_t status_led_init(void);
void      status_led_set(led_color_t color);
/* Light `color` for `on_ms`, `count` times with equal gaps; non-blocking. count 0 cancels. */
void      status_led_blink(led_color_t color, uint32_t on_ms, uint8_t count);
