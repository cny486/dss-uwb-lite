#include "module_test.h"

#include <string.h>
#include <stdlib.h>

#include "esp_log.h"
#include "nvs_flash.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "ads1220.h"
#include "dss_str.h"
#include "net_utils_ls.h"
#include "sdcard.h"
#include "state_machine.h"

static const char *TAG = "module_test";
extern TCP_data_queue *tcp_outgoing_queue;
extern esp_dss_t dss;

typedef struct {
    uint32_t passed;
    uint32_t failed;
} test_report_t;

static void test_check(test_report_t *report, bool condition, const char *name)
{
    if (condition) {
        report->passed++;
        ESP_LOGI(TAG, "TEST PASS: %s", name);
    } else {
        report->failed++;
        ESP_LOGE(TAG, "TEST FAIL: %s", name);
    }
}

static bool wait_for_sampling_state(ads1220_session_state_t expected,
                                    uint32_t timeout_ms)
{
    const TickType_t started = xTaskGetTickCount();
    state_machine_snapshot_t snapshot;
    do {
        state_machine_get_snapshot(&snapshot);
        if (snapshot.sampling.state == expected) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    } while ((xTaskGetTickCount() - started) < pdMS_TO_TICKS(timeout_ms));
    return false;
}

static bool wait_for_storage_state(sd_state_t expected, uint32_t timeout_ms)
{
    const TickType_t started = xTaskGetTickCount();
    state_machine_snapshot_t snapshot;
    do {
        state_machine_get_snapshot(&snapshot);
        if (snapshot.storage.state == expected) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    } while ((xTaskGetTickCount() - started) < pdMS_TO_TICKS(timeout_ms));
    return false;
}

static bool wait_for_storage_mount(uint32_t timeout_ms)
{
    const TickType_t started = xTaskGetTickCount();
    state_machine_snapshot_t snapshot;
    do {
        state_machine_get_snapshot(&snapshot);
        if (snapshot.storage.mounted) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    } while ((xTaskGetTickCount() - started) < pdMS_TO_TICKS(timeout_ms));
    return false;
}

static bool wait_for_packet_count(uint32_t minimum, uint32_t timeout_ms)
{
    const TickType_t started = xTaskGetTickCount();
    state_machine_snapshot_t snapshot;
    do {
        state_machine_get_snapshot(&snapshot);
        if (snapshot.sampling.packet_count >= minimum) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    } while ((xTaskGetTickCount() - started) < pdMS_TO_TICKS(timeout_ms));
    return false;
}

static bool dispatch_and_wait(const dss_ctr_t *command, uint32_t delay_ms)
{
    if (!state_machine_dispatch_command(command)) {
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(delay_ms));
    return true;
}

static void test_storage_module(test_report_t *report)
{
    state_machine_snapshot_t snapshot;
    uint8_t *data;
    sd_write_request_t request;
    sd_file_entry_t entries[16];
    size_t file_count = 0;
    dss_ctr_t command;

    test_check(report, wait_for_storage_mount(5000), "SD mount");

    command = (dss_ctr_t){ .cmd = CMD_REC, .para = 1 };
    test_check(report, dispatch_and_wait(&command, 200) &&
               wait_for_storage_state(SD_STATE_WRITING, 1000) &&
               state_machine_can_write_sd(), "SD write enable");
    test_check(report, sdcard_refresh_info() == ESP_OK, "SD capacity refresh");

    command = (dss_ctr_t){ .cmd = CMD_REC, .para = 0 };
    test_check(report, dispatch_and_wait(&command, 200) &&
               wait_for_storage_state(SD_STATE_READY, 1000) &&
               !state_machine_can_write_sd(), "SD write disable");

    command = (dss_ctr_t){ .cmd = CMD_REC, .para = 1 };
    test_check(report, dispatch_and_wait(&command, 200) &&
               wait_for_storage_state(SD_STATE_WRITING, 1000) &&
               state_machine_can_write_sd(), "SD write re-enable");

    data = malloc(64);
    if (data != NULL) {
        memset(data, 0xA5, 64);
        request = (sd_write_request_t){ .data = data, .length = 64, .sequence = 0x54535431 };
        test_check(report, sdcard_enqueue_write(&request) == ESP_OK &&
                   sdcard_wait_until_idle(pdMS_TO_TICKS(3000)) == ESP_OK,
                   "SD queued packet write");
    } else {
        test_check(report, false, "SD queued packet allocation");
    }

    data = malloc(48 * 1024);
    test_check(report, data != NULL, "SD upload test data allocation");
    if (data != NULL) {
        memset(data, 0xA5, 48 * 1024);
        test_check(report,
                   sdcard_write_file("/sdcard/data/module_test_upload.bin", data, 48 * 1024) == ESP_OK,
                   "SD upload cancellation test file");
        free(data);
    }

    test_check(report, sdcard_list_files(entries, 16, &file_count) == ESP_OK &&
               file_count > 0, "SD file list and file sizes");

    /* The upload task is throttled in test mode, so cancellation is observable. */
    command = (dss_ctr_t){ .cmd = CMD_FILE, .para = SD_FILE_UPLOAD_ALL_PARAMETER };
    test_check(report, dispatch_and_wait(&command, 100) &&
               wait_for_storage_state(SD_STATE_UPLOADING, 5000),
               "SD upload start");

    command = (dss_ctr_t){ .cmd = CMD_FILE, .para = SD_FILE_EXIT_UPLOAD_PARAMETER };
    test_check(report, dispatch_and_wait(&command, 100) &&
               wait_for_storage_state(SD_STATE_WRITING, 5000),
               "SD upload cancel and write-state restore");

    state_machine_get_snapshot(&snapshot);
    ESP_LOGI(TAG, "SD summary: files=%lu free=%llu queue=%lu",
             (unsigned long)snapshot.storage.file_count,
             (unsigned long long)snapshot.storage.free_bytes,
             (unsigned long)snapshot.storage.queue_depth);
}

