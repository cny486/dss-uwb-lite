/*
for distributed seismic sensor, the ESP32 will be used to read data from the ADC, and send the data to the server
developed by: Luyi Shen shenluyi@cug.edu.cn
*/
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_event.h"
#include "esp_log.h"
#include "nvs_flash.h"

#include "driver/gpio.h"

#include "net_utils_ls.h"
#include "declaration_of_paramters.h"
#include "sdcard.h"
#include "dss_str.h"
#include "control.h"
#include "nvs.h"
#include "constchar.h"
#include "adcvol.h"
#include "ads1220.h"
#include "OTA.h"
#include "LED.h"
#include "rmt.h"
#include "tpl0401a.h"
#include "sleep.h"
#include "uwb.h"
#include "uwb_dw1000.h"
#include "system_state.h"
#include "cpu_drift.h"
#include "sync_test.h"

static const char *TAG = "UWB_MAIN";

int sample_rate = 3300;
uint64_t timer_period = 2;
int64_t time_offset = 0;
uint8_t ack_num_recieved = 0;
int64_t last_pps_time = 0;
int32_t last_pps_flag = 0;

volatile int64_t sync_time_local = 0;

extern QueueHandle_t control_queue;
extern int sock;
extern SemaphoreHandle_t TCP_semaphore;
extern TCP_data_queue *tcp_incoming_queue;
extern TCP_data_queue *tcp_outgoing_queue;
extern QueueHandle_t sdcard_write_queue;
extern SemaphoreHandle_t sdcard_mutex;
extern uint8_t a1220_offset_value;
extern uint8_t a1220_gain_value;
extern esp_event_loop_handle_t dw1000_loop_handle;

const esp_event_base_t TCP_connection = "TCP_connection";
const esp_event_base_t TCP_queue_removal = "TCP_EVENT_QUEUE_REMOVE";
const esp_event_base_t seismic_data_rdy = "seismic_data_rdy";
const esp_event_base_t ISR_Timer = "ISR_Timer";
const char *payload = "Message from ESP32 ";

static esp_dss_config_t boot_config = {
        .config_tim = "0",
        .config_wifi_ssid = "cny486",
        .config_wifi_password = "X42d0791",
        .config_host_ip = "192.168.137.201",
        .config_host_port = PORT,
        .config_tri_mode = 0,
        .config_tri_num = 500,
        .config_record_num = 6,
        .config_sample_rate = 0,
        .data_mode = 2,
};
static nvs_param_t boot_persistent = {
        .flag = 0,
        .flag2 = 1,
        .flag3 = 6,
        .tpl_v1 = 64,
        .tpl_v2 = 128,
        .tpl_v3 = 64,
        .tpl_v4 = 64,
        .sleep_after_boot_s = 0,
        .wakeup_after_sleep_s = 0,
};
/* Temporary compatibility storage for the remaining legacy modules.  It is
 * deliberately isolated from boot defaults; migrated modules use only
 * system_state. */
esp_dss_t dss;

esp_dss_config_t default_cfg = {
    .config_tim = "0",
    .config_wifi_ssid = "cny486",
    .config_wifi_password = "X42d0791",
    .config_host_ip = "192.168.137.201",
    .config_host_port = PORT,
    .config_tri_mode = 0,
    .config_tri_num = 500,
    .config_record_num = 6,
    .config_sample_rate = 0,
    .data_mode = 2
};

TaskHandle_t gen_timing_pulse_handle = NULL;
TaskHandle_t adc_read_handle = NULL;
TaskHandle_t TCP_send_response_handle = NULL;
TaskHandle_t seismic_data_buffer_task_TCP_handle = NULL;
TaskHandle_t sdcard_write_zero_task_handle = NULL;
TaskHandle_t sdcard_write_task_handle = NULL;
TaskHandle_t tcp_reciever_handle = NULL;

static gpio_config_t io_conf = {
    .intr_type = GPIO_INTR_DISABLE,
    .mode = GPIO_MODE_OUTPUT,
    .pin_bit_mask = GPIO_OUTPUT_PIN_SEL,
    .pull_down_en = 0,
    .pull_up_en = 0
};

static gpio_config_t io_conf_input_6_8 = {
    .intr_type = GPIO_INTR_DISABLE,
    .mode = GPIO_MODE_OUTPUT,
    .pin_bit_mask = (1ULL << GPIO_NUM_6) | (1ULL << GPIO_NUM_8),
    .pull_down_en = GPIO_PULLDOWN_DISABLE,
    .pull_up_en = GPIO_PULLUP_DISABLE,
};

