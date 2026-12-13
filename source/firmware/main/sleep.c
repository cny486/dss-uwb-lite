//休眠模式函数？
//把休眠逻辑整理一下
//初始化，纠偏，进入休眠
//触发，走唤醒流程，继续休眠
//唤醒流程：记录波形于sd卡中，（每次记录单独为一个文件），4g上传该文件
//注意要使用RTC引脚
//红外可能需要一个复原流程？还是说红外只用于
#include "esp_sleep.h"
#include "driver/rtc_io.h" // 需要包含这个头文件来配置RTC引脚
#include "esp_log.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/uart.h"
#include "rmt.h" // 包含头文件
#include "esp_timer.h" // 需要包含这个头文件用于计时
#include "sleep.h"
#include "nvs.h"
#include "esp_attr.h"
#include "esp_system.h"
#include "esp_rtc_time.h"

static const char *TAG = "SLEEP";
static dss_sleep_state_t s_sleep_state = {
    .phase = SLEEP_SM_IDLE,
};
static SemaphoreHandle_t s_sleep_state_lock = NULL;
static portMUX_TYPE s_sleep_init_lock = portMUX_INITIALIZER_UNLOCKED;

#define DSS_IR_DEEP_SLEEP_WAKEUP_GPIO EXAMPLE_IR_RX_GPIO_NUM
#define DSS_IR_WAKE_CONFIRM_MS 5000U
#define DSS_IR_FALSE_WAKE_LIMIT 3U
#define DSS_IR_BACKOFF_US (60ULL * 1000000ULL)
#define DSS_SLEEP_CONTEXT_MAGIC 0x44535357U
#define DSS_SLEEP_CONTEXT_VERSION 1U

typedef enum {
    WAKE_TIMER_NONE = 0,
    WAKE_TIMER_BUSINESS,
    WAKE_TIMER_IR_BACKOFF,
} wake_timer_role_t;

typedef struct {
    uint64_t business_deadline_us;
    uint32_t magic;
    uint32_t version;
    uint32_t ir_enabled;
    uint32_t false_wake_count;
    uint32_t timer_role;
    uint32_t checksum;
} sleep_rtc_context_t;

static RTC_DATA_ATTR sleep_rtc_context_t s_sleep_rtc;

/* Hash explicit fields, never structure padding. The context is only used
 * across deep sleep, not cold boot/software reset or an incompatible image. */
static uint32_t sleep_context_checksum(void)
{
    const uint32_t words[] = {
        (uint32_t)s_sleep_rtc.business_deadline_us,
        (uint32_t)(s_sleep_rtc.business_deadline_us >> 32),
        s_sleep_rtc.magic, s_sleep_rtc.version, s_sleep_rtc.ir_enabled,
        s_sleep_rtc.false_wake_count, s_sleep_rtc.timer_role,
    };
    uint32_t hash = 2166136261U;
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); ++i) {
        hash = (hash ^ words[i]) * 16777619U;
    }
    return hash;
}

static bool sleep_context_valid(void)
{
    return s_sleep_rtc.magic == DSS_SLEEP_CONTEXT_MAGIC &&
           s_sleep_rtc.version == DSS_SLEEP_CONTEXT_VERSION &&
           s_sleep_rtc.ir_enabled <= 1 &&
           s_sleep_rtc.false_wake_count <= DSS_IR_FALSE_WAKE_LIMIT &&
           s_sleep_rtc.timer_role <= WAKE_TIMER_IR_BACKOFF &&
           (s_sleep_rtc.timer_role != WAKE_TIMER_BUSINESS ||
            s_sleep_rtc.business_deadline_us != 0) &&
           s_sleep_rtc.checksum == sleep_context_checksum();
}

static bool business_wake_due(void)
{
    return s_sleep_rtc.business_deadline_us != 0 &&
           esp_rtc_get_time_us() >= s_sleep_rtc.business_deadline_us;
}

void dss_wake_task(); // Forward declaration

