/*
 * Zigbee sleepy end device: endpoint/cluster layout, commissioning and reporting.
 *
 * Endpoint 1, HA profile, Temperature Sensor device (0x0302):
 *   Server: Basic, Identify, Power Configuration, Temperature Measurement,
 *           Relative Humidity Measurement, Poll Control
 *   Client: OTA Upgrade
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "nvs_flash.h"

#include "esp_zigbee.h"
#include "ezbee/zha.h"

#include "app.h"
#include "status_led.h"

static const char *TAG = "zb";

#define JOINED_BIT BIT0

/* Primary channel set: all channels; ZHA picks the channel. */
#define CHANNEL_MASK_ALL 0x07FFF800U

/* Milliseconds to Poll Control quarter seconds, rounded, at least 1. */
#define POLL_QS(ms) (((ms) + 125) / 250 > 0 ? ((ms) + 125) / 250 : 1)

static EventGroupHandle_t s_events;
static esp_timer_handle_t s_commissioning_timer;
static esp_timer_handle_t s_fast_poll_timer;
static esp_timer_handle_t s_restart_timer;
static uintptr_t          s_commissioning_mode;
static int                s_join_attempts;
static int                s_rejoin_attempts;
static bool               s_app_marked_valid;
static bool               s_temp_sent_valid;
static int16_t            s_temp_sent; /* 0.01 C, last temperature sent by report_attr() */

/* ZCL character strings: first byte is the length. */
static char s_manufacturer_name[33];
static char s_model_id[33];
static char s_sw_build_id[33];

static void zcl_string(char *dst, size_t dst_size, const char *src)
{
    size_t len = strnlen(src, dst_size - 1);
    dst[0]     = (char)len;
    memcpy(&dst[1], src, len);
}

/* ---------------------------------------------------------------------------
 * Commissioning
 * ------------------------------------------------------------------------- */

static void commissioning_timer_cb(void *arg)
{
    (void)arg;
    esp_zigbee_lock_acquire(portMAX_DELAY);
    ezb_bdb_start_top_level_commissioning((ezb_bdb_comm_mode_mask_t)s_commissioning_mode);
    esp_zigbee_lock_release();
}

static void schedule_commissioning(ezb_bdb_comm_mode_mask_t mode, uint32_t delay_ms)
{
    esp_timer_stop(s_commissioning_timer);
    s_commissioning_mode = mode;
    esp_timer_start_once(s_commissioning_timer, (uint64_t)delay_ms * 1000);
}

/*
 * Rejoin the stored network. BDB initialization on a device that already has
 * network settings performs a rejoin and ends in DEVICE_REBOOT. Back off
 * 5 s, 10 s, 20 s ... up to 15 min, so a coordinator that is down for hours
 * doesn't flatten the cell.
 */
#define REJOIN_FIRST_DELAY_S 5
#define REJOIN_MAX_DELAY_S   900

static void schedule_rejoin(void)
{
    uint32_t delay_s = REJOIN_FIRST_DELAY_S << (s_rejoin_attempts < 8 ? s_rejoin_attempts : 8);
    if (delay_s > REJOIN_MAX_DELAY_S) {
        delay_s = REJOIN_MAX_DELAY_S;
    }
    s_rejoin_attempts++;
    ESP_LOGI(TAG, "Rejoin attempt %d in %lu s", s_rejoin_attempts, (unsigned long)delay_s);
    schedule_commissioning(EZB_BDB_MODE_INITIALIZATION, delay_s * 1000);
}

static void restart_timer_cb(void *arg)
{
    (void)arg;
    esp_restart();
}

/* Restart after `delay_ms`, so an LED pattern started just before has time to show. */
static void restart_after(uint32_t delay_ms)
{
    esp_timer_stop(s_restart_timer);
    esp_timer_start_once(s_restart_timer, (uint64_t)delay_ms * 1000);
}

/* ---------------------------------------------------------------------------
 * Poll rate
 *
 * The device polls fast while any reason holds: a timed window (just joined,
 * button pressed) or a running OTA download. One reason ending never cuts
 * another short. s_fast_poll_reasons and s_window_end_us change only with the
 * Zigbee lock held.
 * ------------------------------------------------------------------------- */

#define FAST_POLL_WINDOW BIT0
#define FAST_POLL_OTA    BIT1

