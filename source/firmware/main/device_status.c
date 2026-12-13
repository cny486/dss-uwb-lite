#include "device_status.h"
#include "system_state.h"
#include "uwb_dw1000.h"
#include "rmt.h"
#include "sleep.h"
#include "nvs.h"
#include "adcvol.h"
#include "sdcard.h"
#include "ads1220.h"
#include "tpl0401a.h"
#include "seismic_data_util.h"
#include "tcp_protocol.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <string.h>

extern ads_1220_gain gain;
extern ads_1220_dr dr;
extern TCP_data_queue *tcp_outgoing_queue;

static char s_version[32];
static bool s_version_attempted;
static esp_err_t s_version_result = ESP_ERR_INVALID_STATE;
static QueueHandle_t s_requests;
static SemaphoreHandle_t s_collect_lock;
static SemaphoreHandle_t s_completion;
static portMUX_TYPE s_result_lock = portMUX_INITIALIZER_UNLOCKED;
static device_status_v3_t s_result;
static uint64_t s_next_id;
static uint64_t s_active_id;
static uint64_t s_done_id;
static bool s_has_base;

typedef struct {
    uint64_t id;
    TickType_t started;
    TickType_t budget;
} status_request_t;

static TickType_t remaining_ticks(const status_request_t *job)
{
    TickType_t elapsed = xTaskGetTickCount() - job->started;
    return elapsed >= job->budget ? 0 : job->budget - elapsed;
}

esp_err_t device_info_init(void)
{
    if (s_version_attempted) return s_version_result;
    s_version_attempted = true;
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running == NULL) return s_version_result;
    esp_app_desc_t info;
    s_version_result = esp_ota_get_partition_description(running, &info);
    if (s_version_result != ESP_OK) return s_version_result;
    size_t length = strnlen(info.version, sizeof(info.version));
    if (length == 0 || length >= sizeof(s_version)) {
        return s_version_result = ESP_ERR_INVALID_SIZE;
    }
    for (size_t i = 0; i < length; ++i) {
        if ((uint8_t)info.version[i] < 0x20 || (uint8_t)info.version[i] > 0x7e) {
            return s_version_result = ESP_ERR_INVALID_ARG;
        }
    }
    memcpy(s_version, info.version, length);
    return ESP_OK;
}

esp_err_t device_info_get_firmware_version(char out[32])
{
    if (out == NULL) return ESP_ERR_INVALID_ARG;
    memset(out, 0, 32);
    if (s_version_result != ESP_OK) return s_version_result;
    memcpy(out, s_version, 32);
    return ESP_OK;
}

/* Publish only this live request's completed groups. The worker never holds
 * a pointer to caller memory, even after a blocking hardware call times out. */
static void publish(const status_request_t *job, const device_status_v3_t *value)
{
    portENTER_CRITICAL(&s_result_lock);
    if (s_active_id == job->id && remaining_ticks(job) > 0) {
        s_result = *value;
        s_has_base = true;
    }
    portEXIT_CRITICAL(&s_result_lock);
}

