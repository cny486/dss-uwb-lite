#ifndef _SLEEP_H_
#define _SLEEP_H_

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_timer.h"
#include "device_status.h"

#define DSS_PERSISTENT_SLEEP_MIN_S 60U

/* Must run before NVS, networking, acquisition and normal RMT startup. */
void dss_boot_wake_check(void);

typedef enum {
    SLEEP_SM_IDLE = 0,
    SLEEP_SM_ARMED,
    SLEEP_SM_TRIGGERED,
    SLEEP_SM_ENTERING,
    SLEEP_SM_ERROR,
} sleep_sm_phase_t;

typedef struct {
    sleep_sm_phase_t phase;
    esp_timer_handle_t timer;
    bool timer_active;
    uint32_t sleep_after_s;
    uint32_t wakeup_after_s;
    int64_t timer_created_at_us;
    int64_t timer_trigger_at_us;
    int64_t expected_wakeup_at_us;
} dss_sleep_state_t;

void dss_2_sleep_light();

void dss_2_sleep_deep(uint32_t delay_before_sleep_s, uint32_t wakeup_after_sleep_s);

esp_err_t dss_sleep_state_apply(bool enable, uint32_t sleep_after_s,
                                uint32_t wakeup_after_s);
void dss_sleep_state_get(dss_sleep_state_t *out);
esp_err_t dss_sleep_state_get_snapshot(device_sleep_snapshot_t *out, TickType_t timeout);

#endif
