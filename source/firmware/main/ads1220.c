/*
* - 初始化ads1220spi资源
* - 控制ads1220的寄存器指令
* - 数据存储的缓冲区分配和清除
* - 开始采样和停止采样
*
*
*
*/



#include "ads1220.h"
#include "esp_log.h"
#include "tpl0401a.h"
#include "system_state.h"
#include "cpu_drift.h"
#include <string.h>
#include <stdatomic.h>
#include "freertos/semphr.h"

#ifdef ESP_TIMER_ISR
#define ADS1220_TIMER_DISPATCH_METHOD ESP_TIMER_ISR
#define ADS1220_EVENT_GROUP_SET_BITS(group, bits) xEventGroupSetBitsFromISR((group), (bits), &xHigherPriorityTaskWoken)
#else
#define ADS1220_TIMER_DISPATCH_METHOD ESP_TIMER_TASK
#define ADS1220_EVENT_GROUP_SET_BITS(group, bits) xEventGroupSetBits((group), (bits))
#endif

#define RX0_BIT BIT0
#define RX1_BIT BIT1
#define CLB_BIT BIT2
#define CONVERT_IDLE_BIT BIT3
#define rx0_BIT RX0_BIT
#define rx1_BIT RX1_BIT

static const char *TAG = "ADS1220";
static void ads1220_calibrate_to_target(void);
static esp_err_t ads1220_calibrate_stage2(int64_t diff);
static atomic_bool s_stage2_calibration_requested;
static atomic_bool s_stage2_calibration_only;
static bool s_triggered;
/* Hardware state is synchronous; queued system events may still describe the
 * previous session during stop/start or configuration changes. */
static atomic_bool s_sampling_running;
static atomic_bool s_sampling_initialized;
static atomic_bool s_packet_routing_enabled;
static atomic_uint s_packet_workers;
static SemaphoreHandle_t s_sampling_lock;

bool ads1220_is_sampling(void)
{
    return atomic_load(&s_sampling_running);
}
static esp_dss_config_t ads1220_config_snapshot(void)
{
    esp_dss_config_t config = {0};
    (void)system_state_get_config(&config);
    return config;
}

static spi_device_handle_t ads1220_handle;
//------------------//
//-----全局变量-----//
//-----------------//
uint8_t *a1220_buffer_0;
uint8_t *a1220_buffer_1;
uint32_t dts_1220;          //数据总长度 （代写：根据不同预设adc修改上传任务和sd卡写入任务的长度）
int sps;                    //40,90,,180,35,0,660,1200,2000
TaskHandle_t ss_1220_task_t;
TaskHandle_t single_convert_1220_task_t;
TaskHandle_t per_period_1220_task_t;
EventGroupHandle_t a1220_event_group_t;
//弄两个全局枚举体，根据这两个枚举体做以下操作 spi初始化 -> 双缓申请 -> 配置寄存器0和寄存器1 -> 
ads_1220_gain gain = ADS1220_GAIN_1;
ads_1220_dr dr = ADS1220_DR_1000_2000;
int ads1220_sps;
int ads1220_dts;

extern int64_t last_pps_time;
extern int32_t last_pps_flag;
extern char data_write_path[64];
extern bool change_file;

static int convert_num_t;
esp_timer_handle_t periodic_timer_t;

extern uint32_t adc_dts;
//------------------//
//-----内部变量-----//
//-----------------//
static uint64_t data_time_stamp;        //时间戳
static uint32_t packet_time = 1000;     //打包时间
static uint8_t float_num = 24;          //单个数据长度
static int sps_1220;                    //采样率
static int time_period = 1;                 //1 second for pack
static uint32_t cn;             //一次打包中转换次数
static int last_file_hour = -1;
static bool buffer_num = 0;
static int convert_num = 0;
static int convert_num_clb = 0;
// 自动纠偏相关
static int64_t a1220_total_result = 0;     // 累加和
static int64_t a1220_average_result = 0;  // 平均值
static int64_t a1220_target_code = 0;  // 目标码值，可按需要调整
/* Self-test uses a separate window after the final offset write, without
 * changing the mean used by calibration and trigger detection. */
#define ADS1220_SELF_TEST_SAMPLES 100
#define ADS1220_SELF_TEST_SETTLE_MS 100
static portMUX_TYPE s_self_test_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_self_test_generation;
static int64_t s_self_test_sum;
static int64_t s_self_test_average;
static unsigned s_self_test_count;
static TickType_t s_self_test_settle_start;
static bool s_self_test_settling;
static bool s_self_test_valid;

static void ads1220_collect_self_test_sample(int64_t value, uint32_t generation)
{
    TickType_t now = xTaskGetTickCount();
    portENTER_CRITICAL(&s_self_test_lock);
    if (generation == s_self_test_generation && !s_self_test_valid) {
        if (!s_self_test_settling) {
            s_self_test_settle_start = now;
            s_self_test_settling = true;
        } else if (now - s_self_test_settle_start >=
                   pdMS_TO_TICKS(ADS1220_SELF_TEST_SETTLE_MS)) {
            s_self_test_sum += value;
            if (++s_self_test_count == ADS1220_SELF_TEST_SAMPLES) {
                s_self_test_average = s_self_test_sum / ADS1220_SELF_TEST_SAMPLES;
                s_self_test_valid = true;
            }
        }
    }
    portEXIT_CRITICAL(&s_self_test_lock);
}

uint8_t a1220_gain_value = 64;
uint8_t a1220_offset_value = 127;    // 偏移电位计当前值(0~127)
static spi_transaction_t t = {0};              //传输结构体
#ifdef ESP_TIMER_ISR
static BaseType_t xHigherPriorityTaskWoken = pdFALSE;
#endif

static int64_t result;
static gpio_config_t io_conf = {
    .pin_bit_mask = 1ULL << ADS1220_CS_PIN,
    .mode = GPIO_MODE_OUTPUT,          
    .pull_up_en = 1,                    
    .pull_down_en = 0,                   
    .intr_type = GPIO_INTR_DISABLE      
};                                      //gpio配置用结构体

static gpio_config_t io_conf_0 = {
    .pin_bit_mask = 1ULL << ADS1220_DRDY_PIN,
    .mode = GPIO_MODE_INPUT,          
    .pull_up_en = 1,                    
    .pull_down_en = 0,                   
    .intr_type = GPIO_INTR_NEGEDGE      
};

//Drdy引脚中断
static void IRAM_ATTR gpio_isr_handler(void* arg)
{
    BaseType_t higher_priority_task_woken = pdFALSE;
    if (atomic_load_explicit(&s_sampling_running, memory_order_relaxed) &&
        single_convert_1220_task_t != NULL) {
        xTaskNotifyFromISR(single_convert_1220_task_t, 0, eNoAction,
                           &higher_priority_task_woken);
        if (higher_priority_task_woken == pdTRUE) {
            portYIELD_FROM_ISR();
        }
    }
}