static uint32_t s_fast_poll_reasons;
static int64_t  s_window_end_us;

static void apply_poll_interval_locked(void)
{
    bool fast = s_fast_poll_reasons != 0;
    /*
     * TODO(hw): confirm on hardware that the keep-alive interval sets the SED
     * data-poll period in esp-zigbee-lib 2.x, and that the Poll Control server
     * doesn't override it. If it doesn't, ZHA's interview can time out; fall back
     * to waking via the button during pairing.
     */
    ezb_nwk_set_keepalive_interval(fast ? CONFIG_HAYSTACK_INTERVIEW_POLL_INTERVAL_MS : CONFIG_HAYSTACK_POLL_INTERVAL_MS);
}

static void fast_poll_timer_cb(void *arg)
{
    (void)arg;
    esp_zigbee_lock_acquire(portMAX_DELAY);
    s_fast_poll_reasons &= ~FAST_POLL_WINDOW;
    if (!s_fast_poll_reasons) {
        ESP_LOGI(TAG, "Fast-poll window over, back to idle polling");
    }
    apply_poll_interval_locked();
    esp_zigbee_lock_release();
}

/* Poll fast for at least `seconds` from now; a longer window already running is kept. */
static void fast_poll_window_locked(uint32_t seconds)
{
    int64_t end = esp_timer_get_time() + (int64_t)seconds * 1000000;
    if ((s_fast_poll_reasons & FAST_POLL_WINDOW) && end <= s_window_end_us) {
        return;
    }
    s_window_end_us = end;
    s_fast_poll_reasons |= FAST_POLL_WINDOW;
    esp_timer_stop(s_fast_poll_timer);
    esp_timer_start_once(s_fast_poll_timer, (uint64_t)seconds * 1000000);
    apply_poll_interval_locked();
}

void zb_device_fast_poll_for(uint32_t seconds)
{
    esp_zigbee_lock_acquire(portMAX_DELAY);
    fast_poll_window_locked(seconds);
    esp_zigbee_lock_release();
}

void zb_device_set_ota_fast_poll_locked(bool downloading)
{
    if (downloading) {
        s_fast_poll_reasons |= FAST_POLL_OTA;
    } else {
        s_fast_poll_reasons &= ~FAST_POLL_OTA;
    }
    apply_poll_interval_locked();
}

/* MAC capability flags in the node descriptor (Zigbee spec 2.3.2.3.6). */
#define MAC_CAP_MAINS_POWERED    BIT2
#define MAC_CAP_RX_ON_WHEN_IDLE  BIT3

/* ZHA reads these flags in the interview: mains-powered means no battery entity. */
static void log_power_flags(void)
{
    const ezb_af_node_desc_t *node = ezb_af_get_node_desc();
    if (!node) {
        return;
    }
    bool mains = node->mac_capability_flags & MAC_CAP_MAINS_POWERED;
    ESP_LOGI(TAG, "Node descriptor: %s, receiver %s when idle (MAC flags 0x%02x)", mains ? "MAINS-powered" : "battery-powered",
             (node->mac_capability_flags & MAC_CAP_RX_ON_WHEN_IDLE) ? "on" : "off", node->mac_capability_flags);
}

static void on_network_ready(bool new_join)
{
    log_power_flags();
    xEventGroupSetBits(s_events, JOINED_BIT);
    s_join_attempts   = 0;
    s_rejoin_attempts = 0;

    if (!s_app_marked_valid) {
        /* Rejoining the network proves this image works; stop the bootloader rolling back. */
        esp_ota_mark_app_valid_cancel_rollback();
        s_app_marked_valid = true;
    }

    if (new_join) {
        fast_poll_window_locked(CONFIG_HAYSTACK_INTERVIEW_WINDOW_S);
        status_led_blink(LED_GREEN, 150, 3);
    }

    ota_on_joined();
    sensors_request_measurement(true); /* report everything now, so HA fills in at once */
}

static void start_steering_or_give_up(void)
{
    if (s_join_attempts >= CONFIG_HAYSTACK_JOIN_ATTEMPTS) {
        ESP_LOGW(TAG, "Giving up after %d join attempts; press SW2 to retry", s_join_attempts);
        status_led_blink(LED_RED, 500, 1);
        return;
    }
    s_join_attempts++;
    /* Linear backoff keeps an unpaired device from draining the cell. */
    schedule_commissioning(EZB_BDB_MODE_NETWORK_STEERING, (uint32_t)s_join_attempts * 2000);
}

