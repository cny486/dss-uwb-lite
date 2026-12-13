#include "system_state.h"
#ifdef CONFIG_DSS_STATE_MACHINE_DEBUG_LOG
#include "esp_log.h"
#endif
#include "esp_timer.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "ads1220.h"
#include "control.h"
#include "uwb_dw1000.h"
#include "net_utils_ls.h"
#ifdef CONFIG_DSS_STATE_MACHINE_DEBUG_LOG
#include "tcp_transport.h"
#endif
#include "sleep.h"
#include "sync_test.h"
#include "gps.h"

/* Private control entry points retained while individual modules are migrated. */
extern void uwb_control(uint64_t para);
extern void OTA_control(uint64_t para);

#define STATE_QUEUE_LENGTH 24
#define STATE_FAULT_ADC (1u << 0)
#define STATE_FAULT_SD  (1u << 1)
#define STATE_FAULT_UWB (1u << 2)
#define STATE_FAULT_OTA (1u << 3)
#ifdef CONFIG_DSS_STATE_MACHINE_DEBUG_LOG
static const char *TAG = "SYSTEM_STATE";
#endif
static QueueHandle_t s_event_queue;
static SemaphoreHandle_t s_snapshot_lock;
static system_state_snapshot_t s_state;
static esp_dss_config_t s_config;
static nvs_param_t s_persistent;
static device_last_sync_t s_last_sync;
static portMUX_TYPE s_last_sync_lock = portMUX_INITIALIZER_UNLOCKED;
static uint8_t s_time_source_mask = TIME_SOURCE_MASK_ALL;
extern int64_t time_offset;

uint8_t system_state_get_time_source_mask(void)
{
    portENTER_CRITICAL(&s_last_sync_lock);
    uint8_t mask = s_time_source_mask;
    portEXIT_CRITICAL(&s_last_sync_lock);
    return mask;
}

bool system_state_set_time_source_mask(uint64_t mask)
{
    if (mask > TIME_SOURCE_MASK_ALL) return false;
    portENTER_CRITICAL(&s_last_sync_lock);
    s_time_source_mask = (uint8_t)mask;
    portEXIT_CRITICAL(&s_last_sync_lock);
    return true;
}

uint8_t system_state_get_time_source_mask_from_isr(void)
{
    portENTER_CRITICAL_ISR(&s_last_sync_lock);
    uint8_t mask = s_time_source_mask;
    portEXIT_CRITICAL_ISR(&s_last_sync_lock);
    return mask;
}

bool system_state_apply_time(time_source_t source, int64_t offset_us, int64_t unix_time_us)
{
    uint8_t bit;
    switch (source) {
    case TIME_SOURCE_NTP: bit = TIME_SOURCE_MASK_NTP; break;
    case TIME_SOURCE_RMT: bit = TIME_SOURCE_MASK_RMT; break;
    case TIME_SOURCE_UWB: bit = TIME_SOURCE_MASK_UWB; break;
    case TIME_SOURCE_GPS: bit = TIME_SOURCE_MASK_GPS; break;
    default: return false;
    }
    portENTER_CRITICAL(&s_last_sync_lock);
    bool accepted = (s_time_source_mask & bit) != 0;
    if (accepted) {
        time_offset = offset_us;
        if (unix_time_us > 0)
            s_last_sync = (device_last_sync_t){.source = (uint8_t)source, .unix_time_us = unix_time_us};
    }
    portEXIT_CRITICAL(&s_last_sync_lock);
    return accepted;
}

void system_state_set_last_sync(uint8_t source, int64_t unix_time_us)
{
    if (source < 1 || source > 4 || unix_time_us <= 0) return;
    portENTER_CRITICAL(&s_last_sync_lock);
    s_last_sync = (device_last_sync_t){.source = source, .unix_time_us = unix_time_us};
    portEXIT_CRITICAL(&s_last_sync_lock);
}

esp_err_t system_state_get_last_sync(device_last_sync_t *out)
{
    if (out == NULL) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&s_last_sync_lock);
    *out = s_last_sync;
    portEXIT_CRITICAL(&s_last_sync_lock);
    return ESP_OK;
}
static uint32_t s_next_operation_id = 1;
/* PPS GPIO ISR cannot take the state snapshot mutex. */
static volatile bool s_gps_initialized;
/* All health fields except the ISR pulse observation use s_snapshot_lock. */
/* Allow both 8-second baud probes plus startup margin before declaring no response. */
#define GPS_FIRST_RESPONSE_MS 20000
#define GPS_SIGNAL_TIMEOUT_MS 3000
static portMUX_TYPE s_gps_pulse_lock = portMUX_INITIALIZER_UNLOCKED;
static TickType_t s_gps_pps_tick;
static bool s_gps_pps_seen;
static TickType_t s_gps_started_tick, s_gps_nmea_tick, s_gps_pair_tick;
static bool s_gps_nmea_seen, s_gps_pair_seen, s_gps_fix_valid, s_gps_init_failed;
/* OTA is exclusive: retain the command while acquisition/UWB are being
 * quiesced, then start it only after both have reached a safe state. */
static bool s_ota_start_pending;
static uint64_t s_pending_ota_command;
static uint32_t s_heartbeat_inhibit_mask;
static uint32_t s_sd_file_transfer_count;
static storage_state_t s_storage_before_file_transfer;
/* uwb_dw1000_init() reports an intermediate IDLE before the requested ranging
 * mode is applied. Keep heartbeat suppressed across that transition. */
static bool s_uwb_ranging_requested;

#define HEARTBEAT_INHIBIT_UWB_RANGING (1u << 0)
#define HEARTBEAT_INHIBIT_SD_TRANSFER (1u << 1)
#define HEARTBEAT_INHIBIT_OTA         (1u << 2)

static void commit_locked(void) { s_state.generation++; s_state.changed_at_us = esp_timer_get_time(); }