//ads读取函数
int32_t ads1220_read_data()
{
    uint8_t cmd = ADS1220_CMD_RDATA;
    uint8_t rx_data[3] = {0};

    // 1. 先发送 RDATA 命令
    spi_transaction_t t_cmd = {
        .length = 8,
        .tx_buffer = &cmd,
        .rx_buffer = NULL,
    };
    spi_device_transmit(ads1220_handle, &t_cmd);

    // 2. 再通过 dummy clock 读出 3 字节数据
    spi_transaction_t t_data = {
        .length = 8 * 3,
        .tx_buffer = NULL,
        .rx_buffer = rx_data,
    };
    spi_device_transmit(ads1220_handle, &t_data);

    // 拼接24位结果（未做补码扩展）
    int32_t raw24 = ((int32_t)rx_data[0] << 16) |
                    ((int32_t)rx_data[1] << 8)  |
                    ((int32_t)rx_data[2]);

    // 打印补码转换前的原始24位结果
    printf("ADS1220 raw24: 0x%06lX (bytes: %02X %02X %02X)\n",
           (unsigned long)(raw24 & 0x00FFFFFF),
           rx_data[0], rx_data[1], rx_data[2]);

    int32_t result = raw24;

    // ADS1220 输出为补码格式 → 转换成32位有符号值
    if (result & 0x800000)
        result |= 0xFF000000;

    return result;
}

//ads1220单次读取任务
//稍作改写可以作为连续采样的任务
//我想想，怎么操作，中断中convert_num + 1,达到采样率时cn清零并打包该缓冲区
void ss_1220_task(void *arg){
    int32_t read_buf;

    while(1){
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    read_buf = ads1220_read_data();
    printf("read adc:%ld\n",read_buf);
    }

}

//------------------//
//-----外部变量-----//
//-----------------//
extern int64_t time_offset;                 //offset 
extern TCP_data_queue *tcp_incoming_queue;  //tcp输出
extern TCP_data_queue *tcp_outgoing_queue;  //tcp输入
extern QueueHandle_t sdcard_write_queue;
extern uint8_t UUID[32];

static int ads1220_get_turbo_sps(ads_1220_dr rate)
{
    switch (rate) {
        case ADS1220_DR_1000_2000:
            return 2000;
        case ADS1220_DR_600_1200:
            return 1200;
        case ADS1220_DR_330_660:
            return 660;
        case ADS1220_DR_175_350:
            return 350;
        case ADS1220_DR_90_180:
            return 180;
        case ADS1220_DR_45_90:
            return 90;
        case ADS1220_DR_20_40:
            return 40;
        default:
            return 2000;
    }
}

static bool ads1220_parse_sample_rate(uint64_t para, ads_1220_dr *out_dr, int *out_mode, int *out_sps)
{
    ads_1220_dr parsed_dr;
    int parsed_mode;
    int parsed_sps;

    switch (para) {
        case 0:
        case 2000:
            parsed_dr = ADS1220_DR_1000_2000;
            parsed_mode = 0;
            parsed_sps = 2000;
            break;
        case 1:
        case 1200:
            parsed_dr = ADS1220_DR_600_1200;
            parsed_mode = 1;
            parsed_sps = 1200;
            break;
        case 2:
        case 660:
            parsed_dr = ADS1220_DR_330_660;
            parsed_mode = 2;
            parsed_sps = 660;
            break;
        case 3:
        case 350:
            parsed_dr = ADS1220_DR_175_350;
            parsed_mode = 3;
            parsed_sps = 350;
            break;
        case 4:
        case 180:
            parsed_dr = ADS1220_DR_90_180;
            parsed_mode = 4;
            parsed_sps = 180;
            break;
        case 5:
        case 90:
            parsed_dr = ADS1220_DR_45_90;
            parsed_mode = 5;
            parsed_sps = 90;
            break;
        case 6:
        case 40:
            parsed_dr = ADS1220_DR_20_40;
            parsed_mode = 6;
            parsed_sps = 40;
            break;
        default:
            return false;
    }

    if (out_dr != NULL) {
        *out_dr = parsed_dr;
    }
    if (out_mode != NULL) {
        *out_mode = parsed_mode;
    }
    if (out_sps != NULL) {
        *out_sps = parsed_sps;
    }
    return true;
}

//ads1220 双缓 初始化
esp_err_t ads1220_buffer_init(){
    sps_1220 = ads1220_get_turbo_sps(dr);
    if (a1220_buffer_0 != NULL) {
        free(a1220_buffer_0);
        a1220_buffer_0 = NULL;
    }
    if (a1220_buffer_1 != NULL) {
        free(a1220_buffer_1);
        a1220_buffer_1 = NULL;
    }

//printf("1\n");
    cn = sps_1220 * time_period;

    switch(ads1220_config_snapshot().data_mode){
        case 0:
            dts_1220 = cn * 3 + 59;
            break;
        case 2:
            dts_1220 = cn * 3 + 80;
            break;
        default:
            printf("data mode error! use DAT0\n");
            dts_1220 = cn * 3 + 59;
            break;
    }
    adc_dts = dts_1220;
    a1220_buffer_0 = (uint8_t *)spi_bus_dma_memory_alloc(SPI2_HOST,dts_1220,0);
    a1220_buffer_1 = (uint8_t *)spi_bus_dma_memory_alloc(SPI2_HOST,dts_1220,0);
    
    if (!a1220_buffer_0 || !a1220_buffer_1) {
        ESP_LOGE(TAG, "DMA buffer alloc failed!");
        ads1220_buffer_deinit();
        return ESP_ERR_NO_MEM;
    }

    t.length = 24;
    t.tx_buffer = NULL;     // 合法指针
    t.rx_buffer = a1220_buffer_0; // 先用0

    return ESP_OK;

}
void ads1220_buffer_deinit(){
    free(a1220_buffer_0);
    free(a1220_buffer_1);
    a1220_buffer_0 = NULL;
    a1220_buffer_1 = NULL;
    t.rx_buffer = NULL;
}

void check_hour(uint64_t d_time_stamp_t)
{
    time_t now = (time_t)(d_time_stamp_t / 1000000ULL);
    struct tm timeinfo;

    localtime_r(&now, &timeinfo);
    if (last_file_hour != -1 && timeinfo.tm_hour != last_file_hour) {
        snprintf(data_write_path, sizeof(data_write_path),
                 "/sdcard/data/%04d%02d%02d%02d.bin",
                 timeinfo.tm_year + 1900,
                 timeinfo.tm_mon + 1,
                 timeinfo.tm_mday,
                 timeinfo.tm_hour);
        change_file = true;
    }
    last_file_hour = timeinfo.tm_hour;
}

