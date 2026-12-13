#ifndef DSS_CPU_DRIFT_H
#define DSS_CPU_DRIFT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    CPU_DRIFT_MODE_DISABLED = 0,
    CPU_DRIFT_MODE_UWB,
    CPU_DRIFT_MODE_RMT,
    CPU_DRIFT_MODE_UWB_AND_RMT,
} cpu_drift_mode_t;

typedef enum {
    CPU_DRIFT_SOURCE_UWB = 0,
    CPU_DRIFT_SOURCE_RMT,
    CPU_DRIFT_SOURCE_COUNT,
} cpu_drift_source_t;

#define CPU_DRIFT_HISTORY_SIZE 5

typedef struct {
    int64_t master_time_us;
    int64_t local_rx_time_us;
    int64_t sample_time_us;
    int64_t offset_us;
    uint32_t sequence;
} cpu_drift_sample_t;

typedef struct {
    bool valid;
    uint32_t epoch;
    uint32_t calculation_index;
    int64_t calculated_at_us;
    cpu_drift_sample_t previous_sample;
    cpu_drift_sample_t current_sample;
    int64_t master_delta_us;
    int64_t local_delta_us;
    int64_t offset_delta_us;
    double raw_drift_ppm;
    double filtered_drift_ppm;
} cpu_drift_result_t;

typedef struct {
    bool valid;
    bool stale;
    uint32_t epoch;
    cpu_drift_sample_t latest_sample;
    cpu_drift_sample_t previous_calc_sample;
    uint32_t received_sample_count;
    uint32_t calculated_count;
    bool has_previous_calc_sample;
    uint32_t samples_since_calculation;
    int64_t last_sample_time_us;
    int64_t last_calculated_time_us;
    double latest_raw_drift_ppm;
    double latest_filtered_drift_ppm;
    double drift_window_ppm[CPU_DRIFT_HISTORY_SIZE];
    uint8_t window_count;
    uint8_t window_index;
    cpu_drift_result_t history[CPU_DRIFT_HISTORY_SIZE];
    uint8_t history_count;
    uint8_t history_index;
} cpu_drift_chain_snapshot_t;

/* CDRF status wire format. All multi-byte fields are little-endian on the
 * ESP32 target; doubles are IEEE-754 binary64. */
typedef struct __attribute__((packed)) {
    int64_t master_time_us;
    int64_t local_rx_time_us;
    int64_t sample_time_us;
    int64_t offset_us;
    uint32_t sequence;
} cpu_drift_wire_sample_t;

typedef struct __attribute__((packed)) {
    uint8_t valid;
    uint8_t reserved[3];
    uint32_t epoch;
    uint32_t calculation_index;
    int64_t calculated_at_us;
    cpu_drift_wire_sample_t previous_sample;
    cpu_drift_wire_sample_t current_sample;
    int64_t master_delta_us;
    int64_t local_delta_us;
    int64_t offset_delta_us;
    double raw_drift_ppm;
    double filtered_drift_ppm;
} cpu_drift_wire_result_t;

typedef struct __attribute__((packed)) {
    uint8_t valid;
    uint8_t stale;
    uint8_t window_count;
    uint8_t history_count;
    uint8_t window_index;
    uint8_t history_index;
    uint8_t has_previous_calc_sample;
    uint8_t reserved;
    uint32_t epoch;
    uint32_t received_sample_count;
    uint32_t calculated_count;
    uint32_t samples_since_calculation;
    int64_t last_sample_time_us;
    int64_t last_calculated_time_us;
    double latest_raw_drift_ppm;
    double latest_filtered_drift_ppm;
    cpu_drift_wire_sample_t latest_sample;
    cpu_drift_wire_sample_t previous_calc_sample;
    double drift_window_ppm[CPU_DRIFT_HISTORY_SIZE];
    cpu_drift_wire_result_t history[CPU_DRIFT_HISTORY_SIZE];
} cpu_drift_wire_chain_t;

typedef struct __attribute__((packed)) {
    uint8_t magic[4];                 /* "CDRF" */
    uint16_t version;                 /* 1 */
    uint16_t total_length;
    int64_t captured_at_us;
    uint8_t mode;
    uint8_t preferred_source;         /* 0=UWB, 1=RMT, 0xff=none */
    uint16_t reserved;
    double uwb_minus_rmt_ppm;
    cpu_drift_wire_chain_t uwb;
    cpu_drift_wire_chain_t rmt;
} cpu_drift_status_packet_t;

void cpu_drift_init(void);
bool cpu_drift_submit(cpu_drift_source_t source, int64_t master_time_us,
                      int64_t local_rx_time_us);
bool cpu_drift_source_enabled(cpu_drift_source_t source);
void cpu_drift_get_chain(cpu_drift_source_t source,
                         cpu_drift_chain_snapshot_t *out);
double cpu_drift_get_preferred_ppm(void);
cpu_drift_source_t cpu_drift_get_preferred_source(void);
size_t cpu_drift_serialize_status(uint8_t *buffer, size_t capacity);

#endif
