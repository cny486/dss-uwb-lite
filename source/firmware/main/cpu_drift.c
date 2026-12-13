#include "cpu_drift.h"

#include <math.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "system_state.h"

#define CPU_DRIFT_QUEUE_LENGTH 16
#define CPU_DRIFT_CALCULATION_INTERVAL 10u
#define CPU_DRIFT_MAX_ABS_PPM 200.0

_Static_assert(sizeof(cpu_drift_wire_sample_t) == 36, "CDRF sample size changed");
_Static_assert(sizeof(cpu_drift_wire_result_t) == 132, "CDRF result size changed");
_Static_assert(sizeof(cpu_drift_wire_chain_t) == 828, "CDRF chain size changed");
_Static_assert(sizeof(cpu_drift_status_packet_t) == 1684, "CDRF packet size changed");

typedef struct {
    cpu_drift_source_t source;
    int64_t master_time_us;
    int64_t local_rx_time_us;
    int64_t submitted_at_us;
} cpu_drift_observation_t;

typedef struct {
    cpu_drift_chain_snapshot_t public;
} cpu_drift_chain_t;

static const char *TAG = "CPU_DRIFT";
static QueueHandle_t s_queue;
static SemaphoreHandle_t s_lock;
static cpu_drift_chain_t s_chains[CPU_DRIFT_SOURCE_COUNT];
static cpu_drift_mode_t s_last_mode = CPU_DRIFT_MODE_DISABLED;

static bool source_enabled_for_mode(cpu_drift_source_t source, cpu_drift_mode_t mode)
{
    return mode == CPU_DRIFT_MODE_UWB_AND_RMT ||
           (mode == CPU_DRIFT_MODE_UWB && source == CPU_DRIFT_SOURCE_UWB) ||
           (mode == CPU_DRIFT_MODE_RMT && source == CPU_DRIFT_SOURCE_RMT);
}

bool cpu_drift_source_enabled(cpu_drift_source_t source)
{
    return source < CPU_DRIFT_SOURCE_COUNT &&
           source_enabled_for_mode(source, system_state_get_cpu_drift_mode());
}

static void reset_chain(cpu_drift_chain_t *chain)
{
    uint32_t next_epoch = chain->public.epoch + 1;
    cpu_drift_result_t history[CPU_DRIFT_HISTORY_SIZE];
    uint8_t history_count = chain->public.history_count;
    uint8_t history_index = chain->public.history_index;
    memcpy(history, chain->public.history, sizeof(history));
    memset(chain, 0, sizeof(*chain));
    chain->public.epoch = next_epoch == 0 ? 1 : next_epoch;
    /* Mode transitions start a fresh calculation epoch but retain the last
     * completed results for diagnosis by the upper layer. */
    memcpy(chain->public.history, history, sizeof(history));
    chain->public.history_count = history_count;
    chain->public.history_index = history_index;
}

static void apply_mode(cpu_drift_mode_t mode)
{
    if (mode == s_last_mode) return;
    for (unsigned int i = 0; i < CPU_DRIFT_SOURCE_COUNT; ++i) {
        bool was_enabled = source_enabled_for_mode((cpu_drift_source_t)i, s_last_mode);
        bool is_enabled = source_enabled_for_mode((cpu_drift_source_t)i, mode);
        if (was_enabled != is_enabled) reset_chain(&s_chains[i]);
        s_chains[i].public.stale = !is_enabled;
    }
    s_last_mode = mode;
}

static double filtered_window_value(const cpu_drift_chain_t *chain)
{
    const cpu_drift_chain_snapshot_t *state = &chain->public;
    if (state->window_count < CPU_DRIFT_HISTORY_SIZE) return state->latest_raw_drift_ppm;

    double sum = state->drift_window_ppm[0];
    double min = sum;
    double max = sum;
    for (unsigned int i = 1; i < CPU_DRIFT_HISTORY_SIZE; ++i) {
        double value = state->drift_window_ppm[i];
        sum += value;
        if (value < min) min = value;
        if (value > max) max = value;
    }
    return (sum - min - max) / (CPU_DRIFT_HISTORY_SIZE - 2u);
}