void change_sample_rate(uint64_t para)
{
    bool was_sampling = ads1220_is_sampling();
    ads_1220_dr new_dr;
    int new_mode;
    int new_sps;

    if (!ads1220_parse_sample_rate(para, &new_dr, &new_mode, &new_sps)) {
        ESP_LOGE(TAG, "Unsupported ADS1220 sample-rate request: %llu",
                 (unsigned long long)para);
        return;
    }

    esp_dss_config_t config = ads1220_config_snapshot();
    config.config_sample_rate = new_mode;
    system_state_submit_config(&config);
    if (new_dr == dr) {
        ESP_LOGI(TAG, "ADS1220 sample rate unchanged, turbo %d SPS (mode %d)", new_sps, new_mode);
        return;
    }

    if (was_sampling) {
        ads1220_stop_sample();
    }

    dr = new_dr;
    sps_1220 = new_sps;
    ESP_LOGI(TAG, "ADS1220 sample rate updated via register, turbo %d SPS (mode %d)", new_sps, new_mode);

    if (!was_sampling && ads1220_handle != NULL) {
        reset_1220();
        vTaskDelay(pdMS_TO_TICKS(10));
        set_1220(gain, dr);
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    if (was_sampling) {
        ads1220_start_sample();
    }
}

void calibrate_1220_task(void *arg){
    
    while(1){
        /*
        if(s_calibration_complete){
            //已调平，自删除任务
            vTaskDelete(NULL);
        }
            */
        ////等待平均值计算完毕
        xEventGroupWaitBits(a1220_event_group_t, CLB_BIT, true, pdFALSE, portMAX_DELAY); 
        /* A newer reference setting needs a fresh window, not this mean. */
        if (!ads1220_is_sampling() || atomic_load(&s_stage2_calibration_requested)) {
            a1220_total_result = 0;
            convert_num_clb = 0;
            continue;
        }
        // 在这里做平均值计算与自动纠偏
        if (!system_state_calibration_begin()) {
            continue;
        }
        a1220_average_result = a1220_total_result / 100;
        a1220_total_result = 0;
        /* The calibration routine updates the system state only after it has
         * verified that the final potentiometer write succeeded. */
        if (atomic_load(&s_stage2_calibration_only)) {
            if (ads1220_calibrate_stage2(a1220_average_result - a1220_target_code) == ESP_OK) {
                (void)system_state_calibration_complete();
            } else {
                /* Keep failures on the stage-two path; do not move stage one. */
                system_state_calibration_fail();
            }
        } else {
            ads1220_calibrate_to_target();
        }
        convert_num_clb = 0;
                
    }

}

//ads1220 spi 初始化
esp_err_t ads1220_spi_init(){
    //初始化spi总线
    spi_bus_config_t bus = {
        .mosi_io_num = ADS1220_MOSI_PIN,
        .miso_io_num = ADS1220_MISO_PIN,
        .sclk_io_num = ADS1220_SCLK_PIN,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        //.intr_flags = 1,
    };

    spi_device_interface_config_t ads1220 = {
        .clock_speed_hz = 20 * 1000 * 1000,   // 
        .mode = 1,                            // SPI mode 1
        .spics_io_num = ADS1220_CS_PIN,
        .queue_size = 1,
        //.post_cb = spi_post_trans_cb
    };

    //初始化启用DMA
    esp_err_t ret = spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO);//这里用dma可以正常使用吗
    if (ret != ESP_OK) {
        return ret;
    }

    ret = spi_bus_add_device(SPI2_HOST, &ads1220, &ads1220_handle);
    if (ret != ESP_OK) {
        return ret;
    }

    ret = gpio_config(&io_conf);
    if (ret != ESP_OK) {
        return ret;
    }

    ret = gpio_config(&io_conf_0);
    if (ret != ESP_OK) {
        return ret;
    }

    /* Register DRDY only after the SPI handle, DMA buffers and consumer task
     * are all ready. ads1220_init()/ads1220_start_sample() own that step. */
    return ESP_OK;
}



//reset命令，写入0000 011x
void reset_1220(){

    uint8_t cmd = ADS1220_CMD_RESET;

    spi_transaction_t t = {
        .length = 8,
        .tx_buffer = &cmd,
        .rx_buffer = NULL,
    };

    spi_device_transmit(ads1220_handle, &t);

    convert_num = 0;//后续优化？

}

//配置为单次模式
//我意识到，所以不需要配置寄存器，直接reset并读取即可
void set_1220_ss(){

    uint8_t tx_buf[3];

    tx_buf[0] = 0x41;
    tx_buf[1] = 0x00;
    tx_buf[2] = 0x00;
    spi_transaction_t t = {
        .length = 8 * 3,
        .tx_buffer = &tx_buf,
        .rx_buffer = NULL,
    };

    spi_device_transmit(ads1220_handle, &t);

}

void start_1220(){

   uint8_t cmd = ADS1220_CMD_START;//0000 100x

   spi_transaction_t t = {
        .length = 8,
        .tx_buffer = &cmd,
        .rx_buffer = NULL,
    };

    spi_device_transmit(ads1220_handle, &t);
    printf("start 1220!\n");
}

//采样率
//增益
//连续采样
//调用该函数前需reset？
//当前默认 连续采样 turbo模式
void set_1220(ads_1220_gain gain, ads_1220_dr dr){

    uint8_t tx_buf[4];

    //配置寄存器
    tx_buf[0] = 0x42;//set
    tx_buf[1] = 0b00000000;
    tx_buf[1] |= gain << 1;
    tx_buf[2] = 0b00010100;
    tx_buf[2] |= dr << 5;//test
    tx_buf[3] = 0b01000000;//设置为外部标准电压
    //tx_buf[3] = 

    spi_transaction_t t = {
        .length = 8 * 4,
        .tx_buffer = tx_buf,
        .rx_buffer = NULL,
    };

    esp_err_t ret = spi_device_transmit(ads1220_handle, &t);
    if (ret == ESP_OK)
        ESP_LOGI("ADS1220", "Configuration sent: GAIN=%d, DR=%d, turbo_sps=%d", gain, dr, ads1220_get_turbo_sps(dr));
    else
        ESP_LOGE("ADS1220", "SPI transmit failed: %s", esp_err_to_name(ret));
}



