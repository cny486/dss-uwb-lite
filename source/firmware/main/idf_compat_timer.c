#include "idf_compat_timer.h"

#include "driver/gptimer.h"

typedef struct {
    gptimer_handle_t handle;
    timer_isr_t callback;
    void *callback_args;
    uint64_t alarm_value;
    bool auto_reload;
    bool alarm_enabled;
    bool enabled;
} compat_timer_ctx_t;

static compat_timer_ctx_t s_timers[TIMER_GROUP_MAX][TIMER_MAX];

static inline compat_timer_ctx_t *compat_timer_get_ctx(timer_group_t group_num, timer_idx_t timer_num)
{
    if (group_num < 0 || group_num >= TIMER_GROUP_MAX || timer_num < 0 || timer_num >= TIMER_MAX) {
        return NULL;
    }
    return &s_timers[group_num][timer_num];
}

static bool compat_timer_on_alarm_cb(gptimer_handle_t timer, const gptimer_alarm_event_data_t *edata, void *user_ctx)
{
    (void)timer;
    (void)edata;

    compat_timer_ctx_t *ctx = (compat_timer_ctx_t *)user_ctx;
    if (ctx == NULL || ctx->callback == NULL) {
        return false;
    }
    return ctx->callback(ctx->callback_args);
}

static esp_err_t compat_timer_apply_alarm(compat_timer_ctx_t *ctx)
{
    if (ctx == NULL || ctx->handle == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (!ctx->alarm_enabled) {
        return gptimer_set_alarm_action(ctx->handle, NULL);
    }

    gptimer_alarm_config_t alarm_config = {
        .reload_count = 0,
        .alarm_count = ctx->alarm_value,
        .flags.auto_reload_on_alarm = ctx->auto_reload,
    };
    return gptimer_set_alarm_action(ctx->handle, &alarm_config);
}

static esp_err_t compat_timer_destroy(compat_timer_ctx_t *ctx)
{
    if (ctx == NULL || ctx->handle == NULL) {
        return ESP_OK;
    }

    esp_err_t ret = gptimer_stop(ctx->handle);
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        return ret;
    }

    if (ctx->enabled) {
        ret = gptimer_disable(ctx->handle);
        if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
            return ret;
        }
    }

    ret = gptimer_del_timer(ctx->handle);
    if (ret != ESP_OK) {
        return ret;
    }

    ctx->handle = NULL;
    ctx->callback = NULL;
    ctx->callback_args = NULL;
    ctx->alarm_value = 0;
    ctx->auto_reload = false;
    ctx->alarm_enabled = false;
    ctx->enabled = false;
    return ESP_OK;
}

esp_err_t timer_init(timer_group_t group_num, timer_idx_t timer_num, const timer_config_t *config)
{
    compat_timer_ctx_t *ctx = compat_timer_get_ctx(group_num, timer_num);
    if (ctx == NULL || config == NULL || config->divider == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    ESP_ERROR_CHECK(compat_timer_destroy(ctx));

    gptimer_config_t timer_config = {
        .clk_src = GPTIMER_CLK_SRC_DEFAULT,
        .direction = (config->counter_dir == TIMER_COUNT_DOWN) ? GPTIMER_COUNT_DOWN : GPTIMER_COUNT_UP,
        .resolution_hz = 80000000UL / config->divider,
    };

    esp_err_t ret = gptimer_new_timer(&timer_config, &ctx->handle);
    if (ret != ESP_OK) {
        return ret;
    }

    ctx->auto_reload = config->auto_reload;
    ctx->alarm_enabled = (config->alarm_en == TIMER_ALARM_EN);
    return ESP_OK;
}

esp_err_t timer_set_counter_value(timer_group_t group_num, timer_idx_t timer_num, uint64_t load_val)
{
    compat_timer_ctx_t *ctx = compat_timer_get_ctx(group_num, timer_num);
    if (ctx == NULL || ctx->handle == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    return gptimer_set_raw_count(ctx->handle, load_val);
}

esp_err_t timer_set_alarm_value(timer_group_t group_num, timer_idx_t timer_num, uint64_t alarm_value)
{
    compat_timer_ctx_t *ctx = compat_timer_get_ctx(group_num, timer_num);
    if (ctx == NULL || ctx->handle == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    ctx->alarm_value = alarm_value;
    return compat_timer_apply_alarm(ctx);
}

esp_err_t timer_isr_callback_add(timer_group_t group_num, timer_idx_t timer_num, timer_isr_t isr_handler, void *args, int intr_alloc_flags)
{
    (void)intr_alloc_flags;

    compat_timer_ctx_t *ctx = compat_timer_get_ctx(group_num, timer_num);
    if (ctx == NULL || ctx->handle == NULL || isr_handler == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    ctx->callback = isr_handler;
    ctx->callback_args = args;

    gptimer_event_callbacks_t callbacks = {
        .on_alarm = compat_timer_on_alarm_cb,
    };
    return gptimer_register_event_callbacks(ctx->handle, &callbacks, ctx);
}

esp_err_t timer_start(timer_group_t group_num, timer_idx_t timer_num)
{
    compat_timer_ctx_t *ctx = compat_timer_get_ctx(group_num, timer_num);
    if (ctx == NULL || ctx->handle == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t ret = ESP_OK;
    if (!ctx->enabled) {
        ret = gptimer_enable(ctx->handle);
        if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
            return ret;
        }
        ctx->enabled = true;
    }

    ret = compat_timer_apply_alarm(ctx);
    if (ret != ESP_OK) {
        return ret;
    }

    ret = gptimer_start(ctx->handle);
    if (ret == ESP_ERR_INVALID_STATE) {
        return ESP_OK;
    }
    return ret;
}

esp_err_t timer_pause(timer_group_t group_num, timer_idx_t timer_num)
{
    compat_timer_ctx_t *ctx = compat_timer_get_ctx(group_num, timer_num);
    if (ctx == NULL || ctx->handle == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t ret = gptimer_stop(ctx->handle);
    if (ret == ESP_ERR_INVALID_STATE) {
        return ESP_OK;
    }
    return ret;
}