static esp_err_t enable_ir_deep_sleep_wakeup(void)
{
    gpio_num_t wakeup_gpio = DSS_IR_DEEP_SLEEP_WAKEUP_GPIO;

    ESP_RETURN_ON_ERROR(gpio_reset_pin(wakeup_gpio), TAG, "Reset IR GPIO failed");

    ESP_RETURN_ON_ERROR(rtc_gpio_init(wakeup_gpio), TAG, "初始化红外 RTC GPIO 失败");
    ESP_RETURN_ON_ERROR(rtc_gpio_set_direction(wakeup_gpio, RTC_GPIO_MODE_INPUT_ONLY), TAG, "配置红外 RTC GPIO 方向失败");
    ESP_RETURN_ON_ERROR(rtc_gpio_pullup_en(wakeup_gpio), TAG, "配置红外 RTC GPIO 上拉失败");
    ESP_RETURN_ON_ERROR(rtc_gpio_pulldown_dis(wakeup_gpio), TAG, "配置红外 RTC GPIO 下拉失败");

    return esp_sleep_enable_ext1_wakeup_io(1ULL << wakeup_gpio, ESP_EXT1_WAKEUP_ANY_LOW);
}

/* Require 30 ms continuously idle within a bounded 200 ms release window.
 * A single high sample between IR pulses must not count as a released key. */