static void collect_worker(void *arg)
{
    (void)arg;
    status_request_t job;
    for (;;) {
        if (xQueueReceive(s_requests, &job, portMAX_DELAY) != pdTRUE) continue;
        if (remaining_ticks(&job) == 0) continue;
        device_status_v3_t value = {0};
        system_state_snapshot_t state;
        system_state_get_snapshot(&state);
        value.state_word = system_state_encode(&state);
        value.gps_state = (uint8_t)state.gps;
        value.gps_reason = (uint8_t)state.gps_reason;
        value.gps_flags = state.gps_flags;
        value.valid_mask |= DEVICE_STATUS_VALID_GPS;
        value.time_source_mask = system_state_get_time_source_mask();
        value.rmt_state = (uint8_t)rmt_get_state();
        value.valid_mask |= DEVICE_STATUS_VALID_TIME_SOURCES | DEVICE_STATUS_VALID_RMT;
        value.uwb_time_broadcast_active = uwb_time_broadcast_is_active();
        value.uwb_time_broadcast_enabled = uwb_time_broadcast_is_enabled();
        /* A concurrent close may occur between the two reads. */
        value.uwb_time_broadcast_active &= value.uwb_time_broadcast_enabled;
        value.valid_mask |= DEVICE_STATUS_VALID_UWB_BROADCAST;
        value.ir_wakeup_enabled = nvs_ir_wakeup_enabled();
        value.valid_mask |= DEVICE_STATUS_VALID_IR_WAKEUP;
        publish(&job, &value);

        if (remaining_ticks(&job) == 0) goto done;
        if (nvs_get_uuid(value.uuid) == ESP_OK) value.valid_mask |= DEVICE_STATUS_VALID_UUID;
        if (device_info_get_firmware_version(value.firmware_version) == ESP_OK)
            value.valid_mask |= DEVICE_STATUS_VALID_VERSION;
        if (system_state_get_last_sync(&value.sync) == ESP_OK)
            value.valid_mask |= DEVICE_STATUS_VALID_SYNC;
        publish(&job, &value);

        if (remaining_ticks(&job) == 0) goto done;
        if (dss_sleep_state_get_snapshot(&value.sleep, remaining_ticks(&job)) == ESP_OK)
            value.valid_mask |= DEVICE_STATUS_VALID_SLEEP;
        if (nvs_get_saved_sleep_config(&value.saved_sleep) == ESP_OK)
            value.valid_mask |= DEVICE_STATUS_VALID_NVS_SLEEP;
        publish(&job, &value);

        if (remaining_ticks(&job) == 0) goto done;
        nvs_param_t persistent;
        unsigned pga = (unsigned)gain;
        if (system_state_get_persistent(&persistent) == ESP_OK &&
            pga <= 7 && persistent.tpl_v1 >= 16 && persistent.tpl_v1 <= 127 &&
            state.tpl0401_offset_wiper <= 127) {
            value.ads1220_pga_gain = (uint8_t)pga;
            value.tpl0401_gain_wiper = persistent.tpl_v1;
            value.tpl1401_gain_position = tpl1401_gain_position_current;
            value.tpl0401_offset_wiper = state.tpl0401_offset_wiper;
            value.tpl1401_offset_position = state.tpl1401_offset_position;
            value.valid_mask |= DEVICE_STATUS_VALID_GAIN;
        }
        /* Current ADS1220 turbo register selection, not the saved NVS mode. */
        static const uint32_t sample_rates_hz[] = {40, 90, 180, 350, 660, 1200, 2000};
        unsigned rate_index = (unsigned)dr;
        if (rate_index < sizeof(sample_rates_hz) / sizeof(sample_rates_hz[0])) {
            value.sample_rate_hz = sample_rates_hz[rate_index];
            value.valid_mask |= DEVICE_STATUS_VALID_SAMPLE_RATE;
        }
        publish(&job, &value);

        if (remaining_ticks(&job) == 0) goto done;
        uint32_t battery_mv = 0;
        if (adcvol_read_battery_input_mv(&battery_mv, remaining_ticks(&job)) == ESP_OK) {
            value.battery_mv = battery_mv;
            value.valid_mask |= DEVICE_STATUS_VALID_BATTERY;
        }
        publish(&job, &value);

        if (remaining_ticks(&job) == 0) goto done;
        uint64_t total = 0, used = 0;
        if (state.storage != STORE_UNAVAILABLE &&
            sdcard_get_capacity(&total, &used, remaining_ticks(&job)) == ESP_OK) {
            value.sd_total_bytes = total;
            value.sd_used_bytes = used;
            value.valid_mask |= DEVICE_STATUS_VALID_SD;
        }
        publish(&job, &value);
done:
        portENTER_CRITICAL(&s_result_lock);
        if (s_active_id == job.id) s_done_id = job.id;
        portEXIT_CRITICAL(&s_result_lock);
        xSemaphoreGive(s_completion);
    }
}