static void gps_reset_health_locked(bool enabled)
{
    s_gps_started_tick = xTaskGetTickCount();
    s_gps_nmea_seen = s_gps_pair_seen = s_gps_fix_valid = s_gps_init_failed = false;
    portENTER_CRITICAL(&s_gps_pulse_lock);
    s_gps_initialized = enabled;
    s_gps_pps_seen = false;
    portEXIT_CRITICAL(&s_gps_pulse_lock);
    s_state.gps = enabled ? GPS_INITIALIZING : GPS_DISABLED;
    s_state.gps_reason = enabled ? GPS_REASON_WAIT_NMEA : GPS_REASON_NONE;
    s_state.gps_flags = enabled ? GPS_FLAG_ENABLED : 0;
}

static bool gps_pps_alive(void)
{
    portENTER_CRITICAL(&s_gps_pulse_lock);
    bool seen = s_gps_pps_seen;
    TickType_t pulse_tick = s_gps_pps_tick;
    portEXIT_CRITICAL(&s_gps_pulse_lock);
    /* Read now after the pulse snapshot: an ISR can arrive during a health
     * update, and unsigned subtraction from an older tick would look stale. */
    return seen && (TickType_t)(xTaskGetTickCount() - pulse_tick) < pdMS_TO_TICKS(GPS_SIGNAL_TIMEOUT_MS);
}

static void gps_refresh_health_locked(TickType_t now)
{
    if (!s_gps_initialized) return;
    bool nmea_alive = s_gps_nmea_seen &&
        (TickType_t)(now - s_gps_nmea_tick) < pdMS_TO_TICKS(GPS_SIGNAL_TIMEOUT_MS);
    bool pps_alive = gps_pps_alive();
    bool pair_alive = s_gps_pair_seen &&
        (TickType_t)(now - s_gps_pair_tick) < pdMS_TO_TICKS(GPS_SIGNAL_TIMEOUT_MS);
    uint8_t flags = GPS_FLAG_ENABLED |
        (nmea_alive ? GPS_FLAG_NMEA_ALIVE : 0) |
        (nmea_alive && s_gps_fix_valid ? GPS_FLAG_FIX_VALID : 0) |
        (pps_alive ? GPS_FLAG_PPS_ALIVE : 0);
    gps_state_t state;
    gps_reason_t reason;
    if (s_gps_init_failed) {
        state = GPS_FAULT; reason = GPS_REASON_INIT_FAILED;
    } else if (!s_gps_nmea_seen) {
        bool expired = (TickType_t)(now - s_gps_started_tick) >= pdMS_TO_TICKS(GPS_FIRST_RESPONSE_MS);
        state = expired ? GPS_FAULT : GPS_INITIALIZING;
        reason = expired ? GPS_REASON_NO_RESPONSE : GPS_REASON_WAIT_NMEA;
    } else if (!nmea_alive) {
        state = GPS_FAULT; reason = GPS_REASON_NMEA_TIMEOUT;
    } else if (!s_gps_fix_valid) {
        state = GPS_WAIT_VALID; reason = GPS_REASON_FIX_INVALID;
    } else if (!pps_alive) {
        state = GPS_WAIT_VALID; reason = GPS_REASON_PPS_MISSING;
    } else if (!pair_alive) {
        state = GPS_WAIT_VALID; reason = GPS_REASON_WAIT_PAIR;
    } else {
        state = GPS_VALID; reason = GPS_REASON_NONE;
    }
    if (s_state.gps != state || s_state.gps_reason != reason || s_state.gps_flags != flags) {
        s_state.gps = state;
        s_state.gps_reason = reason;
        s_state.gps_flags = flags;
        commit_locked();
    }
}

void IRAM_ATTR system_state_gps_pps_from_isr(void)
{
    portENTER_CRITICAL_ISR(&s_gps_pulse_lock);
    if (s_gps_initialized) {
        s_gps_pps_tick = xTaskGetTickCountFromISR();
        s_gps_pps_seen = true;
    }
    portEXIT_CRITICAL_ISR(&s_gps_pulse_lock);
}

void system_state_gps_update(bool fix_valid, bool used_pps)
{
    if (s_snapshot_lock == NULL) return;
    xSemaphoreTake(s_snapshot_lock, portMAX_DELAY);
    if (s_gps_initialized) {
        TickType_t now = xTaskGetTickCount();
        s_gps_nmea_seen = true;
        /* A running parser can recover after an earlier allocation/initialization failure. */
        s_gps_init_failed = false;
        s_gps_nmea_tick = now;
        s_gps_fix_valid = fix_valid;
        if (!fix_valid) s_gps_pair_seen = false;
        if (fix_valid && used_pps && gps_pps_alive()) {
            s_gps_pair_seen = true;
            s_gps_pair_tick = now;
        }
        gps_refresh_health_locked(now);
    }
    xSemaphoreGive(s_snapshot_lock);
}

void system_state_gps_init_failed(void)
{
    if (s_snapshot_lock == NULL) return;
    xSemaphoreTake(s_snapshot_lock, portMAX_DELAY);
    if (s_gps_initialized) {
        s_gps_init_failed = true;
        gps_refresh_health_locked(xTaskGetTickCount());
    }
    xSemaphoreGive(s_snapshot_lock);
}

static void gps_health_tick(void)
{
    xSemaphoreTake(s_snapshot_lock, portMAX_DELAY);
    gps_refresh_health_locked(xTaskGetTickCount());
    xSemaphoreGive(s_snapshot_lock);
}
static uint32_t begin_operation_locked(void) { uint32_t id = s_next_operation_id++; if (id == 0) id = s_next_operation_id++; s_state.active_operation = id; return id; }
static void set_heartbeat_inhibit_locked(uint32_t reason, bool inhibit) {
    if (inhibit) s_heartbeat_inhibit_mask |= reason;
    else s_heartbeat_inhibit_mask &= ~reason;
    s_state.heartbeat_enabled = s_heartbeat_inhibit_mask == 0;
}
static uwb_state_t map_uwb_status(uint64_t status) {
    switch ((esp_dss_uwb_status_t)status) {
    case UWB_STATUS_IDLE: return UWB_SM_IDLE; case UWB_STATUS_CTRL_BASE: return UWB_SM_TIME_MASTER;
    case UWB_STATUS_CTRL_SLAVE: return UWB_SM_TIME_SLAVE; case UWB_STATUS_RANGING_MASTER: return UWB_SM_RANGING_MASTER;
    case UWB_STATUS_RANGING_SLAVE: return UWB_SM_RANGING_SLAVE; default: return UWB_SM_DISABLED;
    }
}
static bool ota_uses_sd_download(uint64_t para) { return para >= 1 && para <= 5; }
static bool ota_uses_sd_apply(uint64_t para) { return para >= 6 && para <= 10; }