static bool ir_input_is_idle(void)
{
    const gpio_config_t input = {
        .pin_bit_mask = 1ULL << DSS_IR_DEEP_SLEEP_WAKEUP_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    if (rtc_gpio_deinit(DSS_IR_DEEP_SLEEP_WAKEUP_GPIO) != ESP_OK ||
        gpio_config(&input) != ESP_OK) return false;
    int64_t stop_us = esp_timer_get_time() + 200000;
    int64_t high_since_us = 0;
    do {
        int64_t now_us = esp_timer_get_time();
        if (gpio_get_level(DSS_IR_DEEP_SLEEP_WAKEUP_GPIO)) {
            if (high_since_us == 0) high_since_us = now_us;
            if (now_us - high_since_us >= 30000) return true;
        } else {
            high_since_us = 0;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    } while (esp_timer_get_time() < stop_us);
    return false;
}

/* Returns only when the original business deadline has arrived. No normal
 * module is initialized on this path. Backoff RTC wakes only rearm this gate. */
static void resleep_unconfirmed_ir(bool force_backoff)
{
    for (;;) {
        if (business_wake_due()) return;
        esp_err_t err = esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
        if (err != ESP_OK) goto retry;

        bool ir_armed = false;
        if (s_sleep_rtc.ir_enabled && !force_backoff &&
            s_sleep_rtc.false_wake_count < DSS_IR_FALSE_WAKE_LIMIT && ir_input_is_idle()) {
            err = enable_ir_deep_sleep_wakeup();
            if (err == ESP_OK) {
                ir_armed = true;
            } else {
                ESP_LOGW(TAG, "Cannot rearm IR: %s; using RTC backoff", esp_err_to_name(err));
                rtc_gpio_deinit(DSS_IR_DEEP_SLEEP_WAKEUP_GPIO);
                err = esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
                if (err != ESP_OK) goto retry;
            }
        }
        ESP_LOGI(TAG, "Unconfirmed IR wake: count=%lu, IR=%s, business deadline=%llu us",
                 (unsigned long)s_sleep_rtc.false_wake_count, ir_armed ? "armed" : "backoff",
                 (unsigned long long)s_sleep_rtc.business_deadline_us);
        uart_wait_tx_idle_polling(CONFIG_ESP_CONSOLE_UART_NUM);

        /* Compute the remaining time after the GPIO release check and logs.
         * Never restart the original duration or promote a backoff to business. */
        uint64_t now_us = esp_rtc_get_time_us();
        if (s_sleep_rtc.business_deadline_us != 0 &&
            now_us >= s_sleep_rtc.business_deadline_us) return;
        uint64_t delay_us = s_sleep_rtc.business_deadline_us != 0
            ? s_sleep_rtc.business_deadline_us - now_us : 0;
        s_sleep_rtc.timer_role = delay_us ? WAKE_TIMER_BUSINESS : WAKE_TIMER_NONE;
        if (!ir_armed && (delay_us == 0 || delay_us > DSS_IR_BACKOFF_US)) {
            delay_us = DSS_IR_BACKOFF_US;
            s_sleep_rtc.timer_role = WAKE_TIMER_IR_BACKOFF;
        }
        if (delay_us != 0) {
            err = esp_sleep_enable_timer_wakeup(delay_us);
            if (err != ESP_OK) goto retry;
        }
        s_sleep_rtc.checksum = sleep_context_checksum();
        esp_deep_sleep_start();

retry:
        ESP_LOGE(TAG, "IR resleep configuration failed: %s; retrying", esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void dss_boot_wake_check(void)
{
    if (esp_reset_reason() != ESP_RST_DEEPSLEEP) {
        s_sleep_rtc = (sleep_rtc_context_t){0};
        return;
    }
    uint32_t causes = esp_sleep_get_wakeup_causes();
    uint64_t pins = esp_sleep_get_ext1_wakeup_status();
    bool valid = sleep_context_valid();
    bool timer_wake = (causes & BIT(ESP_SLEEP_WAKEUP_TIMER)) != 0;
    bool ir_wake = (causes & BIT(ESP_SLEEP_WAKEUP_EXT1)) != 0;

    /* Business RTC wins when both sources trigger. A backoff timer must never
     * grant this permission. Without a valid context, a simultaneous EXT1
     * trigger still requires confirmation; a timer-only wake keeps RTC behavior. */
    if ((valid && business_wake_due()) ||
        (timer_wake && ((valid && s_sleep_rtc.timer_role != WAKE_TIMER_IR_BACKOFF) ||
                        (!valid && !ir_wake)))) {
        ESP_LOGI(TAG, "Business RTC wake: continue normal boot");
        s_sleep_rtc = (sleep_rtc_context_t){0};
        return;
    }
    if (!ir_wake && !(valid && timer_wake && s_sleep_rtc.timer_role == WAKE_TIMER_IR_BACKOFF)) {
        s_sleep_rtc = (sleep_rtc_context_t){0};
        return;
    }
    if (!valid) {
        /* Do not bypass confirmation on EXT1 just because RTC data was lost.
         * The old temporary business deadline is unrecoverable; retain IR only. */
        ESP_LOGW(TAG, "Invalid sleep context: IR confirmation required; old RTC deadline unavailable");
        s_sleep_rtc = (sleep_rtc_context_t){
            .magic = DSS_SLEEP_CONTEXT_MAGIC,
            .version = DSS_SLEEP_CONTEXT_VERSION,
            .ir_enabled = 1,
        };
    }
    bool force_backoff = false;
    if (ir_wake) {
        ESP_LOGI(TAG, "EXT1 wake pins=0x%llx: waiting for key 9", (unsigned long long)pins);
        esp_err_t result = rmt_wait_nec_wake_command(CMD_NUM_9, DSS_IR_WAKE_CONFIRM_MS,
                                                     s_sleep_rtc.business_deadline_us);
        if (result == ESP_OK || business_wake_due()) {
            s_sleep_rtc = (sleep_rtc_context_t){0};
            return;
        }
        if (s_sleep_rtc.false_wake_count < DSS_IR_FALSE_WAKE_LIMIT) {
            ++s_sleep_rtc.false_wake_count;
        }
        force_backoff = result != ESP_ERR_TIMEOUT;
        ESP_LOGW(TAG, "IR wake not confirmed: %s", esp_err_to_name(result));
    } else {
        /* After one backoff interval, try the line again. Persistent low level
         * will select another backoff without starting a confirmation window. */
        s_sleep_rtc.false_wake_count = 0;
    }
    resleep_unconfirmed_ir(force_backoff);
    s_sleep_rtc = (sleep_rtc_context_t){0};
}

static esp_err_t ensure_sleep_state_lock(void)
{
    portENTER_CRITICAL(&s_sleep_init_lock);
    bool needs_lock = s_sleep_state_lock == NULL;
    portEXIT_CRITICAL(&s_sleep_init_lock);
    if (needs_lock) {
        SemaphoreHandle_t candidate = xSemaphoreCreateMutex();
        if (candidate == NULL) return ESP_ERR_NO_MEM;
        portENTER_CRITICAL(&s_sleep_init_lock);
        if (s_sleep_state_lock == NULL) { s_sleep_state_lock = candidate; candidate = NULL; }
        portEXIT_CRITICAL(&s_sleep_init_lock);
        if (candidate != NULL) vSemaphoreDelete(candidate);
    }
    return ESP_OK;
}

static void mark_sleep_state_error(void)
{
    if (s_sleep_state_lock == NULL) {
        return;
    }
    xSemaphoreTake(s_sleep_state_lock, portMAX_DELAY);
    s_sleep_state.phase = SLEEP_SM_ERROR;
    s_sleep_state.timer_active = false;
    xSemaphoreGive(s_sleep_state_lock);
}

static esp_err_t enter_deep_sleep_now(uint32_t wakeup_after_sleep_s)
{
    esp_err_t err;
    uint64_t wakeup_after_sleep_us = (uint64_t)wakeup_after_sleep_s * 1000000ULL;
    bool ir_wakeup_enabled = nvs_ir_wakeup_enabled();

    err = esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "清除已有唤醒源失败: %s", esp_err_to_name(err));
        return err;
    }

    if (wakeup_after_sleep_s > 0) {
        err = esp_sleep_enable_timer_wakeup(wakeup_after_sleep_us);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "配置 RTC 定时唤醒失败: %s", esp_err_to_name(err));
            return err;
        }
    }

    if (ir_wakeup_enabled) {
        rmt_suspend();
        err = enable_ir_deep_sleep_wakeup();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "配置 GPIO %d 红外唤醒失败: %s",
                     DSS_IR_DEEP_SLEEP_WAKEUP_GPIO,
                     esp_err_to_name(err));
            rtc_gpio_deinit(DSS_IR_DEEP_SLEEP_WAKEUP_GPIO);
            rmt_resume();
            esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
            return err;
        }
    }

    if (!ir_wakeup_enabled) {
        ESP_LOGI(TAG, "即将进入深度睡眠，红外 GPIO 唤醒已禁用，RTC 唤醒延迟为 %lu s（0 表示禁用）",
                 (unsigned long)wakeup_after_sleep_s);
    } else if (wakeup_after_sleep_s > 0) {
        ESP_LOGI(TAG,
                 "即将进入深度睡眠，%lu s 后由 RTC 定时器唤醒，或由 GPIO %d 红外低电平唤醒",
                 (unsigned long)wakeup_after_sleep_s,
                 DSS_IR_DEEP_SLEEP_WAKEUP_GPIO);
    } else {
        ESP_LOGI(TAG,
                 "即将进入深度睡眠，RTC 定时唤醒已禁用，仅由 GPIO %d 红外低电平唤醒",
                 DSS_IR_DEEP_SLEEP_WAKEUP_GPIO);
    }

    uart_wait_tx_idle_polling(CONFIG_ESP_CONSOLE_UART_NUM);
    s_sleep_rtc = (sleep_rtc_context_t){
        .business_deadline_us = wakeup_after_sleep_s > 0
            ? esp_rtc_get_time_us() + wakeup_after_sleep_us : 0,
        .magic = DSS_SLEEP_CONTEXT_MAGIC,
        .version = DSS_SLEEP_CONTEXT_VERSION,
        .ir_enabled = ir_wakeup_enabled,
        .timer_role = wakeup_after_sleep_s > 0 ? WAKE_TIMER_BUSINESS : WAKE_TIMER_NONE,
    };
    s_sleep_rtc.checksum = sleep_context_checksum();
    esp_deep_sleep_start();
    return ESP_OK;
}