static bool app_signal_handler(const ezb_app_signal_t *app_signal)
{
    ezb_app_signal_type_t type = ezb_app_signal_get_type(app_signal);

    switch (type) {
    case EZB_ZDO_SIGNAL_SKIP_STARTUP:
        ESP_LOGI(TAG, "Initialize Zigbee stack");
        ezb_bdb_start_top_level_commissioning(EZB_BDB_MODE_INITIALIZATION);
        break;

    case EZB_BDB_SIGNAL_DEVICE_FIRST_START:
    case EZB_BDB_SIGNAL_DEVICE_REBOOT: {
        ezb_bdb_comm_status_t status = *(ezb_bdb_comm_status_t *)ezb_app_signal_get_params(app_signal);
        if (status != EZB_BDB_STATUS_SUCCESS) {
            /* Usually: paired, but the parent or coordinator can't be reached. */
            ESP_LOGW(TAG, "%s failed (0x%02x)", ezb_app_signal_to_string(type), status);
            schedule_rejoin();
            break;
        }
        if (ezb_bdb_is_factory_new()) {
            ESP_LOGI(TAG, "Factory new: starting network steering");
            status_led_blink(LED_BLUE, 100, 2);
            s_join_attempts = 0;
            start_steering_or_give_up();
        } else {
            ESP_LOGI(TAG, "Rejoined existing network (PAN 0x%04hx)", ezb_nwk_get_panid());
            on_network_ready(false);
        }
    } break;

    case EZB_BDB_SIGNAL_STEERING: {
        ezb_bdb_comm_status_t status = *(ezb_bdb_comm_status_t *)ezb_app_signal_get_params(app_signal);
        if (status == EZB_BDB_STATUS_SUCCESS) {
            ezb_extpanid_t ext_pan;
            ezb_nwk_get_extended_panid(&ext_pan);
            ESP_LOGI(TAG, "Joined: PAN 0x%04hx (ext 0x%llx), channel %d, short 0x%04hx", ezb_nwk_get_panid(),
                     ext_pan.u64, ezb_nwk_get_current_channel(), ezb_nwk_get_short_address());
            on_network_ready(true);
        } else {
            ESP_LOGW(TAG, "Join attempt %d failed (0x%02x)", s_join_attempts, status);
            start_steering_or_give_up();
        }
    } break;

    case EZB_ZDO_SIGNAL_LEAVE: {
        const ezb_zdo_signal_leave_params_t *p = ezb_app_signal_get_params(app_signal);
        xEventGroupClearBits(s_events, JOINED_BIT);
        ESP_LOGW(TAG, "Left network (type %d)", p->leave_type);
        if (p->leave_type == EZB_ZDO_LEAVE_TYPE_RESET) {
            /* Removed from ZHA or factory reset: reboot factory-new and look for a network. */
            status_led_blink(LED_RED, 150, 3);
            restart_after(1000); /* three 150 ms blinks with gaps take 750 ms */
        }
    } break;

    case EZB_ZDO_SIGNAL_PARENT_LOST:
        ESP_LOGW(TAG, "Parent lost");
        xEventGroupClearBits(s_events, JOINED_BIT);
        s_rejoin_attempts = 0;
        schedule_rejoin();
        break;

    default:
        ESP_LOGD(TAG, "Signal %s (0x%02x)", ezb_app_signal_to_string(type), type);
        break;
    }
    return true;
}

/* ZCL Identify effect identifiers (ZCL spec, Trigger Effect command). */
#define IDENTIFY_EFFECT_BLINK          0x00
#define IDENTIFY_EFFECT_BREATHE        0x01
#define IDENTIFY_EFFECT_OKAY           0x02
#define IDENTIFY_EFFECT_CHANNEL_CHANGE 0x0B
#define IDENTIFY_EFFECT_FINISH         0xFE
#define IDENTIFY_EFFECT_STOP           0xFF

