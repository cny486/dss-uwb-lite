#ifndef DSS_DEVICE_STATUS_H
#define DSS_DEVICE_STATUS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"

#define DEVICE_STATUS_V3_FRAME_SIZE 188U
#define DEVICE_STATUS_VALID_UUID       (1U << 0)
#define DEVICE_STATUS_VALID_VERSION    (1U << 1)
#define DEVICE_STATUS_VALID_BATTERY    (1U << 2)
#define DEVICE_STATUS_VALID_SYNC       (1U << 3)
#define DEVICE_STATUS_VALID_SLEEP      (1U << 4)
#define DEVICE_STATUS_VALID_NVS_SLEEP  (1U << 5)
#define DEVICE_STATUS_VALID_SD         (1U << 6)
#define DEVICE_STATUS_VALID_GAIN       (1U << 7)
#define DEVICE_STATUS_VALID_SAMPLE_RATE (1U << 8)
#define DEVICE_STATUS_VALID_GPS         (1U << 9)
#define DEVICE_STATUS_VALID_TIME_SOURCES (1U << 10)
#define DEVICE_STATUS_VALID_RMT          (1U << 11)
#define DEVICE_STATUS_VALID_UWB_BROADCAST (1U << 12)
#define DEVICE_STATUS_VALID_IR_WAKEUP     (1U << 13)

typedef struct {
    uint8_t source;
    int64_t unix_time_us;
} device_last_sync_t;

typedef struct {
    uint8_t phase;
    bool timer_active;
    uint32_t sleep_after_s;
    uint32_t wakeup_after_s;
    uint32_t remaining_s;
    int64_t snapshot_mono_us;
    int64_t trigger_at_us;
    int64_t created_at_us;
} device_sleep_snapshot_t;

typedef struct {
    uint32_t sleep_after_s;
    uint32_t wakeup_after_s;
} device_saved_sleep_t;

/* RAM snapshot, never copied directly to the wire. */
typedef struct {
    uint32_t valid_mask;
    uint8_t uuid[32];
    char firmware_version[32];
    uint32_t state_word;
    uint8_t ads1220_pga_gain;
    uint8_t tpl0401_gain_wiper;
    uint8_t tpl1401_gain_position;
    uint8_t tpl0401_offset_wiper;
    uint8_t tpl1401_offset_position;
    uint32_t battery_mv; /* Calibrated ADC input mV; no divider multiplier. */
    device_last_sync_t sync;
    device_sleep_snapshot_t sleep;
    device_saved_sleep_t saved_sleep;
    uint64_t sd_total_bytes;
    uint64_t sd_used_bytes;
    uint32_t sample_rate_hz;
    uint8_t gps_state;
    uint8_t gps_reason;
    uint8_t gps_flags;
    uint8_t time_source_mask;
    uint8_t rmt_state;
    bool uwb_time_broadcast_enabled;
    bool uwb_time_broadcast_active;
    bool ir_wakeup_enabled;
} device_status_v3_t;

esp_err_t device_info_init(void);
esp_err_t device_info_get_firmware_version(char out[32]);
esp_err_t device_status_init(void);
/* Partial snapshots return ESP_OK; inspect valid_mask for individual groups.
 * Total caller wait is capped at 1000 ms, including collector serialization. */
esp_err_t device_status_collect(device_status_v3_t *out, TickType_t timeout);
esp_err_t send_state_v3_to_tcp(uint32_t request_id);

#endif