void pack_data_1220_0(){

    uint64_t d_time_stamp_t;

    //uint32_t packet_time;

    //data_time_stamp = esp_timer_get_time();

    //ESP_LOGI("DATA", "packtime: %lld", data_time_stamp);
    //ESP_LOGI("DATA", "convert num: %d", convert_num_t);


    d_time_stamp_t =  data_time_stamp + time_offset;

    check_hour(d_time_stamp_t);//检查是否跨秒


    esp_dss_config_t config = ads1220_config_snapshot();
    switch(config.data_mode){
        case 0:
            a1220_buffer_0[0] = (uint8_t)DAT_header[0]; 
            a1220_buffer_0[1] = (uint8_t)DAT_header[1]; 
            a1220_buffer_0[2] = (uint8_t)DAT_header[2]; 
            memcpy(&a1220_buffer_0[3], &UUID, 32);
            memcpy(&a1220_buffer_0[35], &dts_1220, 4);
            memcpy(&a1220_buffer_0[39], &d_time_stamp_t, 8);
            memcpy(&a1220_buffer_0[47], &packet_time, 4);
            memcpy(&a1220_buffer_0[51], &convert_num_t, 4);
            a1220_buffer_0[55] = float_num;
            memcpy(&a1220_buffer_0[dts_1220 - 3], &EOF_ender, 3);
            break;
        case 2:
            memcpy(&a1220_buffer_0[0], DAT2_header, 4);
            memcpy(&a1220_buffer_0[4], &UUID, 32);
            memcpy(&a1220_buffer_0[36], &dts_1220, 4);
            memcpy(&a1220_buffer_0[40], &d_time_stamp_t, 8);
            memcpy(&a1220_buffer_0[48], &last_pps_time, 8);
            memcpy(&a1220_buffer_0[56], &last_pps_flag, 4);
            double cpu_drift_ppm = cpu_drift_get_preferred_ppm();
            memcpy(&a1220_buffer_0[60], &cpu_drift_ppm, sizeof(cpu_drift_ppm));
            memcpy(&a1220_buffer_0[68], &packet_time, 4);
            memcpy(&a1220_buffer_0[72], &convert_num_t, 4);
            a1220_buffer_0[76] = float_num;
            memcpy(&a1220_buffer_0[dts_1220 - 3], &EOF_ender, 3);
            break;
        default:
            printf("pack_data_1220_0: unknown data_mode %d\n", config.data_mode);
            break;
    }
}

void pack_data_1220_1(){

    uint64_t d_time_stamp_t;

    //uint32_t packet_time;

    //data_time_stamp = esp_timer_get_time();
    //ESP_LOGI("DATA", "packtime: %lld", data_time_stamp);
    //ESP_LOGI("DATA", "convert num: %d", convert_num_t);

    d_time_stamp_t =  data_time_stamp + time_offset;

    check_hour(d_time_stamp_t);//检查是否跨秒

    //packet_time = cn/2;//2000cn = 0.1s = 1000ms

    //uint8_t float_num;

    //printf();

    //uint16_t triggered_times_t = cn;//这里暂时给一个固定值

    esp_dss_config_t config = ads1220_config_snapshot();
    switch(config.data_mode){
        case 0:
            a1220_buffer_1[0] = (uint8_t)DAT_header[0]; 
            a1220_buffer_1[1] = (uint8_t)DAT_header[1]; 
            a1220_buffer_1[2] = (uint8_t)DAT_header[2]; 
            memcpy(&a1220_buffer_1[3], &UUID, 32);
            memcpy(&a1220_buffer_1[35], &dts_1220, 4);
            memcpy(&a1220_buffer_1[39], &d_time_stamp_t, 8);
            memcpy(&a1220_buffer_1[47], &packet_time, 4);
            memcpy(&a1220_buffer_1[51], &convert_num_t, 4);
            a1220_buffer_1[55] = float_num;
            memcpy(&a1220_buffer_1[dts_1220 - 3], &EOF_ender, 3);
            break;
        case 2:
            memcpy(&a1220_buffer_1[0], DAT2_header, 4);
            memcpy(&a1220_buffer_1[4], &UUID, 32);
            memcpy(&a1220_buffer_1[36], &dts_1220, 4);
            memcpy(&a1220_buffer_1[40], &d_time_stamp_t, 8);
            memcpy(&a1220_buffer_1[48], &last_pps_time, 8);
            memcpy(&a1220_buffer_1[56], &last_pps_flag, 4);
            double cpu_drift_ppm = cpu_drift_get_preferred_ppm();
            memcpy(&a1220_buffer_1[60], &cpu_drift_ppm, sizeof(cpu_drift_ppm));
            memcpy(&a1220_buffer_1[68], &packet_time, 4);
            memcpy(&a1220_buffer_1[72], &convert_num_t, 4);
            a1220_buffer_1[76] = float_num;
            memcpy(&a1220_buffer_1[dts_1220 - 3], &EOF_ender, 3);
            break;
        default:
            printf("pack_data_1220_1: unknown data_mode %d\n", config.data_mode);
            break;
    }
}
static int64_t result_buf;

// 单次转换任务：仅负责采样填充双缓，不做平均与校准
void single_convert_1220_task(void *arg){
    size_t offset;
    size_t payload_start;
    while(1){
        xTaskNotifyWait(0x00, 0x00, NULL, portMAX_DELAY);

        if (!atomic_load_explicit(&s_sampling_running,
                                  memory_order_acquire)) {
            xEventGroupSetBits(a1220_event_group_t, CONVERT_IDLE_BIT);
            continue;
        }

        payload_start = (ads1220_config_snapshot().data_mode == 2) ? 77 : 56;
        offset = payload_start + convert_num * 3;
        if (a1220_buffer_0 == NULL || a1220_buffer_1 == NULL ||
            offset + 3 > dts_1220) {
            ESP_LOGE(TAG, "Invalid ADS1220 DMA target: offset=%u size=%u",
                     (unsigned)offset, (unsigned)dts_1220);
            continue;
        }
        if(!buffer_num){
            t.rx_buffer = a1220_buffer_0 + offset;
        }else{
            t.rx_buffer = a1220_buffer_1 + offset;
        }
        convert_num++;
        

        /* A conversion crossing a calibration transition must not enter the
         * post-calibration window. Invalidation also cancels in-flight reads. */
        portENTER_CRITICAL(&s_self_test_lock);
        uint32_t self_test_generation = s_self_test_generation;
        portEXIT_CRITICAL(&s_self_test_lock);
        system_state_snapshot_t before_read;
        system_state_get_snapshot(&before_read);
        esp_err_t ret = spi_device_polling_transmit(ads1220_handle, &t);
        if (ret != ESP_OK) {
            ESP_LOGE("ADS1220", "SPI transmit failed: %s", esp_err_to_name(ret));
        }



        int64_t current_value;
        if(!buffer_num){
            int32_t raw24 = ((int32_t)(a1220_buffer_0[offset] & 0xFF) << 16)
                            | ((int32_t)(a1220_buffer_0[offset+1] & 0xFF) << 8)
                            | ((int32_t)(a1220_buffer_0[offset+2] & 0xFF));
            raw24 = (raw24 ^ 0x800000) - 0x800000; // 另一种 sign-extend 技巧
            current_value = (int64_t)raw24;
            
        }else{
            int32_t raw24 = ((int32_t)(a1220_buffer_1[offset] & 0xFF) << 16)
                            | ((int32_t)(a1220_buffer_1[offset+1] & 0xFF) << 8)
                            | ((int32_t)(a1220_buffer_1[offset+2] & 0xFF));
            raw24 = (raw24 ^ 0x800000) - 0x800000; // 另一种 sign-extend 技巧
            current_value = (int64_t)raw24;

        }
    
        // 更新最大值
        if(current_value > result_buf){
            result_buf = current_value;
        }

        //求和
        //那这个平均值没什么用啊
        system_state_snapshot_t state;
        system_state_get_snapshot(&state);
        if (ret == ESP_OK &&
            before_read.calibration == CALIBRATION_CALIBRATED &&
            state.calibration == CALIBRATION_CALIBRATED &&
            ads1220_is_sampling() &&
            !atomic_load(&s_stage2_calibration_requested)) {
            ads1220_collect_self_test_sample(current_value, self_test_generation);
        }
        if (convert_num_clb < 100 &&
            atomic_exchange(&s_stage2_calibration_requested, false)) {
            const bool stage2_only = state.calibration == CALIBRATION_CALIBRATED ||
                                     atomic_load(&s_stage2_calibration_only);
            ads1220_calibration_invalidate();
            atomic_store(&s_stage2_calibration_only, stage2_only);
            /* Discard the conversion spanning the gain change. Start the
             * new 100-point window with the following conversion. */
        } else if(state.calibration != CALIBRATION_CALIBRATED && convert_num_clb < 100){
            convert_num_clb++;//
            a1220_total_result += current_value;//求和
            if(convert_num_clb == 100){
                xEventGroupSetBits(a1220_event_group_t, CLB_BIT);//通知调平任务调平
            }
        }
    
    //这里似乎是有convert_num写超的风险

        // 到达一包长度，切换缓冲并通知 per_period_1220_task
        // 这里的逻辑交给时间函数
        
        if (convert_num >= cn) {
            convert_num = 0;
        }
            
    }
}
//static int convert_num_t;
//esp_timer_handle_t periodic_timer_t;

