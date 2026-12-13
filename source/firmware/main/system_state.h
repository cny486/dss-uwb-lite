#ifndef DSS_SYSTEM_STATE_H
#define DSS_SYSTEM_STATE_H

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "dss_str.h"
#include "cpu_drift.h"
#include "device_status.h"

void system_state_set_last_sync(uint8_t source, int64_t unix_time_us);
esp_err_t system_state_get_last_sync(device_last_sync_t *out);

/* Source IDs match the last-sync wire field; mask bits are independent. */
typedef enum { TIME_SOURCE_UWB = 1, TIME_SOURCE_GPS, TIME_SOURCE_RMT, TIME_SOURCE_NTP } time_source_t;
#define TIME_SOURCE_MASK_NTP (1u << 0)
#define TIME_SOURCE_MASK_RMT (1u << 1)
#define TIME_SOURCE_MASK_UWB (1u << 2)
#define TIME_SOURCE_MASK_GPS (1u << 3)
#define TIME_SOURCE_MASK_ALL 0x0Fu
uint8_t system_state_get_time_source_mask(void);
uint8_t system_state_get_time_source_mask_from_isr(void);
bool system_state_set_time_source_mask(uint64_t mask);
/* Acceptance check and clock write share a lock with mask changes. */
bool system_state_apply_time(time_source_t source, int64_t offset_us, int64_t unix_time_us);

typedef enum { SYS_BOOT, SYS_SELF_TEST, SYS_READY, SYS_RUNNING, SYS_TRANSITIONING, SYS_DEGRADED, SYS_SLEEP_PREPARE, SYS_OTA_APPLY, SYS_FAULT } system_phase_t;
typedef enum { ACQ_STOPPED, ACQ_STARTING, ACQ_RUNNING, ACQ_CALIBRATING, ACQ_TRIGGER_ARMED, ACQ_TRIGGERED_RECORDING, ACQ_STOPPING, ACQ_ERROR } acquisition_state_t;
typedef enum { CALIBRATION_NOT_CALIBRATED, CALIBRATION_CALIBRATING, CALIBRATION_CALIBRATED } calibration_state_t;
typedef enum { NET_OFF, NET_WIFI_CONNECTING, NET_IP_READY, NET_TCP_CONNECTING, NET_TCP_ONLINE, NET_RETRY_BACKOFF, NET_ERROR } network_state_t;
typedef enum { TIME_UNSYNCED, TIME_SYNCING_NTP, TIME_NTP_VALID, TIME_SYNCING_PPS, TIME_PPS_VALID, TIME_HOLDOVER, TIME_LOST } time_state_t;
typedef enum { STORE_UNAVAILABLE, STORE_MOUNTING, STORE_READY, STORE_WRITING, STORE_FILE_TRANSFER, STORE_MAINTENANCE, STORE_ERROR } storage_state_t;
typedef enum { OTA_IDLE, OTA_DOWNLOADING, OTA_DOWNLOADED, OTA_VERIFYING, OTA_READY_TO_APPLY, OTA_APPLYING, OTA_ROLLBACK_CHECK, OTA_FAILED } ota_state_t;
typedef enum { PWR_ACTIVE, PWR_SLEEP_PENDING, PWR_QUIESCING, PWR_DEEP_SLEEP, PWR_WAKE_RECOVERY } power_state_t;
typedef enum { UWB_SM_DISABLED, UWB_SM_INITIALIZING, UWB_SM_IDLE, UWB_SM_SWITCHING, UWB_SM_TIME_MASTER, UWB_SM_TIME_SLAVE, UWB_SM_RANGING_MASTER, UWB_SM_RANGING_SLAVE, UWB_SM_RECOVERING, UWB_SM_ERROR } uwb_state_t;
typedef enum { NO_TEST = 0, SYNC_TEST = 1 } test_state_t;
typedef enum {
    GPS_DISABLED = 0, GPS_INITIALIZING, GPS_WAIT_VALID, GPS_VALID, GPS_FAULT
} gps_state_t;
typedef enum {
    GPS_REASON_NONE = 0, GPS_REASON_WAIT_NMEA, GPS_REASON_FIX_INVALID,
    GPS_REASON_PPS_MISSING, GPS_REASON_WAIT_PAIR, GPS_REASON_NO_RESPONSE,
    GPS_REASON_NMEA_TIMEOUT, GPS_REASON_INIT_FAILED
} gps_reason_t;
#define GPS_FLAG_ENABLED    (1u << 0)
#define GPS_FLAG_NMEA_ALIVE (1u << 1)
#define GPS_FLAG_FIX_VALID  (1u << 2)
#define GPS_FLAG_PPS_ALIVE  (1u << 3)

#define SYSTEM_OUTPUT_NONE 0u
#define SYSTEM_OUTPUT_SD   (1u << 0)
#define SYSTEM_OUTPUT_TCP  (1u << 1)

/* Recoverable exceptions are intentionally independent from the storage
 * state.  A full card remains mounted/readable (STORE_READY), but must not
 * accept additional writes. */
#define SYSTEM_EXCEPTION_NONE     0u
#define SYSTEM_EXCEPTION_SD_FULL  (1u << 0)