static void start_pending_ota_if_quiesced(void) {
    uint64_t command = 0;

    xSemaphoreTake(s_snapshot_lock, portMAX_DELAY);
    if (s_ota_start_pending && s_state.acquisition == ACQ_STOPPED &&
        (s_state.uwb == UWB_SM_IDLE || s_state.uwb == UWB_SM_DISABLED)) {
        command = s_pending_ota_command;
        s_ota_start_pending = false;
        s_state.active_operation = begin_operation_locked();
        s_state.ota = ota_uses_sd_apply(command) ? OTA_APPLYING : OTA_DOWNLOADING;
        s_state.phase = ota_uses_sd_apply(command) ? SYS_OTA_APPLY : SYS_TRANSITIONING;
        commit_locked();
    }
    xSemaphoreGive(s_snapshot_lock);

    if (command != 0) {
        OTA_control(command);
    }
}

static void process_event(const system_event_t *e) {
    xSemaphoreTake(s_snapshot_lock, portMAX_DELAY);
    switch (e->id) {
    case SYS_EVT_BOOT_COMPLETE: s_state.phase = SYS_SELF_TEST; break;
    case SYS_EVT_SELF_TEST_COMPLETE: s_state.phase = e->result == ESP_OK ? SYS_READY : SYS_DEGRADED; break;
    case SYS_EVT_WIFI_CONNECTED: s_state.network = NET_WIFI_CONNECTING; break;
    case SYS_EVT_WIFI_DISCONNECTED: s_state.network = NET_RETRY_BACKOFF; break;
    case SYS_EVT_IP_ACQUIRED: s_state.network = NET_TCP_CONNECTING; break;
    case SYS_EVT_TCP_CONNECTED: s_state.network = NET_TCP_ONLINE; break;
    case SYS_EVT_TCP_DISCONNECTED: s_state.network = NET_RETRY_BACKOFF; break;
    case SYS_EVT_NTP_VALID: s_state.time = TIME_NTP_VALID; break;
    case SYS_EVT_NTP_LOST: s_state.time = TIME_LOST; break;
    case SYS_EVT_PPS_VALID: s_state.time = TIME_PPS_VALID; break;
    case SYS_EVT_PPS_LOST: if (s_state.time == TIME_PPS_VALID) s_state.time = TIME_HOLDOVER; break;
    case SYS_EVT_ADC_STARTED: s_state.acquisition = s_config.config_tri_mode ? ACQ_TRIGGER_ARMED : ACQ_RUNNING; s_state.active_operation = 0; break;
    case SYS_EVT_ADC_STOPPED: s_state.acquisition = ACQ_STOPPED; s_state.active_operation = 0; break;
    case SYS_EVT_ADC_ERROR: s_state.acquisition = ACQ_ERROR; s_state.fault_mask |= STATE_FAULT_ADC; break;
    case SYS_EVT_TRIGGER_DETECTED: s_state.acquisition = ACQ_TRIGGERED_RECORDING; break;
    case SYS_EVT_SD_READY:
        if (s_sd_file_transfer_count == 0) s_state.storage = STORE_WRITING;
        break;
    case SYS_EVT_SD_ERROR: s_state.storage = STORE_ERROR; s_state.fault_mask |= STATE_FAULT_SD; break;
    case SYS_EVT_UWB_MODE_APPLIED:
        s_state.uwb = map_uwb_status(e->arg0);
        if (!(s_uwb_ranging_requested && s_state.uwb == UWB_SM_IDLE)) {
            s_uwb_ranging_requested = false;
            set_heartbeat_inhibit_locked(HEARTBEAT_INHIBIT_UWB_RANGING,
                s_state.uwb == UWB_SM_RANGING_MASTER || s_state.uwb == UWB_SM_RANGING_SLAVE);
        }
        s_state.active_operation = 0;
        break;
    case SYS_EVT_UWB_ERROR:
        s_state.uwb = UWB_SM_ERROR;
        s_uwb_ranging_requested = false;
        set_heartbeat_inhibit_locked(HEARTBEAT_INHIBIT_UWB_RANGING, false);
        s_state.fault_mask |= STATE_FAULT_UWB;
        break;
    case SYS_EVT_OTA_FINISHED:
        s_state.ota = OTA_DOWNLOADED; s_state.phase = SYS_READY; s_state.active_operation = 0;
        set_heartbeat_inhibit_locked(HEARTBEAT_INHIBIT_OTA, false);
        break;
    case SYS_EVT_OTA_FAILED:
        s_state.ota = OTA_FAILED; s_state.phase = SYS_DEGRADED; s_state.fault_mask |= STATE_FAULT_OTA; s_state.active_operation = 0;
        set_heartbeat_inhibit_locked(HEARTBEAT_INHIBIT_OTA, false);
        break;
    case SYS_EVT_OPERATION_TIMEOUT: s_state.phase = SYS_DEGRADED; s_state.active_operation = 0; break;
    case SYS_EVT_CPU_DRIFT_MODE_SET:
        if (e->arg0 <= CPU_DRIFT_MODE_UWB_AND_RMT) s_state.cpu_drift_mode = (cpu_drift_mode_t)e->arg0;
        break;
    default: break;
    }
    if (s_state.phase == SYS_READY && s_state.power == PWR_ACTIVE) s_state.phase = SYS_RUNNING;
    commit_locked(); xSemaphoreGive(s_snapshot_lock);
    start_pending_ota_if_quiesced();
}

#ifdef CONFIG_DSS_STATE_MACHINE_DEBUG_LOG
static const char *state_name(const char *const *names, size_t count,
                              unsigned value)
{
    return value < count ? names[value] : "INVALID";
}