static void test_sampling_module(test_report_t *report)
{
    state_machine_snapshot_t snapshot;
    dss_ctr_t command;
    uint32_t target_rate;

    const esp_err_t init_result = ads1220_init();
    state_machine_post_sampling_initialized(init_result);
    test_check(report, init_result == ESP_OK, "ADS1220 initialize");
    test_check(report, wait_for_sampling_state(ADS1220_SESSION_IDLE, 1000),
               "ADS1220 initial idle state");

    command = (dss_ctr_t){ .cmd = CMD_DATA, .para = 1 };
    test_check(report, dispatch_and_wait(&command, 100) &&
               wait_for_sampling_state(ADS1220_SESSION_SAMPLING, 5000),
               "ADS1220 start sampling");
    test_check(report, wait_for_packet_count(2, 6000), "ADS1220 second packet generation");

    state_machine_get_snapshot(&snapshot);
    target_rate = snapshot.sampling.config.sample_rate_mode == 0 ? 1 : 0;
    command = (dss_ctr_t){ .cmd = CMD_SR, .para = target_rate };
    test_check(report, dispatch_and_wait(&command, 100) &&
               wait_for_sampling_state(ADS1220_SESSION_SAMPLING, 5000),
               "ADS1220 sample-rate reconfigure");

    command = (dss_ctr_t){ .cmd = CMD_GAIN, .para = (uint64_t)1 << 32 };
    test_check(report, dispatch_and_wait(&command, 100) &&
               wait_for_sampling_state(ADS1220_SESSION_SAMPLING, 5000),
               "ADS1220 internal gain reconfigure");

    command = (dss_ctr_t){ .cmd = CMD_DATA, .para = 0 };
    test_check(report, dispatch_and_wait(&command, 100) &&
               wait_for_sampling_state(ADS1220_SESSION_IDLE, 5000),
               "ADS1220 stop sampling");

    state_machine_get_snapshot(&snapshot);
    test_check(report, !snapshot.sampling.buffers_ready,
               "ADS1220 buffers released after stop");
}

static void module_test_task(void *arg)
{
    test_report_t report = {0};
    esp_err_t result;
    (void)arg;

    ESP_LOGW(TAG, "Hardware module test mode: use a disposable SD card.");
    result = nvs_flash_init();
    if (result == ESP_ERR_NVS_NO_FREE_PAGES || result == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        result = nvs_flash_init();
    }
    ESP_ERROR_CHECK(result);
    ESP_ERROR_CHECK(gpio_install_isr_service(0));

    init_TCP_data_queue(&tcp_outgoing_queue);
    state_machine_init();

    sdcard_module_init();

    test_storage_module(&report);
    test_sampling_module(&report);

    ESP_LOGI(TAG, "TEST SUMMARY: %lu passed, %lu failed",
             (unsigned long)report.passed, (unsigned long)report.failed);
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void module_test_main(void)
{
    BaseType_t created = xTaskCreatePinnedToCore(module_test_task, "module_test",
                                                  12288, NULL, 4, NULL, 0);
    if (created != pdPASS) {
        ESP_LOGE(TAG, "Unable to create module test task");
    }
}