/* Identify (ZHA's "Identify" button): flash white twice a second for IdentifyTime seconds. */
static void identify_set_time(uint16_t seconds)
{
    ESP_LOGI(TAG, "Identify for %u s", seconds);
    uint32_t blinks = (uint32_t)seconds * 2;
    status_led_blink(LED_WHITE, 250, (uint8_t)(blinks > 255 ? 255 : blinks));
}

static void identify_effect(uint8_t effect_id)
{
    ESP_LOGI(TAG, "Identify effect 0x%02x", effect_id);
    switch (effect_id) {
    case IDENTIFY_EFFECT_BLINK:          status_led_blink(LED_WHITE, 500, 1); break;
    case IDENTIFY_EFFECT_BREATHE:        status_led_blink(LED_WHITE, 500, 15); break;
    case IDENTIFY_EFFECT_OKAY:           status_led_blink(LED_GREEN, 250, 2); break;
    case IDENTIFY_EFFECT_CHANNEL_CHANGE: status_led_blink(LED_YELLOW, 4000, 1); break;
    case IDENTIFY_EFFECT_FINISH:
    case IDENTIFY_EFFECT_STOP:
    default:                             status_led_blink(LED_OFF, 0, 0); break;
    }
}

static void zcl_core_action_handler(ezb_zcl_core_action_callback_id_t callback_id, void *message)
{
    if (ota_handle_core_action(callback_id, message)) {
        return;
    }
    switch (callback_id) {
    case EZB_ZCL_CORE_SET_ATTR_VALUE_CB_ID: {
        /* The Identify command reaches the app as a write of IdentifyTime. */
        ezb_zcl_set_attr_value_message_t *msg = message;
        if (msg->info.cluster_id == EZB_ZCL_CLUSTER_ID_IDENTIFY &&
            msg->in.attribute.id == EZB_ZCL_ATTR_IDENTIFY_IDENTIFY_TIME_ID && msg->in.attribute.data.value) {
            identify_set_time(*(const uint16_t *)msg->in.attribute.data.value);
        }
        msg->out.result = EZB_ZCL_STATUS_SUCCESS;
    } break;
    case EZB_ZCL_CORE_IDENTIFY_EFFECT_CB_ID: {
        ezb_zcl_identify_effect_message_t *msg = message;
        identify_effect(msg->in.effect_id);
        msg->out.result = EZB_ZCL_STATUS_SUCCESS;
    } break;
    case EZB_ZCL_CORE_DEFAULT_RSP_CB_ID: {
        const ezb_zcl_cmd_default_rsp_message_t *rsp = message;
        ESP_LOGD(TAG, "Default response status 0x%02x", rsp->in.status_code);
    } break;
    default:
        ESP_LOGD(TAG, "Unhandled ZCL core action 0x%04lx", callback_id);
        break;
    }
}

/* ---------------------------------------------------------------------------
 * Data model
 * ------------------------------------------------------------------------- */

