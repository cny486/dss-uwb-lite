#ifndef IDF_COMPAT_TIMER_H
#define IDF_COMPAT_TIMER_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

typedef enum {
    TIMER_GROUP_0 = 0,
    TIMER_GROUP_1 = 1,
    TIMER_GROUP_MAX,
} timer_group_t;

typedef enum {
    TIMER_0 = 0,
    TIMER_1 = 1,
    TIMER_MAX,
} timer_idx_t;

typedef enum {
    TIMER_COUNT_DOWN = 0,
    TIMER_COUNT_UP = 1,
} timer_count_dir_t;

typedef enum {
    TIMER_PAUSE = 0,
    TIMER_START = 1,
} timer_start_t;

typedef enum {
    TIMER_ALARM_DIS = 0,
    TIMER_ALARM_EN = 1,
} timer_alarm_t;

typedef struct {
    uint32_t divider;
    timer_count_dir_t counter_dir;
    timer_start_t counter_en;
    timer_alarm_t alarm_en;
    bool auto_reload;
} timer_config_t;

typedef bool (*timer_isr_t)(void *args);

esp_err_t timer_init(timer_group_t group_num, timer_idx_t timer_num, const timer_config_t *config);
esp_err_t timer_set_counter_value(timer_group_t group_num, timer_idx_t timer_num, uint64_t load_val);
esp_err_t timer_set_alarm_value(timer_group_t group_num, timer_idx_t timer_num, uint64_t alarm_value);
esp_err_t timer_isr_callback_add(timer_group_t group_num, timer_idx_t timer_num, timer_isr_t isr_handler, void *args, int intr_alloc_flags);
esp_err_t timer_start(timer_group_t group_num, timer_idx_t timer_num);
esp_err_t timer_pause(timer_group_t group_num, timer_idx_t timer_num);

#endif