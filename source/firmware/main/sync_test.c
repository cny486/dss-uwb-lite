#include "sync_test.h"

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "driver/gpio.h"
#include "gps.h"
#include "control.h"

extern int64_t time_offset;
extern int64_t last_pps_time;
extern int32_t last_pps_flag;

#define SYNC_TEST_QUEUE_LENGTH 8

static const char *TAG = "sync_test";
static QueueHandle_t s_sample_queue;
static volatile bool s_enabled;

static void sync_test_task(void *arg)
{
    sync_test_sample_t sample;
    (void)arg;

    while (xQueueReceive(s_sample_queue, &sample, portMAX_DELAY) == pdTRUE) {
        send_sync_test_sample_to_tcp(&sample);
    }
}

void sync_test_init(void)
{
    if (s_sample_queue != NULL) {
        return;
    }

    s_sample_queue = xQueueCreate(SYNC_TEST_QUEUE_LENGTH, sizeof(sync_test_sample_t));
    configASSERT(s_sample_queue != NULL);
    xTaskCreatePinnedToCore(sync_test_task, "sync_test", 3072, NULL, 3, NULL, 0);
}

void sync_test_set_enabled(bool enabled)
{
    s_enabled = enabled;
    if (enabled) {
        /* This configures GPSPPS as a rising-edge input the first time and
         * re-enables it on subsequent entries into SYNC_TEST. */
        pps_gpio_init();
        ESP_LOGI(TAG, "SYNC_TEST enabled");
    } else {
        gpio_intr_disable(PPS_GPIO);
        ESP_LOGI(TAG, "SYNC_TEST disabled");
    }
}

void IRAM_ATTR sync_test_capture_from_isr(int64_t device_time_us)
{
    BaseType_t higher_priority_task_woken = pdFALSE;
    sync_test_sample_t sample;

    if (!s_enabled || s_sample_queue == NULL) {
        return;
    }

    sample.device_time_us = device_time_us;
    sample.time_offset_us = time_offset;
    sample.last_sync_source = last_pps_flag;
    sample.last_sync_time_us = last_pps_time;
    if (xQueueSendFromISR(s_sample_queue, &sample, &higher_priority_task_woken) != pdTRUE) {
        /* A full queue only drops this diagnostic sample; normal PPS timing
         * remains unaffected. */
        return;
    }
    if (higher_priority_task_woken) {
        portYIELD_FROM_ISR();
    }
}
