//配置adc引脚，一定时间读取一次电压，推算电池电量
#include "adcvol.h"
#include "system_state.h"
#include <time.h>
#include <sys/time.h>
#include <errno.h>

//-----------------//
//-----全局变量-----//
//-----------------//
//adc_oneshot_unit_handle_t adc1_handle;

const static char *TAG = "adcvol";

//理解一下这个

//-----------------//
//-----外部变量-----//
//-----------------//
extern SemaphoreHandle_t sdcard_mutex;  // SD 卡互斥锁

//------------------//
//-----内部变量-----//
//-----------------//
static bool example_adc_calibration_init(adc_unit_t unit, adc_channel_t channel, adc_atten_t atten, adc_cali_handle_t *out_handle);
static SemaphoreHandle_t s_adc_lock;
static portMUX_TYPE s_adc_init_lock = portMUX_INITIALIZER_UNLOCKED;
static adc_oneshot_unit_handle_t s_adc_handle;
static adc_cali_handle_t s_adc_calibration;

static esp_err_t adcvol_read_sample(uint32_t *out_mv, int *out_raw,
                                   unsigned samples, TickType_t timeout)
{
    if (out_mv == NULL) return ESP_ERR_INVALID_ARG;
    TickType_t started = xTaskGetTickCount();
    /* Only mutex installation races; ADC creation is serialized by it. */
    portENTER_CRITICAL(&s_adc_init_lock);
    bool needs_lock = s_adc_lock == NULL;
    portEXIT_CRITICAL(&s_adc_init_lock);
    if (needs_lock) {
        SemaphoreHandle_t candidate = xSemaphoreCreateMutex();
        if (candidate == NULL) return ESP_ERR_NO_MEM;
        portENTER_CRITICAL(&s_adc_init_lock);
        if (s_adc_lock == NULL) { s_adc_lock = candidate; candidate = NULL; }
        portEXIT_CRITICAL(&s_adc_init_lock);
        if (candidate != NULL) vSemaphoreDelete(candidate);
    }
    TickType_t elapsed = xTaskGetTickCount() - started;
    if (elapsed >= timeout || xSemaphoreTake(s_adc_lock, timeout - elapsed) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    esp_err_t result = ESP_OK;
    if (s_adc_handle == NULL) {
        adc_oneshot_unit_init_cfg_t init = {.unit_id = ADC_UNIT_1};
        result = adc_oneshot_new_unit(&init, &s_adc_handle);
        if (result != ESP_OK) goto done;
        adc_oneshot_chan_cfg_t channel = {
            .atten = EXAMPLE_ADC_ATTEN, .bitwidth = ADC_BITWIDTH_DEFAULT};
        result = adc_oneshot_config_channel(s_adc_handle, EXAMPLE_ADC1_CHAN0, &channel);
        if (result != ESP_OK) goto done;
        if (!example_adc_calibration_init(ADC_UNIT_1, EXAMPLE_ADC1_CHAN0,
                                         EXAMPLE_ADC_ATTEN, &s_adc_calibration)) {
            result = ESP_ERR_NOT_SUPPORTED;
            goto done;
        }
    }
    uint64_t sum = 0;
    int raw = 0;
    for (unsigned i = 0; i < samples; ++i) {
        if (xTaskGetTickCount() - started >= timeout) { result = ESP_ERR_TIMEOUT; goto done; }
        int mv = 0;
        result = adc_oneshot_read(s_adc_handle, EXAMPLE_ADC1_CHAN0, &raw);
        if (result != ESP_OK) goto done;
        result = adc_cali_raw_to_voltage(s_adc_calibration, raw, &mv);
        if (result != ESP_OK || mv <= 0) {
            if (result == ESP_OK) result = ESP_ERR_INVALID_STATE;
            goto done;
        }
        sum += (uint32_t)mv;
        if (i + 1 < samples) {
            TickType_t delay = pdMS_TO_TICKS(100);
            TickType_t used = xTaskGetTickCount() - started;
            if (used >= timeout || timeout - used <= delay) { result = ESP_ERR_TIMEOUT; goto done; }
            vTaskDelay(delay);
        }
    }
    if (xTaskGetTickCount() - started >= timeout) { result = ESP_ERR_TIMEOUT; goto done; }
    *out_mv = (uint32_t)(sum / samples);
    if (out_raw != NULL) *out_raw = raw;
done:
    if (result != ESP_OK && s_adc_handle != NULL && s_adc_calibration == NULL) {
        (void)adc_oneshot_del_unit(s_adc_handle);
        s_adc_handle = NULL;
    }
    xSemaphoreGive(s_adc_lock);
    return result;
}

esp_err_t adcvol_read_battery_input_mv(uint32_t *out_mv, TickType_t timeout)
{
    return adcvol_read_sample(out_mv, NULL, 5, timeout);
}

//-----------------//
//-----主要函数-----//
//-----------------//

/**
 * @brief 每五分钟读取一次电池电压并保存到 SD 卡文件
 * 
 * 该任务会周期性读取 ADC 电压值，并将时间戳和电压值追加写入到
 * /sdcard/voltage_log.txt 文件中
 * 使用互斥锁保护 SD 卡写入操作
 * 
 * @param arg 任务参数（未使用）
 */
void read_battery_vol_to_sd_task(void *arg)
{
    ESP_LOGI(TAG, "Battery voltage logging task started");
    
    // SD 卡文件路径
    const char *log_file_path = "/sdcard/voltage_log.txt";
    int adc_raw_val = 0;
    int voltage_mv = 0;
    uint32_t sample_count = 0;

    while (1) {
        uint32_t measured_mv = 0;
        esp_err_t ret = adcvol_read_sample(&measured_mv, &adc_raw_val, 1,
                                          pdMS_TO_TICKS(1000));
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "ADC input voltage unavailable: %s", esp_err_to_name(ret));
            vTaskDelay(pdMS_TO_TICKS(300000));
            continue;
        }
        voltage_mv = (int)measured_mv;
        system_state_set_battery_mv(measured_mv);

        ESP_LOGI(TAG, "Sample #%lu - ADC Raw: %d, Voltage: %d mV", 
                 sample_count, adc_raw_val, voltage_mv);

        // 获取当前时间戳
        time_t now;
        struct tm timeinfo;
        time(&now);
        localtime_r(&now, &timeinfo);
        
        char time_str[64];
        strftime(time_str, sizeof(time_str), "%Y-%m-%d %H:%M:%S", &timeinfo);

        // 获取 SD 卡互斥锁后再进行文件操作
        if (xSemaphoreTake(sdcard_mutex, portMAX_DELAY)) {
            // 打开文件并追加写入
            FILE *f = fopen(log_file_path, "a");
            if (f == NULL) {
                ESP_LOGE(TAG, "Failed to open file for writing: %s", log_file_path);
                ESP_LOGE(TAG, "Error: %s", strerror(errno));
                xSemaphoreGive(sdcard_mutex);  // 释放互斥锁
            } else {
                // 写入格式：时间戳,样本编号,ADC原始值,电压值(mV)
                sdcard_is_writing = true;
                fprintf(f, "%s,%lu,%d,%d\n", time_str, sample_count, adc_raw_val, voltage_mv);
                fflush(f);
                fsync(fileno(f));
                sdcard_is_writing = false;
                fclose(f);
                
                ESP_LOGI(TAG, "Voltage logged to SD card: %s | %d mV", time_str, voltage_mv);
                
                xSemaphoreGive(sdcard_mutex);  // 释放互斥锁
            }
        } else {
            ESP_LOGE(TAG, "Failed to take sdcard_mutex");
        }

        sample_count++;
        
        // 延迟 5 分钟（300000 ms）
        vTaskDelay(pdMS_TO_TICKS(300000));
    }

    vTaskDelete(NULL);
}

