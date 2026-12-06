/*
 * Zigbee OTA Upgrade client.
 *
 * The device asks ZHA (the OTA server on the coordinator) for a newer image once
 * after joining and then every CONFIG_HAYSTACK_OTA_QUERY_INTERVAL_MIN minutes.
 * Images are written to the inactive app slot; the new image must rejoin the
 * network before it marks itself valid (see zb_device.c), otherwise the
 * bootloader rolls back on the next reset.
 *
 * Block handling follows esp-zigbee-sdk examples/ota_upgrade/ota_client.
 */
#include <inttypes.h>

#include "esp_check.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"

#include "esp_zigbee.h"

#include "app.h"
#include "ota_file_parser.h"
#include "status_led.h"

static const char *TAG = "ota";

#define FIRST_QUERY_DELAY_S 60 /* after joining; leaves room for the ZHA interview */

/*
 * zigpy (ZHA) answers with at most 50 bytes per block for most manufacturers, to
 * stay clear of APS fragmentation, so asking for more only gets truncated replies.
 * A ~560 KB image is ~11,500 blocks: an update takes one to two hours at the fast
 * poll interval, and the device must keep polling fast all the way (zigpy gives
 * up after 30 s without a block request).
 */
#define OTA_BLOCK_SIZE 50

static const esp_partition_t    *s_partition;
static esp_zb_ota_file_parser_t *s_parser;
static esp_ota_handle_t          s_handle;
static esp_timer_handle_t        s_first_query_timer;
static esp_timer_handle_t        s_periodic_query_timer;

static void ota_cleanup(void)
{
    if (s_handle) {
        esp_ota_abort(s_handle);
    }
    if (s_parser) {
        esp_zb_free_ota_file_parser(s_parser);
        s_parser = NULL;
    }
    s_handle    = 0;
    s_partition = NULL;
}

static void query_next_image(void *arg)
{
    (void)arg;
    if (!zb_device_is_joined()) {
        return;
    }
    const ezb_zcl_ota_upgrade_query_next_image_req_cmd_t req = {
        .cmd_ctrl =
            {
                .dst_addr = EZB_ADDRESS_SHORT(HAYSTACK_COORDINATOR_ADDR),
                .dst_ep   = HAYSTACK_COORDINATOR_EP,
                .src_ep   = HAYSTACK_ENDPOINT,
            },
        .payload =
            {
                .fc           = 0,
                .manuf_code   = CONFIG_HAYSTACK_ZB_MANUF_CODE,
                .image_type   = CONFIG_HAYSTACK_OTA_IMAGE_TYPE,
                .file_version = HAYSTACK_OTA_FILE_VERSION,
            },
    };
    esp_zigbee_lock_acquire(portMAX_DELAY);
    ezb_err_t err = ezb_zcl_ota_upgrade_query_next_image_cmd_req(&req);
    esp_zigbee_lock_release();
    if (err != EZB_ERR_NONE) {
        ESP_LOGW(TAG, "Query Next Image failed: 0x%04x", err);
    }
}

static esp_err_t on_progress(ezb_zcl_ota_upgrade_client_progress_message_t *msg)
{
    esp_err_t ret = ESP_OK;

    switch (msg->in.progress) {
    case EZB_ZCL_OTA_UPGRADE_PROGRESS_START:
        ESP_LOGI(TAG, "Start: file version 0x%08" PRIx32 ", %" PRIu32 " bytes", msg->in.start.file_version,
                 msg->in.start.image_size);
        ota_cleanup(); /* a download that died without an ABORT leaves its parser and handle behind */
        zb_device_set_ota_fast_poll_locked(true);
        s_partition = esp_ota_get_next_update_partition(NULL);
        ESP_RETURN_ON_FALSE(s_partition, ESP_ERR_NOT_FOUND, TAG, "no OTA partition");
        s_parser = esp_zb_create_ota_file_parser(msg->in.start.image_size);
        ESP_RETURN_ON_FALSE(s_parser, ESP_ERR_NO_MEM, TAG, "parser");
        ESP_RETURN_ON_ERROR(esp_ota_begin(s_partition, OTA_WITH_SEQUENTIAL_WRITES, &s_handle), TAG, "esp_ota_begin");
        status_led_blink(LED_CYAN, 100, 1);
        break;

    case EZB_ZCL_OTA_UPGRADE_PROGRESS_RECEIVING:
        esp_zb_ota_file_parser_setup(s_parser, msg->in.receiving.block_size, msg->in.receiving.block);
        do {
            ret = esp_zb_ota_file_parser_process(s_parser);
            if (esp_zb_ota_file_parser_is_element_value(s_parser) && s_parser->element.type == UPGRADE_IMAGE) {
                ESP_RETURN_ON_FALSE(s_parser->element.total <= s_partition->size, ESP_ERR_INVALID_SIZE, TAG,
                                    "image larger than partition");
                ESP_RETURN_ON_ERROR(esp_ota_write(s_handle, s_parser->element.val, s_parser->element.length), TAG,
                                    "esp_ota_write");
            }
        } while (ret == ESP_ERR_NOT_FINISHED);
        ret = ESP_OK;
        ESP_LOGD(TAG, "%" PRIu32 " / %" PRIu32, msg->in.receiving.file_offset + msg->in.receiving.block_size,
                 s_parser->total_image_size);
        break;

    case EZB_ZCL_OTA_UPGRADE_PROGRESS_CHECK:
        ret = esp_zb_ota_file_parser_check(s_parser);
        ESP_LOGI(TAG, "Check: %s", esp_err_to_name(ret));
        break;

    case EZB_ZCL_OTA_UPGRADE_PROGRESS_APPLY: {
        esp_err_t end = esp_ota_end(s_handle);
        s_handle      = 0; /* esp_ota_end frees the handle even when it fails */
        ESP_RETURN_ON_ERROR(end, TAG, "esp_ota_end");
        ESP_RETURN_ON_ERROR(esp_ota_set_boot_partition(s_partition), TAG, "set boot partition");
        ESP_LOGI(TAG, "Apply: boot partition set to %s", s_partition->label);
    } break;

    case EZB_ZCL_OTA_UPGRADE_PROGRESS_FINISH:
        ESP_LOGI(TAG, "Finish: restarting");
        ota_cleanup();
        esp_restart();
        break;

    case EZB_ZCL_OTA_UPGRADE_PROGRESS_ABORT:
        ESP_LOGW(TAG, "Abort");
        ota_cleanup();
        zb_device_set_ota_fast_poll_locked(false);
        status_led_blink(LED_RED, 100, 2);
        break;

    default:
        break;
    }
    return ret;
}

