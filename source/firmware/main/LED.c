#include "LED.h"
#include "system_state.h"

TaskHandle_t led_status_task_handle = NULL;
QueueHandle_t led_effect_queue = NULL;

static void led_flash_single(gpio_num_t led_pin, TickType_t on_time,
                             TickType_t off_time, int repeat_count)
{
    for (int i = 0; i < repeat_count; i++) {
        gpio_set_level(led_pin, 1);
        vTaskDelay(on_time);
        gpio_set_level(led_pin, 0);
        vTaskDelay(off_time);
    }
}

static void led_play_effect(led_effect_t effect)
{
    if (effect == LED_both_blink) {
        const TickType_t blink_duration = pdMS_TO_TICKS(3000);
        const TickType_t blink_interval = pdMS_TO_TICKS(200);
        TickType_t start_time = xTaskGetTickCount();
        int blink_level = 0;

        while ((xTaskGetTickCount() - start_time) < blink_duration) {
            blink_level = !blink_level;
            gpio_set_level(LED1, blink_level);
            gpio_set_level(LED2, blink_level);
            vTaskDelay(blink_interval);
        }

        gpio_set_level(LED1, 0);
        gpio_set_level(LED2, 0);
        return;
    }

    if (effect == LED1_triple_blink) {
        led_flash_single(LED1, pdMS_TO_TICKS(200), pdMS_TO_TICKS(200), 3);
        return;
    }

    if (effect == LED1_fast_triple_blink) {
        led_flash_single(LED1, pdMS_TO_TICKS(100), pdMS_TO_TICKS(100), 3);
        return;
    }

    if (effect == LED2_triple_blink) {
        led_flash_single(LED2, pdMS_TO_TICKS(200), pdMS_TO_TICKS(200), 3);
        return;
    }

    if (effect == LED2_fast_triple_blink) {
        led_flash_single(LED2, pdMS_TO_TICKS(100), pdMS_TO_TICKS(100), 3);
        return;
    }

    gpio_set_level(LED2, 1);
    vTaskDelay(pdMS_TO_TICKS(500));
    if (effect == LEDE_KNOWN_OK) {
        led_flash_single(LED2, pdMS_TO_TICKS(200), pdMS_TO_TICKS(200), 3);
    } else if (effect == LEDE_KNOWN_FAIL) {
        gpio_set_level(LED2, 0);
        vTaskDelay(pdMS_TO_TICKS(100));
    } else if (effect == LEDE_UNKNOWN) {
        gpio_set_level(LED2, 1);
        vTaskDelay(pdMS_TO_TICKS(100));
        gpio_set_level(LED2, 0);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

static void led_status_task(void *arg)
{
    const TickType_t blink_fast = pdMS_TO_TICKS(200);
    const TickType_t blink_slow = pdMS_TO_TICKS(1000);
    const TickType_t sample_signature_period = pdMS_TO_TICKS(2000);
    const TickType_t sample_signature_off = pdMS_TO_TICKS(40);
    const TickType_t sample_signature_on = pdMS_TO_TICKS(60);
    int led1_level = 0;
    int led2_level = 0;

    gpio_reset_pin(LED1);
    gpio_set_direction(LED1, GPIO_MODE_OUTPUT);
    gpio_reset_pin(LED2);
    gpio_set_direction(LED2, GPIO_MODE_OUTPUT);

    led_effect_t effect;
    TickType_t led1_last_wake = xTaskGetTickCount();
    TickType_t led2_last_wake = led1_last_wake;
    TickType_t sample_signature_last = led1_last_wake;
    TickType_t sample_signature_mark = led1_last_wake;
    int sample_signature_stage = 0;

    while (1) {
        if (led_effect_queue && xQueueReceive(led_effect_queue, &effect, 0) == pdTRUE) {
            led_play_effect(effect);
            continue;
        }

        TickType_t now = xTaskGetTickCount();
        int out_led1_level;
        int out_led2_level;

        system_state_snapshot_t state;
        system_state_get_snapshot(&state);
        if (state.time == TIME_PPS_VALID) {
            led2_level = 1;
        } else if (state.time == TIME_NTP_VALID) {
            if (now - led2_last_wake >= blink_slow) {
                led2_last_wake = now;
                led2_level = !led2_level;
            }
        } else {
            led2_level = 0;
        }

        if (!system_state_is_wifi_connected()) {
            led1_level = 0;
        } else if (system_state_is_tcp_connected()) {
            led1_level = 1;
        } else if (!system_state_is_tcp_enabled()) {
            if (now - led1_last_wake >= blink_fast) {
                led1_last_wake = now;
                led1_level = !led1_level;
            }
        } else {
            if (now - led1_last_wake >= blink_slow) {
                led1_last_wake = now;
                led1_level = !led1_level;
            }
        }

        out_led1_level = led1_level;
        out_led2_level = led2_level;

        if (system_state_is_sampling()) {
            if (sample_signature_stage == 0 &&
                (now - sample_signature_last) >= sample_signature_period) {
                sample_signature_last = now;
                sample_signature_mark = now;
                sample_signature_stage = 1;
            }

            if (sample_signature_stage == 1) {
                out_led1_level = 0;
                out_led2_level = 0;
                if ((now - sample_signature_mark) >= sample_signature_off) {
                    sample_signature_mark = now;
                    sample_signature_stage = 2;
                }
            } else if (sample_signature_stage == 2) {
                out_led1_level = 1;
                out_led2_level = 1;
                if ((now - sample_signature_mark) >= sample_signature_on) {
                    sample_signature_stage = 0;
                }
            }
        } else {
            sample_signature_last = now;
            sample_signature_mark = now;
            sample_signature_stage = 0;
        }

        gpio_set_level(LED1, out_led1_level);
        gpio_set_level(LED2, out_led2_level);

        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

void LED_module_init(void)
{
    led_effect_queue = xQueueCreate(8, sizeof(led_effect_t));
    xTaskCreatePinnedToCore(led_status_task, "led_status", 3072, NULL, 1,
                            &led_status_task_handle, 0);
}

void LED_trigger_effect(led_effect_t effect)
{
    if (led_effect_queue != NULL) {
        (void)xQueueSend(led_effect_queue, &effect, 0);
    }
}