void IRAM_ATTR periodic_timer_callback_1220(void* arg)
{
    //adc_counter = 7;
    convert_num_t = convert_num; // save the number of times the trigger happened
    convert_num = 0;
    //trigger_printf = trigger_times;
    data_time_stamp = esp_timer_get_time(); 
    if (!buffer_num){
        ADS1220_EVENT_GROUP_SET_BITS(a1220_event_group_t, rx0_BIT);
        buffer_num = 1;
    } else{
        ADS1220_EVENT_GROUP_SET_BITS(a1220_event_group_t, rx1_BIT);
        buffer_num = 0;
    }
}

const esp_timer_create_args_t periodic_timer_1220_args = {
    .callback = &periodic_timer_callback_1220,
    /* name is optional, but may help identify the timer when debugging */
    .name = "periodic",
    .dispatch_method = ADS1220_TIMER_DISPATCH_METHOD
};

// 校准函数：将平均值校到 a1220_target_code 附近

/* 根据当前误差执行一次二级偏移补偿，供完整调平和二级单独调平复用。 */
static esp_err_t ads1220_calibrate_stage2(int64_t diff)
{
    const uint8_t reference_position = tpl1401_gain_position_current;
    const uint8_t old_position = tpl1401_offset_position_current;
    const unsigned gain_code = (unsigned)gain;
    system_state_snapshot_t state;
    system_state_get_snapshot(&state);
    if (!ads1220_is_sampling() || state.calibration != CALIBRATION_CALIBRATING) {
        return ESP_ERR_INVALID_STATE;
    }
    /* set_1220() 将 gain 左移一位写入 GAIN[2:0]，实际倍率为 2^gain。 */
    if (reference_position == 0 || gain_code > 7) {
        ESP_LOGE(TAG, "Stage2 calibration invalid config: ref=%u gain_code=%u",
                 reference_position, gain_code);
        return ESP_ERR_INVALID_STATE;
    }

    const unsigned pga_gain = 1U << gain_code;
    /* U30 -> AIN1，U28 -> REFP0，两者均使用 VDD 参考、256 档。
     * U30 每增加一档：ADC 码值变化 = -2^23 * PGA / U28档位。
     * 所需档数 = round(当前误差 * U28档位 / (2^23 * PGA))。
     * 使用有符号 64 位中间值，并对正负误差对称四舍五入。 */
    const int64_t denominator = 8388608LL * pga_gain;
    const int64_t numerator = diff * reference_position;
    const int64_t steps = numerator >= 0
        ? (numerator + denominator / 2) / denominator
        : -((-numerator + denominator / 2) / denominator);
    const int64_t requested_position = (int64_t)old_position + steps;
    const uint8_t new_position = requested_position < 0 ? 0
        : requested_position > 255 ? 255 : (uint8_t)requested_position;
    const int64_t predicted_diff = diff
        - ((int64_t)new_position - old_position) * denominator / reference_position;

    if (reference_position < 59) {
        ESP_LOGW(TAG, "Stage2 ref=%u is below ADS1220 0.75V minimum at nominal 3.3V; prediction may be inaccurate",
                 reference_position);
    }
    ESP_LOGI(TAG, "Stage2 calibration: diff=%lld ref=%u pga=%u offset=%u->%u steps=%lld clamped=%d predicted_diff=%lld",
             (long long)diff, reference_position, pga_gain,
             old_position, new_position, (long long)steps,
             requested_position != (int64_t)new_position, (long long)predicted_diff);

    /* 小于半档的误差保持原档位，不来回跳档。 */
    if (new_position == old_position) {
        return ESP_OK;
    }
    esp_err_t ret = tpl1401_set_offset_position(new_position);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Stage2 calibration write failed: %s", esp_err_to_name(ret));
    }
    return ret;
}