static void deep_sleep_delay_timer_cb(void *arg)
{
    (void)arg;
    if (s_sleep_state_lock == NULL) {
        return;
    }

    xSemaphoreTake(s_sleep_state_lock, portMAX_DELAY);
    int64_t now_us = esp_timer_get_time();
    if (!s_sleep_state.timer_active || s_sleep_state.phase != SLEEP_SM_ARMED ||
        now_us < s_sleep_state.timer_trigger_at_us) {
        xSemaphoreGive(s_sleep_state_lock);
        return;
    }

    uint32_t wakeup_after_sleep_s = s_sleep_state.wakeup_after_s;
    s_sleep_state.timer_active = false;
    s_sleep_state.phase = SLEEP_SM_TRIGGERED;
    s_sleep_state.phase = SLEEP_SM_ENTERING;
    xSemaphoreGive(s_sleep_state_lock);

    esp_err_t err = enter_deep_sleep_now(wakeup_after_sleep_s);
    if (err != ESP_OK) {
        mark_sleep_state_error();
    }
}

esp_err_t dss_sleep_state_apply(bool enable, uint32_t sleep_after_s,
                                uint32_t wakeup_after_s)
{
    esp_err_t err = ensure_sleep_state_lock();
    if (err != ESP_OK) {
        return err;
    }

    xSemaphoreTake(s_sleep_state_lock, portMAX_DELAY);
    if (s_sleep_state.phase == SLEEP_SM_ENTERING) {
        xSemaphoreGive(s_sleep_state_lock);
        return ESP_ERR_INVALID_STATE;
    }

    if (s_sleep_state.timer != NULL) {
        err = esp_timer_stop(s_sleep_state.timer);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            s_sleep_state.phase = SLEEP_SM_ERROR;
            s_sleep_state.timer_active = false;
            xSemaphoreGive(s_sleep_state_lock);
            return err;
        }
    }

    s_sleep_state.timer_active = false;
    s_sleep_state.sleep_after_s = sleep_after_s;
    s_sleep_state.wakeup_after_s = wakeup_after_s;
    s_sleep_state.timer_created_at_us = 0;
    s_sleep_state.timer_trigger_at_us = 0;
    s_sleep_state.expected_wakeup_at_us = 0;

    if (!enable) {
        s_sleep_state.phase = SLEEP_SM_IDLE;
        xSemaphoreGive(s_sleep_state_lock);
        ESP_LOGI(TAG, "自动深度睡眠定时器已禁用");
        return ESP_OK;
    }

    int64_t now_us = esp_timer_get_time();
    uint64_t sleep_delay_us = (uint64_t)sleep_after_s * 1000000ULL;
    uint64_t wakeup_delay_us = (uint64_t)wakeup_after_s * 1000000ULL;
    s_sleep_state.timer_created_at_us = now_us;
    s_sleep_state.timer_trigger_at_us = now_us + (int64_t)sleep_delay_us;
    s_sleep_state.expected_wakeup_at_us = wakeup_after_s > 0
        ? s_sleep_state.timer_trigger_at_us + (int64_t)wakeup_delay_us
        : 0;

    if (sleep_after_s == 0) {
        s_sleep_state.phase = SLEEP_SM_TRIGGERED;
        s_sleep_state.phase = SLEEP_SM_ENTERING;
        xSemaphoreGive(s_sleep_state_lock);
        err = enter_deep_sleep_now(wakeup_after_s);
        if (err != ESP_OK) {
            mark_sleep_state_error();
        }
        return err;
    }

    if (s_sleep_state.timer == NULL) {
        esp_timer_create_args_t timer_args = {
            .callback = deep_sleep_delay_timer_cb,
            .arg = NULL,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "deep_sleep_delay",
            .skip_unhandled_events = true,
        };
        err = esp_timer_create(&timer_args, &s_sleep_state.timer);
        if (err != ESP_OK) {
            s_sleep_state.phase = SLEEP_SM_ERROR;
            xSemaphoreGive(s_sleep_state_lock);
            return err;
        }
    }

    err = esp_timer_start_once(s_sleep_state.timer, sleep_delay_us);
    if (err != ESP_OK) {
        s_sleep_state.phase = SLEEP_SM_ERROR;
        xSemaphoreGive(s_sleep_state_lock);
        return err;
    }

    s_sleep_state.timer_active = true;
    s_sleep_state.phase = SLEEP_SM_ARMED;
    xSemaphoreGive(s_sleep_state_lock);

    ESP_LOGI(TAG, "%lu s 后进入深度睡眠，RTC 唤醒延迟为 %lu s",
             (unsigned long)sleep_after_s,
             (unsigned long)wakeup_after_s);
    return ESP_OK;
}