//好像是每一秒读一次对应引脚电压
//我直接写成红外触发一次不就得了
void read_battery_vol_task(void)
{
    for (;;) {
        read_battery_vol();
        vTaskDelay(pdMS_TO_TICKS(300000));
    }
}

void read_battery_vol(void)
{
    uint32_t mv = 0;
    esp_err_t result = adcvol_read_battery_input_mv(&mv, pdMS_TO_TICKS(1000));
    if (result == ESP_OK) {
        system_state_set_battery_mv(mv);
        ESP_LOGI(TAG, "Average ADC input voltage: %lu mV", (unsigned long)mv);
    } else {
        ESP_LOGW(TAG, "ADC input voltage unavailable: %s", esp_err_to_name(result));
    }
}

//ADC校准
/*---------------------------------------------------------------
        ADC Calibration
---------------------------------------------------------------*/
static bool example_adc_calibration_init(adc_unit_t unit, adc_channel_t channel, adc_atten_t atten, adc_cali_handle_t *out_handle)
{
    adc_cali_handle_t handle = NULL;
    esp_err_t ret = ESP_FAIL;
    bool calibrated = false;

#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    if (!calibrated) {
        ESP_LOGI(TAG, "calibration scheme version is %s", "Curve Fitting");
        adc_cali_curve_fitting_config_t cali_config = {
            .unit_id = unit,
            .chan = channel,
            .atten = atten,
            .bitwidth = ADC_BITWIDTH_DEFAULT,
        };
        ret = adc_cali_create_scheme_curve_fitting(&cali_config, &handle);
        if (ret == ESP_OK) {
            calibrated = true;
        }
    }
#endif

#if ADC_CALI_SCHEME_LINE_FITTING_SUPPORTED
    if (!calibrated) {
        ESP_LOGI(TAG, "calibration scheme version is %s", "Line Fitting");
        adc_cali_line_fitting_config_t cali_config = {
            .unit_id = unit,
            .atten = atten,
            .bitwidth = ADC_BITWIDTH_DEFAULT,
        };
        ret = adc_cali_create_scheme_line_fitting(&cali_config, &handle);
        if (ret == ESP_OK) {
            calibrated = true;
        }
    }
#endif

    *out_handle = handle;
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "Calibration Success");
    } else if (ret == ESP_ERR_NOT_SUPPORTED || !calibrated) {
        ESP_LOGW(TAG, "eFuse not burnt, skip software calibration");
    } else {
        ESP_LOGE(TAG, "Invalid arg or no memory");
    }

    return calibrated;
}

void adcvol_module_init(){
    xTaskCreatePinnedToCore(read_battery_vol_to_sd_task,"read_battery_vol_to_sd_task", 4096, NULL ,1, NULL, 0);
}