static void process_observation(const cpu_drift_observation_t *observation)
{
    cpu_drift_chain_t *chain = &s_chains[observation->source];
    cpu_drift_chain_snapshot_t *state = &chain->public;
    cpu_drift_sample_t current = {
        .master_time_us = observation->master_time_us,
        .local_rx_time_us = observation->local_rx_time_us,
        .sample_time_us = observation->submitted_at_us,
        .offset_us = observation->master_time_us - observation->local_rx_time_us,
        .sequence = state->received_sample_count + 1,
    };

    state->latest_sample = current;
    state->last_sample_time_us = current.sample_time_us;
    state->received_sample_count++;
    state->stale = false;

    if (!state->has_previous_calc_sample) {
        state->previous_calc_sample = current;
        state->has_previous_calc_sample = true;
        return;
    }
    if (++state->samples_since_calculation < CPU_DRIFT_CALCULATION_INTERVAL) return;
    state->samples_since_calculation = 0;

    cpu_drift_sample_t previous = state->previous_calc_sample;
    int64_t local_delta = current.local_rx_time_us - previous.local_rx_time_us;
    int64_t master_delta = current.master_time_us - previous.master_time_us;
    int64_t offset_delta = current.offset_us - previous.offset_us;
    state->previous_calc_sample = current;

    if (local_delta <= 0 || master_delta <= 0) {
        ESP_LOGW(TAG, "drop source=%d invalid interval local=%lld master=%lld",
                 observation->source, (long long)local_delta, (long long)master_delta);
        return;
    }

    double raw_ppm = ((double)offset_delta / (double)local_delta) * 1000000.0;
    if (!isfinite(raw_ppm) || fabs(raw_ppm) > CPU_DRIFT_MAX_ABS_PPM) {
        ESP_LOGW(TAG, "drop source=%d raw drift %.6f ppm", observation->source, raw_ppm);
        return;
    }

    state->latest_raw_drift_ppm = raw_ppm;
    state->drift_window_ppm[state->window_index] = raw_ppm;
    state->window_index = (state->window_index + 1u) % CPU_DRIFT_HISTORY_SIZE;
    if (state->window_count < CPU_DRIFT_HISTORY_SIZE) state->window_count++;
    state->latest_filtered_drift_ppm = filtered_window_value(chain);
    state->valid = state->window_count == CPU_DRIFT_HISTORY_SIZE;
    state->last_calculated_time_us = esp_timer_get_time();
    state->calculated_count++;

    cpu_drift_result_t result = {
        .valid = true,
        .epoch = state->epoch,
        .calculation_index = state->calculated_count,
        .calculated_at_us = state->last_calculated_time_us,
        .previous_sample = previous,
        .current_sample = current,
        .master_delta_us = master_delta,
        .local_delta_us = local_delta,
        .offset_delta_us = offset_delta,
        .raw_drift_ppm = raw_ppm,
        .filtered_drift_ppm = state->latest_filtered_drift_ppm,
    };
    state->history[state->history_index] = result;
    state->history_index = (state->history_index + 1u) % CPU_DRIFT_HISTORY_SIZE;
    if (state->history_count < CPU_DRIFT_HISTORY_SIZE) state->history_count++;

    ESP_LOGI(TAG, "source=%d raw=%.6f ppm filtered=%.6f ppm interval=%lldus",
             observation->source, raw_ppm, state->latest_filtered_drift_ppm,
             (long long)local_delta);
}

static void cpu_drift_task(void *arg)
{
    (void)arg;
    cpu_drift_observation_t observation;
    for (;;) {
        cpu_drift_mode_t mode = system_state_get_cpu_drift_mode();
        xSemaphoreTake(s_lock, portMAX_DELAY);
        apply_mode(mode);
        xSemaphoreGive(s_lock);

        if (xQueueReceive(s_queue, &observation, pdMS_TO_TICKS(1000)) != pdTRUE) continue;
        mode = system_state_get_cpu_drift_mode();
        if (!source_enabled_for_mode(observation.source, mode)) continue;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        apply_mode(mode);
        process_observation(&observation);
        xSemaphoreGive(s_lock);
    }
}

void cpu_drift_init(void)
{
    if (s_queue != NULL) return;
    s_lock = xSemaphoreCreateMutex();
    s_queue = xQueueCreate(CPU_DRIFT_QUEUE_LENGTH, sizeof(cpu_drift_observation_t));
    configASSERT(s_lock != NULL && s_queue != NULL);
    s_last_mode = system_state_get_cpu_drift_mode();
    for (unsigned int i = 0; i < CPU_DRIFT_SOURCE_COUNT; ++i) {
        reset_chain(&s_chains[i]);
        s_chains[i].public.stale = !source_enabled_for_mode((cpu_drift_source_t)i, s_last_mode);
    }
    xTaskCreatePinnedToCore(cpu_drift_task, "cpu_drift", 4096, NULL, 2, NULL, 0);
}

bool cpu_drift_submit(cpu_drift_source_t source, int64_t master_time_us,
                      int64_t local_rx_time_us)
{
    if (s_queue == NULL || !cpu_drift_source_enabled(source)) return false;
    cpu_drift_observation_t observation = {
        .source = source,
        .master_time_us = master_time_us,
        .local_rx_time_us = local_rx_time_us,
        .submitted_at_us = esp_timer_get_time(),
    };
    return xQueueSend(s_queue, &observation, 0) == pdTRUE;
}