void dss_sleep_state_get(dss_sleep_state_t *out)
{
    if (out == NULL) {
        return;
    }
    if (ensure_sleep_state_lock() != ESP_OK) {
        *out = (dss_sleep_state_t){ .phase = SLEEP_SM_ERROR };
        return;
    }

    xSemaphoreTake(s_sleep_state_lock, portMAX_DELAY);
    *out = s_sleep_state;
    xSemaphoreGive(s_sleep_state_lock);
}

esp_err_t dss_sleep_state_get_snapshot(device_sleep_snapshot_t *out, TickType_t timeout)
{
    if (out == NULL) return ESP_ERR_INVALID_ARG;
    esp_err_t result = ensure_sleep_state_lock();
    if (result != ESP_OK) return result;
    if (xSemaphoreTake(s_sleep_state_lock, timeout) != pdTRUE) return ESP_ERR_TIMEOUT;
    int64_t now = esp_timer_get_time();
    int64_t remaining = s_sleep_state.timer_trigger_at_us > now
        ? s_sleep_state.timer_trigger_at_us - now : 0;
    *out = (device_sleep_snapshot_t){
        .phase = (uint8_t)s_sleep_state.phase,
        .timer_active = s_sleep_state.timer_active,
        .sleep_after_s = s_sleep_state.sleep_after_s,
        .wakeup_after_s = s_sleep_state.wakeup_after_s,
        .remaining_s = s_sleep_state.timer_active
            ? (uint32_t)((remaining + 999999) / 1000000) : 0,
        .snapshot_mono_us = now,
        .trigger_at_us = s_sleep_state.timer_trigger_at_us,
        .created_at_us = s_sleep_state.timer_created_at_us,
    };
    xSemaphoreGive(s_sleep_state_lock);
    return ESP_OK;
}