static void log_state_snapshot(void)
{
    static const char *const phase_names[] = {
        "BOOT", "SELF_TEST", "READY", "RUNNING", "TRANSITIONING",
        "DEGRADED", "SLEEP_PREPARE", "OTA_APPLY", "FAULT"
    };
    static const char *const acquisition_names[] = {
        "STOPPED", "STARTING", "RUNNING", "CALIBRATING", "TRIGGER_ARMED",
        "TRIGGERED_RECORDING", "STOPPING", "ERROR"
    };
    static const char *const network_names[] = {
        "OFF", "WIFI_CONNECTING", "IP_READY", "TCP_CONNECTING",
        "TCP_ONLINE", "RETRY_BACKOFF", "ERROR"
    };
    static const char *const time_names[] = {
        "UNSYNCED", "SYNCING_NTP", "NTP_VALID", "SYNCING_PPS",
        "PPS_VALID", "HOLDOVER", "LOST"
    };
    static const char *const storage_names[] = {
        "UNAVAILABLE", "MOUNTING", "READY", "WRITING", "FILE_TRANSFER",
        "MAINTENANCE", "ERROR"
    };
    static const char *const ota_names[] = {
        "IDLE", "DOWNLOADING", "DOWNLOADED", "VERIFYING", "READY_TO_APPLY",
        "APPLYING", "ROLLBACK_CHECK", "FAILED"
    };
    static const char *const power_names[] = {
        "ACTIVE", "SLEEP_PENDING", "QUIESCING", "DEEP_SLEEP", "WAKE_RECOVERY"
    };
    static const char *const uwb_names[] = {
        "DISABLED", "INITIALIZING", "IDLE", "SWITCHING", "TIME_MASTER",
        "TIME_SLAVE", "RANGING_MASTER", "RANGING_SLAVE", "RECOVERING", "ERROR"
    };
    system_state_snapshot_t snapshot;
    system_state_get_snapshot(&snapshot);

    ESP_LOGI(TAG,
             "phase=%s(%u) acq=%s(%u) net=%s(%u) tcp_connected=%u "
             "tcp_requested=%u time=%s(%u) storage=%s(%u) ota=%s(%u) "
             "power=%s(%u) uwb=%s(%u) output=0x%02x heartbeat=%u "
             "op=%lu gen=%lu fault=0x%08lx exception=0x%08lx queue=%u",
             state_name(phase_names, sizeof(phase_names) / sizeof(phase_names[0]), snapshot.phase),
             (unsigned)snapshot.phase,
             state_name(acquisition_names, sizeof(acquisition_names) / sizeof(acquisition_names[0]), snapshot.acquisition),
             (unsigned)snapshot.acquisition,
             state_name(network_names, sizeof(network_names) / sizeof(network_names[0]), snapshot.network),
             (unsigned)snapshot.network,
             tcp_module_is_connected() ? 1U : 0U,
             tcp_module_is_requested() ? 1U : 0U,
             state_name(time_names, sizeof(time_names) / sizeof(time_names[0]), snapshot.time),
             (unsigned)snapshot.time,
             state_name(storage_names, sizeof(storage_names) / sizeof(storage_names[0]), snapshot.storage),
             (unsigned)snapshot.storage,
             state_name(ota_names, sizeof(ota_names) / sizeof(ota_names[0]), snapshot.ota),
             (unsigned)snapshot.ota,
             state_name(power_names, sizeof(power_names) / sizeof(power_names[0]), snapshot.power),
             (unsigned)snapshot.power,
             state_name(uwb_names, sizeof(uwb_names) / sizeof(uwb_names[0]), snapshot.uwb),
             (unsigned)snapshot.uwb,
             (unsigned)snapshot.output_mask,
             snapshot.heartbeat_enabled ? 1U : 0U,
             (unsigned long)snapshot.active_operation,
             (unsigned long)snapshot.generation,
             (unsigned long)snapshot.fault_mask,
             (unsigned long)snapshot.exception_mask,
             (unsigned)uxQueueMessagesWaiting(s_event_queue));
}
#endif