static esp_err_t create_device(void)
{
    const ezb_af_ep_config_t ep_config = {
        .ep_id              = HAYSTACK_ENDPOINT,
        .app_profile_id     = EZB_AF_HA_PROFILE_ID,
        .app_device_id      = EZB_ZHA_TEMPERATURE_SENSOR_DEVICE_ID,
        .app_device_version = 0,
    };
    ezb_af_device_desc_t dev_desc = ezb_af_create_device_desc();
    ezb_af_ep_desc_t     ep_desc  = ezb_af_create_endpoint_desc(&ep_config);

    /* Basic */
    const ezb_zcl_basic_cluster_server_config_t basic_cfg = {
        .zcl_version  = EZB_ZCL_BASIC_ZCL_VERSION_DEFAULT_VALUE,
        .power_source = EZB_ZCL_BASIC_POWER_SOURCE_BATTERY,
    };
    zcl_string(s_manufacturer_name, sizeof(s_manufacturer_name), CONFIG_HAYSTACK_MANUFACTURER_NAME);
    zcl_string(s_model_id, sizeof(s_model_id), CONFIG_HAYSTACK_MODEL_ID);
    zcl_string(s_sw_build_id, sizeof(s_sw_build_id), esp_app_get_description()->version);

    ezb_zcl_cluster_desc_t basic = ezb_zcl_basic_create_cluster_desc(&basic_cfg, EZB_ZCL_CLUSTER_SERVER);
    ESP_RETURN_ON_ERROR(ezb_zcl_basic_cluster_desc_add_attr(basic, EZB_ZCL_ATTR_BASIC_MANUFACTURER_NAME_ID, s_manufacturer_name), TAG, "basic");
    ESP_RETURN_ON_ERROR(ezb_zcl_basic_cluster_desc_add_attr(basic, EZB_ZCL_ATTR_BASIC_MODEL_IDENTIFIER_ID, s_model_id), TAG, "basic");
    ESP_RETURN_ON_ERROR(ezb_zcl_basic_cluster_desc_add_attr(basic, EZB_ZCL_ATTR_BASIC_SW_BUILD_ID_ID, s_sw_build_id), TAG, "basic");
    ESP_RETURN_ON_ERROR(ezb_af_endpoint_add_cluster_desc(ep_desc, basic), TAG, "basic");

    /* Identify */
    ESP_RETURN_ON_ERROR(ezb_af_endpoint_add_cluster_desc(ep_desc, ezb_zcl_identify_create_cluster_desc(NULL, EZB_ZCL_CLUSTER_SERVER)), TAG, "identify");

    /* Power Configuration: battery attributes, filled from the MAX17048 */
    uint8_t battery_voltage = 0;    /* 100 mV units */
    uint8_t battery_pct     = 0xFF; /* 0.5 % units, 0xFF = unknown */
    uint8_t battery_size    = EZB_ZCL_POWER_CONFIG_BATTERY_SIZE_OTHER; /* 18650 has no ZCL enum */
    uint8_t battery_qty     = 1;
    uint8_t battery_rated   = 37;   /* 3.7 V nominal */
    ezb_zcl_cluster_desc_t power = ezb_zcl_power_config_create_cluster_desc(NULL, EZB_ZCL_CLUSTER_SERVER);
    ESP_RETURN_ON_ERROR(ezb_zcl_power_config_cluster_desc_add_attr(power, EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_VOLTAGE_ID, &battery_voltage), TAG, "power");
    ESP_RETURN_ON_ERROR(ezb_zcl_power_config_cluster_desc_add_attr(power, EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_PERCENTAGE_REMAINING_ID, &battery_pct), TAG, "power");
    ESP_RETURN_ON_ERROR(ezb_zcl_power_config_cluster_desc_add_attr(power, EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_SIZE_ID, &battery_size), TAG, "power");
    ESP_RETURN_ON_ERROR(ezb_zcl_power_config_cluster_desc_add_attr(power, EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_QUANTITY_ID, &battery_qty), TAG, "power");
    ESP_RETURN_ON_ERROR(ezb_zcl_power_config_cluster_desc_add_attr(power, EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_RATED_VOLTAGE_ID, &battery_rated), TAG, "power");
    /*
     * The ZCL makes BatteryVoltage read-only, so the stack refuses to report it
     * (EZB_ERR_NOT_FOUND). ZHA configures reporting for it anyway: allow it.
     */
    ezb_zcl_attr_desc_t voltage_attr =
        ezb_zcl_cluster_get_attr_desc(power, EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_VOLTAGE_ID, EZB_ZCL_STD_MANUF_CODE);
    ESP_RETURN_ON_FALSE(voltage_attr != EZB_INVALID_ZCL_ATTR_DESC, ESP_FAIL, TAG, "battery voltage attribute");
    ESP_RETURN_ON_ERROR(ezb_zcl_attr_desc_set_access(voltage_attr, ezb_zcl_attr_desc_get_access(voltage_attr) | EZB_ZCL_ATTR_ACCESS_REPORTING), TAG, "power");
    ESP_RETURN_ON_ERROR(ezb_af_endpoint_add_cluster_desc(ep_desc, power), TAG, "power");

    /* Temperature: SHT41 range -40..125 C, units of 0.01 C */
    const ezb_zcl_temperature_measurement_cluster_server_config_t temp_cfg = {
        .measured_value     = EZB_ZCL_TEMPERATURE_MEASUREMENT_MEASURED_VALUE_DEFAULT_VALUE,
        .min_measured_value = -4000,
        .max_measured_value = 12500,
    };
    ESP_RETURN_ON_ERROR(ezb_af_endpoint_add_cluster_desc(ep_desc, ezb_zcl_temperature_measurement_create_cluster_desc(&temp_cfg, EZB_ZCL_CLUSTER_SERVER)), TAG, "temp");

    /* Relative humidity: 0..100 %, units of 0.01 % */
    const ezb_zcl_rel_humidity_measurement_cluster_server_config_t rh_cfg = {
        .measured_value     = EZB_ZCL_REL_HUMIDITY_MEASUREMENT_MEASURED_VALUE_DEFAULT_VALUE,
        .min_measured_value = 0,
        .max_measured_value = 10000,
    };
    ESP_RETURN_ON_ERROR(ezb_af_endpoint_add_cluster_desc(ep_desc, ezb_zcl_rel_humidity_measurement_create_cluster_desc(&rh_cfg, EZB_ZCL_CLUSTER_SERVER)), TAG, "rh");

    /*
     * Poll Control: ZHA binds it during the interview and answers check-ins, asking
     * for fast polling when it has something queued. The intervals (quarter seconds)
     * match the keep-alive settings, so the cluster and the stack agree on the rate.
     */
    const ezb_zcl_poll_control_cluster_server_config_t poll_cfg = {
        .check_in_interval   = EZB_ZCL_POLL_CONTROL_CHECK_IN_INTERVAL_DEFAULT_VALUE, /* 1 h */
        .long_poll_interval  = POLL_QS(CONFIG_HAYSTACK_POLL_INTERVAL_MS),
        .short_poll_interval = POLL_QS(CONFIG_HAYSTACK_INTERVIEW_POLL_INTERVAL_MS),
        .fast_poll_timeout   = EZB_ZCL_POLL_CONTROL_FAST_POLL_TIMEOUT_DEFAULT_VALUE, /* 10 s */
    };
    ESP_RETURN_ON_ERROR(ezb_af_endpoint_add_cluster_desc(ep_desc, ezb_zcl_poll_control_create_cluster_desc(&poll_cfg, EZB_ZCL_CLUSTER_SERVER)), TAG, "poll");

    /* OTA Upgrade client */
    ESP_RETURN_ON_ERROR(ota_add_client_cluster(ep_desc), TAG, "ota");

    ESP_RETURN_ON_ERROR(ezb_af_device_add_endpoint_desc(dev_desc, ep_desc), TAG, "endpoint");
    ESP_RETURN_ON_ERROR(ezb_af_device_desc_register(dev_desc), TAG, "register");

    ezb_af_node_desc_set_manuf_code(CONFIG_HAYSTACK_ZB_MANUF_CODE);

    /*
     * Declare battery power. USB isn't listed: it only powers the board on the bench,
     * and ZHA creates no battery entity for a device that says it is mains-powered.
     */
    const ezb_af_node_power_desc_t power_desc = {
        .current_power_mode         = EZB_AF_NODE_POWER_MODE_COME_ON_PERIODICALLY,
        .available_power_sources    = EZB_AF_NODE_POWER_SOURCE_RECHARGEABLE_BATTERY,
        .current_power_source       = EZB_AF_NODE_POWER_SOURCE_RECHARGEABLE_BATTERY,
        .current_power_source_level = EZB_AF_NODE_POWER_SOURCE_LEVEL_100_PERCENT,
    };
    ezb_err_t err = ezb_af_set_node_power_desc(&power_desc);
    if (err != EZB_ERR_NONE) {
        ESP_LOGW(TAG, "Setting the power descriptor failed: 0x%04x", err);
    }
    ezb_zcl_core_action_handler_register(zcl_core_action_handler);
    return ESP_OK;
}