void dss_2_sleep_light(){
    // 1. 暂停 RMT 模块，释放 GPIO 5
    rmt_suspend();

    // 2. 强制重置 GPIO 5，清除 RTC/RMT 残留配置
    gpio_reset_pin(GPIO_NUM_14);

    // 3. 配置 RTC IO (必须使用 RTC 函数)
    // EXT1 唤醒使用的是 RTC 通道，不经过数字 GPIO 矩阵，因此不会触发 CPU 中断
    rtc_gpio_init(GPIO_NUM_14);
    rtc_gpio_set_direction(GPIO_NUM_14, RTC_GPIO_MODE_INPUT_ONLY);
    rtc_gpio_pulldown_en(GPIO_NUM_14);       // 启用 RTC 内部上拉
    rtc_gpio_pullup_dis(GPIO_NUM_14);    // 禁用下拉

    // 4. 配置 EXT1 唤醒
    // 1ULL << 5 表示选择 GPIO 5
    // ESP_EXT1_WAKEUP_ANY_LOW: 只要引脚变低就唤醒
    esp_err_t err = esp_sleep_enable_ext1_wakeup(1ULL << GPIO_NUM_14, ESP_EXT1_WAKEUP_ANY_HIGH);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "配置 EXT1 唤醒失败: %s", esp_err_to_name(err));
    }

    // [加固] 确保 RTC 外设在浅睡眠中开启，保证 EXT1 逻辑正常工作
    esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);

    ESP_LOGI(TAG, "即将进入浅睡眠 (Light Sleep)... 使用 EXT1 监听 GPIO 14 低电平");
    esp_send_to_edge(KEY_STA,CMD_BAT,1,END_EST);
    
    
    // 确保日志打印完成
    uart_wait_tx_idle_polling(CONFIG_ESP_CONSOLE_UART_NUM);

    // 5. 进入浅睡眠
    esp_light_sleep_start();
    //esp_deep_sleep_start();//进入深度睡眠

    // -------------------------------------------------------
    // 唤醒后
    // -------------------------------------------------------
    
    // 6. 打印唤醒原因
    esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
    ESP_LOGI(TAG, "已唤醒! 唤醒原因: %d (EXT1应为 %d)", cause, ESP_SLEEP_WAKEUP_EXT1);

    // 7. 恢复现场
    // [关键] 释放 RTC 控制，交还给数字矩阵
    rtc_gpio_deinit(GPIO_NUM_14);
    
    // 恢复 RMT 功能
    rmt_resume();

    ESP_LOGI(TAG, "继续执行后续逻辑...");
    
    // 执行唤醒后的业务逻辑
    dss_wake_task();
}

void dss_2_sleep_deep(uint32_t delay_before_sleep_s, uint32_t wakeup_after_sleep_s){
    esp_err_t err = dss_sleep_state_apply(true, delay_before_sleep_s,
                                          wakeup_after_sleep_s);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "设置深度睡眠失败: %s", esp_err_to_name(err));
    }
}


//唤醒后的流程
//启用ADC
//记录数据
//上传刚刚记录的数据
void dss_wake_task(){
    ESP_LOGI(TAG, "执行唤醒任务：记录数据并上传...");
    esp_send_to_edge(KEY_STA,CMD_BAT,0,END_EST);
    
    // 你的业务逻辑：
    // 1. 启用ADC采集
    // 2. 记录波形到SD卡
    // 3. 4G上传
    
    // 任务完成后，如果需要再次休眠，可以在主循环中再次调用 dss_2_sleep()
}