static void system_state_task(void *arg)
{
#ifdef CONFIG_DSS_STATE_MACHINE_DEBUG_LOG
    const TickType_t log_period = pdMS_TO_TICKS(1000);
    TickType_t last_log = xTaskGetTickCount();
    system_event_t event;
    (void)arg;

    for (;;) {
        TickType_t now = xTaskGetTickCount();
        TickType_t elapsed = now - last_log;
        TickType_t wait = elapsed >= log_period ? 0 : log_period - elapsed;
        if (wait > pdMS_TO_TICKS(100)) wait = pdMS_TO_TICKS(100);
        if (xQueueReceive(s_event_queue, &event, wait) == pdTRUE) {
            process_event(&event);
        }
        now = xTaskGetTickCount();
        gps_health_tick();
        if (now - last_log >= log_period) {
            log_state_snapshot();
            last_log = now;
        }
    }
#else
    system_event_t event;
    (void)arg;

    for (;;) {
        if (xQueueReceive(s_event_queue, &event, pdMS_TO_TICKS(100)) == pdTRUE) {
            process_event(&event);
        }
        gps_health_tick();
    }
#endif
}
void system_state_init(void) {
    if (s_event_queue != NULL) return;
    s_snapshot_lock = xSemaphoreCreateMutex(); s_event_queue = xQueueCreate(STATE_QUEUE_LENGTH, sizeof(system_event_t));
    configASSERT(s_snapshot_lock != NULL && s_event_queue != NULL);
    s_heartbeat_inhibit_mask = 0;
    s_sd_file_transfer_count = 0;
    s_uwb_ranging_requested = false;
    s_state = (system_state_snapshot_t){ .phase = SYS_BOOT, .acquisition = ACQ_STOPPED, .calibration = CALIBRATION_NOT_CALIBRATED, .network = NET_OFF, .time = TIME_UNSYNCED, .storage = STORE_UNAVAILABLE, .ota = OTA_IDLE, .power = PWR_ACTIVE, .uwb = UWB_SM_DISABLED, .test = NO_TEST, .gps = GPS_DISABLED, .heartbeat_enabled = true, .cpu_drift_mode = CPU_DRIFT_MODE_UWB_AND_RMT, .output_mask = SYSTEM_OUTPUT_NONE, .changed_at_us = esp_timer_get_time() };
    xTaskCreatePinnedToCore(system_state_task, "system_state", 4096, NULL, 4, NULL, 0);
}
static esp_dss_uwb_status_t unmap_uwb_state(uwb_state_t state) {
    switch (state) {
    case UWB_SM_IDLE: return UWB_STATUS_IDLE;
    case UWB_SM_TIME_MASTER: return UWB_STATUS_CTRL_BASE;
    case UWB_SM_TIME_SLAVE: return UWB_STATUS_CTRL_SLAVE;
    case UWB_SM_RANGING_MASTER: return UWB_STATUS_RANGING_MASTER;
    case UWB_SM_RANGING_SLAVE: return UWB_STATUS_RANGING_SLAVE;
    default: return UWB_STATUS_DISABLED;
    }
}
void system_state_bootstrap(const esp_dss_config_t *config, const nvs_param_t *persistent, bool sd_available) {
    if (s_snapshot_lock == NULL) return;
    xSemaphoreTake(s_snapshot_lock, portMAX_DELAY);
    if (config != NULL) s_config = *config;
    if (persistent != NULL) s_persistent = *persistent;
    s_state.storage = sd_available ? STORE_READY : STORE_UNAVAILABLE;
    if (sd_available) s_state.output_mask |= SYSTEM_OUTPUT_SD;
    commit_locked();
    xSemaphoreGive(s_snapshot_lock);
}
void system_state_get_snapshot(system_state_snapshot_t *out) { if (out == NULL) return; if (s_snapshot_lock == NULL) { *out = (system_state_snapshot_t){0}; return; } xSemaphoreTake(s_snapshot_lock, portMAX_DELAY); *out = s_state; xSemaphoreGive(s_snapshot_lock); }
esp_err_t system_state_get_config(esp_dss_config_t *out) { if (out == NULL || s_snapshot_lock == NULL) return ESP_ERR_INVALID_STATE; xSemaphoreTake(s_snapshot_lock, portMAX_DELAY); *out = s_config; xSemaphoreGive(s_snapshot_lock); return ESP_OK; }
esp_err_t system_state_submit_config(const esp_dss_config_t *config) { if (config == NULL || s_snapshot_lock == NULL) return ESP_ERR_INVALID_ARG; xSemaphoreTake(s_snapshot_lock, portMAX_DELAY); s_config = *config; commit_locked(); xSemaphoreGive(s_snapshot_lock); return ESP_OK; }
esp_err_t system_state_get_persistent(nvs_param_t *out) { if (out == NULL || s_snapshot_lock == NULL) return ESP_ERR_INVALID_STATE; xSemaphoreTake(s_snapshot_lock, portMAX_DELAY); *out = s_persistent; xSemaphoreGive(s_snapshot_lock); return ESP_OK; }
esp_err_t system_state_set_persistent(const nvs_param_t *persistent) { if (persistent == NULL || s_snapshot_lock == NULL) return ESP_ERR_INVALID_ARG; xSemaphoreTake(s_snapshot_lock, portMAX_DELAY); s_persistent = *persistent; commit_locked(); xSemaphoreGive(s_snapshot_lock); return ESP_OK; }
uint32_t system_state_encode(const system_state_snapshot_t *s) {
    if (s == NULL) return 0;
    return ((uint32_t)s->phase) | ((uint32_t)s->acquisition << 4) |
           ((uint32_t)s->network << 7) | ((uint32_t)s->time << 10) |
           ((uint32_t)s->storage << 13) | ((uint32_t)s->ota << 16) |
           ((uint32_t)s->power << 19) | ((uint32_t)s->uwb << 22) |
           ((uint32_t)(s->output_mask & SYSTEM_OUTPUT_SD ? 1 : 0) << 26) |
           ((uint32_t)(s->output_mask & SYSTEM_OUTPUT_TCP ? 1 : 0) << 27) |
           ((s->fault_mask & 0x0Fu) << 28);
}
esp_err_t system_state_post(const system_event_t *e, TickType_t timeout) { if (e == NULL || s_event_queue == NULL) return ESP_ERR_INVALID_STATE; return xQueueSend(s_event_queue, e, timeout) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT; }
BaseType_t system_state_post_from_isr(const system_event_t *e, BaseType_t *woken) { return (e != NULL && s_event_queue != NULL) ? xQueueSendFromISR(s_event_queue, e, woken) : pdFALSE; }
static bool time_is_usable(time_state_t state) { return state == TIME_NTP_VALID || state == TIME_PPS_VALID || state == TIME_HOLDOVER; }
bool system_state_can_emit_tcp(void) { system_state_snapshot_t s; system_state_get_snapshot(&s); return s.acquisition >= ACQ_RUNNING && s.acquisition <= ACQ_TRIGGERED_RECORDING && time_is_usable(s.time) && (s.output_mask & SYSTEM_OUTPUT_TCP) && s.network == NET_TCP_ONLINE; }
bool system_state_can_write_sd(void) { system_state_snapshot_t s; system_state_get_snapshot(&s); return s.acquisition >= ACQ_RUNNING && s.acquisition <= ACQ_TRIGGERED_RECORDING && time_is_usable(s.time) && (s.output_mask & SYSTEM_OUTPUT_SD) && s.storage == STORE_WRITING && !(s.exception_mask & SYSTEM_EXCEPTION_SD_FULL); }
bool system_state_is_sd_full(void) { system_state_snapshot_t s; system_state_get_snapshot(&s); return (s.exception_mask & SYSTEM_EXCEPTION_SD_FULL) != 0; }
bool system_state_is_sampling(void) { system_state_snapshot_t s; system_state_get_snapshot(&s); return s.acquisition == ACQ_RUNNING || s.acquisition == ACQ_TRIGGER_ARMED || s.acquisition == ACQ_TRIGGERED_RECORDING || s.acquisition == ACQ_CALIBRATING; }
bool system_state_calibration_begin(void) {
    if (s_snapshot_lock == NULL) return false;
    xSemaphoreTake(s_snapshot_lock, portMAX_DELAY);
    if (s_state.calibration == CALIBRATION_CALIBRATED) {
        xSemaphoreGive(s_snapshot_lock);
        return false;
    }
    if (s_state.calibration == CALIBRATION_NOT_CALIBRATED) {
        s_state.calibration = CALIBRATION_CALIBRATING;
        commit_locked();
    }
    xSemaphoreGive(s_snapshot_lock);
    return true;
}
bool system_state_calibration_complete(void) {
    if (s_snapshot_lock == NULL) return false;
    xSemaphoreTake(s_snapshot_lock, portMAX_DELAY);
    if (s_state.calibration != CALIBRATION_CALIBRATING) {
        xSemaphoreGive(s_snapshot_lock);
        return false;
    }
    s_state.calibration = CALIBRATION_CALIBRATED;
    commit_locked();
    xSemaphoreGive(s_snapshot_lock);
    return true;
}
void system_state_calibration_fail(void) {
    if (s_snapshot_lock == NULL) return;
    xSemaphoreTake(s_snapshot_lock, portMAX_DELAY);
    if (s_state.calibration == CALIBRATION_CALIBRATING) {
        s_state.calibration = CALIBRATION_NOT_CALIBRATED;
        commit_locked();
    }
    xSemaphoreGive(s_snapshot_lock);
}
void system_state_calibration_invalidate(void) {
    if (s_snapshot_lock == NULL) return;
    xSemaphoreTake(s_snapshot_lock, portMAX_DELAY);
    if (s_state.calibration != CALIBRATION_NOT_CALIBRATED) {
        s_state.calibration = CALIBRATION_NOT_CALIBRATED;
        commit_locked();
    }
    xSemaphoreGive(s_snapshot_lock);
}
bool system_state_is_time_valid(void) { system_state_snapshot_t s; system_state_get_snapshot(&s); return time_is_usable(s.time); }
test_state_t system_state_get_test_state(void) { system_state_snapshot_t s; system_state_get_snapshot(&s); return s.test; }
gps_state_t system_state_get_gps_state(void) { system_state_snapshot_t s; system_state_get_snapshot(&s); return s.gps; }
bool system_state_is_gps_initialized(void) { return s_gps_initialized; }
bool system_state_is_gps_initialized_from_isr(void) { return s_gps_initialized; }
void system_state_set_battery_mv(uint32_t mv) { if (s_snapshot_lock == NULL) return; xSemaphoreTake(s_snapshot_lock, portMAX_DELAY); s_state.battery_mv = mv; commit_locked(); xSemaphoreGive(s_snapshot_lock); }
void system_state_set_cpu_drift_mode(cpu_drift_mode_t mode) { if (mode > CPU_DRIFT_MODE_UWB_AND_RMT || s_snapshot_lock == NULL) return; xSemaphoreTake(s_snapshot_lock, portMAX_DELAY); s_state.cpu_drift_mode = mode; commit_locked(); xSemaphoreGive(s_snapshot_lock); }
cpu_drift_mode_t system_state_get_cpu_drift_mode(void) { system_state_snapshot_t s; system_state_get_snapshot(&s); return s.cpu_drift_mode; }
uint32_t system_state_get_battery_mv(void) { system_state_snapshot_t s; system_state_get_snapshot(&s); return s.battery_mv; }
void system_state_set_gps_info(const esp_dss_gps_t *gps) { if (gps == NULL || s_snapshot_lock == NULL) return; xSemaphoreTake(s_snapshot_lock, portMAX_DELAY); s_state.gps_info = *gps; commit_locked(); xSemaphoreGive(s_snapshot_lock); }
void system_state_set_tpl0401_offset_wiper(uint8_t value) { if (s_snapshot_lock == NULL) return; xSemaphoreTake(s_snapshot_lock, portMAX_DELAY); s_state.tpl0401_offset_wiper = value; commit_locked(); xSemaphoreGive(s_snapshot_lock); }
void system_state_set_tpl1401_offset_position(uint8_t value) { if (s_snapshot_lock == NULL) return; xSemaphoreTake(s_snapshot_lock, portMAX_DELAY); s_state.tpl1401_offset_position = value; commit_locked(); xSemaphoreGive(s_snapshot_lock); }
esp_dss_uwb_status_t system_state_get_uwb_status(void) { system_state_snapshot_t s; system_state_get_snapshot(&s); return unmap_uwb_state(s.uwb); }
bool system_state_is_wifi_connected(void) { system_state_snapshot_t s; system_state_get_snapshot(&s); return s.network == NET_IP_READY || s.network == NET_TCP_CONNECTING || s.network == NET_TCP_ONLINE; }
bool system_state_is_tcp_enabled(void) { system_state_snapshot_t s; system_state_get_snapshot(&s); return s.network == NET_TCP_CONNECTING || s.network == NET_TCP_ONLINE; }
bool system_state_is_tcp_connected(void) { system_state_snapshot_t s; system_state_get_snapshot(&s); return s.network == NET_TCP_ONLINE; }
bool system_state_is_storage_enabled(void) { system_state_snapshot_t s; system_state_get_snapshot(&s); return (s.output_mask & SYSTEM_OUTPUT_SD) != 0; }
bool system_state_is_upload_enabled(void) { system_state_snapshot_t s; system_state_get_snapshot(&s); return (s.output_mask & SYSTEM_OUTPUT_TCP) != 0; }
bool system_state_is_heartbeat_enabled(void) { system_state_snapshot_t s; system_state_get_snapshot(&s); return s.heartbeat_enabled; }
void system_state_set_sd_file_transfer(bool active) {
    if (active) {
        (void)system_state_try_begin_sd_file_transfer();
    } else {
        system_state_end_sd_file_transfer();
    }
}