void cpu_drift_get_chain(cpu_drift_source_t source,
                         cpu_drift_chain_snapshot_t *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    if (source >= CPU_DRIFT_SOURCE_COUNT || s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_chains[source].public;
    xSemaphoreGive(s_lock);
}

cpu_drift_source_t cpu_drift_get_preferred_source(void)
{
    cpu_drift_chain_snapshot_t uwb;
    cpu_drift_chain_snapshot_t rmt;
    cpu_drift_get_chain(CPU_DRIFT_SOURCE_UWB, &uwb);
    cpu_drift_get_chain(CPU_DRIFT_SOURCE_RMT, &rmt);
    if (uwb.valid && !uwb.stale) return CPU_DRIFT_SOURCE_UWB;
    if (rmt.valid && !rmt.stale) return CPU_DRIFT_SOURCE_RMT;
    return CPU_DRIFT_SOURCE_COUNT;
}

static cpu_drift_wire_sample_t wire_sample(cpu_drift_sample_t sample)
{
    return (cpu_drift_wire_sample_t){
        .master_time_us = sample.master_time_us,
        .local_rx_time_us = sample.local_rx_time_us,
        .sample_time_us = sample.sample_time_us,
        .offset_us = sample.offset_us,
        .sequence = sample.sequence,
    };
}

static cpu_drift_wire_result_t wire_result(cpu_drift_result_t result)
{
    return (cpu_drift_wire_result_t){
        .valid = result.valid ? 1u : 0u,
        .epoch = result.epoch,
        .calculation_index = result.calculation_index,
        .calculated_at_us = result.calculated_at_us,
        .previous_sample = wire_sample(result.previous_sample),
        .current_sample = wire_sample(result.current_sample),
        .master_delta_us = result.master_delta_us,
        .local_delta_us = result.local_delta_us,
        .offset_delta_us = result.offset_delta_us,
        .raw_drift_ppm = result.raw_drift_ppm,
        .filtered_drift_ppm = result.filtered_drift_ppm,
    };
}

static cpu_drift_wire_chain_t wire_chain(cpu_drift_chain_snapshot_t chain)
{
    cpu_drift_wire_chain_t wire = {
        .valid = chain.valid ? 1u : 0u,
        .stale = chain.stale ? 1u : 0u,
        .window_count = chain.window_count,
        .history_count = chain.history_count,
        .window_index = chain.window_index,
        .history_index = chain.history_index,
        .has_previous_calc_sample = chain.has_previous_calc_sample ? 1u : 0u,
        .epoch = chain.epoch,
        .received_sample_count = chain.received_sample_count,
        .calculated_count = chain.calculated_count,
        .samples_since_calculation = chain.samples_since_calculation,
        .last_sample_time_us = chain.last_sample_time_us,
        .last_calculated_time_us = chain.last_calculated_time_us,
        .latest_raw_drift_ppm = chain.latest_raw_drift_ppm,
        .latest_filtered_drift_ppm = chain.latest_filtered_drift_ppm,
        .latest_sample = wire_sample(chain.latest_sample),
        .previous_calc_sample = wire_sample(chain.previous_calc_sample),
    };
    memcpy(wire.drift_window_ppm, chain.drift_window_ppm, sizeof(wire.drift_window_ppm));
    for (unsigned int i = 0; i < CPU_DRIFT_HISTORY_SIZE; ++i) {
        wire.history[i] = wire_result(chain.history[i]);
    }
    return wire;
}

size_t cpu_drift_serialize_status(uint8_t *buffer, size_t capacity)
{
    if (buffer == NULL || capacity < sizeof(cpu_drift_status_packet_t)) return 0;
    cpu_drift_chain_snapshot_t uwb;
    cpu_drift_chain_snapshot_t rmt;
    cpu_drift_get_chain(CPU_DRIFT_SOURCE_UWB, &uwb);
    cpu_drift_get_chain(CPU_DRIFT_SOURCE_RMT, &rmt);
    cpu_drift_source_t preferred = cpu_drift_get_preferred_source();
    cpu_drift_status_packet_t packet = {
        .magic = {'C', 'D', 'R', 'F'},
        .version = 1,
        .total_length = sizeof(cpu_drift_status_packet_t),
        .captured_at_us = esp_timer_get_time(),
        .mode = (uint8_t)system_state_get_cpu_drift_mode(),
        .preferred_source = preferred < CPU_DRIFT_SOURCE_COUNT ? (uint8_t)preferred : 0xffu,
        .uwb_minus_rmt_ppm = uwb.latest_filtered_drift_ppm - rmt.latest_filtered_drift_ppm,
        .uwb = wire_chain(uwb),
        .rmt = wire_chain(rmt),
    };
    memcpy(buffer, &packet, sizeof(packet));
    return sizeof(packet);
}

double cpu_drift_get_preferred_ppm(void)
{
    cpu_drift_source_t source = cpu_drift_get_preferred_source();
    cpu_drift_chain_snapshot_t chain;
    if (source >= CPU_DRIFT_SOURCE_COUNT) return 0.0;
    cpu_drift_get_chain(source, &chain);
    return chain.latest_filtered_drift_ppm;
}