static esp_err_t setup_commissioning(void)
{
    ezb_aps_secur_enable_distributed_security(false);
    ESP_RETURN_ON_ERROR(ezb_bdb_set_primary_channel_set(CHANNEL_MASK_ALL), TAG, "channels");
    ESP_RETURN_ON_ERROR(ezb_bdb_set_secondary_channel_set(CHANNEL_MASK_ALL), TAG, "channels");
    ESP_RETURN_ON_ERROR(ezb_app_signal_add_handler(app_signal_handler), TAG, "signals");
    ezb_nwk_set_rx_on_when_idle(false);
    return ESP_OK;
}

static void zigbee_task(void *arg)
{
    (void)arg;
    esp_zigbee_config_t config = {
        .device_config =
            {
                .device_type         = EZB_NWK_DEVICE_TYPE_END_DEVICE,
                .install_code_policy = false,
                .zed_config =
                    {
                        .ed_timeout = EZB_NWK_ED_TIMEOUT_64MIN,
                        .keep_alive = CONFIG_HAYSTACK_POLL_INTERVAL_MS,
                    },
            },
        .platform_config =
            {
                .storage_partition_name = "nvs",
                .radio_config           = {.radio_mode = ESP_ZIGBEE_RADIO_MODE_NATIVE},
            },
    };

    ESP_ERROR_CHECK(esp_zigbee_init(&config));
    ESP_ERROR_CHECK(setup_commissioning());
    ESP_ERROR_CHECK(create_device());
    ESP_ERROR_CHECK(esp_zigbee_start(false));
    esp_zigbee_launch_mainloop();

    esp_zigbee_deinit();
    vTaskDelete(NULL);
}