bool system_state_try_begin_sd_file_transfer(void) {
    if (s_snapshot_lock == NULL) return false;
    xSemaphoreTake(s_snapshot_lock, portMAX_DELAY);
    if (s_sd_file_transfer_count != 0 ||
        s_state.storage == STORE_UNAVAILABLE ||
        s_state.storage == STORE_ERROR) {
        xSemaphoreGive(s_snapshot_lock);
        return false;
    }
    s_sd_file_transfer_count = 1;
    s_storage_before_file_transfer = s_state.storage;
    s_state.storage = STORE_FILE_TRANSFER;
    if (ads1220_is_sampling()) s_state.acquisition = ACQ_STOPPING;
    set_heartbeat_inhibit_locked(HEARTBEAT_INHIBIT_SD_TRANSFER, true);
    commit_locked();
    xSemaphoreGive(s_snapshot_lock);
    return true;
}

void system_state_end_sd_file_transfer(void) {
    if (s_snapshot_lock == NULL) return;
    xSemaphoreTake(s_snapshot_lock, portMAX_DELAY);
    if (s_sd_file_transfer_count != 0) {
        s_sd_file_transfer_count = 0;
        if (s_state.storage == STORE_FILE_TRANSFER) {
            s_state.storage = s_storage_before_file_transfer;
        }
        set_heartbeat_inhibit_locked(HEARTBEAT_INHIBIT_SD_TRANSFER, false);
        commit_locked();
    }
    xSemaphoreGive(s_snapshot_lock);
}

