/*
 * Haystack board pin maps (from hw/haystack/haystack.kicad_sch), selected by
 * Haystack > Board revision in menuconfig.
 *
 *              SW2      VBUS sense   R17 (ALERT pull-up)
 *   rev1       GPIO2    none         10k
 *   rev1-mod   GPIO9    GPIO2        100k   (rev 1 reworked to rev 2)
 *   rev2       GPIO9    GPIO1        100k
 */
#pragma once

#include "driver/gpio.h"
#include "sdkconfig.h"

/* I2C bus: SHT41 (remote board via J2/J3 FFC) and MAX17048. 4.7k pull-ups R10/R11. */
#define BOARD_I2C_SDA     GPIO_NUM_5
#define BOARD_I2C_SCL     GPIO_NUM_4
#define BOARD_I2C_FREQ_HZ 100000

/* MAX17048 ~ALERT, open drain into R17. Not an LP GPIO: cannot wake light/deep sleep. */
#define BOARD_GAUGE_ALERT GPIO_NUM_3

/* LED1 Wurth 155124M173200 RGB, common anode on +3V3; cathodes driven low to light. */
#define BOARD_LED_RED   GPIO_NUM_10 /* via R12 */
#define BOARD_LED_GREEN GPIO_NUM_11 /* via R18 */
#define BOARD_LED_BLUE  GPIO_NUM_12 /* via R19 */

#if CONFIG_HAYSTACK_BOARD_REV1

/* SW2 to GND, 10k pull-up R16. Not an LP GPIO (LP GPIOs are 7-14). */
#define BOARD_BUTTON         GPIO_NUM_2
#define BOARD_BUTTON_LP_WAKE 0
#define BOARD_HAS_VBUS_SENSE 0

#elif CONFIG_HAYSTACK_BOARD_REV1_MOD || CONFIG_HAYSTACK_BOARD_REV2

/*
 * SW2 to GND on GPIO9 (BOOT strap, LP GPIO), 10k pull-up. Holding SW2 while
 * pressing SW3 (reset) enters download mode.
 */
#define BOARD_BUTTON         GPIO_NUM_9
#define BOARD_BUTTON_LP_WAKE 1

/* VBUS through a 100k/150k divider: high (~3 V) on USB power, low on battery. */
#define BOARD_HAS_VBUS_SENSE 1
#if CONFIG_HAYSTACK_BOARD_REV1_MOD
#define BOARD_VBUS_SENSE GPIO_NUM_2 /* rev 1 rework: GPIO1 is under the module */
#else
#define BOARD_VBUS_SENSE GPIO_NUM_1 /* R21/R22, /VBUS_SENSE */
#endif

#else
#error "No Haystack board revision selected (menuconfig: Haystack > Board revision)"
#endif

/*
 * A button outside GPIO7-14 can't wake the chip with the peripheral power domain
 * off. menuconfig keeps this option set after switching back to rev1, so catch it.
 */
#if !BOARD_BUTTON_LP_WAKE && CONFIG_PM_POWER_DOWN_PERIPHERAL_IN_LIGHT_SLEEP
#error "Rev 1: SW2 (GPIO2) can't wake the chip with CONFIG_PM_POWER_DOWN_PERIPHERAL_IN_LIGHT_SLEEP; turn it off in menuconfig"
#endif

/*
 * Other connections, for reference:
 *   GPIO8      strapping pin, 10k pull-up R20
 *   GPIO9      BOOT strap; TP1 (rev 1: short to GND at reset for download mode)
 *   GPIO13/14  32.768 kHz crystal Y1
 *   GPIO23/24  UART0 RX/TX on TP3/TP2
 *   GPIO26/27  USB D-/D+ (USB Serial/JTAG) on J1
 *   EN         SW3 reset button
 */