/* ---------------------------------------------------------------------------
 * Public API
 * ------------------------------------------------------------------------- */

esp_err_t zb_device_start(void)
{
    s_events = xEventGroupCreate();
    ESP_RETURN_ON_FALSE(s_events, ESP_ERR_NO_MEM, TAG, "event group");

    const esp_timer_create_args_t comm_args = {.callback = commissioning_timer_cb, .name = "zb_comm"};
    ESP_RETURN_ON_ERROR(esp_timer_create(&comm_args, &s_commissioning_timer), TAG, "timer");
    const esp_timer_create_args_t poll_args = {.callback = fast_poll_timer_cb, .name = "zb_fastpoll"};
    ESP_RETURN_ON_ERROR(esp_timer_create(&poll_args, &s_fast_poll_timer), TAG, "timer");
    const esp_timer_create_args_t restart_args = {.callback = restart_timer_cb, .name = "zb_restart"};
    ESP_RETURN_ON_ERROR(esp_timer_create(&restart_args, &s_restart_timer), TAG, "timer");

    BaseType_t ok = xTaskCreate(zigbee_task, "zigbee", 6144, NULL, 5, NULL);
    return ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

bool zb_device_is_joined(void)
{
    return s_events && (xEventGroupGetBits(s_events) & JOINED_BIT);
}

bool zb_device_wait_joined(uint32_t timeout_ms)
{
    EventBits_t bits = xEventGroupWaitBits(s_events, JOINED_BIT, pdFALSE, pdTRUE,
                                           timeout_ms == UINT32_MAX ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms));
    return bits & JOINED_BIT;
}

void zb_device_request_join(void)
{
    if (zb_device_is_joined()) {
        return;
    }
    ESP_LOGI(TAG, "Join requested");
    status_led_blink(LED_BLUE, 100, 2);
    s_join_attempts = 0;
    esp_zigbee_lock_acquire(portMAX_DELAY);
    s_join_attempts++;
    ezb_bdb_start_top_level_commissioning(EZB_BDB_MODE_NETWORK_STEERING);
    esp_zigbee_lock_release();
}

void zb_device_factory_reset(void)
{
    ESP_LOGW(TAG, "Factory reset");
    status_led_set(LED_RED);
    if (zb_device_is_joined()) {
        /* Sends Leave so ZHA drops the device; the LEAVE signal then restarts us. */
        esp_zigbee_lock_acquire(portMAX_DELAY);
        ezb_bdb_reset_via_local_action();
        esp_zigbee_lock_release();
        return;
    }
    /* Not on a network: wipe Zigbee state directly (NVS holds nothing else). */
    nvs_flash_erase();
    esp_restart();
}

/*
 * Send a report straight to the coordinator. Once ZHA has configured reporting
 * for an attribute, the stack reports it by itself using ZHA's thresholds, so a
 * report from here would be a duplicate; then only `force` (button press, just
 * joined, temperature moved by CONFIG_HAYSTACK_TEMP_REPORT_DELTA) sends one anyway.
 * Returns true if a report was handed to the stack.
 */