typedef enum {
    SYS_EVT_BOOT_COMPLETE, SYS_EVT_SELF_TEST_COMPLETE,
    SYS_EVT_WIFI_CONNECTED, SYS_EVT_WIFI_DISCONNECTED, SYS_EVT_IP_ACQUIRED,
    SYS_EVT_TCP_CONNECTED, SYS_EVT_TCP_DISCONNECTED,
    SYS_EVT_NTP_VALID, SYS_EVT_NTP_LOST, SYS_EVT_PPS_VALID, SYS_EVT_PPS_LOST,
    SYS_EVT_ADC_STARTED, SYS_EVT_ADC_STOPPED, SYS_EVT_ADC_ERROR,
    SYS_EVT_TRIGGER_DETECTED, SYS_EVT_SD_READY, SYS_EVT_SD_ERROR,
    SYS_EVT_UWB_MODE_APPLIED, SYS_EVT_UWB_ERROR,
    SYS_EVT_OTA_FINISHED, SYS_EVT_OTA_FAILED, SYS_EVT_OPERATION_TIMEOUT,
    SYS_EVT_CPU_DRIFT_MODE_SET
} system_event_id_t;

typedef struct { system_event_id_t id; uint32_t operation_id; int32_t result; uint64_t arg0; uint64_t arg1; } system_event_t;
typedef struct {
    system_phase_t phase; acquisition_state_t acquisition; network_state_t network;
    time_state_t time; storage_state_t storage; ota_state_t ota; power_state_t power;
    uwb_state_t uwb; test_state_t test; gps_state_t gps; calibration_state_t calibration;
    gps_reason_t gps_reason;
    uint8_t gps_flags;
    /* False while a bandwidth/latency-sensitive exclusive operation owns the
     * main TCP path (UWB ranging, SD file upload, or OTA). */
    bool heartbeat_enabled;
    uint8_t output_mask; uint32_t active_operation;
    uint32_t fault_mask; uint32_t exception_mask; uint32_t generation; int64_t changed_at_us;
    uint32_t battery_mv;
    cpu_drift_mode_t cpu_drift_mode;
    esp_dss_gps_t gps_info;
    /* Last successfully applied external front-end offset settings. */
    uint8_t tpl0401_offset_wiper;
    uint8_t tpl1401_offset_position;
} system_state_snapshot_t;

void system_state_init(void);
/* Boot-owned configuration and persistent parameters become the only
 * mutable copies used by runtime modules after this call. */
void system_state_bootstrap(const esp_dss_config_t *config,
                            const nvs_param_t *persistent,
                            bool sd_available);
void system_state_get_snapshot(system_state_snapshot_t *out);
esp_err_t system_state_get_config(esp_dss_config_t *out);
esp_err_t system_state_submit_config(const esp_dss_config_t *config);
esp_err_t system_state_get_persistent(nvs_param_t *out);
esp_err_t system_state_set_persistent(const nvs_param_t *persistent);
uint32_t system_state_encode(const system_state_snapshot_t *snapshot);
esp_err_t system_state_post(const system_event_t *event, TickType_t timeout);
BaseType_t system_state_post_from_isr(const system_event_t *event, BaseType_t *higher_priority_task_woken);
bool system_state_dispatch_command(const dss_ctr_t *command);
test_state_t system_state_get_test_state(void);
gps_state_t system_state_get_gps_state(void);
bool system_state_is_gps_initialized(void);
bool system_state_is_gps_initialized_from_isr(void);
/* Observe the existing GPS implementation without changing its time updates. */
void system_state_gps_pps_from_isr(void);
void system_state_gps_update(bool fix_valid, bool used_pps);
void system_state_gps_init_failed(void);
bool system_state_can_emit_tcp(void);
bool system_state_can_write_sd(void);
bool system_state_is_sd_full(void);
void system_state_set_sd_full(bool full);
bool system_state_is_sampling(void);
/* Calibration transitions are synchronous because gain and sampling changes
 * must invalidate a concurrent calibration before it can report success. */
bool system_state_calibration_begin(void);
bool system_state_calibration_complete(void);
void system_state_calibration_fail(void);
void system_state_calibration_invalidate(void);
bool system_state_is_time_valid(void);
void system_state_set_battery_mv(uint32_t mv);
void system_state_set_cpu_drift_mode(cpu_drift_mode_t mode);
cpu_drift_mode_t system_state_get_cpu_drift_mode(void);
uint32_t system_state_get_battery_mv(void);
void system_state_set_gps_info(const esp_dss_gps_t *gps);
void system_state_set_tpl0401_offset_wiper(uint8_t value);
void system_state_set_tpl1401_offset_position(uint8_t value);
esp_dss_uwb_status_t system_state_get_uwb_status(void);
bool system_state_is_wifi_connected(void);
bool system_state_is_tcp_enabled(void);
bool system_state_is_tcp_connected(void);
bool system_state_is_storage_enabled(void);
bool system_state_is_upload_enabled(void);
bool system_state_is_heartbeat_enabled(void);
void system_state_set_sd_file_transfer(bool active);
bool system_state_try_begin_sd_file_transfer(void);
void system_state_end_sd_file_transfer(void);
bool system_state_is_sd_file_transfer_active(void);
void system_state_set_upload_enabled(bool enabled);
void system_state_set_storage_enabled(bool enabled);

#endif