bool system_state_is_sd_file_transfer_active(void) {
    bool active;
    if (s_snapshot_lock == NULL) return false;
    xSemaphoreTake(s_snapshot_lock, portMAX_DELAY);
    active = s_sd_file_transfer_count != 0;
    xSemaphoreGive(s_snapshot_lock);
    return active;
}
void system_state_set_upload_enabled(bool enabled) { if (s_snapshot_lock == NULL) return; xSemaphoreTake(s_snapshot_lock, portMAX_DELAY); if (enabled) s_state.output_mask |= SYSTEM_OUTPUT_TCP; else s_state.output_mask &= ~SYSTEM_OUTPUT_TCP; commit_locked(); xSemaphoreGive(s_snapshot_lock); }
void system_state_set_storage_enabled(bool enabled) { if (s_snapshot_lock == NULL) return; xSemaphoreTake(s_snapshot_lock, portMAX_DELAY); if (s_sd_file_transfer_count != 0) { xSemaphoreGive(s_snapshot_lock); return; } if (enabled && !(s_state.exception_mask & SYSTEM_EXCEPTION_SD_FULL)) { s_state.output_mask |= SYSTEM_OUTPUT_SD; if (s_state.storage != STORE_UNAVAILABLE) s_state.storage = STORE_WRITING; } else { s_state.output_mask &= ~SYSTEM_OUTPUT_SD; if (s_state.storage != STORE_UNAVAILABLE) s_state.storage = STORE_READY; } commit_locked(); xSemaphoreGive(s_snapshot_lock); }
void system_state_set_sd_full(bool full) {
    if (s_snapshot_lock == NULL) return;
    xSemaphoreTake(s_snapshot_lock, portMAX_DELAY);
    if (full) {
        s_state.exception_mask |= SYSTEM_EXCEPTION_SD_FULL;
        /* The card remains readable/maintainable; only further recording is
         * inhibited.  Do not touch acquisition or TCP output here. */
        if (s_sd_file_transfer_count == 0) s_state.storage = STORE_READY;
        s_state.output_mask &= ~SYSTEM_OUTPUT_SD;
    } else {
        s_state.exception_mask &= ~SYSTEM_EXCEPTION_SD_FULL;
        /* A recovered card stays READY until an explicit REC command starts
         * recording again. */
        if (s_sd_file_transfer_count == 0 &&
            s_state.storage != STORE_UNAVAILABLE) {
            s_state.storage = STORE_READY;
        }
    }
    commit_locked();
    xSemaphoreGive(s_snapshot_lock);
}
bool system_state_dispatch_command(const dss_ctr_t *c) {
    if (c == NULL) return false;
    /* Status and the clock acceptance mask do not acquire hardware resources
     * or change the active business operation, including during SD/OTA work. */
    if (c->cmd == CMD_STA || c->cmd == CMD_TSRC) return false;
    if (s_snapshot_lock == NULL) return false;
    xSemaphoreTake(s_snapshot_lock, portMAX_DELAY);
    /* SD file transfer owns both the storage state and the main TCP path.
     * Status remains readable; every state-changing command is consumed. */
    if (s_sd_file_transfer_count != 0) {
        xSemaphoreGive(s_snapshot_lock);
        return c->cmd != CMD_STA;
    }
    if (s_state.phase == SYS_OTA_APPLY) { xSemaphoreGive(s_snapshot_lock); return c->cmd != CMD_STA; }
    /* During an OTA transfer no new work may restart acquisition, SD output,
     * or UWB.  A completed download accepts only its matching apply command. */
    if (s_state.ota == OTA_DOWNLOADING || s_state.ota == OTA_VERIFYING || s_state.ota == OTA_APPLYING || s_ota_start_pending) { xSemaphoreGive(s_snapshot_lock); return c->cmd != CMD_STA; }
    if (s_state.ota == OTA_DOWNLOADED && !(c->cmd == CMD_OTA && ota_uses_sd_apply(c->para))) { xSemaphoreGive(s_snapshot_lock); return c->cmd != CMD_STA; }
    /* Do not overwrite the current state or touch acquisition resources for a
     * duplicate command. The driver checks again under its lifecycle mutex. */
    if (c->cmd == CMD_DATA && c->para == 1 && ads1220_is_sampling()) {
        xSemaphoreGive(s_snapshot_lock);
        return true;
    }
    if (c->cmd == CMD_SLEP) {
        xSemaphoreGive(s_snapshot_lock);
        dss_2_sleep_deep((uint32_t)(c->para >> 32), (uint32_t)c->para);
        return true;
    }
    begin_operation_locked();
    if (c->cmd == CMD_DATA && (c->para == 0 || c->para == 1)) {
        s_state.acquisition = c->para ? ACQ_STARTING : ACQ_STOPPING; commit_locked(); xSemaphoreGive(s_snapshot_lock);
        if (c->para) restart_sample_cpu_mem(); else free_sample_cpu_mem();
        /* Only the driver reports completion; allocation failures must remain
         * ADC_ERROR rather than being overwritten by a synthetic success. */
        return true;
    }
    if (c->cmd == CMD_DATA && (c->para == 2 || c->para == 3)) { if (c->para == 2) s_state.output_mask &= ~SYSTEM_OUTPUT_TCP; else s_state.output_mask |= SYSTEM_OUTPUT_TCP; s_state.active_operation = 0; commit_locked(); xSemaphoreGive(s_snapshot_lock); return true; }
    if (c->cmd == CMD_REC) {
        s_state.active_operation = 0;
        if (c->para == 0) {
            s_state.output_mask &= ~SYSTEM_OUTPUT_SD;
            if (s_state.storage != STORE_UNAVAILABLE) s_state.storage = STORE_READY;
        } else if (!(s_state.exception_mask & SYSTEM_EXCEPTION_SD_FULL) &&
                   s_state.storage != STORE_UNAVAILABLE) {
            s_state.output_mask |= SYSTEM_OUTPUT_SD;
            s_state.storage = STORE_WRITING;
        }
        commit_locked(); xSemaphoreGive(s_snapshot_lock); return true;
    }
    if (c->cmd == CMD_TCP) { s_state.network = c->para ? NET_TCP_CONNECTING : NET_OFF; commit_locked(); xSemaphoreGive(s_snapshot_lock); if (c->para) restart_tcp_connection(); else close_tcp_connection(); return true; }
    if (c->cmd == CMD_UWB) {
        uint16_t command_code = (uint16_t)((c->para >> 16) & 0xFFFFu);
        if (command_code >= 7 && !uwb_fast_valid(c->para)) {
            xSemaphoreGive(s_snapshot_lock);
            if (command_code == 7 && (c->para >> 40) && !(uint16_t)c->para && !(uint8_t)(c->para >> 32))
                uwb_control(c->para);
            return true;
        }
        if (command_code == 4 || command_code == 5 || uwb_fast_valid(c->para)) {
            s_uwb_ranging_requested = true;
            set_heartbeat_inhibit_locked(HEARTBEAT_INHIBIT_UWB_RANGING, true);
        } else {
            s_uwb_ranging_requested = false;
        }
        s_state.uwb = UWB_SM_SWITCHING; commit_locked(); xSemaphoreGive(s_snapshot_lock); uwb_control(c->para); return true;
    }
    if (c->cmd == CMD_OTA) {
        if (c->para == 0) {
            s_state.active_operation = 0;
            xSemaphoreGive(s_snapshot_lock);
            OTA_control(c->para); /* firmware-version query is non-exclusive */
            return true;
        }
        bool valid_download = ota_uses_sd_download(c->para);
        bool valid_apply = ota_uses_sd_apply(c->para);
        bool can_start = (valid_download && (s_state.ota == OTA_IDLE || s_state.ota == OTA_FAILED)) ||
                         (valid_apply && (s_state.ota == OTA_IDLE || s_state.ota == OTA_DOWNLOADED));
        bool sampling = ads1220_is_sampling();
        bool uwb_needs_exit = s_state.uwb != UWB_SM_IDLE && s_state.uwb != UWB_SM_DISABLED;
        if (!can_start) { s_state.active_operation = 0; xSemaphoreGive(s_snapshot_lock); return true; }

        /* OTA owns the SD card but must keep it mounted for the image file. */
        s_pending_ota_command = c->para;
        s_ota_start_pending = true;
        set_heartbeat_inhibit_locked(HEARTBEAT_INHIBIT_OTA, true);
        s_state.phase = SYS_TRANSITIONING;
        s_state.ota = valid_apply ? OTA_VERIFYING : OTA_DOWNLOADING;
        s_state.output_mask &= ~SYSTEM_OUTPUT_SD;
        if (s_state.storage != STORE_UNAVAILABLE) s_state.storage = STORE_READY;
        if (sampling) s_state.acquisition = ACQ_STOPPING;
        if (uwb_needs_exit) s_state.uwb = UWB_SM_SWITCHING;
        s_state.active_operation = 0;
        commit_locked();
        xSemaphoreGive(s_snapshot_lock);

        if (sampling) free_sample_cpu_mem();
        if (uwb_needs_exit) {
            /* B reset restores its time-master role; OTA must quiesce the
             * radio instead of restarting automatic broadcasts. */
            uwb_control(uwb_is_broadcast_device() ? 0 : (uint64_t)1 << 16);
        }
        start_pending_ota_if_quiesced();
        return true;
    }
    if (c->cmd == CMD_GPS && c->para <= 1) {
        bool enable_gps = c->para == 1;
        /* Repeated GPS=1 still runs the existing GPIO enable path, but does
         * not reset a healthy session or create another parser task. */
        if (!enable_gps || !s_gps_initialized || s_state.gps == GPS_FAULT) {
            gps_reset_health_locked(enable_gps);
        }
        /* GPS and SYNC_TEST share GPSPPS, so entering one exits the other. */
        if (enable_gps) s_state.test = NO_TEST;
        s_state.active_operation = 0;
        commit_locked();
        xSemaphoreGive(s_snapshot_lock);
        if (enable_gps) {
            sync_test_set_enabled(false);
            gps_init();
        } else {
            gps_deinit();
        }
        return true;
    }
    if (c->cmd == CMD_TEST) {
        if (c->para > SYNC_TEST) { s_state.active_operation = 0; xSemaphoreGive(s_snapshot_lock); return false; }
        s_state.test = (test_state_t)c->para;
        if (c->para == SYNC_TEST) {
            gps_reset_health_locked(false);
        }
        s_state.active_operation = 0;
        commit_locked();
        xSemaphoreGive(s_snapshot_lock);
        if (c->para == SYNC_TEST) gps_deinit();
        sync_test_set_enabled(c->para == SYNC_TEST);
        return true;
    }
    s_state.active_operation = 0; xSemaphoreGive(s_snapshot_lock); return false;
}
