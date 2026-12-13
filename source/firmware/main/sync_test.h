#ifndef DSS_SYNC_TEST_H
#define DSS_SYNC_TEST_H

#include <stdint.h>
#include <stdbool.h>

/* A PPS snapshot is captured in the GPIO ISR and sent by a task. */
typedef struct {
    int64_t device_time_us;
    int64_t time_offset_us;
    int32_t last_sync_source;
    int64_t last_sync_time_us;
} sync_test_sample_t;

void sync_test_init(void);
void sync_test_set_enabled(bool enabled);
void sync_test_capture_from_isr(int64_t device_time_us);

#endif
