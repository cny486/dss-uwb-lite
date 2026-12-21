#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "esp_event.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

//测距记录结构体
#define TWR_RECORD_MAX 20
extern const esp_event_base_t DW1000_EVENT_BASE;


typedef struct {
    uint16_t dst_addr;      // 测距目标地址
    float    distance_m;    // 距离（米）
    int64_t  timestamp_us;  // 本机时间戳（us）
} twr_record_t;

//测距结果（事件处理器 -> 任务 的共享数据）
extern volatile float    twr_last_distance;
extern volatile uint16_t twr_last_dst_addr;

//事件驱动 -事件ID
typedef enum {
    IRQ_TRRIGER = 0,   // 一包采样完成
    SEND_REQUSET_POLL = 1, //发送请求包
    RESET_AND_REINIT_DW1000 = 2, //手动reset或模式切换后重置并重新初始化dw1000
    GO_RESP = 3, //作为resp端准备接收
    RX_ENABLE_IMMEDIATE = 4, // 通过事件循环立即开RX
    DS_TWR_INITIATE_EVENT = 5, // 通过事件循环发起DS-TWR
    SEND_TIME_PACKET = 6, // 控制基站发送时间广播
    GO_TIME_RECIEVE = 7, // 控制从机开启常驻接收
    UWB_DEINIT_EVENT = 8, // 关闭并释放UWB相关资源
    UWB_FAULT_RECOVER_EVENT = 9, // 故障恢复，恢复到故障前模式
    UWB_ENTER_IDLE_EVENT = 10, // 结束当前流程并回到空闲态

    UWB_FAST_TICK = 11,
    UWB_V2_COMMAND = 12,
    UWB_V2_TICK = 13,
} dw1000_event_id_t;

void uwb_v2_submit(const uint8_t *frame, uint32_t epoch);

static inline bool uwb_fast_valid(uint64_t p)
{
    unsigned code = (uint16_t)(p >> 16), n = code / 1000 % 10;
    unsigned f = code / 100 % 10, t = code % 100;
    return (p >> 40) && (uint8_t)(p >> 32) == 4 &&
           (code / 10000 == 1 || code / 10000 == 2) &&
           (n == 1 || n == 3 || n == 5 || n == 7) &&
           f >= 3 && f <= 5 && t >= 5 && t <= 50;
}
void uwb_fast_report(uint32_t id, uint8_t event, float distance);

void IRAM_ATTR rx_intr_handler(void *arg);


//void send_after_delay(int64_t time_ , int64_t send_delay);
void uwb_dw1000_init_per(void);
/* Called once at boot, before the UWB event loop or control tasks start. */
void uwb_dw1000_configure_boot_role(bool broadcast_device);
bool uwb_is_broadcast_device(void);
bool uwb_time_broadcast_is_enabled(void);
/* True when periodic sending is allowed; does not indicate an in-flight TX. */
bool uwb_time_broadcast_is_active(void);
void uwb_dw1000_init(void);
void send_after_delay(int64_t time_ , int64_t send_delay);
//void rx_intr_handler(void);

void send_poll_msg(void);
void test_4_rx();

void register_dw1000_event_handler(void);

void send_time_packet_dw1000();
void send_ctrl_packet_dw1000(uint64_t para);
void ss_TWR_request(uint16_t dst_addr);
void ss_TWR_response(uint16_t dst_addr);

void uwb_dump_timestamps(void);
void ds_TWR_initiate(uint16_t dst_addr);
void ds_TWR_respond(uint16_t dst_addr);
void ds_TWR_send_done(uint16_t dst_addr, uint16_t done_count);
void uwb_note_ranging_command_received(uint16_t command_code, uint16_t target_addr);
void print_debug_timestamps(void);

void ds_TWR_request_poll(uint16_t dst_addr);

extern TaskHandle_t dss_ds_twr_task_handle;
void dss_ds_twr_task(void *arg);
void dss_ds_twr_start(uint16_t dst_addr);

void uwb_time_sync_master_timer_start(void);
void uwb_time_sync_master_timer_stop(void);
void uwb_ctrl_slave_handle_command(uint64_t para);
void uwb_dw1000_stop_activity(void);
void uwb_dw1000_deinit(void);
void reset_and_reinit_dw1000(void);

void spi_init_lock();
void spi_lock();
void spi_unlock();
void dw1000_isr(void);
void IRAM_ATTR rx_intr_handler_4_deca(void *arg);
void auto_dtr_poll(uint16_t addr);