static int64_t lowest_diff = 8388607;
static uint8_t lowest_diff_offset = 64;
static void ads1220_calibrate_to_target()
{
    static uint8_t low = 0;
    static uint8_t high = 127;
    static bool first_run = true;
    static int64_t last_diff = 0;

    int64_t diff = a1220_average_result - a1220_target_code;
    //int64_t last_diff = diff; 
    //记录调平过程中最小的偏移值对应
    if(llabs(diff)<=llabs(lowest_diff)){
        lowest_diff = diff;
        lowest_diff_offset = a1220_offset_value;
    }
    //记录之后在哪里用这个value？
    /*
    ESP_LOGI(TAG, "ADS1220校准: avg=%llu, target=%lld, diff=%lld, offset=%d/128",
             (unsigned long long)a1220_average_result,
             a1220_target_code,
             (long long)diff,
             a1220_offset_value);
             */

    if (llabs(diff) <= 500) {
        /*
        ESP_LOGI(TAG, "ADS1220校准完成: avg=%llu 接近目标 %lld, offset=%d/128",
                 (unsigned long long)a1220_average_result,
                 a1220_target_code,
                 a1220_offset_value);
                 */
        a1220_offset_value = lowest_diff_offset;
        if (offset_change_resistance(lowest_diff_offset) != ESP_OK ||
            ads1220_calibrate_stage2(lowest_diff) != ESP_OK) {
            system_state_calibration_fail();
            return;
        }
        lowest_diff = 5000000;
        (void)system_state_calibration_complete();
        low = 0;
        high = 127;
        first_run = true;
        return;
    }

    if (first_run) {
        low = 0;
        high = 127;
        //a1220_offset_value = 64;
        //lowest_diff = 5000000; 
        lowest_diff_offset = a1220_offset_value;
        //first_run = false;
        //ESP_LOGI(TAG, "ADS1220开始校准，初始offset=%d/128", a1220_offset_value);
    }

    if (diff > 0) {
        high = a1220_offset_value;   // 平均值太大，减小偏移
    } else {
        low = a1220_offset_value;    // 平均值太小，增大偏移
    }
    uint8_t new_value = (low + high) / 2;
    
    if(first_run){
        //首次运行没有last_diff
        if(diff > 0){
        new_value = low;
    }else{
        new_value = high;
    }
    first_run = false;
       // last_diff = diff;
    }else{
        //首次运行外，根据两次diff是否同号判断逻辑
        if ( (diff ^ last_diff) >= 0 ) {
            // 同号
            if(diff > 0){
                new_value = low;
            }else{
                new_value = high;
            }
        } else {
            // 异号
            new_value = (low + high)/2;
        }
    }
    last_diff = diff;
    
    if (new_value == a1220_offset_value) {
        /*
        ESP_LOGW(TAG, "ADS1220校准达到精度极限 offset=%d/128, diff=%lld",
                 a1220_offset_value, (long long)diff);
                 */
        a1220_offset_value = lowest_diff_offset;
        /* Apply stage one's best offset, then compensate its measured error
         * with stage two before reporting calibration complete. */
        if (offset_change_resistance(lowest_diff_offset) != ESP_OK ||
            ads1220_calibrate_stage2(lowest_diff) != ESP_OK) {
            system_state_calibration_fail();
            return;
        }
        ESP_LOGW(TAG, "ADS1220 calibration reached resolution limit at offset=%u, diff=%lld",
                 a1220_offset_value, (long long)diff);
        (void)system_state_calibration_complete();
        //
        /*
        if(llabs(lowest_diff) > 1388000){
            printf("the gain is too large to calibrate,make the gain level down!");
            persistent.tpl_v1 = persistent.tpl_v1 - 1;
            gain_change_resistance(persistent.tpl_v1);
            save_params_to_nvs();
            esp_send_to_edge(KEY_ERR,CMD_GAIN,persistent.tpl_v1,END_EST);
        }
            */
        //
        //gain_change_resistance();
        lowest_diff = 8388607;
        low = 0;
        high = 127;
        first_run = true;
        return;
    }

    a1220_offset_value = new_value;

    esp_err_t ret = offset_change_resistance(a1220_offset_value);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "ADS1220设置数字电位计失败: %s", esp_err_to_name(ret));
        lowest_diff = 5000000;
        system_state_calibration_fail();
        low = 0;
        high = 127;
        first_run = true;
        return;
    }
/*
    ESP_LOGI(TAG, "ADS1220校准二分调整: offset=%d/128 (range %d~%d)",
             a1220_offset_value, low, high);
    */
}

void ads1220_calibration_invalidate(void)
{
    atomic_store(&s_stage2_calibration_requested, false);
    atomic_store(&s_stage2_calibration_only, false);
    system_state_calibration_invalidate();
    portENTER_CRITICAL(&s_self_test_lock);
    ++s_self_test_generation;
    s_self_test_sum = 0;
    s_self_test_count = 0;
    s_self_test_settling = false;
    s_self_test_valid = false;
    portEXIT_CRITICAL(&s_self_test_lock);
    /* A gain/sample transition must not let a partial pre-change window
     * become the first window of the next calibration. */
    convert_num_clb = 0;
    a1220_total_result = 0;
    lowest_diff = 8388607;
    lowest_diff_offset = a1220_offset_value;
}

void ads1220_request_stage2_calibration(void)
{
    if (ads1220_is_sampling()) {
        atomic_store(&s_stage2_calibration_requested, true);
    }
}

void per_period_1220_task(void *arg){
    while(1){
        EventBits_t bits = xEventGroupWaitBits(a1220_event_group_t, rx0_BIT | rx1_BIT, true, pdFALSE, portMAX_DELAY); 


            //校准逻辑
            if (convert_num_t == 0) {
                ESP_LOGW(TAG, "convert_num_t == 0, skip average & calibration this period");
                esp_send_to_edge(KEY_ERR,CMD_DATA,0,END_EST);
                a1220_total_result = 0;       // 丢弃上一周期残留的累加
                // keep the average state local to this module.
                continue;
            }
            //有个问题，在这里修改的话，会不会修改阻值时时序不同步的问题导致平均值计算出错
    
                
            //触发逻辑
            esp_dss_config_t config = ads1220_config_snapshot();
            if(config.config_tri_mode == 1){
            if(!s_triggered){
                if(result <= config.config_tri_num + a1220_average_result){//判断逻辑为平均值加阈值修改
                    continue;
                }else{
                    s_triggered = true;
                    system_state_post(&(system_event_t){ .id = SYS_EVT_TRIGGER_DETECTED }, 0);
                    // record window comes from the configuration snapshot.
                    printf("Trigger ON! Start recording...\n");           
                }
        } }  
    
            result = 0;
    

        /* Register before rechecking the gate.  Once stop clears the gate,
         * either this worker is visible to the waiter or it observes the
         * closed gate and touches no sample buffer. */
        atomic_fetch_add_explicit(&s_packet_workers, 1, memory_order_acq_rel);
        if (!atomic_load_explicit(&s_packet_routing_enabled,
                                  memory_order_acquire)) {
            atomic_fetch_sub_explicit(&s_packet_workers, 1,
                                      memory_order_acq_rel);
            continue;
        }

        if (bits & rx0_BIT) {
            pack_data_1220_0();
            //printf("sample 1 time period and pack the data in  buffer0 !\n");
            if(atomic_load_explicit(&s_packet_routing_enabled,
                                    memory_order_acquire) &&
               system_state_can_emit_tcp()){
                add_to_tcp_queue(&tcp_outgoing_queue, a1220_buffer_0,dts_1220); 
                //printf("send the buffer0 data to tcp queue!\n");
            }
            if(atomic_load_explicit(&s_packet_routing_enabled,
                                    memory_order_acquire) &&
               system_state_can_write_sd() && !system_state_is_sd_full()){
                if (!sdcard_enqueue_sample_buffer(a1220_buffer_0)) {
                    ESP_LOGW(TAG, "SD queue full; sample packet dropped");
                }
                //printf("write the buffer0 data in sdcard!\n");
            }
        }
        if (bits & rx1_BIT) {
            pack_data_1220_1();
           // printf("sample 1 time period and pack the data in  buffer1 !!\n");
            if(atomic_load_explicit(&s_packet_routing_enabled,
                                    memory_order_acquire) &&
               system_state_can_emit_tcp()){
                add_to_tcp_queue(&tcp_outgoing_queue, a1220_buffer_1, dts_1220); 
               // printf("send the buffer1 data to tcp queue!\n");
            }
            if(atomic_load_explicit(&s_packet_routing_enabled,
                                    memory_order_acquire) &&
               system_state_can_write_sd() && !system_state_is_sd_full()){
                if (!sdcard_enqueue_sample_buffer(a1220_buffer_1)) {
                    ESP_LOGW(TAG, "SD queue full; sample packet dropped");
                }
                //printf("write the buffer1 data in sdcard!\n");
            }
        }
        atomic_fetch_sub_explicit(&s_packet_workers, 1,
                                  memory_order_acq_rel);
    }
}

