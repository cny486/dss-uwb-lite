#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "esp_err.h"

#include "lwip/err.h"
#include "lwip/sys.h"

#include "lwip/sockets.h"
#include <lwip/netdb.h>

#include "driver/rmt_rx.h"
#include "driver/rmt_tx.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "dss_str.h"
#include "ir_nec_encoder.h"
#include "adcvol.h"
#include "constchar.h"


#define EXAMPLE_IR_RESOLUTION_HZ     1000000 // 1MHz resolution, 1 tick = 1us
#define EXAMPLE_IR_TX_GPIO_NUM       37     // TX GPIO
#define EXAMPLE_IR_RX_GPIO_NUM       5    // RX的GPIO接口
#define EXAMPLE_IR_NEC_DECODE_MARGIN 400     // Tolerance for parsing RMT symbols into bit stream

#define NEC_LEADING_CODE_DURATION_0  9000
#define NEC_LEADING_CODE_DURATION_1  4500
#define NEC_PAYLOAD_ZERO_DURATION_0  560
#define NEC_PAYLOAD_ZERO_DURATION_1  560
#define NEC_PAYLOAD_ONE_DURATION_0   560
#define NEC_PAYLOAD_ONE_DURATION_1   1690
#define NEC_REPEAT_CODE_DURATION_0   9000
#define NEC_REPEAT_CODE_DURATION_1   2250

#define CMD_A                           0xBA45
#define CMD_B                           0xB946
#define CMD_C                           0xB847
#define CMD_SET                         0xEA15
#define CMD_NTP_MASTER                  0xE619
#define CMD_NTP_SLAVE_T                 0xFFF1
#define CMD_NTP_SLAVE_DT                0xFFF0
#define CMD_D                           0xBB44
#define CMD_E                           0xBC43
//#define CMD_READ_VOL

#define CMD_NUM_0                       0xE916
#define CMD_NUM_1                       0xF30C
#define CMD_NUM_2                       0xE718
#define CMD_NUM_3                       0xA15E
#define CMD_NUM_4                       0xF708
#define CMD_NUM_5                       0xE31C
#define CMD_NUM_6                       0xA55A
#define CMD_NUM_7                       0xBD42
#define CMD_NUM_8                       0xAD52
#define CMD_NUM_9                       0xB54A



extern int64_t rmt_arrival_time_us;
extern SemaphoreHandle_t rmt_semaphore;

extern TaskHandle_t gen_timing_pulse_handle;
extern TaskHandle_t adc_read_handle;
extern TaskHandle_t TCP_send_response_handle;
extern TaskHandle_t seismic_data_buffer_task_TCP_handle;

typedef enum {
    RMT_STATE_DISABLED = 0,
    RMT_STATE_CMD_ONLY,
    RMT_STATE_CMD_AND_TIME_RX,
    RMT_STATE_CMD_AND_TIME_TX,
} rmt_state_t;

typedef enum {
    HANDLE_SINGER,         
    HANDLE_SET_STA_NUM_FIRST,
    HANDLE_SET_STA_NUM_SECOND,
    HANDLE_SET_STA_NUM_THIRD,       
} rmt_handle_state_t;               //状态机实现组合键设计

typedef struct {
    int command_type;
    uint16_t command_code;
    uint16_t address_code;
    int64_t pps_master_time;
    int64_t pps_master_time_SR;
    int64_t local_rx_time;
    //const char *command_name;
} rmt_parse_t;

//nec-like 编码
typedef struct {
    uint16_t header;   // 高 16 位
    int64_t payload;  // 低 64 位
} my_nec80_frame_t;

// 16 + 64 + 64 版本的帧结构
typedef struct {
    uint16_t header;    // 高 16 位
    int64_t  payload1;  // 第一个 64 位
    int64_t  payload2;  // 第二个 64 位
} my_nec144_frame_t;


void rmt_receive_and_send_init();
void retrans_nec_command(uint16_t command);

void rmt_receive_and_handle_task(void *pvParameters);

void rmt_gpio_isr_init();

void mode_switch_upload_on(void);//得改写
void mode_switch_upload_off(void);
void upload_sd_card_data(void);
void set_sta_num();
void rmt_module_init();
void rmt_module_init_v2();

void send_nec_command(uint16_t address,uint16_t command);

void pps_test_init();
void pps_master(bool if_trans);
void send_time_rmt();

void rmt_suspend(void);
void rmt_resume(void);

/* Boot-only receiver; deadline is absolute RTC time, or zero for no deadline.
 * Does not dispatch commands or touch the normal RMT state/queues. */
esp_err_t rmt_wait_nec_wake_command(uint16_t command, uint32_t timeout_ms,
                                   uint64_t rtc_deadline_us);

void create_one_sec_timer();
void create_five_sec_timer();

void start_pps_master();
void stop_pps_master();
rmt_state_t rmt_get_state(void);
void rmt_set_state(rmt_state_t state);
void rmt_set_relay_enabled(bool enabled);
bool rmt_get_relay_enabled(void);
void pfs_timer_cb(void* arg);

void ntp_slave_send();
void be_ntp_master();
void be_ntp_slave();
void handle_ntp_packet(rmt_parse_t rmt_parse);

void create_timer_timer_cb(void* arg);

void slave_handle_rmt_v2(rmt_parse_t rmt_parse);

void apply_new_cpu_offset();


void stop_ntp_mode();

void apply_new_cpu_offset_to_relay();
void restart_pfs_timer_with_new_division();
int64_t return_gps_device_status();



#ifdef __cplusplus
}
#endif

//一点心得：用于组成的函数可以和体现主要功能的函数分开描述，这样会让文件结构更清晰，所以这就要求在架构时就做清晰的设计
//突然想到：需要开关的任务应该在开始时就在任务写好自动删除部分，这样其它函数只需要简单操作一个状态变量就可以实现控制任务。并且这种设计可以保证任务运行的完整性。
//类似上锁机制应当放在函数内部，这样可以让最终的调用逻辑更简洁
//功能的层级抽象