static void self_test_task(void *arg)
{
    const char *wifi_status;
    const char *uwb_status;
    const char *sd_status;

    vTaskDelay(pdMS_TO_TICKS(5000));

    system_state_snapshot_t state;
    system_state_get_snapshot(&state);
    wifi_status = system_state_is_wifi_connected() ? "连接" : "未连接";

    esp_log_level_set("adcvol", ESP_LOG_NONE);
    read_battery_vol();
    esp_log_level_set("adcvol", ESP_LOG_INFO);

    if (state.uwb == UWB_SM_IDLE || state.uwb == UWB_SM_TIME_SLAVE ||
        state.uwb == UWB_SM_TIME_MASTER) {
        uwb_status = "挂载成功";
    } else {
        uwb_status = "挂载失败";
    }

    if (state.storage != STORE_UNAVAILABLE) {
        sd_status = "挂载成功";
    } else {
        sd_status = "挂载失败";
    }

    printf("STEST WIFI:%s\n", wifi_status);
    printf("STEST SD:%s\n", sd_status);
    printf("STEST UWB:%s\n", uwb_status);
    printf("STEST BAT:%lumV\n", (unsigned long)system_state_get_battery_mv());

    vTaskDelete(NULL);
}

void app_main(void)
{
    dss_boot_wake_check();
    bool persistent_needs_save = false;
    // printf("Start of the program!\n");

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    nvs_open_check();
    nvs_read_uuid();
    uwb_dw1000_configure_boot_role(nvs_uuid_is_broadcast());
    esp_err_t persistent_err = load_params_from_nvs(&boot_persistent);
    if (persistent_err == ESP_OK) {
        if (!boot_persistent.flag2) {
            /* Legacy blobs stored tpl_v2=64 even though TPL1401 actually
             * started at 128, and did not contain the appended sleep fields. */
            boot_persistent.flag2 = true;
            boot_persistent.tpl_v2 = 128;
            boot_persistent.sleep_after_boot_s = 0;
            boot_persistent.wakeup_after_sleep_s = 0;
            persistent_needs_save = true;
        } else if (boot_persistent.sleep_after_boot_s > 0 &&
                   boot_persistent.sleep_after_boot_s < DSS_PERSISTENT_SLEEP_MIN_S) {
            ESP_LOGW(TAG, "Invalid persisted sleep delay %lu s; disabling automatic sleep",
                     (unsigned long)boot_persistent.sleep_after_boot_s);
            boot_persistent.sleep_after_boot_s = 0;
            boot_persistent.wakeup_after_sleep_s = 0;
            persistent_needs_save = true;
        }
    }
    dss.sd = 1;
    dss.oled = 1;
    dss.is_wifi_on = 1;
    dss.is_storage = 0;
    dss.is_sampling = 0;
    dss.ADC_type = ADS1220;
    dss.uwb_status = UWB_STATUS_DISABLED;
    dss.cfg = boot_config;
    dss.nvs_param = boot_persistent;
    init_TCP_data_queue(&tcp_outgoing_queue);

    gpio_config(&io_conf);
    gpio_set_level(PULSE_IO, 0);
    gpio_set_level(LED1, 1);
    gpio_set_level(PULSE_IO, 0);
    gpio_config(&io_conf_input_6_8);
    gpio_set_level(GPIO_NUM_6, 1);
    gpio_set_level(GPIO_NUM_8, 1);
    ESP_ERROR_CHECK(gpio_install_isr_service(0));

    control_module_init();
    system_state_init();
    system_state_bootstrap(&boot_config, &boot_persistent, false);
    if (persistent_needs_save) {
        esp_err_t save_err = save_params_to_nvs();
        if (save_err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to migrate persistent parameters: %s",
                     esp_err_to_name(save_err));
        }
    }
    sync_test_init();
    cpu_drift_init();
    esp_err_t status_err = device_status_init();
    if (status_err != ESP_OK) {
        ESP_LOGE(TAG, "Device status initialization failed: %s", esp_err_to_name(status_err));
    }
    sdcard_module_init();
    net_module_init();
    LED_module_init();
    rmt_module_init_v2();

    uwb_dw1000_init_per();
    register_dw1000_event_handler();
    esp_event_post_to(
        dw1000_loop_handle,
        DW1000_EVENT_BASE,
        RESET_AND_REINIT_DW1000,
        NULL,
        0,
        pdMS_TO_TICKS(10)
    );

    esp_err_t sleep_err = dss_sleep_state_apply(
        boot_persistent.sleep_after_boot_s != 0,
        boot_persistent.sleep_after_boot_s,
        boot_persistent.wakeup_after_sleep_s);
    if (sleep_err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to apply persistent sleep configuration: %s",
                 esp_err_to_name(sleep_err));
    }
    system_state_post(&(system_event_t){ .id = SYS_EVT_BOOT_COMPLETE, .result = ESP_OK }, 0);
    system_state_post(&(system_event_t){ .id = SYS_EVT_SELF_TEST_COMPLETE, .result = ESP_OK }, 0);

    xTaskCreatePinnedToCore(self_test_task, "self_test_task", 4096, NULL, 2, NULL, 0);

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}