bool ota_handle_core_action(ezb_zcl_core_action_callback_id_t callback_id, void *message)
{
    switch (callback_id) {
    case EZB_ZCL_CORE_OTA_UPGRADE_CLIENT_PROGRESS_CB_ID: {
        ezb_zcl_ota_upgrade_client_progress_message_t *msg = message;
        esp_err_t err = on_progress(msg);
        msg->out.result = err == ESP_OK ? EZB_ZCL_STATUS_SUCCESS : EZB_ZCL_STATUS_ABORT;
        if (err != ESP_OK && msg->in.progress != EZB_ZCL_OTA_UPGRADE_PROGRESS_ABORT) {
            ESP_LOGE(TAG, "Aborting upgrade: %s", esp_err_to_name(err));
        }
        return true;
    }
    case EZB_ZCL_CORE_OTA_UPGRADE_QUERY_NEXT_IMAGE_RSP_CB_ID: {
        ezb_zcl_ota_upgrade_query_next_image_rsp_message_t *msg = message;
        if (msg->in.image.status == EZB_ZCL_OTA_UPGRADE_STATUS_CODE_SUCCESS) {
            ESP_LOGI(TAG, "Image available: version 0x%08" PRIx32 ", %" PRIu32 " bytes", msg->in.image.file_version,
                     msg->in.image.size);
        } else {
            ESP_LOGI(TAG, "No new image (status 0x%02x)", msg->in.image.status);
        }
        msg->out.result = EZB_ZCL_STATUS_SUCCESS;
        return true;
    }
    default:
        return false;
    }
}

esp_err_t ota_add_client_cluster(ezb_af_ep_desc_t ep_desc)
{
    const ezb_zcl_ota_upgrade_cluster_client_config_t cfg = {
        .upgrade_server_id    = EZB_ZCL_OTA_UPGRADE_UPGRADE_SERVER_ID_DEFAULT_VALUE,
        .file_offset          = 0,
        .image_upgrade_status = EZB_ZCL_OTA_UPGRADE_IMAGE_UPGRADE_STATUS_DEFAULT_VALUE,
        .manufacturer_id      = CONFIG_HAYSTACK_ZB_MANUF_CODE,
        .image_type_id        = CONFIG_HAYSTACK_OTA_IMAGE_TYPE,
    };
    ezb_zcl_cluster_desc_t ota = ezb_zcl_ota_upgrade_create_cluster_desc(&cfg, EZB_ZCL_CLUSTER_CLIENT);
    const uint32_t current_version = HAYSTACK_OTA_FILE_VERSION;
    ESP_RETURN_ON_ERROR(ezb_zcl_ota_upgrade_cluster_desc_add_attr(ota, EZB_ZCL_ATTR_OTA_UPGRADE_CURRENT_FILE_VERSION_ID,
                                                                  &current_version), TAG, "version attr");
    ESP_RETURN_ON_ERROR(ezb_af_endpoint_add_cluster_desc(ep_desc, ota), TAG, "add");

    const esp_timer_create_args_t first = {.callback = query_next_image, .name = "ota_first"};
    ESP_RETURN_ON_ERROR(esp_timer_create(&first, &s_first_query_timer), TAG, "timer");
    const esp_timer_create_args_t periodic = {.callback = query_next_image, .name = "ota_periodic"};
    ESP_RETURN_ON_ERROR(esp_timer_create(&periodic, &s_periodic_query_timer), TAG, "timer");
    return ESP_OK;
}

void ota_on_joined(void)
{
    /* Runs in the Zigbee task, so no lock is taken here. */
    ezb_zcl_ota_upgrade_set_download_block_size(HAYSTACK_ENDPOINT, OTA_BLOCK_SIZE);

    esp_timer_stop(s_first_query_timer);
    esp_timer_start_once(s_first_query_timer, (uint64_t)FIRST_QUERY_DELAY_S * 1000000);
    if (!esp_timer_is_active(s_periodic_query_timer)) {
        esp_timer_start_periodic(s_periodic_query_timer, (uint64_t)CONFIG_HAYSTACK_OTA_QUERY_INTERVAL_MIN * 60 * 1000000);
    }
}