static bool report_attr(uint16_t cluster_id, uint16_t attr_id, bool force)
{
    if (!force && ezb_zcl_reporting_info_find(HAYSTACK_ENDPOINT, cluster_id, EZB_ZCL_CLUSTER_SERVER, attr_id,
                                              EZB_ZCL_STD_MANUF_CODE) != EZB_ZCL_INVALID_REPORTING_INFO) {
        return false;
    }
    const ezb_zcl_report_attr_cmd_t cmd = {
        .cmd_ctrl =
            {
                .dst_addr     = EZB_ADDRESS_SHORT(HAYSTACK_COORDINATOR_ADDR),
                .dst_ep       = HAYSTACK_COORDINATOR_EP,
                .src_ep       = HAYSTACK_ENDPOINT,
                .cluster_id   = cluster_id,
                .fc.direction = EZB_ZCL_CMD_DIRECTION_TO_CLI,
            },
        .payload = {.attr_id = attr_id},
    };
    ezb_err_t err = ezb_zcl_report_attr_cmd_req(&cmd);
    if (err != EZB_ERR_NONE) {
        ESP_LOGW(TAG, "Report 0x%04x/0x%04x failed: 0x%04x", cluster_id, attr_id, err);
        return false;
    }
    return true;
}

/* True once the temperature has moved far enough from the last one sent from here. */
static bool temp_change_due(int16_t temp)
{
    return CONFIG_HAYSTACK_TEMP_REPORT_DELTA > 0 &&
           (!s_temp_sent_valid || abs(temp - s_temp_sent) >= CONFIG_HAYSTACK_TEMP_REPORT_DELTA);
}

static void set_attr(uint16_t cluster_id, uint16_t attr_id, void *value)
{
    ezb_zcl_status_t st = ezb_zcl_set_attr_value(HAYSTACK_ENDPOINT, cluster_id, EZB_ZCL_CLUSTER_SERVER, attr_id,
                                                 EZB_ZCL_STD_MANUF_CODE, value, false);
    if (st != EZB_ZCL_STATUS_SUCCESS) {
        ESP_LOGW(TAG, "Set 0x%04x/0x%04x failed: 0x%02x", cluster_id, attr_id, st);
    }
}

void zb_device_publish(const app_measurement_t *m, bool force)
{
    if (!zb_device_is_joined()) {
        return;
    }

    esp_zigbee_lock_acquire(portMAX_DELAY);

    if (m->climate_valid) {
        int16_t  temp = (int16_t)lroundf(m->temperature_c * 100.0f);
        uint16_t rh   = (uint16_t)lroundf(m->humidity_pct * 100.0f);
        set_attr(EZB_ZCL_CLUSTER_ID_TEMPERATURE_MEASUREMENT, EZB_ZCL_ATTR_TEMPERATURE_MEASUREMENT_MEASURED_VALUE_ID, &temp);
        set_attr(EZB_ZCL_CLUSTER_ID_REL_HUMIDITY_MEASUREMENT, EZB_ZCL_ATTR_REL_HUMIDITY_MEASUREMENT_MEASURED_VALUE_ID, &rh);
        if (report_attr(EZB_ZCL_CLUSTER_ID_TEMPERATURE_MEASUREMENT, EZB_ZCL_ATTR_TEMPERATURE_MEASUREMENT_MEASURED_VALUE_ID,
                        force || temp_change_due(temp))) {
            s_temp_sent       = temp;
            s_temp_sent_valid = true;
        }
        report_attr(EZB_ZCL_CLUSTER_ID_REL_HUMIDITY_MEASUREMENT, EZB_ZCL_ATTR_REL_HUMIDITY_MEASUREMENT_MEASURED_VALUE_ID, force);
    }

    if (m->battery_valid) {
        uint8_t voltage = (uint8_t)((m->cell_mv + 50) / 100);
        float   half    = m->soc_pct * 2.0f;
        uint8_t pct     = (uint8_t)(half < 0.0f ? 0 : (half > 200.0f ? 200 : lroundf(half)));
        set_attr(EZB_ZCL_CLUSTER_ID_POWER_CONFIG, EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_VOLTAGE_ID, &voltage);
        set_attr(EZB_ZCL_CLUSTER_ID_POWER_CONFIG, EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_PERCENTAGE_REMAINING_ID, &pct);
        report_attr(EZB_ZCL_CLUSTER_ID_POWER_CONFIG, EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_VOLTAGE_ID, force);
        report_attr(EZB_ZCL_CLUSTER_ID_POWER_CONFIG, EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_PERCENTAGE_REMAINING_ID, force);
    }

    esp_zigbee_lock_release();
}