void read_one_data(){
    reset_1220();
    start_1220();
    int32_t read_buf = ads1220_read_data();
    printf("read adc:%ld\n",read_buf);
}

void ss_1220_test_init(){
    ads1220_spi_init();
    reset_1220();
    xTaskCreatePinnedToCore(ss_1220_task, "ss_1220_task", 4096, NULL, 5, &ss_1220_task_t, 1);
}

esp_err_t ads1220_init(){
    ads_1220_dr init_dr;
    int init_mode;
    int init_sps;
    esp_err_t ret;

    if (s_sampling_lock == NULL) {
        s_sampling_lock = xSemaphoreCreateMutex();
        if (s_sampling_lock == NULL) return ESP_ERR_NO_MEM;
    }
    if (atomic_load(&s_sampling_initialized)) return ESP_OK;

    esp_dss_config_t config = ads1220_config_snapshot();
    if (ads1220_parse_sample_rate(config.config_sample_rate, &init_dr, &init_mode, &init_sps)) {
        dr = init_dr;
        sps_1220 = init_sps;
        config.config_sample_rate = init_mode;
    } else {
        dr = ADS1220_DR_1000_2000;
        sps_1220 = 2000;
        config.config_sample_rate = 0;
        ESP_LOGW(TAG, "Invalid config_sample_rate, fallback to turbo 2000 SPS");
    }

    // SPI、DMA缓冲和总线必须先于采样任务及DRDY中断就绪。
    a1220_event_group_t = xEventGroupCreate();
    if (a1220_event_group_t == NULL) return ESP_ERR_NO_MEM;
    ret = ads1220_spi_init();
    if (ret != ESP_OK) {
        return ret;
    }

    ret = ads1220_buffer_init();
    if (ret != ESP_OK) {
        return ret;
    }

    ret = spi_device_acquire_bus(ads1220_handle, portMAX_DELAY);
    if (ret != ESP_OK) {
        return ret;
    }

    /* Only now may tasks exist: the SPI device is exclusively acquired and
     * every pointer they can consume is valid. */
    if (xTaskCreatePinnedToCore(single_convert_1220_task,
                                "single_convert_1220_task", 4096, NULL, 5,
                                &single_convert_1220_task_t, 1) != pdPASS ||
        xTaskCreatePinnedToCore(per_period_1220_task,
                                "per_period_1220_task", 4096, NULL, 3,
                                &per_period_1220_task_t, 0) != pdPASS ||
        xTaskCreatePinnedToCore(calibrate_1220_task,
                                "calibrate_1220_task", 4096, NULL, 3,
                                NULL, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    ret = esp_timer_create(&periodic_timer_1220_args, &periodic_timer_t);
    if (ret != ESP_OK) {
        return ret;
    }
    //a1220_event_group_t = xEventGroupCreate();
    //xTaskCreatePinnedToCore(single_convert_1220_task, "single_convert_1220_task", 4096, NULL, 5,&single_convert_1220_task_t, 1);//core 1
    //xTaskCreatePinnedToCore(per_period_1220_task, "per_period_1220_task",4096,NULL,3, &per_period_1220_task_t,0 );
    //reset设置
    //read_one_data();
    
    reset_1220();
    vTaskDelay(pdMS_TO_TICKS(10));
    set_1220(gain, dr);
    vTaskDelay(pdMS_TO_TICKS(10));
    system_state_submit_config(&config);
    atomic_store_explicit(&s_sampling_initialized, true, memory_order_release);
    atomic_store_explicit(&s_sampling_running, true, memory_order_release);
    atomic_store_explicit(&s_packet_workers, 0, memory_order_release);
    atomic_store_explicit(&s_packet_routing_enabled, true,
                          memory_order_release);
    xEventGroupClearBits(a1220_event_group_t, CONVERT_IDLE_BIT);
    ret = gpio_isr_handler_add(ADS1220_DRDY_PIN, gpio_isr_handler,
                               (void*) ADS1220_DRDY_PIN);
    if (ret != ESP_OK) {
        atomic_store(&s_sampling_running, false);
        return ret;
    }
    start_1220();
    //这个是打包计时器
    ret = esp_timer_start_periodic(periodic_timer_t, time_period*1000000);
    if (ret != ESP_OK) {
        atomic_store(&s_sampling_running, false);
        gpio_isr_handler_remove(ADS1220_DRDY_PIN);
        return ret;
    }

    return ESP_OK;
    //停止打包计时器
    //ESP_ERROR_CHECK(esp_timer_stop(periodic_timer_t));
    //用新的偏移来启动timer
    //ESP_ERROR_CHECK(esp_timer_start_periodic(periodic_timer_t, time_period*1000000 + master_slave_cpu_average_offset));
    
}
// 重置 ADS1220，配置为单次采样模式，启动一次转换并读取结果打印
void ads1220_single_sample_once(void)
{
    // 1. 复位芯片
    reset_1220();
    vTaskDelay(pdMS_TO_TICKS(5));   // 适当延时，等待复位完成

    // 2. 配置为单次模式（你已经预留了 set_1220_ss，可在内部写寄存器）
    set_1220_ss();
    vTaskDelay(pdMS_TO_TICKS(1));   // 写寄存器后的保护时间

    // 3. 触发一次转换
    start_1220();

    // 4. 等待转换完成（简单粗暴地延时，也可以改为等 DRDY 下降中断）
    vTaskDelay(pdMS_TO_TICKS(100));

    // 5. 读一次数据并打印
    int32_t read_buf = ads1220_read_data();
    printf("ADS1220 single sample: %ld (0x%08lX)\n", read_buf, (unsigned long)read_buf);
}

//测一下改变GAIN会怎么变化
//默认使用turbo模式
void ads1220_stop_sample(){
    if (!atomic_load(&s_sampling_initialized)) return;
    xSemaphoreTake(s_sampling_lock, portMAX_DELAY);
    if (!ads1220_is_sampling()) {
        /* A repeated stop must not free resources a second time. */
        system_state_post(&(system_event_t){ .id = SYS_EVT_ADC_STOPPED }, 0);
        xSemaphoreGive(s_sampling_lock);
        return;
    }
    ads1220_calibration_invalidate();
    /* Stop new notifications first, then wake the conversion task and wait
     * until any in-flight SPI transaction has completed. */
    atomic_store_explicit(&s_sampling_running, false, memory_order_release);
    atomic_store_explicit(&s_packet_routing_enabled, false,
                          memory_order_release);
    gpio_intr_disable(ADS1220_DRDY_PIN);
    gpio_isr_handler_remove(ADS1220_DRDY_PIN);
    xEventGroupClearBits(a1220_event_group_t, CONVERT_IDLE_BIT);
    xTaskNotify(single_convert_1220_task_t, 0, eNoAction);
    EventBits_t idle_bits = xEventGroupWaitBits(
        a1220_event_group_t, CONVERT_IDLE_BIT, pdTRUE, pdTRUE,
        pdMS_TO_TICKS(1000));
    if ((idle_bits & CONVERT_IDLE_BIT) == 0) {
        ESP_LOGE(TAG, "Timed out waiting for ADS1220 conversion task");
        system_state_post(&(system_event_t){ .id = SYS_EVT_ADC_ERROR,
                          .result = ESP_ERR_TIMEOUT }, 0);
        xSemaphoreGive(s_sampling_lock);
        return;
    }
    if (periodic_timer_t != NULL) {
        esp_timer_stop(periodic_timer_t);
        esp_timer_delete(periodic_timer_t);
        periodic_timer_t = NULL;
    }
    xEventGroupClearBits(a1220_event_group_t, rx0_BIT | rx1_BIT);

    TickType_t packet_wait_start = xTaskGetTickCount();
    while (atomic_load_explicit(&s_packet_workers,
                                memory_order_acquire) != 0) {
        if ((xTaskGetTickCount() - packet_wait_start) >=
            pdMS_TO_TICKS(1000)) {
            ESP_LOGE(TAG, "Timed out waiting for ADS1220 packet task");
            system_state_post(&(system_event_t){ .id = SYS_EVT_ADC_ERROR,
                              .result = ESP_ERR_TIMEOUT }, 0);
            xSemaphoreGive(s_sampling_lock);
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }

    esp_err_t sd_idle = sdcard_wait_until_idle(pdMS_TO_TICKS(10000));
    esp_err_t tcp_idle = tcp_data_queue_wait_until_idle(
        tcp_outgoing_queue, pdMS_TO_TICKS(10000));
    if (sd_idle != ESP_OK || tcp_idle != ESP_OK) {
        ESP_LOGE(TAG, "Refusing to free sample buffers: SD idle=%s TCP idle=%s",
                 esp_err_to_name(sd_idle), esp_err_to_name(tcp_idle));
        system_state_post(&(system_event_t){ .id = SYS_EVT_ADC_ERROR,
                          .result = ESP_ERR_TIMEOUT }, 0);
        xSemaphoreGive(s_sampling_lock);
        return;
    }
    /* The public state may already be ACQ_STOPPING. */
    reset_1220();
    ads1220_buffer_deinit();
    system_state_post(&(system_event_t){ .id = SYS_EVT_ADC_STOPPED }, 0);
    xSemaphoreGive(s_sampling_lock);
}

void ads1220_start_sample(){
    if (!atomic_load(&s_sampling_initialized)) {
        system_state_post(&(system_event_t){ .id = SYS_EVT_ADC_ERROR,
                          .result = ESP_ERR_INVALID_STATE }, 0);
        return;
    }
    xSemaphoreTake(s_sampling_lock, portMAX_DELAY);
    if (ads1220_is_sampling()) {
        /* Check before calibration, reset, allocation, GPIO or timer changes. */
        system_state_post(&(system_event_t){ .id = SYS_EVT_ADC_STARTED }, 0);
        xSemaphoreGive(s_sampling_lock);
        return;
    }
    ads1220_calibration_invalidate();
    esp_err_t ret = ads1220_buffer_init();
    if (ret != ESP_OK) goto failed;
    ret = esp_timer_create(&periodic_timer_1220_args, &periodic_timer_t);
    if (ret != ESP_OK) goto failed;
    ret = esp_timer_start_periodic(periodic_timer_t, time_period*1000000);
    if (ret != ESP_OK) goto failed;
    atomic_store_explicit(&s_sampling_running, true, memory_order_release);
    atomic_store_explicit(&s_packet_routing_enabled, true,
                          memory_order_release);
    xEventGroupClearBits(a1220_event_group_t, CONVERT_IDLE_BIT);
    ret = gpio_isr_handler_add(ADS1220_DRDY_PIN, gpio_isr_handler,
                               (void*) ADS1220_DRDY_PIN);
    if (ret != ESP_OK) goto failed;
    set_1220(gain, dr);
    start_1220();
    system_state_post(&(system_event_t){ .id = SYS_EVT_ADC_STARTED }, 0);
    xSemaphoreGive(s_sampling_lock);
    return;

failed:
    atomic_store(&s_sampling_running, false);
    gpio_isr_handler_remove(ADS1220_DRDY_PIN);
    if (periodic_timer_t != NULL) {
        esp_timer_stop(periodic_timer_t);
        esp_timer_delete(periodic_timer_t);
        periodic_timer_t = NULL;
    }
    ads1220_buffer_deinit();
    ESP_LOGE(TAG, "Start sampling failed: %s", esp_err_to_name(ret));
    system_state_post(&(system_event_t){ .id = SYS_EVT_ADC_ERROR, .result = ret }, 0);
    xSemaphoreGive(s_sampling_lock);
}

esp_err_t ads1220_get_average_result(int64_t *out_average)
{
    if (out_average == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    system_state_snapshot_t state;
    system_state_get_snapshot(&state);
    if (!ads1220_is_sampling() ||
        state.calibration != CALIBRATION_CALIBRATED ||
        atomic_load(&s_stage2_calibration_requested)) {
        return ESP_ERR_INVALID_STATE;
    }

    portENTER_CRITICAL(&s_self_test_lock);
    esp_err_t ret = s_self_test_valid ? ESP_OK : ESP_ERR_NOT_FOUND;
    if (ret == ESP_OK) {
        *out_average = s_self_test_average;
    }
    portEXIT_CRITICAL(&s_self_test_lock);
    return ret;
}
