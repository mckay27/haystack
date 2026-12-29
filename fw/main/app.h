/*
 * Shared types and cross-module entry points.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#define HAYSTACK_ENDPOINT 1

/* ZHA's coordinator endpoint; reports and OTA queries go here directly. */
#define HAYSTACK_COORDINATOR_ADDR 0x0000
#define HAYSTACK_COORDINATOR_EP   1

typedef struct {
    bool     climate_valid;
    float    temperature_c;
    float    humidity_pct;
    bool     battery_valid;
    uint16_t cell_mv;
    float    soc_pct;
} app_measurement_t;

/* zb_device.c */
esp_err_t zb_device_start(void);
bool      zb_device_is_joined(void);
/* Blocks until joined or the timeout expires. */
bool      zb_device_wait_joined(uint32_t timeout_ms);
void      zb_device_request_join(void);
void      zb_device_factory_reset(void);
/*
 * Set the attributes; report them unless ZHA has configured reporting, or always if `force`.
 * Temperature is also reported after a change of CONFIG_HAYSTACK_TEMP_REPORT_DELTA.
 */
void      zb_device_publish(const app_measurement_t *m, bool force);
/*
 * Poll the parent quickly for at least `seconds` from now (button press). The device
 * polls fast while any request holds: this window, the post-join window or an OTA download.
 */
void      zb_device_fast_poll_for(uint32_t seconds);
/* Keep polling fast for the whole OTA download; Zigbee task only (ZCL callbacks). */
void      zb_device_set_ota_fast_poll_locked(bool downloading);

/* sensors.c */
esp_err_t sensors_init(void);
esp_err_t sensors_start(void);
/* Measure now; `force_report` sends the values even if ZHA-configured reporting would hold them back. */
void      sensors_request_measurement(bool force_report);

/* ota.c */
#include "esp_zigbee.h"
esp_err_t ota_add_client_cluster(ezb_af_ep_desc_t ep_desc);
/* Returns true if the callback was an OTA callback and has been handled. */
bool      ota_handle_core_action(ezb_zcl_core_action_callback_id_t callback_id, void *message);
void      ota_on_joined(void);

/* button.c */
esp_err_t button_init(void);