esp_err_t device_status_init(void)
{
    if (s_requests != NULL) return ESP_OK;
    /* Version failure only invalidates that group; other status still works. */
    (void)device_info_init();
    s_requests = xQueueCreate(1, sizeof(status_request_t));
    s_collect_lock = xSemaphoreCreateMutex();
    s_completion = xSemaphoreCreateBinary();
    if (s_requests == NULL || s_collect_lock == NULL || s_completion == NULL ||
        xTaskCreate(collect_worker, "status_collect", 4096, NULL, 3, NULL) != pdPASS) {
        if (s_requests != NULL) vQueueDelete(s_requests);
        if (s_collect_lock != NULL) vSemaphoreDelete(s_collect_lock);
        if (s_completion != NULL) vSemaphoreDelete(s_completion);
        s_requests = NULL;
        s_collect_lock = NULL;
        s_completion = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t device_status_collect(device_status_v3_t *out, TickType_t timeout)
{
    if (out == NULL) return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    if (s_requests == NULL) return ESP_ERR_INVALID_STATE;
    status_request_t job = {.started = xTaskGetTickCount(),
        .budget = timeout < pdMS_TO_TICKS(1000) ? timeout : pdMS_TO_TICKS(1000)};
    if (job.budget == 0 || xSemaphoreTake(s_collect_lock, job.budget) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    if (remaining_ticks(&job) == 0) {
        xSemaphoreGive(s_collect_lock);
        return ESP_ERR_TIMEOUT;
    }
    while (xSemaphoreTake(s_completion, 0) == pdTRUE) {}
    portENTER_CRITICAL(&s_result_lock);
    job.id = ++s_next_id;
    s_active_id = job.id;
    s_done_id = 0;
    s_has_base = false;
    memset(&s_result, 0, sizeof(s_result));
    portEXIT_CRITICAL(&s_result_lock);
    bool queued = xQueueSend(s_requests, &job, 0) == pdTRUE;
    while (queued && remaining_ticks(&job) > 0) {
        portENTER_CRITICAL(&s_result_lock);
        bool done = s_done_id == job.id;
        portEXIT_CRITICAL(&s_result_lock);
        if (done) break;
        (void)xSemaphoreTake(s_completion, remaining_ticks(&job));
    }
    portENTER_CRITICAL(&s_result_lock);
    bool ready = s_has_base;
    *out = s_result;
    s_active_id = 0;
    portEXIT_CRITICAL(&s_result_lock);
    xSemaphoreGive(s_collect_lock);
    return queued && ready ? ESP_OK : ESP_ERR_TIMEOUT;
}

static void put_be(uint8_t *buffer, size_t *offset, uint64_t value, unsigned width)
{
    for (unsigned i = width; i > 0; --i)
        buffer[(*offset)++] = (uint8_t)(value >> ((i - 1) * 8));
}

static size_t device_status_serialize_v3(const device_status_v3_t *s,
                                        uint32_t request_id, uint8_t *buffer, size_t capacity)
{
    if (s == NULL || buffer == NULL || capacity < DEVICE_STATUS_V3_FRAME_SIZE) return 0;
    size_t o = 0;
    memcpy(buffer, "STS3", 4); o += 4;
    buffer[o++] = 3; buffer[o++] = 0;
    put_be(buffer, &o, DEVICE_STATUS_V3_FRAME_SIZE, 2);
    put_be(buffer, &o, request_id, 4);
    put_be(buffer, &o, s->valid_mask, 4);
    memcpy(buffer + o, s->uuid, 32); o += 32;
    memcpy(buffer + o, s->firmware_version, 32); o += 32;
    put_be(buffer, &o, s->state_word, 4);
    buffer[o++] = s->ads1220_pga_gain;
    buffer[o++] = s->tpl0401_gain_wiper;
    buffer[o++] = s->tpl1401_gain_position;
    buffer[o++] = s->tpl0401_offset_wiper;
    buffer[o++] = s->tpl1401_offset_position;
    buffer[o++] = s->sync.source;
    buffer[o++] = s->sleep.phase;
    buffer[o++] = s->sleep.timer_active ? 1 : 0;
    put_be(buffer, &o, s->battery_mv, 4);
    put_be(buffer, &o, (uint64_t)s->sync.unix_time_us, 8);
    put_be(buffer, &o, (uint64_t)s->sleep.snapshot_mono_us, 8);
    put_be(buffer, &o, s->sleep.sleep_after_s, 4);
    put_be(buffer, &o, s->sleep.wakeup_after_s, 4);
    put_be(buffer, &o, s->sleep.remaining_s, 4);
    put_be(buffer, &o, (uint64_t)s->sleep.trigger_at_us, 8);
    put_be(buffer, &o, (uint64_t)s->sleep.created_at_us, 8);
    put_be(buffer, &o, s->saved_sleep.sleep_after_s, 4);
    put_be(buffer, &o, s->saved_sleep.wakeup_after_s, 4);
    put_be(buffer, &o, s->sd_total_bytes, 8);
    put_be(buffer, &o, s->sd_used_bytes, 8);
    put_be(buffer, &o, s->sample_rate_hz, 4);
    /* STS3 GPS extension: bytes 168..171; older 168/172-byte frames remain readable. */
    buffer[o++] = s->gps_state;
    buffer[o++] = s->gps_reason;
    buffer[o++] = s->gps_flags;
    buffer[o++] = 0;
    /* STS3 time-source/RMT extension: bytes 172..175. */
    buffer[o++] = s->time_source_mask;
    buffer[o++] = s->rmt_state;
    buffer[o++] = 0;
    buffer[o++] = 0;
    /* STS3 broadcast extension: bytes 176..179, validity bit 12. */
    buffer[o++] = s->uwb_time_broadcast_enabled ? 1 : 0;
    buffer[o++] = s->uwb_time_broadcast_active ? 1 : 0;
    buffer[o++] = 0;
    buffer[o++] = 0;
    /* STS3 IR wakeup extension: bytes 180..183, validity bit 13.
     * Reports the saved permission, not the temporary false-wake backoff. */
    buffer[o++] = s->ir_wakeup_enabled ? 1 : 0;
    buffer[o++] = 0;
    buffer[o++] = 0;
    buffer[o++] = 0;
    if (o != 184) return 0;
    uint32_t crc = seismic_crc32(buffer, o);
    put_be(buffer, &o, crc, 4);
    return o;
}

esp_err_t send_state_v3_to_tcp(uint32_t request_id)
{
    if (request_id == 0) return ESP_ERR_INVALID_ARG;
    uint32_t connection_epoch = tcp_protocol_connection_epoch();
    if (!tcp_module_is_connected()) return ESP_ERR_INVALID_STATE;
    device_status_v3_t status;
    esp_err_t result = device_status_collect(&status, pdMS_TO_TICKS(1000));
    if (result != ESP_OK) return result;
    if (!tcp_module_is_connected() ||
        connection_epoch != tcp_protocol_connection_epoch()) return ESP_ERR_INVALID_STATE;
    uint8_t buffer[DEVICE_STATUS_V3_FRAME_SIZE];
    size_t length = device_status_serialize_v3(&status, request_id, buffer, sizeof(buffer));
    if (length != sizeof(buffer)) return ESP_ERR_INVALID_SIZE;
    return add_to_tcp_queue(&tcp_outgoing_queue, buffer, (int)length) != 0
        ? ESP_OK : ESP_ERR_TIMEOUT;
}
