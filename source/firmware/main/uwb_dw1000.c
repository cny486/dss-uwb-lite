#include <stdio.h>
 #include "freertos/FreeRTOS.h"
 #include "freertos/task.h"
 #include "freertos/queue.h"
#include "esp_log.h"
#include "esp_attr.h"
#include "esp_system.h"
 
 #include "port.h"
 #include "deca_device_api.h"
 
 #include <string.h>
#include <stdio.h> 
#include <inttypes.h>

#include "esp_event.h"
#include "esp_timer.h"
#include "uwb_dw1000.h"
#include <math.h>
#include "tcp_protocol.h"
#include "constchar.h"
#include "dss_str.h"
#include "LED.h"
#include "net_utils_ls.h"
#include "control.h"
#include "system_state.h"
#include "cpu_drift.h"

extern volatile int64_t sync_time_local;

ESP_EVENT_DEFINE_BASE(DW1000_EVENT_BASE);

static const char *TAG = "DW1000_MAIN";

/* Hardware lifecycle latch, independent of the asynchronous system snapshot.
 * Written during init/deinit and read by the IRQ/event paths. */
static volatile bool s_uwb_radio_enabled = false;
static volatile int s_applied_uwb_status = UWB_STATUS_DISABLED;
static bool s_broadcast_device = false;
/* Keep user intent separate from a timer paused for ranging/reinit. */
static volatile bool s_time_broadcast_enabled = false;

void uwb_dw1000_configure_boot_role(bool broadcast_device)
{
    s_broadcast_device = broadcast_device;
    s_time_broadcast_enabled = broadcast_device;
    ESP_LOGI(TAG, "Boot UWB role: %s, time broadcast %s",
             broadcast_device ? "B time master" : "legacy time slave",
             broadcast_device ? "enabled (waiting for valid time)" : "disabled");
}

bool uwb_is_broadcast_device(void)
{
    return s_broadcast_device;
}

static bool uwb_event_allowed_while_disabled(int32_t event_id)
{
    return event_id == RESET_AND_REINIT_DW1000 || event_id == UWB_DEINIT_EVENT;
}

extern QueueHandle_t control_queue;

static uint8_t ss_TWR_request_msg[] = {0x41, 0x88, 0, 0xCA, 0xDE, 'W', 'A', 'V', 'E',0x21, 'R', 'A', 'N', 'G' ,0x00,0x00};//测距主机请求包
static uint8_t ss_TWR_response_msg[] = {0x41, 0x88, 0, 0xCA, 0xDE, 'V', 'E', 'W', 'A', 0x21,'R', 'E', 'S', 'P',0x00,0x00};//测距从机响应包
static uint8_t tx_response_msg[] = {0x41, 0x88, 0, 0xCA, 0xDE, 'V', 'E', 'W', 'A', 0x10, 0x02, 0, 0, 0, 0};
static uint8_t ds_TWR_request_poll_msg[] = {0x41, 0x88, 0, 0xCA, 0xDE, 'W', 'A', 'V', 'E',0x21, 'R', 'E', 'P', 'L' ,0x00,0x00};
static uint8_t ds_TWR_poll_msg[] = {0x41, 0x88, 0, 0xCA, 0xDE, 'W', 'A', 'V', 'E',0x21, 'D', 'S', 'P', 'L' ,0x00,0x00};
static uint8_t ds_TWR_response_msg[] = {0x41, 0x88, 0, 0xCA, 0xDE, 'W', 'A', 'V', 'E',0x21, 'D', 'S', 'R', 'S' ,0x00,0x00};
static uint8_t ds_final_msg[]={0x41, 0x88, 0, 0xCA, 0xDE, 'W', 'A', 'V', 'E',0x21, 'D', 'S', 'F', 'I' ,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}; 
static uint8_t ds_done_msg[] = {0x41, 0x88, 0, 0xCA, 0xDE, 'W', 'A', 'V', 'E', 0x21, 'D', 'S', 'D', 'N', 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
esp_event_loop_handle_t dw1000_loop_handle;

typedef struct {
    int64_t master_command_received_us;
    int64_t master_mode_enter_us;
    int64_t master_first_poll_tx_us;
    uint16_t master_target_addr;
    int64_t slave_command_received_us;
    int64_t slave_mode_enter_us;
    uint16_t slave_target_addr;
} ranging_control_timing_t;

static ranging_control_timing_t s_ranging_control_timing = {0};

static void clear_twr_result_queue(void);
static void apply_uwb_mode_context(int status, uint16_t target_addr, uint8_t ranging_channel);
static void enter_uwb_rest_state(void);

typedef enum {
    UWB_IDLE_REPORT_NONE = 0,
    UWB_IDLE_REPORT_MASTER_DONE,
    UWB_IDLE_REPORT_MASTER_FAIL,
    UWB_IDLE_REPORT_SLAVE_FAIL,
} uwb_idle_report_t;

static const uint8_t s_uwb_end_cmd[4] = {'E', 'N', 'D', 0x00};
static const uint8_t s_uwb_err0_cmd[4] = {'E', 'R', 'R', 0x00};
static const uint8_t s_uwb_err1_cmd[4] = {'E', 'R', 'R', 0x01};

static esp_err_t post_dw1000_event(dw1000_event_id_t event_id, const void *event_data, size_t event_data_size)
{
    if (dw1000_loop_handle == NULL) {
        ESP_LOGW("DW1000_MAIN", "DW1000 event loop not ready, event=%ld", (long)event_id);
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = esp_event_post_to(
        dw1000_loop_handle,
        DW1000_EVENT_BASE,
        event_id,
        event_data,
        event_data_size,
        pdMS_TO_TICKS(10)
    );

    if (err != ESP_OK) {
        ESP_LOGW("DW1000_MAIN", "post_dw1000_event failed, event=%ld err=%d", (long)event_id, err);
    }

    return err;
}

static esp_timer_handle_t s_uwb_time_sync_timer = NULL;

#define DSS_DS_TWR_MAX_COUNT 20
#define DSS_SLAVE_RESULT_TARGET 7
#define DSS_SLAVE_RESULT_TIMEOUT_MS 2000

#define UWB_DEFAULT_RANGING_CHANNEL 4U
#define UWB_FIXED_TIME_SYNC_CHANNEL 4U
#define UWB_REQUEST_CHANNEL_MASK 0xFFU

static uint8_t s_active_ranging_channel = UWB_DEFAULT_RANGING_CHANNEL;
static uint8 frame_seq_nb = 0;
static uint8_t general_msg_buffer[64];

static inline void int64_to_bytes_le(int64_t value, uint8_t *buf, size_t offset)
{
    uint64_t v = (uint64_t)value;
    buf[offset + 0] = (uint8_t)(v & 0xFF);
    buf[offset + 1] = (uint8_t)((v >> 8) & 0xFF);
    buf[offset + 2] = (uint8_t)((v >> 16) & 0xFF);
    buf[offset + 3] = (uint8_t)((v >> 24) & 0xFF);
    buf[offset + 4] = (uint8_t)((v >> 32) & 0xFF);
    buf[offset + 5] = (uint8_t)((v >> 40) & 0xFF);
    buf[offset + 6] = (uint8_t)((v >> 48) & 0xFF);
    buf[offset + 7] = (uint8_t)((v >> 56) & 0xFF);
}

static inline int64_t bytes_to_int64_le(const uint8_t *buf, size_t offset)
{
    uint64_t value = 0;
    value |= ((uint64_t)buf[offset + 0]) << 0;
    value |= ((uint64_t)buf[offset + 1]) << 8;
    value |= ((uint64_t)buf[offset + 2]) << 16;
    value |= ((uint64_t)buf[offset + 3]) << 24;
    value |= ((uint64_t)buf[offset + 4]) << 32;
    value |= ((uint64_t)buf[offset + 5]) << 40;
    value |= ((uint64_t)buf[offset + 6]) << 48;
    value |= ((uint64_t)buf[offset + 7]) << 56;
    return (int64_t)value;
}

static bool enqueue_control_queue_command(esp_cmd_t cmd, uint64_t para)
{
    dss_ctr_t ctr = {
        .key = KEY_STA,
        .cmd = cmd,
        .para = para,
        .end = END_EST,
    };

    if (control_queue_send_command(&ctr, pdMS_TO_TICKS(100), 1) != pdTRUE) {
        ESP_LOGW(TAG, "enqueue control command failed, cmd=%d", (int)cmd);
        return false;
    }

    return true;
}

static void uwb_ctrl_base_placeholder_enter(void)
{
    ESP_LOGI(TAG, "Entered control base mode, AT+BROD placeholder pending");
}

static void uwb_ctrl_slave_placeholder_handle_command(const uint8_t *frame, uint32_t frame_len)
{
    uint64_t para = 0;

    if (frame_len >= 22) {
        para = (uint64_t)bytes_to_int64_le(frame, 14);
    }

    uwb_ctrl_slave_handle_command(para);
}

void uwb_ctrl_slave_handle_command(uint64_t para)
{
    bool queued = false;

    switch (para) {
    case 3:
        queued = enqueue_control_queue_command(CMD_RM, 0);
        break;
    case 4:
        queued = enqueue_control_queue_command(CMD_DATA, 1);
        break;
    case 5:
        queued = enqueue_control_queue_command(CMD_GAIN, ((uint64_t)40 << 32) | 3ULL);
        break;
    case 6:
        queued = enqueue_control_queue_command(CMD_GAIN, ((uint64_t)20 << 32) | 3ULL);
        break;
    case 7:
        queued = enqueue_control_queue_command(CMD_WIFI, 11);
        break;
    case 8:
        queued = enqueue_control_queue_command(CMD_WIFI, 0);
        break;
    case 9:
        queued = enqueue_control_queue_command(CMD_TCP, 1);
        break; 
    case 10:
        queued = enqueue_control_queue_command(CMD_TCP, 0);
        break;
    default:
        ESP_LOGI(TAG, "Received CTRL command placeholder, para=%llu",
            (unsigned long long)para);
        return;
    }

    ESP_LOGI(TAG, "Received CTRL command para=%llu queued=%d",
        (unsigned long long)para,
        queued ? 1 : 0);
}

void send_ctrl_packet_dw1000(uint64_t para)
{
    dwt_forcetrxoff();
    uint32_t delay_uus = 5000;
    uint64 now_dtu = dwt_readsystimestamphi32();
    uint64 delay_dtu = (uint64)delay_uus * 65536ULL;
    uint64 target_dtu = (now_dtu << 8) + delay_dtu;
    uint32 target_high32 = (uint32)(target_dtu >> 8);

    dwt_setdelayedtrxtime(target_high32);

    general_msg_buffer[0] = 0x41;
    general_msg_buffer[1] = 0x88;
    general_msg_buffer[2] = frame_seq_nb++;
    general_msg_buffer[3] = 0xCA;
    general_msg_buffer[4] = 0xDE;

    general_msg_buffer[5] = 0xFF;
    general_msg_buffer[6] = 0xFF;
    general_msg_buffer[7] = 'V';
    general_msg_buffer[8] = 'E';

    general_msg_buffer[9] = 0x21;

    memset(general_msg_buffer + 14, 0, sizeof(general_msg_buffer) - 14);
    memcpy(general_msg_buffer + 10, command_CTRL, 4);
    int64_to_bytes_le((int64_t)para, general_msg_buffer, 14);

    dwt_writetxdata(sizeof(general_msg_buffer), general_msg_buffer, 0);
    dwt_writetxfctrl(sizeof(general_msg_buffer), 0, 1);
    dwt_starttx(1);

    ESP_LOGI(TAG, "send_ctrl_packet_dw1000: para=%llu",
        (unsigned long long)para);
}

static void send_uwb_idle_report(uwb_idle_report_t report)
{
    switch (report) {
    case UWB_IDLE_REPORT_MASTER_DONE:
        ESP_LOGI(TAG, "send UWB master END");
        esp_send_at_to_edge(s_uwb_end_cmd, 0);
        break;
    case UWB_IDLE_REPORT_MASTER_FAIL:
        ESP_LOGI(TAG, "send UWB master ERR\\1");
        esp_send_at_to_edge(s_uwb_err1_cmd, 0);
        break;
    case UWB_IDLE_REPORT_SLAVE_FAIL:
        ESP_LOGI(TAG, "send UWB slave ERR\\0");
        esp_send_at_to_edge(s_uwb_err0_cmd, 0);
        break;
    case UWB_IDLE_REPORT_NONE:
    default:
        break;
    }
}

static void request_enter_idle_state(uwb_idle_report_t report, const char *reason)
{
    esp_err_t err = post_dw1000_event(UWB_ENTER_IDLE_EVENT, &report, sizeof(report));
    if (err == ESP_OK) {
        return;
    }

    ESP_LOGW(TAG, "Failed to post UWB_ENTER_IDLE_EVENT, err=%d%s%s",
        err,
        reason != NULL ? " reason=" : "",
        reason != NULL ? reason : "");
    clear_twr_result_queue();
    uwb_dw1000_stop_activity();
    enter_uwb_rest_state();
    send_uwb_idle_report(report);
}

static void uwb_time_sync_timer_callback(void *arg)
{
    (void)arg;
    if (post_dw1000_event(SEND_TIME_PACKET, NULL, 0) != ESP_OK) {
        ESP_LOGW(TAG, "Failed to post SEND_TIME_PACKET from timer");
    }
}

static void resume_time_sync_timer(void)
{
    if (s_uwb_time_sync_timer == NULL) {
        const esp_timer_create_args_t timer_args = {
            .callback = uwb_time_sync_timer_callback,
            .arg = NULL,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "uwb_time_sync"
        };
        ESP_ERROR_CHECK(esp_timer_create(&timer_args, &s_uwb_time_sync_timer));
    }

    esp_err_t err = esp_timer_restart(s_uwb_time_sync_timer, 5000000);
    if (err == ESP_ERR_INVALID_STATE) {
        ESP_ERROR_CHECK(esp_timer_start_periodic(s_uwb_time_sync_timer, 5000000));
    } else {
        ESP_ERROR_CHECK(err);
    }
}

static void pause_time_sync_timer(void)
{
    if (s_uwb_time_sync_timer == NULL) {
        return;
    }

    esp_err_t err = esp_timer_stop(s_uwb_time_sync_timer);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "Failed to stop uwb time sync timer, err=%d", err);
    }
}

void uwb_time_sync_master_timer_start(void)
{
    s_time_broadcast_enabled = true;
    if (s_uwb_radio_enabled && s_applied_uwb_status == UWB_STATUS_CTRL_BASE)
        resume_time_sync_timer();
}

void uwb_time_sync_master_timer_stop(void)
{
    /* A timer callback may already be queued; the send path checks this too. */
    s_time_broadcast_enabled = false;
    pause_time_sync_timer();
}

static bool uwb_status_is_control_plane(int status)
{
    return status == UWB_STATUS_CTRL_BASE || status == UWB_STATUS_CTRL_SLAVE;
}

static bool uwb_status_allows_ranging_frame(
    int status,
    bool is_dspl_frame,
    bool is_dsrs_frame,
    bool is_dsfi_frame,
    bool is_dsdn_frame)
{
    if (status == UWB_STATUS_RANGING_MASTER) {
        return is_dsrs_frame || is_dsdn_frame;
    }

    if (status == UWB_STATUS_RANGING_SLAVE) {
        return is_dspl_frame || is_dsfi_frame;
    }

    return false;
}


static SemaphoreHandle_t spi_mutex;

void spi_init_lock()
{
    spi_mutex = xSemaphoreCreateMutex();

    if (spi_mutex == NULL) {
        printf("Failed to create SPI mutex!\n");
        abort();
    }
}

void spi_lock() {
    //xSemaphoreTake(spi_mutex, portMAX_DELAY);
}

void spi_unlock() {
    //xSemaphoreGive(spi_mutex);
}

//测距结果共享变量（事件处理器写入，任务读取）
volatile float    twr_last_distance = 0.0f;
volatile uint16_t twr_last_dst_addr = 0;

#define RESP_DELAY_UUS 1500
#define RESP_DELAY_DTU (RESP_DELAY_UUS * UUS_TO_DWT_TIME)

uint64_t debug_dw_dtu_1;
uint64_t debug_dw_dtu_2;
uint64_t debug_dw_dtu_3;
uint64_t debug_dw_dtu_4;
uint64_t debug_dw_dtu_5;

uint16_t test_addr_poll = 0x0001;
uint16_t test_addr_resp = 0x0002;

//打印所有debug时间戳
void print_debug_timestamps(void)
{
    ESP_LOGI("AG", "Debug DW1000 Timestamps:");
    ESP_LOGI("AG", "  debug_dw_dtu_1: %llu", debug_dw_dtu_1);
    ESP_LOGI("AG", "  debug_dw_dtu_2: %llu", debug_dw_dtu_2);
    ESP_LOGI("AG", "  debug_dw_dtu_3: %llu", debug_dw_dtu_3);
    ESP_LOGI("AG", "  debug_dw_dtu_4: %llu", debug_dw_dtu_4);
    ESP_LOGI("AG", "  debug_dw_dtu_5: %llu", debug_dw_dtu_5);
}

static uint64_t poll_rx_ts;





typedef enum {
    UWB_TRACE_STAGE_IDLE = 0,
    UWB_TRACE_STAGE_INIT_ENTER,
    UWB_TRACE_STAGE_INIT_DONE,
    UWB_TRACE_STAGE_GO_RESP,
    UWB_TRACE_STAGE_RX_ENABLE,
    UWB_TRACE_STAGE_DS_TWR_TASK_LOOP,
    UWB_TRACE_STAGE_DS_TWR_POST_INITIATE,
    UWB_TRACE_STAGE_EVENT_DS_TWR_INITIATE,
    UWB_TRACE_STAGE_SEND_DS_REQUEST,
    UWB_TRACE_STAGE_SEND_DS_POLL,
    UWB_TRACE_STAGE_SEND_DS_RESP,
    UWB_TRACE_STAGE_SEND_DS_FINAL,
    UWB_TRACE_STAGE_SEND_SS_REQUEST,
    UWB_TRACE_STAGE_SEND_SS_RESP,
    UWB_TRACE_STAGE_ISR_ENTER,
    UWB_TRACE_STAGE_ISR_POST_FAIL,
    UWB_TRACE_STAGE_IRQ_EVENT,
    UWB_TRACE_STAGE_IRQ_RX_ERR,
    UWB_TRACE_STAGE_IRQ_RX_OK,
    UWB_TRACE_STAGE_IRQ_TX_DONE,
    UWB_TRACE_STAGE_RX_REPL,
    UWB_TRACE_STAGE_RX_DSPL,
    UWB_TRACE_STAGE_RX_DSRS,
    UWB_TRACE_STAGE_RX_DSFI,
    UWB_TRACE_STAGE_RESULT_QUEUE,
    UWB_TRACE_STAGE_RESULT_TASK,
    UWB_TRACE_STAGE_RESET_REINIT,
    UWB_TRACE_STAGE_SEND_POLL_WAIT_TX,
} uwb_trace_stage_t;

RTC_DATA_ATTR static uint32_t s_uwb_trace_stage = UWB_TRACE_STAGE_IDLE;
RTC_DATA_ATTR static int64_t s_uwb_trace_time_us = 0;
RTC_DATA_ATTR static uint32_t s_uwb_trace_detail0 = 0;
RTC_DATA_ATTR static uint32_t s_uwb_trace_detail1 = 0;
RTC_DATA_ATTR static uint32_t s_uwb_trace_seq = 0;
static bool s_uwb_trace_boot_reported = false;

#define UWB_INIT_FAIL_REASON_SPI_BUG_FIX   1U
#define UWB_INIT_FAIL_REASON_SPI_SLOWRATE  2U
#define UWB_INIT_FAIL_REASON_DWT_INIT      3U
#define UWB_INIT_FAIL_REASON_SPI_FASTRATE  4U
#define UWB_INIT_FAIL_ALARM_CODE           5U

static const char *uwb_trace_stage_name(uwb_trace_stage_t stage)
{
    switch (stage) {
    case UWB_TRACE_STAGE_IDLE:
        return "IDLE";
    case UWB_TRACE_STAGE_INIT_ENTER:
        return "INIT_ENTER";
    case UWB_TRACE_STAGE_INIT_DONE:
        return "INIT_DONE";
    case UWB_TRACE_STAGE_GO_RESP:
        return "GO_RESP";
    case UWB_TRACE_STAGE_RX_ENABLE:
        return "RX_ENABLE";
    case UWB_TRACE_STAGE_DS_TWR_TASK_LOOP:
        return "DS_TWR_TASK_LOOP";
    case UWB_TRACE_STAGE_DS_TWR_POST_INITIATE:
        return "DS_TWR_POST_INITIATE";
    case UWB_TRACE_STAGE_EVENT_DS_TWR_INITIATE:
        return "EVENT_DS_TWR_INITIATE";
    case UWB_TRACE_STAGE_SEND_DS_REQUEST:
        return "SEND_DS_REQUEST";
    case UWB_TRACE_STAGE_SEND_DS_POLL:
        return "SEND_DS_POLL";
    case UWB_TRACE_STAGE_SEND_DS_RESP:
        return "SEND_DS_RESP";
    case UWB_TRACE_STAGE_SEND_DS_FINAL:
        return "SEND_DS_FINAL";
    case UWB_TRACE_STAGE_SEND_SS_REQUEST:
        return "SEND_SS_REQUEST";
    case UWB_TRACE_STAGE_SEND_SS_RESP:
        return "SEND_SS_RESP";
    case UWB_TRACE_STAGE_ISR_ENTER:
        return "ISR_ENTER";
    case UWB_TRACE_STAGE_ISR_POST_FAIL:
        return "ISR_POST_FAIL";
    case UWB_TRACE_STAGE_IRQ_EVENT:
        return "IRQ_EVENT";
    case UWB_TRACE_STAGE_IRQ_RX_ERR:
        return "IRQ_RX_ERR";
    case UWB_TRACE_STAGE_IRQ_RX_OK:
        return "IRQ_RX_OK";
    case UWB_TRACE_STAGE_IRQ_TX_DONE:
        return "IRQ_TX_DONE";
    case UWB_TRACE_STAGE_RX_REPL:
        return "RX_REPL";
    case UWB_TRACE_STAGE_RX_DSPL:
        return "RX_DSPL";
    case UWB_TRACE_STAGE_RX_DSRS:
        return "RX_DSRS";
    case UWB_TRACE_STAGE_RX_DSFI:
        return "RX_DSFI";
    case UWB_TRACE_STAGE_RESULT_QUEUE:
        return "RESULT_QUEUE";
    case UWB_TRACE_STAGE_RESULT_TASK:
        return "RESULT_TASK";
    case UWB_TRACE_STAGE_RESET_REINIT:
        return "RESET_REINIT";
    case UWB_TRACE_STAGE_SEND_POLL_WAIT_TX:
        return "SEND_POLL_WAIT_TX";
    default:
        return "UNKNOWN";
    }
}

static bool uwb_trace_stage_should_log(uwb_trace_stage_t stage)
{
    switch (stage) {
    case UWB_TRACE_STAGE_GO_RESP:
    case UWB_TRACE_STAGE_ISR_POST_FAIL:
    case UWB_TRACE_STAGE_IRQ_RX_ERR:
    case UWB_TRACE_STAGE_RESULT_QUEUE:
    case UWB_TRACE_STAGE_RESET_REINIT:
        return true;
    default:
        return false;
    }
}

static void uwb_trace_stage_record(uwb_trace_stage_t stage, uint32_t detail0, uint32_t detail1, const char *note)
{
    s_uwb_trace_stage = (uint32_t)stage;
    s_uwb_trace_time_us = esp_timer_get_time();
    s_uwb_trace_detail0 = detail0;
    s_uwb_trace_detail1 = detail1;
    s_uwb_trace_seq++;

    if (!uwb_trace_stage_should_log(stage)) {
        return;
    }

    ESP_LOGW(
        TAG,
        "[TRACE] %s d0=0x%08" PRIX32 " d1=0x%08" PRIX32 "%s%s",
        uwb_trace_stage_name(stage),
        detail0,
        detail1,
        note != NULL ? " note=" : "",
        note != NULL ? note : ""
    );
}

static void IRAM_ATTR uwb_trace_stage_record_isr(uwb_trace_stage_t stage, uint32_t detail0, uint32_t detail1)
{
    s_uwb_trace_stage = (uint32_t)stage;
    s_uwb_trace_time_us = esp_timer_get_time();
    s_uwb_trace_detail0 = detail0;
    s_uwb_trace_detail1 = detail1;
    s_uwb_trace_seq++;
}

static void uwb_trace_report_boot_snapshot(void)
{
    if (s_uwb_trace_boot_reported) {
        return;
    }

    s_uwb_trace_boot_reported = true;
    ESP_LOGW(
        TAG,
        "[TRACE_BOOT] reset_reason=%d last_stage=%s seq=%" PRIu32 " last_t=%lld d0=0x%08" PRIX32 " d1=0x%08" PRIX32,
        esp_reset_reason(),
        uwb_trace_stage_name((uwb_trace_stage_t)s_uwb_trace_stage),
        s_uwb_trace_seq,
        (long long)s_uwb_trace_time_us,
        s_uwb_trace_detail0,
        s_uwb_trace_detail1
    );
}

static void uwb_report_init_failure(uint32_t reason, esp_err_t err, const char *note)
{
    port_DisableEXT_IRQ();
    system_state_post(&(system_event_t){ .id = SYS_EVT_UWB_MODE_APPLIED, .arg0 = UWB_STATUS_DISABLED }, 0);

    ESP_LOGE(TAG, "UWB init aborted, reason=%" PRIu32 " err=%d%s%s",
        reason,
        err,
        note != NULL ? " note=" : "",
        note != NULL ? note : "");
    esp_send_to_edge(KEY_ERR, CMD_UWB, UWB_INIT_FAIL_ALARM_CODE, END_EST);
}

 uint64_t ss_TWR_t;
 uint64_t ss_TWR_r;
 double   ss_TWR_d;   // 距离改为用浮点数保存（单位：米）
 
 /****************************************************************************//**
  *
  *                          Example Selection
  *
  * Uncomment ONE of the following defines to select which example to compile:
  * - DW1000_EXAMPLE_INITIATOR: This device will initiate ranging (send poll)
  * - DW1000_EXAMPLE_RESPONDER: This device will respond to ranging requests
  *
  *******************************************************************************/
 
 #define DW1000_EXAMPLE_INITIATOR    1
 #define DW1000_EXAMPLE_RESPONDER    2
 
 /* Select which example to use - change this value to switch between examples */
 #ifndef DW1000_EXAMPLE
 #define DW1000_EXAMPLE  DW1000_EXAMPLE_INITIATOR
 #endif
 
 /* External function declarations from examples */
 extern int dw_main_initiator(void);
 extern int dw_main_responder(void);
 
 /****************************************************************************//**
  *
  *                          Main Application
  *
  *******************************************************************************/
 
 void test_app_main(void)
 {
     ESP_LOGI(TAG, "========================================");
     ESP_LOGI(TAG, "   ESP32-S3 DW1000 UWB Application");
     ESP_LOGI(TAG, "========================================");
     
 #if (DW1000_EXAMPLE == DW1000_EXAMPLE_INITIATOR)
     ESP_LOGI(TAG, "Mode: DS TWR INITIATOR");
 #elif (DW1000_EXAMPLE == DW1000_EXAMPLE_RESPONDER)
     ESP_LOGI(TAG, "Mode: DS TWR RESPONDER");
 #else
     ESP_LOGE(TAG, "Invalid DW1000_EXAMPLE selection!");
     return;
 #endif
     
     ESP_LOGI(TAG, "----------------------------------------");
     ESP_LOGI(TAG, "Pin Configuration:");
     ESP_LOGI(TAG, "  SPI CLK  : GPIO%d", DW_SPI_CLK_PIN);
     ESP_LOGI(TAG, "  SPI MISO : GPIO%d", DW_SPI_MISO_PIN);
     ESP_LOGI(TAG, "  SPI MOSI : GPIO%d", DW_SPI_MOSI_PIN);
     ESP_LOGI(TAG, "  SPI CS   : GPIO%d", DW_SPI_CS_PIN);
     ESP_LOGI(TAG, "  IRQ      : GPIO%d", DW_IRQ_PIN);
     ESP_LOGI(TAG, "  RESET    : GPIO%d", DW_RESET_PIN);
     ESP_LOGI(TAG, "----------------------------------------");
 
     /* Initialize peripherals (GPIO, SPI) */
     ESP_LOGI(TAG, "Initializing peripherals...");
     if (peripherals_init() != 0)
     {
         ESP_LOGE(TAG, "Peripherals initialization failed!");
         return;
     }
     ESP_LOGI(TAG, "Peripherals initialized successfully");
 
     /* Small delay to ensure DW1000 is powered up */
     vTaskDelay(pdMS_TO_TICKS(100));
     
     /* Run the selected DW1000 example */
     ESP_LOGI(TAG, "Starting DW1000 example...");
     
 #if (DW1000_EXAMPLE == DW1000_EXAMPLE_INITIATOR)
     dw_main_initiator();
 #elif (DW1000_EXAMPLE == DW1000_EXAMPLE_RESPONDER)
     dw_main_responder();
 #endif
     
     /* Should never reach here as dw_main_xxx() has infinite loop */
     ESP_LOGE(TAG, "dw_main() returned unexpectedly!");
 }
 
 
//授时实现
extern int64_t time_offset;
extern int64_t last_pps_time;
extern int32_t last_pps_flag;

#define LAST_PPS_FLAG_UWB 1

int64_t get_time = 0;
#include "esp_timer.h"
#include "deca_regs.h"

/* Default antenna delay values for 64 MHz PRF. See NOTE 1 below. */
#define TX_ANT_DLY 16436
#define RX_ANT_DLY 16436

static const uint8_t s_supported_ranging_channels[] = {1, 2, 3, 4, 5, 7};

static const dwt_config_t s_base_uwb_config = {
    4,
    DWT_PRF_64M,
    DWT_PLEN_256,
    DWT_PAC16,
    9,
    9,
    0,
    DWT_BR_850K,
    DWT_PHRMODE_STD,
    (256 + 1 + 8 - 16)
};

static const dwt_txconfig_t s_base_uwb_tx_config = {
    0x95,
    0x9A9A9A9A
};

static uint8_t s_pending_init_channel = UWB_DEFAULT_RANGING_CHANNEL;

static uint8_t normalize_ranging_channel(uint8_t requested_channel)
{
    if (requested_channel == 0) {
        return UWB_DEFAULT_RANGING_CHANNEL;
    }

    for (size_t index = 0; index < sizeof(s_supported_ranging_channels) / sizeof(s_supported_ranging_channels[0]); ++index) {
        if (s_supported_ranging_channels[index] == requested_channel) {
            return requested_channel;
        }
    }

    ESP_LOGW(TAG, "Unsupported ranging channel=%u, fallback to %u",
        (unsigned)requested_channel,
        (unsigned)UWB_DEFAULT_RANGING_CHANNEL);
    return UWB_DEFAULT_RANGING_CHANNEL;
}

static uint8_t get_channel_pgdelay(uint8_t channel)
{
    switch (channel) {
    case 1:
        return TC_PGDELAY_CH1;
    case 2:
        return TC_PGDELAY_CH2;
    case 3:
        return TC_PGDELAY_CH3;
    case 4:
        return TC_PGDELAY_CH4;
    case 5:
        return TC_PGDELAY_CH5;
    case 7:
        return TC_PGDELAY_CH7;
    default:
        return TC_PGDELAY_CH4;
    }
}

static uint8_t uwb_request_get_channel(uint64_t request_para)
{
    uint32_t remain_para = (uint32_t)(request_para >> 32);
    return (uint8_t)(remain_para & UWB_REQUEST_CHANNEL_MASK);
}

static void prepare_uwb_init_channel(int status, uint8_t requested_channel)
{
    if (status == UWB_STATUS_CTRL_BASE || status == UWB_STATUS_CTRL_SLAVE) {
        s_pending_init_channel = UWB_FIXED_TIME_SYNC_CHANNEL;
        return;
    }

    if (status == UWB_STATUS_RANGING_MASTER || status == UWB_STATUS_RANGING_SLAVE) {
        s_pending_init_channel = normalize_ranging_channel(requested_channel);
        return;
    }

    s_pending_init_channel = s_active_ranging_channel;
}


/* Frames used in the ranging process. See NOTE 2 below. */
static uint8 tx_poll_msg[] = {0x41, 0x88, 0, 0xCA, 0xDE, 'W', 'A', 'V', 'E', 0x21, 0, 0};
static uint8 rx_resp_msg[] = {0x41, 0x88, 0, 0xCA, 0xDE, 'V', 'E', 'W', 'A', 0x10, 0x02, 0, 0, 0, 0};
static uint8 tx_final_msg[] = {0x41, 0x88, 0, 0xCA, 0xDE, 'W', 'A', 'V', 'E', 0x23, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
/* Length of the common part of the message (up to and including the function code, see NOTE 2 below). */
#define ALL_MSG_COMMON_LEN 10
/* Indexes to access some of the fields in the frames defined above. */
#define ALL_MSG_SN_IDX 2
#define FINAL_MSG_POLL_TX_TS_IDX 10
#define FINAL_MSG_RESP_RX_TS_IDX 14
#define FINAL_MSG_FINAL_TX_TS_IDX 18
#define FINAL_MSG_TS_LEN 4
/* Frame sequence number, incremented after each transmission. */

/* Buffer to store received response message.
 * Its size is adjusted to longest frame that this example code is supposed to handle. */
#define RX_BUF_LEN 128
static uint8 rx_buffer[RX_BUF_LEN];

/* Hold copy of status register state here for reference so that it can be examined at a debug breakpoint. */
static uint32 status_reg = 0;

/* UWB microsecond (uus) to device time unit (dtu, around 15.65 ps) conversion factor.
 * 1 uus = 512 / 499.2 us and 1 us = 499.2 * 128 dtu. */
#define UUS_TO_DWT_TIME 65536

/* Delay between frames, in UWB microseconds. See NOTE 4 below. */
/* This is the delay from the end of the frame transmission to the enable of the receiver, as programmed for the DW1000's wait for response feature. */
/* For 6.8Mbps, shorter frame time means faster response */
#define POLL_TX_TO_RESP_RX_DLY_UUS 300 //120
/* This is the delay from Frame RX timestamp to TX reply timestamp used for calculating/setting the DW1000's delayed TX function. */
/* For 6.8Mbps with 128 preamble, frame time is ~0.2ms */
#define RESP_RX_TO_FINAL_TX_DLY_UUS 4650//3100//6200 //1800
/* Receive response timeout. */
/* Increased for reliability - wait up to 6ms for response */
#define RESP_RX_TIMEOUT_UUS 270000 //8000
/* Preamble timeout, in multiple of PAC size. See NOTE 6 below. */
/* For PAC8, preamble 128: timeout = 128/8 = 16 */
#define PRE_TIMEOUT 8


//初始化
void uwb_dw1000_init_per(void){
   // ESP_LOGI(TAG, "Initializing peripherals...");
    if (peripherals_init() != 0)
    {
        ESP_LOGE(TAG, "Peripherals initialization failed!");
        return;
    }
    ESP_LOGI(TAG, "Peripherals initialized successfully");
   // gpio_isr_handler_add(DW_IRQ_PIN, rx_intr_handler, NULL);
    //gpio_intr_enable(DW_IRQ_PIN);
    //dwt_isr();

}

extern uint8_t UUID[32];
uint16_t uuid_addr;
void uwb_dw1000_init(void){
    s_uwb_radio_enabled = false;
    s_applied_uwb_status = UWB_STATUS_DISABLED;
    port_DisableEXT_IRQ();
    esp_err_t ret;
    uint8_t selected_channel = normalize_ranging_channel(s_pending_init_channel);
    dwt_config_t runtime_config = s_base_uwb_config;
    dwt_txconfig_t runtime_tx_config = s_base_uwb_tx_config;

    runtime_config.chan = selected_channel;
    runtime_tx_config.PGdly = get_channel_pgdelay(selected_channel);

    uwb_trace_report_boot_snapshot();
    uwb_trace_stage_record(UWB_TRACE_STAGE_INIT_ENTER, uuid_addr, selected_channel, "uwb_dw1000_init enter");
     /* Display application name. */
     //ESP_LOGI(TAG, "%s", APP_NAME);

     /* ========== DEBUG: Pre-reset SPI communication test ========== */
    // ESP_LOGI(TAG, "--- Debug: Pre-Init Diagnostics ---");
     
     /* Test SPI read before reset to check basic connectivity */
     /*
     {
         uint32 dev_id_pre = dwt_readdevid();
       //  ESP_LOGI(TAG, "[PRE-RESET] DEV_ID raw: 0x%08lX (expected 0xDECA0130)", dev_id_pre);
 
         //mismatch 以warning形式呈现，为dw1000固有错误；
         if (dev_id_pre == 0xFFFFFFFF) {
       //      ESP_LOGE(TAG, "[PRE-RESET] SPI read all 1s - check MISO connection or DW1000 power");
         } else if (dev_id_pre == 0x00000000) {
      //       ESP_LOGE(TAG, "[PRE-RESET] SPI read all 0s - check MOSI/CLK connection or CS signal");
         } else if (dev_id_pre != 0xDECA0130) {
       //      ESP_LOGW(TAG, "[PRE-RESET] DEV_ID mismatch - DW1000 may need reset");
         }
     }
         */
     
     /* Reset and initialise DW1000.
      * For initialisation, DW1000 clocks must be temporarily set to crystal speed. After initialisation SPI rate can be increased for optimum
      * performance. */
  //   ESP_LOGI(TAG, "Resetting DW1000...");
    reset_DW1000(); /* Target specific drive of RSTn line into DW1000 low for a period. */
 //    ESP_LOGI(TAG, "Reset complete, waiting for XTAL stabilization...");
     
     /* Additional delay after reset for crystal stabilization */
    Sleep(10);
     
     /* Apply DW1000 SPI bug fix - MUST be called after reset */
    ret = dw1000_spi_fix_bug();
     if (ret != ESP_OK) {
         uwb_report_init_failure(UWB_INIT_FAIL_REASON_SPI_BUG_FIX, ret, "dw1000_spi_fix_bug failed");
         return;
     }
     
  //   ESP_LOGI(TAG, "Setting SPI to slow rate for init...");
    ret = port_set_dw1000_slowrate();
     if (ret != ESP_OK) {
         uwb_report_init_failure(UWB_INIT_FAIL_REASON_SPI_SLOWRATE, ret, "port_set_dw1000_slowrate failed");
         return;
     }
     
    
    // ESP_LOGI(TAG, "Calling dwt_initialise(DWT_LOADUCODE)...");
    if (dwt_initialise(DWT_LOADUCODE) == DWT_ERROR)
     {
         /* ========== DEBUG: Initialization failure diagnostics ========== */
         ESP_LOGE(TAG, "INIT FAILED");
         
         uint32 dev_id_fail = dwt_readdevid();
         ESP_LOGE(TAG, "[INIT_FAIL] DEV_ID: 0x%08lX (need 0xDECA0130)", dev_id_fail);
         
         if (dev_id_fail != 0xDECA0130) {
             ESP_LOGE(TAG, "[INIT_FAIL] Root cause: DEV_ID mismatch!");
             ESP_LOGE(TAG, "Possible causes:");
             ESP_LOGE(TAG, "  1. SPI wiring error (check CLK/MOSI/MISO/CS)");
             ESP_LOGE(TAG, "  2. DW1000 not powered or XTAL not running");
             ESP_LOGE(TAG, "  3. SPI clock too fast for current state");
             ESP_LOGE(TAG, "  4. CS pin not properly controlled");
             ESP_LOGE(TAG, "  5. RESET pin not properly released");
         }
         
         /* Additional diagnostic reads */
         uint32 sys_cfg = dwt_read32bitreg(SYS_CFG_ID);
         uint32 sys_status = dwt_read32bitreg(SYS_STATUS_ID);
         ESP_LOGE(TAG, "[INIT_FAIL] SYS_CFG: 0x%08lX", sys_cfg);
         ESP_LOGE(TAG, "[INIT_FAIL] SYS_STATUS: 0x%08lX", sys_status);

         uwb_report_init_failure(UWB_INIT_FAIL_REASON_DWT_INIT, ESP_FAIL, "dwt_initialise failed");
         return;
     }
       //  ESP_LOGI(TAG, "DW1000 Init OK");
        ret = port_set_dw1000_fastrate();
    if (ret != ESP_OK) {
        uwb_report_init_failure(UWB_INIT_FAIL_REASON_SPI_FASTRATE, ret, "port_set_dw1000_fastrate failed");
        return;
    }
 
     /* Configure DW1000. See NOTE 7 below. */
     //spi_lock();
    dwt_configure(&runtime_config);
    dwt_configuretxrf(&runtime_tx_config);
 
     /* Apply default antenna delay value. See NOTE 1 below. */
    dwt_setrxantennadelay(RX_ANT_DLY);
    dwt_settxantennadelay(TX_ANT_DLY);
 
     /* Set expected response's delay and timeout. See NOTE 4, 5 and 6 below.
      * As this example only handles one incoming frame with always the same delay and timeout, those values can be set here once for all. */
    dwt_setrxaftertxdelay(POLL_TX_TO_RESP_RX_DLY_UUS);
    dwt_setrxtimeout(RESP_RX_TIMEOUT_UUS);
     //这里前导码的超时等待也要设置成0；就是禁用前导码超时；
     // dwt_setpreambledetecttimeout(PRE_TIMEOUT);
    dwt_setpreambledetecttimeout(0);
    // dwt_setrxtimeout(0);

         dwt_setinterrupt(
        DWT_INT_RFCG | 
        DWT_INT_RFTO | 
        DWT_INT_RXPTO |
        DWT_INT_RXOVRR |
        DWT_INT_TFRS|
        DWT_INT_RPHE |
        DWT_INT_ARFE|
        DWT_INT_RFSL|
       DWT_INT_SFDT|
        DWT_INT_RFCE
        ,
        1);
 
     //ESP_LOGI(TAG, "dw1000 init");

     //在这里设置本机地址
     //打印UUID的前六字节，取第五字节和第六字节作为地址
    dwt_setpanid(0xDECA);

    uuid_addr = (UUID[30] << 8) | UUID[31];
   // printf("Setting DW1000 address to 0x%04X based on UUID[4..5]\n", uuid_addr);

    dwt_setaddress16(uuid_addr);
    dwt_enableframefilter(DWT_FF_DATA_EN);
    //开启自动重新接收
   // dwt_en
   //dwt_setautorx(DWT_AUTORX_ENABLE);
   //dwt_rxenable();
        //中断相关配置
    port_set_deca_isr(dw1000_isr);
   // gpio_isr_handler_add(DW_IRQ_PIN, rx_intr_handler_4_deca, NULL);
    s_uwb_radio_enabled = true;
    port_EnableEXT_IRQ();
  //  spi_unlock();

        system_state_post(&(system_event_t){ .id = SYS_EVT_UWB_MODE_APPLIED, .arg0 = UWB_STATUS_IDLE }, 0);

        printf("DW1000 initialized with address 0x%04X\n", uuid_addr);

        uwb_trace_stage_record(UWB_TRACE_STAGE_INIT_DONE, uuid_addr, selected_channel, "uwb_dw1000_init done");

   
 
}
//读取时间戳的函数
static uint64 get_tx_timestamp_u64(void)
{
    uint8 ts_tab[5];
    uint64 ts = 0;
    int i;
    dwt_readtxtimestamp(ts_tab);
    for (i = 4; i >= 0; i--)
    {
        ts <<= 8;
        ts |= ts_tab[i];
    }
    return ts;
}

static uint64 get_rx_timestamp_u64(void)
{
    uint8 ts_tab[5];
    uint64 ts = 0;
    int i;
    dwt_readrxtimestamp(ts_tab);
    for (i = 4; i >= 0; i--)
    {
        ts <<= 8;
        ts |= ts_tab[i];
    }
    return ts;
}

// 读取当前系统时间戳（40bit）并返回为 uint64
static uint64 get_sys_timestamp_u64(void)
{
    uint8 ts_tab[5];
    uint64 ts = 0;
    int i;

    dwt_readsystime(ts_tab);  // 读取当前 DW1000 系统时间戳，低位在 ts_tab[0]

    for (i = 4; i >= 0; i--)
    {
        ts <<= 8;
        ts |= ts_tab[i];
    }
    return ts;
}

static bool fast_tx_error;
static void ds_TWR_initiate_internal(uint16_t dst_addr)
{
    uwb_trace_stage_record(UWB_TRACE_STAGE_SEND_DS_POLL, dst_addr, uuid_addr, "ds_TWR_initiate_internal");
    dwt_forcetrxoff();

    // 发起端：目的 = 传入对端；源 = 本机
    ds_TWR_poll_msg[5] = (uint8_t)(dst_addr & 0xFF);
    ds_TWR_poll_msg[6] = (uint8_t)(dst_addr >> 8);
    ds_TWR_poll_msg[7] = (uint8_t)(uuid_addr & 0xFF);
    ds_TWR_poll_msg[8] = (uint8_t)(uuid_addr >> 8);

    dwt_writetxdata(sizeof(ds_TWR_poll_msg), ds_TWR_poll_msg, 0);
    dwt_writetxfctrl(sizeof(ds_TWR_poll_msg), 0, 1);
    if (system_state_get_uwb_status() == UWB_STATUS_RANGING_MASTER &&
        s_ranging_control_timing.master_first_poll_tx_us == 0) {
        s_ranging_control_timing.master_first_poll_tx_us = esp_timer_get_time();
    }
    fast_tx_error = dwt_starttx(DWT_START_TX_IMMEDIATE|DWT_RESPONSE_EXPECTED) == DWT_ERROR;
}

static void rx_enable_immediate_internal(void)
{
    if (!s_uwb_radio_enabled) return;
    uwb_trace_stage_record(UWB_TRACE_STAGE_RX_ENABLE, 0, 0, "rx_enable_immediate_internal");
    dwt_setrxtimeout(0);
    dwt_rxenable(DWT_START_RX_IMMEDIATE);
}

//主机端单次发送函数
void send_poll_msg(void){
    //写入要发送的数据
    dwt_forcetrxoff();
   // printf("1");
    tx_poll_msg[ALL_MSG_SN_IDX] = frame_seq_nb;
    dwt_writetxdata(sizeof(tx_poll_msg), tx_poll_msg, 0); /* Zero offset in TX buffer. */
    dwt_writetxfctrl(sizeof(tx_poll_msg), 0, 1); /* Zero offset in TX buffer, ranging. */

    /* DEBUG: 改用手动RX enable来排查下行链路问题 */
    //这里会引入时序抖动，但是主要是为了排查问题；
    /* 1. 只发送Poll，不自动开RX */
    dwt_starttx(DWT_START_TX_IMMEDIATE);
    
    //轮询等待完成
    /* 2. 等待TX完成 */
    int wait_loops = 0;
    while (!((status_reg = dwt_read32bitreg(SYS_STATUS_ID)) & SYS_STATUS_TXFRS))
    {
        wait_loops++;
        if ((wait_loops % 200) == 0) {
            uwb_trace_stage_record(UWB_TRACE_STAGE_SEND_POLL_WAIT_TX, status_reg, (uint32_t)wait_loops, "waiting TXFRS");
        }
        vTaskDelay(1);
    };
    dwt_write32bitreg(SYS_STATUS_ID, SYS_STATUS_TXFRS); /* 清除TX完成标志 */
    uwb_trace_stage_record(UWB_TRACE_STAGE_SEND_POLL_WAIT_TX, status_reg, (uint32_t)wait_loops, "TXFRS reached");
   //ESP_LOGI(TAG, "Poll TX done");

}

bool uwb_time_broadcast_is_enabled(void)
{
    return s_time_broadcast_enabled;
}

bool uwb_time_broadcast_is_active(void)
{
    if (!s_uwb_radio_enabled || !s_time_broadcast_enabled ||
        s_applied_uwb_status != UWB_STATUS_CTRL_BASE) return false;
    if (s_broadcast_device) {
        device_last_sync_t sync;
        /* A PPS edge alone can mark the legacy time state valid before
         * an absolute clock has been set. B devices require an accepted
         * NTP clock or a valid GPS NMEA/PPS pair before transmitting. */
        if (!system_state_is_time_valid() ||
            system_state_get_last_sync(&sync) != ESP_OK || sync.unix_time_us <= 0 ||
            (sync.source != TIME_SOURCE_NTP && sync.source != TIME_SOURCE_GPS) ||
            (sync.source == TIME_SOURCE_GPS && system_state_get_gps_state() != GPS_VALID) ||
            esp_timer_get_time() + time_offset < sync.unix_time_us) return false;
    }
    return true;
}

//延时后发送指定内容(时间戳)
void send_time_packet_dw1000(){
    if (!uwb_time_broadcast_is_active()) return;
    //general_msg_buffer[0] = command_TIME[0];
    //general_msg_buffer[1] = command_;
    //这里应该发广播
    dwt_forcetrxoff();
    uint32_t delay_uus = 5000; 
    int64_to_bytes_le(esp_timer_get_time() + 5000 + time_offset, general_msg_buffer, 14);
    printf("send_time_packet_dw1000: %lld\r\n", esp_timer_get_time() + 5000 + time_offset);
    uint64 now_dtu = dwt_readsystimestamphi32();   // 当前 DW1000 时间的高 32bit
    uint64 delay_dtu = (uint64)delay_uus * UUS_TO_DWT_TIME;
    uint64 target_dtu = (now_dtu << 8) + delay_dtu;  // 补上低 8bit 再加延时
    uint32 target_high32 = (uint32)(target_dtu >> 8);

    dwt_setdelayedtrxtime(target_high32);
    //答应当前时间戳和目标时间戳，验证计算正确性
    //ESP_LOGI(TAG, "Current DW1000 time (dtu): %llu", (unsigned long long)now_dtu);
    //ESP_LOGI(TAG, "Target DW1000 time (dtu): %llu", (unsigned long long)target_dtu);
    
    //uint64_t now_dtu = dw1000_read();
    //dwt_setdelayedtrxtime(5000 * UUS_TO_DWT_TIME);//固定延时就好了
    general_msg_buffer[0] = 0x41;
    general_msg_buffer[1] = 0x88;
    general_msg_buffer[2] = frame_seq_nb++;
    general_msg_buffer[3] = 0xCA;
    general_msg_buffer[4] = 0xDE;

    general_msg_buffer[5] = 0xFF;
    general_msg_buffer[6] = 0xFF;
    general_msg_buffer[7] = 'V';
    general_msg_buffer[8] = 'E';

    general_msg_buffer[9] = 0x21;

    //general_msg_buffer[62] = 0;
    //general_msg_buffer[63] = 0;



    memcpy(general_msg_buffer + 10, command_TIME, 4);
    dwt_writetxdata(sizeof(general_msg_buffer), general_msg_buffer, 0); /* Zero offset in TX buffer. */
    dwt_writetxfctrl(sizeof(general_msg_buffer), 0, 1); /* Zero offset in TX buffer, ranging. */
    dwt_starttx(1);//DWT_START_TX_DELAYED
/*
    while (!((status_reg = dwt_read32bitreg(SYS_STATUS_ID)) & SYS_STATUS_TXFRS))
    { vTaskDelay(1); };
    dwt_write32bitreg(SYS_STATUS_ID, SYS_STATUS_TXFRS); 清除TX完成标志 
    */


}

static void final_msg_set_ts(uint8 *ts_field, uint64 ts)
{
    int i;
    for (i = 0; i < FINAL_MSG_TS_LEN; i++)
    {
        ts_field[i] = (uint8) ts;
        ts >>= 8;
    }
}

static void final_msg_get_ts(const uint8 *ts_field, uint32 *ts)
{
    int i;
    *ts = 0;
    for (i = 0; i < FINAL_MSG_TS_LEN; i++)
    {
        *ts += ts_field[i] << (i * 8);
    }
}

//这个稍微修改下，让接收端可以辨别其类型


//ds-TWR
void ds_TWR_request_poll(uint16_t dst_addr){
    //spi_lock();
    uwb_trace_stage_record(UWB_TRACE_STAGE_SEND_DS_REQUEST, dst_addr, uuid_addr, "ds_TWR_request_poll");
    dwt_forcetrxoff();
    ds_TWR_request_poll_msg[5] = (uint8_t)(dst_addr & 0xFF);
    ds_TWR_request_poll_msg[6] = (uint8_t)(dst_addr >> 8);
    ds_TWR_request_poll_msg[7] = (uint8_t)(uuid_addr & 0xFF);
    ds_TWR_request_poll_msg[8] = (uint8_t)(uuid_addr >> 8);

    //send_poll_msg();
    //tx_poll_msg[ALL_MSG_SN_IDX] = frame_seq_nb;
    dwt_writetxdata(sizeof(ds_TWR_request_poll_msg), ds_TWR_request_poll_msg, 0); /* Zero offset in TX buffer. */
    //vTaskDelay(pdMS_TO_TICKS(5)); //这里加个小延时
    dwt_writetxfctrl(sizeof(ds_TWR_request_poll_msg), 0, 1); /* Zero offset in TX buffer, ranging. */
   // vTaskDelay(pdMS_TO_TICKS(5)); //这里加个小延时

    dwt_starttx(DWT_START_TX_IMMEDIATE|DWT_RESPONSE_EXPECTED);//看看效果1
   // spi_unlock();
}

void ds_TWR_initiate(uint16_t dst_addr){
    uwb_trace_stage_record(UWB_TRACE_STAGE_DS_TWR_POST_INITIATE, dst_addr, 0, "post DS_TWR_INITIATE_EVENT");
    if (post_dw1000_event(DS_TWR_INITIATE_EVENT, &dst_addr, sizeof(dst_addr)) != ESP_OK) {
        ESP_LOGW(TAG, "Failed to post DS_TWR_INITIATE_EVENT for 0x%04X", dst_addr);
    }
}

void ds_TWR_respond(uint16_t dst_addr){
    //spi_lock();
    uwb_trace_stage_record(UWB_TRACE_STAGE_SEND_DS_RESP, dst_addr, uuid_addr, "ds_TWR_respond");
    dwt_forcetrxoff();

    // 响应端：目的 = 传入对端(发起端)；源 = 本机
    ds_TWR_response_msg[5] = (uint8_t)(dst_addr & 0xFF);
    ds_TWR_response_msg[6] = (uint8_t)(dst_addr >> 8);
    ds_TWR_response_msg[7] = (uint8_t)(uuid_addr & 0xFF);
    ds_TWR_response_msg[8] = (uint8_t)(uuid_addr >> 8);

    dwt_writetxdata(sizeof(ds_TWR_response_msg), ds_TWR_response_msg, 0);
  //  vTaskDelay(pdMS_TO_TICKS(5)); //这里加个小延时
    dwt_writetxfctrl(sizeof(ds_TWR_response_msg), 0, 1);
    //debug_dw_dtu_3 = get_sys_timestamp_u64();
    fast_tx_error = dwt_starttx(DWT_START_TX_IMMEDIATE|DWT_RESPONSE_EXPECTED) == DWT_ERROR;
   // spi_unlock();
}

void ds_TWR_send_done(uint16_t dst_addr, uint16_t done_count)
{
    uwb_trace_stage_record(UWB_TRACE_STAGE_SEND_DS_RESP, dst_addr, done_count, "ds_TWR_send_done");
    dwt_forcetrxoff();

    ds_done_msg[2] = frame_seq_nb++;
    ds_done_msg[5] = (uint8_t)(dst_addr & 0xFF);
    ds_done_msg[6] = (uint8_t)(dst_addr >> 8);
    ds_done_msg[7] = (uint8_t)(uuid_addr & 0xFF);
    ds_done_msg[8] = (uint8_t)(uuid_addr >> 8);
    memset(&ds_done_msg[14], 0, sizeof(ds_done_msg) - 14);
    ds_done_msg[14] = (uint8_t)(done_count & 0xFF);

    dwt_writetxdata(sizeof(ds_done_msg), ds_done_msg, 0);
    dwt_writetxfctrl(sizeof(ds_done_msg), 0, 1);
    fast_tx_error = dwt_starttx(DWT_START_TX_IMMEDIATE | DWT_RESPONSE_EXPECTED) == DWT_ERROR;
}

//#define
void ds_TWR_final(uint16_t dst_addr){
      //  spi_lock();
   // dwt_forcetrxoff();
    uint64_t tx_ts = get_tx_timestamp_u64();
    uint64_t rx_ts = get_rx_timestamp_u64();
    uint64_t tx_ts_target  = rx_ts + RESP_DELAY_DTU;
    uint64_t final_tx_ts = tx_ts_target + TX_ANT_DLY;
    uint32_t target_high32 = (uint32_t)(tx_ts_target >> 8);


    dwt_setdelayedtrxtime(target_high32);
    uwb_trace_stage_record(UWB_TRACE_STAGE_SEND_DS_FINAL, dst_addr, target_high32, "ds_TWR_final");

    ds_final_msg[5] = (uint8_t)(dst_addr & 0xFF);
    ds_final_msg[6] = (uint8_t)(dst_addr >> 8);
    ds_final_msg[7] = (uint8_t)(uuid_addr & 0xFF);
    ds_final_msg[8] = (uint8_t)(uuid_addr >> 8);

    final_msg_set_ts(&ds_final_msg[14], tx_ts);
    final_msg_set_ts(&ds_final_msg[18], rx_ts);
    final_msg_set_ts(&ds_final_msg[22], final_tx_ts);
    //send_poll_msg();
    //tx_poll_msg[ALL_MSG_SN_IDX] = frame_seq_nb;
    dwt_forcetrxoff();
    dwt_writetxdata(sizeof(ds_final_msg), ds_final_msg, 0); /* Zero offset in TX buffer. */
    //vTaskDelay(pdMS_TO_TICKS(5)); //这里加个小延时
    dwt_writetxfctrl(sizeof(ds_final_msg), 0, 1); /* Zero offset in TX buffer, ranging. */

     // 5. 启动“延时发送”
     //debug_dw_dtu_4 = get_sys_timestamp_u64();
     int ret = dwt_starttx(DWT_START_TX_DELAYED|DWT_RESPONSE_EXPECTED);
     //spi_unlock();

     //打印接收时间戳和发送时间戳
 
     fast_tx_error = ret == DWT_ERROR;
     if (ret == DWT_ERROR) {
         ESP_LOGE(TAG, "[RESP] dwt_starttx(DWT_START_TX_DELAYED))");
     } else {
        // ESP_LOGI(TAG, "[RESP] dwt_starttx(DWT_START_TX_DELAYED) OK");
     }
}

//主机请求函数：接收对端短地址，按照地址填入MAC头
void ss_TWR_request(uint16_t dst_addr){
    uwb_trace_stage_record(UWB_TRACE_STAGE_SEND_SS_REQUEST, dst_addr, uuid_addr, "ss_TWR_request");
   dwt_forcetrxoff();

    // 目的 = 调用者传入的对端地址；源 = 本机
    ss_TWR_request_msg[5] = (uint8_t)(dst_addr & 0xFF);
    ss_TWR_request_msg[6] = (uint8_t)(dst_addr >> 8);
    ss_TWR_request_msg[7] = (uint8_t)(uuid_addr & 0xFF);
    ss_TWR_request_msg[8] = (uint8_t)(uuid_addr >> 8);

    dwt_writetxdata(sizeof(ss_TWR_request_msg), ss_TWR_request_msg, 0); /* Zero offset in TX buffer. */
    dwt_writetxfctrl(sizeof(ss_TWR_request_msg), 0, 1); /* Zero offset in TX buffer, ranging. */

    dwt_starttx(DWT_START_TX_IMMEDIATE|DWT_RESPONSE_EXPECTED);
}

//从机响应函数：接收对端短地址（即请求方地址），按地址填入MAC头后延时发送
void ss_TWR_response(uint16_t dst_addr){
    uint64_t rx_ts = get_rx_timestamp_u64();
    uint64_t tx_ts_target  = rx_ts + RESP_DELAY_DTU;
    uint32_t target_high32 = (uint32_t)(tx_ts_target >> 8);

    uwb_trace_stage_record(UWB_TRACE_STAGE_SEND_SS_RESP, dst_addr, target_high32, "ss_TWR_response");

    dwt_forcetrxoff();
    dwt_setdelayedtrxtime(target_high32);

    // 目的 = 调用者传入的对端地址；源 = 本机
    ss_TWR_response_msg[5] = (uint8_t)(dst_addr & 0xFF);
    ss_TWR_response_msg[6] = (uint8_t)(dst_addr >> 8);
    ss_TWR_response_msg[7] = (uint8_t)(uuid_addr & 0xFF);
    ss_TWR_response_msg[8] = (uint8_t)(uuid_addr >> 8);

    dwt_writetxdata(sizeof(ss_TWR_response_msg), ss_TWR_response_msg, 0);
    dwt_writetxfctrl(sizeof(ss_TWR_response_msg), 0, 1);

    int ret = dwt_starttx(DWT_START_TX_DELAYED|DWT_RESPONSE_EXPECTED);
    if (ret == DWT_ERROR) {
        ESP_LOGE(TAG, "[RESP] dwt_starttx(DWT_START_TX_DELAYED))");
    } else {
        ESP_LOGI(TAG, "[RESP] dwt_starttx(DWT_START_TX_DELAYED) OK");
    }
}

void ss_TWR_calculate_distance(){

}

void test_4_rx(){
    uwb_trace_stage_record(UWB_TRACE_STAGE_RX_ENABLE, 0, 0, "post RX_ENABLE_IMMEDIATE");
    if (post_dw1000_event(RX_ENABLE_IMMEDIATE, NULL, 0) != ESP_OK) {
        ESP_LOGW(TAG, "Failed to post RX_ENABLE_IMMEDIATE event");
    }
}

//从机接收中断
//从机测距标志位
bool ss_TWR_request_received = true;

//IRQ引脚拉高后的回调函数
int64_t irq_tri_time = 0;

void IRAM_ATTR rx_intr_handler_4_deca(void *arg)
{
    if (port_deca_isr) {
        port_deca_isr();   // 调用DW1000 ISR
    }
}

void dw1000_isr(void)
{
    // 👉 把你原来 rx_intr_handler 的“核心逻辑”放这里
    port_DisableEXT_IRQ();
    if (!s_uwb_radio_enabled) return;
    sync_time_local = esp_timer_get_time();
    uwb_trace_stage_record_isr(UWB_TRACE_STAGE_ISR_ENTER, (uint32_t)sync_time_local, 0);
    //time_offset = get_time - rx_time;
    /*
    if(ss_TWR_request_received == true){
        //接到之后立刻读当前rx时间戳并加一个偏移并写入发送时间寄存器，并启动发送
        uint64_t rx_ts = dwt_readrxtimestamphi32();  // 高32位
                rx_ts <<= 8;                                 // 对齐到 40bit 格式的高位
                rx_ts |= dwt_readrxtimestamplo32() & 0xFF;
                rx_ts = rx_ts + 2000000000;
                uint32_t target_high32 = (uint32_t)(rx_ts >> 8);
                dwt_setdelayedtrxtime(target_high32);
                dwt_writetxdata(sizeof(ss_TWR_response_msg), ss_TWR_response_msg, 0);
                dwt_writetxfctrl(sizeof(ss_TWR_response_msg), 0, 1);
                dwt_starttx(DWT_START_TX_DELAYED);

    }
                */
  
                BaseType_t xHigherPriorityTaskWoken = pdFALSE;
                esp_err_t err = esp_event_isr_post_to(
                    dw1000_loop_handle,
                    DW1000_EVENT_BASE,
                    IRQ_TRRIGER,
                    NULL,
                    0,
                    &xHigherPriorityTaskWoken
                );

                if (err != ESP_OK) {
                    uwb_trace_stage_record_isr(UWB_TRACE_STAGE_ISR_POST_FAIL, (uint32_t)err, 0);
                    port_EnableEXT_IRQ();
                    return;
                }
            
                if (xHigherPriorityTaskWoken) {
                    portYIELD_FROM_ISR();
                }
}

void IRAM_ATTR rx_intr_handler(void *arg){
    sync_time_local = esp_timer_get_time();
    //time_offset = get_time - rx_time;
    /*
    if(ss_TWR_request_received == true){
        //接到之后立刻读当前rx时间戳并加一个偏移并写入发送时间寄存器，并启动发送
        uint64_t rx_ts = dwt_readrxtimestamphi32();  // 高32位
                rx_ts <<= 8;                                 // 对齐到 40bit 格式的高位
                rx_ts |= dwt_readrxtimestamplo32() & 0xFF;
                rx_ts = rx_ts + 2000000000;
                uint32_t target_high32 = (uint32_t)(rx_ts >> 8);
                dwt_setdelayedtrxtime(target_high32);
                dwt_writetxdata(sizeof(ss_TWR_response_msg), ss_TWR_response_msg, 0);
                dwt_writetxfctrl(sizeof(ss_TWR_response_msg), 0, 1);
                dwt_starttx(DWT_START_TX_DELAYED);

    }
                */
  
                BaseType_t xHigherPriorityTaskWoken = pdFALSE;
                esp_err_t err = esp_event_isr_post_to(
                    dw1000_loop_handle,
                    DW1000_EVENT_BASE,
                    IRQ_TRRIGER,
                    NULL,
                    0,
                    &xHigherPriorityTaskWoken
                );

                if (err != ESP_OK) {
                    port_EnableEXT_IRQ();
                    return;
                }
            
                if (xHigherPriorityTaskWoken) {
                    portYIELD_FROM_ISR();
                }
}
    
//配置一个引脚，上升沿中断
//配置中断回调函数为rx_intr_handler
//使用gpio_config

void config_rx_interrupt(void){
   gpio_set_intr_type(DW_IRQ_PIN, GPIO_INTR_NEGEDGE);
   gpio_install_isr_service(0);
   gpio_isr_handler_add(DW_IRQ_PIN, rx_intr_handler, NULL);
}
//打包一个函数，读当前tx rx 和系统时间戳并打印

// 读并打印当前 TX/RX/系统时间戳（单位：dtu，40bit 展开为 uint64）
void uwb_dump_timestamps(void)
{
    // 1) 当前 TX 时间戳
    uint64_t tx_ts = 0;
    {
        uint32_t hi = dwt_readtxtimestamphi32();
        uint32_t lo = dwt_readtxtimestamplo32();
        tx_ts  = ((uint64_t)hi << 8) | (lo & 0xFFu);
    }

    // 2) 当前 RX 时间戳
    uint64_t rx_ts = 0;
    {
        uint32_t hi = dwt_readrxtimestamphi32();
        uint32_t lo = dwt_readrxtimestamplo32();
        rx_ts  = ((uint64_t)hi << 8) | (lo & 0xFFu);
    }

    // 3) 当前系统时间戳 SYS_TIME（40bit）
    uint8_t ts_raw[5] = {0};
    dwt_readsystime(ts_raw);  // 低位在 ts_raw[0]
    uint64_t sys_ts = 0;
    sys_ts |= (uint64_t)ts_raw[0];
    sys_ts |= (uint64_t)ts_raw[1] << 8;
    sys_ts |= (uint64_t)ts_raw[2] << 16;
    sys_ts |= (uint64_t)ts_raw[3] << 24;
    sys_ts |= (uint64_t)ts_raw[4] << 32;

    ESP_LOGI(TAG, "[TS] TX ts(dtu):  %llu", (unsigned long long)tx_ts);
    ESP_LOGI(TAG, "[TS] RX ts(dtu):  %llu", (unsigned long long)rx_ts);
    ESP_LOGI(TAG, "[TS] SYS ts(dtu): %llu", (unsigned long long)sys_ts);
}

//错误累计次数
static uint32_t error_count = 0;
static int64_t s_last_reinit_us = 0;
static bool s_reinit_pending = false;
#define DW1000_RX_ERROR_REINIT_THRESHOLD 10
#define DW1000_REINIT_COOLDOWN_US 200000
//累计测距次数
static uint32_t ranging_sus_count = 0;
static twr_record_t twr_records[7] = {0}; // 缓冲区存储7次成功测距记录

typedef struct {
    uint64_t poll_rx_ts;
    uint64_t resp_tx_ts;
    uint64_t final_rx_ts;
    int64_t poll_rx_time_us;
    int64_t final_rx_time_us;
    int64_t queue_push_time_us;
    uint8_t rx_buffer[RX_BUF_LEN];
} twr_result_msg_t;

typedef struct {
    uint32_t sample_count;
    int64_t batch_start_us;
    int64_t total_poll_to_final_us;
    int64_t total_final_to_queue_us;
    int64_t total_queue_wait_us;
    int64_t total_calc_us;
    int64_t total_done_send_us;
    int64_t total_rearm_post_us;
    int64_t total_end_to_end_us;
    int64_t max_end_to_end_us;
    int64_t min_end_to_end_us;
} slave_ranging_timing_stats_t;

typedef struct {
    int status;
    uint16_t target_addr;
    uint8_t ranging_channel;
} uwb_mode_context_t;

static QueueHandle_t twr_result_queue = NULL;
static TaskHandle_t twr_result_task_handle = NULL;
static uint16_t twr_addr = 0x0000;
static volatile uint8_t s_master_done_count = 0;
static int64_t s_slave_sample_poll_rx_time_us = 0;
static slave_ranging_timing_stats_t s_slave_timing_stats = {0};
static void twr_result_task(void *arg);
static uwb_mode_context_t s_uwb_recovery_context = {
    .status = UWB_STATUS_IDLE,
    .target_addr = 0,
    .ranging_channel = UWB_DEFAULT_RANGING_CHANNEL,
};

static void clear_twr_result_queue(void)
{
    if (twr_result_queue == NULL) {
        return;
    }

    twr_result_msg_t dropped_msg;
    while (xQueueReceive(twr_result_queue, &dropped_msg, 0) == pdTRUE) {
    }
}

static void reset_master_ranging_control_timing(void)
{
    s_ranging_control_timing.master_command_received_us = 0;
    s_ranging_control_timing.master_mode_enter_us = 0;
    s_ranging_control_timing.master_first_poll_tx_us = 0;
    s_ranging_control_timing.master_target_addr = 0;
}

static void reset_slave_ranging_control_timing(void)
{
    s_ranging_control_timing.slave_command_received_us = 0;
    s_ranging_control_timing.slave_mode_enter_us = 0;
    s_ranging_control_timing.slave_target_addr = 0;
}

void uwb_note_ranging_command_received(uint16_t command_code, uint16_t target_addr)
{
    int64_t now_us = esp_timer_get_time();

    if (command_code == 4) {
        reset_master_ranging_control_timing();
        s_ranging_control_timing.master_command_received_us = now_us;
        s_ranging_control_timing.master_target_addr = target_addr;
        return;
    }

    if (command_code == 5) {
        reset_slave_ranging_control_timing();
        s_ranging_control_timing.slave_command_received_us = now_us;
        s_ranging_control_timing.slave_target_addr = target_addr;
    }
}

static void reset_slave_ranging_timing_stats(void)
{
    memset(&s_slave_timing_stats, 0, sizeof(s_slave_timing_stats));
    s_slave_timing_stats.min_end_to_end_us = -1;
    s_slave_sample_poll_rx_time_us = 0;
}

static void update_slave_ranging_timing_stats(
    int64_t poll_rx_time_us,
    int64_t final_rx_time_us,
    int64_t queue_push_time_us,
    int64_t queue_pop_time_us,
    int64_t calc_done_time_us,
    int64_t done_send_time_us,
    int64_t rx_rearm_post_time_us)
{
    int64_t poll_to_final_us = final_rx_time_us - poll_rx_time_us;
    int64_t final_to_queue_us = queue_push_time_us - final_rx_time_us;
    int64_t queue_wait_us = queue_pop_time_us - queue_push_time_us;
    int64_t calc_us = calc_done_time_us - queue_pop_time_us;
    int64_t done_send_us = done_send_time_us - calc_done_time_us;
    int64_t rearm_post_us = 0;
    int64_t end_to_end_us = done_send_time_us - poll_rx_time_us;

    if (rx_rearm_post_time_us > 0) {
        rearm_post_us = rx_rearm_post_time_us - done_send_time_us;
    }

    if (s_slave_timing_stats.sample_count == 0) {
        s_slave_timing_stats.batch_start_us = poll_rx_time_us;
        s_slave_timing_stats.min_end_to_end_us = end_to_end_us;
        s_slave_timing_stats.max_end_to_end_us = end_to_end_us;
    } else {
        if (end_to_end_us < s_slave_timing_stats.min_end_to_end_us) {
            s_slave_timing_stats.min_end_to_end_us = end_to_end_us;
        }
        if (end_to_end_us > s_slave_timing_stats.max_end_to_end_us) {
            s_slave_timing_stats.max_end_to_end_us = end_to_end_us;
        }
    }

    s_slave_timing_stats.sample_count++;
    s_slave_timing_stats.total_poll_to_final_us += poll_to_final_us;
    s_slave_timing_stats.total_final_to_queue_us += final_to_queue_us;
    s_slave_timing_stats.total_queue_wait_us += queue_wait_us;
    s_slave_timing_stats.total_calc_us += calc_us;
    s_slave_timing_stats.total_done_send_us += done_send_us;
    s_slave_timing_stats.total_rearm_post_us += rearm_post_us;
    s_slave_timing_stats.total_end_to_end_us += end_to_end_us;
}

static void log_slave_ranging_timing_stats(int64_t upload_call_time_us)
{
    if (s_slave_timing_stats.sample_count == 0 || s_slave_timing_stats.batch_start_us == 0) {
        return;
    }

    double sample_count = (double)s_slave_timing_stats.sample_count;
    double first_poll_to_upload_call_ms = (double)(upload_call_time_us - s_slave_timing_stats.batch_start_us) / 1000.0;
    double slave_cmd_to_first_poll_ms = -1.0;
    double slave_cmd_to_mode_ms = -1.0;
    double slave_cmd_to_upload_call_ms = -1.0;
    double avg_poll_to_final_ms = (double)s_slave_timing_stats.total_poll_to_final_us / sample_count / 1000.0;
    double avg_final_to_queue_ms = (double)s_slave_timing_stats.total_final_to_queue_us / sample_count / 1000.0;
    double avg_queue_wait_ms = (double)s_slave_timing_stats.total_queue_wait_us / sample_count / 1000.0;
    double avg_calc_ms = (double)s_slave_timing_stats.total_calc_us / sample_count / 1000.0;
    double avg_done_send_ms = (double)s_slave_timing_stats.total_done_send_us / sample_count / 1000.0;
    double avg_rearm_post_ms = (double)s_slave_timing_stats.total_rearm_post_us / sample_count / 1000.0;
    double avg_end_to_end_ms = (double)s_slave_timing_stats.total_end_to_end_us / sample_count / 1000.0;
    double min_end_to_end_ms = (double)s_slave_timing_stats.min_end_to_end_us / 1000.0;
    double max_end_to_end_ms = (double)s_slave_timing_stats.max_end_to_end_us / 1000.0;

    if (s_ranging_control_timing.slave_command_received_us > 0) {
        slave_cmd_to_first_poll_ms =
            (double)(s_slave_timing_stats.batch_start_us - s_ranging_control_timing.slave_command_received_us) / 1000.0;
        slave_cmd_to_upload_call_ms =
            (double)(upload_call_time_us - s_ranging_control_timing.slave_command_received_us) / 1000.0;
    }

    if (s_ranging_control_timing.slave_command_received_us > 0 &&
        s_ranging_control_timing.slave_mode_enter_us > 0) {
        slave_cmd_to_mode_ms =
            (double)(s_ranging_control_timing.slave_mode_enter_us - s_ranging_control_timing.slave_command_received_us) / 1000.0;
    }

    ESP_LOGI(TAG,
        "Slave ranging timing summary:\n"
        "  ctrl : cmd_to_mode=%.3f ms cmd_to_first_poll=%.3f ms cmd_to_upload_call=%.3f ms\n"
        "  batch: samples=%lu first_poll_to_upload_call=%.3f ms\n"
        "  avg  : poll_to_final=%.3f ms final_to_queue=%.3f ms queue_wait=%.3f ms calc=%.3f ms done_send=%.3f ms rearm_post=%.3f ms\n"
        "  e2e  : avg=%.3f ms min=%.3f ms max=%.3f ms",
        slave_cmd_to_mode_ms,
        slave_cmd_to_first_poll_ms,
        slave_cmd_to_upload_call_ms,
        (unsigned long)s_slave_timing_stats.sample_count,
        first_poll_to_upload_call_ms,
        avg_poll_to_final_ms,
        avg_final_to_queue_ms,
        avg_queue_wait_ms,
        avg_calc_ms,
        avg_done_send_ms,
        avg_rearm_post_ms,
        avg_end_to_end_ms,
        min_end_to_end_ms,
        max_end_to_end_ms);
}

static void log_master_ranging_control_timing(void)
{
    if (s_ranging_control_timing.master_command_received_us <= 0) {
        return;
    }

    double cmd_to_mode_ms = -1.0;
    double mode_to_first_poll_ms = -1.0;
    double cmd_to_first_poll_ms = -1.0;

    if (s_ranging_control_timing.master_mode_enter_us > 0) {
        cmd_to_mode_ms =
            (double)(s_ranging_control_timing.master_mode_enter_us - s_ranging_control_timing.master_command_received_us) / 1000.0;
    }

    if (s_ranging_control_timing.master_mode_enter_us > 0 &&
        s_ranging_control_timing.master_first_poll_tx_us > 0) {
        mode_to_first_poll_ms =
            (double)(s_ranging_control_timing.master_first_poll_tx_us - s_ranging_control_timing.master_mode_enter_us) / 1000.0;
    }

    if (s_ranging_control_timing.master_first_poll_tx_us > 0) {
        cmd_to_first_poll_ms =
            (double)(s_ranging_control_timing.master_first_poll_tx_us - s_ranging_control_timing.master_command_received_us) / 1000.0;
    }

    ESP_LOGI(TAG,
        "Master ranging control timing: cmd_to_mode=%.3f ms mode_to_first_poll=%.3f ms cmd_to_first_poll=%.3f ms target=0x%04X",
        cmd_to_mode_ms,
        mode_to_first_poll_ms,
        cmd_to_first_poll_ms,
        s_ranging_control_timing.master_target_addr);
}

static void save_uwb_mode_context(int status, uint16_t target_addr, uint8_t ranging_channel)
{
    s_uwb_recovery_context.status = status;
    s_uwb_recovery_context.target_addr = target_addr;
    s_uwb_recovery_context.ranging_channel = normalize_ranging_channel(ranging_channel);
}

static void snapshot_current_uwb_mode_context(void)
{
    esp_dss_uwb_status_t current_status = system_state_get_uwb_status();
    switch (current_status) {
    case UWB_STATUS_RANGING_MASTER:
        save_uwb_mode_context(UWB_STATUS_RANGING_MASTER, twr_addr, s_active_ranging_channel);
        break;
    case UWB_STATUS_CTRL_BASE:
    case UWB_STATUS_CTRL_SLAVE:
    case UWB_STATUS_RANGING_SLAVE:
    case UWB_STATUS_IDLE:
    case UWB_STATUS_DISABLED:
        save_uwb_mode_context(current_status, 0, s_active_ranging_channel);
        break;
    default:
        save_uwb_mode_context(UWB_STATUS_IDLE, 0, s_active_ranging_channel);
        break;
    }
}

static void apply_uwb_mode_context(int status, uint16_t target_addr, uint8_t ranging_channel)
{
    uint8_t normalized_ranging_channel = normalize_ranging_channel(ranging_channel);

    s_applied_uwb_status = status;
    save_uwb_mode_context(status, target_addr, normalized_ranging_channel);
    s_master_done_count = 0;
    reset_slave_ranging_timing_stats();

    switch (status) {
    case UWB_STATUS_CTRL_BASE:
        twr_addr = 0;
        uwb_ctrl_base_placeholder_enter();
        if (s_time_broadcast_enabled) resume_time_sync_timer();
        break;
    case UWB_STATUS_CTRL_SLAVE:
        twr_addr = 0;
        rx_enable_immediate_internal();
        break;
    case UWB_STATUS_RANGING_MASTER:
        ranging_sus_count = 0;
        memset(twr_records, 0, sizeof(twr_records));
        twr_addr = target_addr;
        s_active_ranging_channel = normalized_ranging_channel;
        s_ranging_control_timing.master_mode_enter_us = esp_timer_get_time();
        s_ranging_control_timing.master_first_poll_tx_us = 0;
        dss_ds_twr_start(target_addr);
        break;
    case UWB_STATUS_RANGING_SLAVE:
        ranging_sus_count = 0;
        memset(twr_records, 0, sizeof(twr_records));
        twr_addr = 0;
        s_active_ranging_channel = normalized_ranging_channel;
        s_ranging_control_timing.slave_mode_enter_us = esp_timer_get_time();
        if (twr_result_task_handle == NULL) {
            xTaskCreatePinnedToCore(twr_result_task, "twr_result_task", 8192, NULL, 6, &twr_result_task_handle, 1);
        }
        rx_enable_immediate_internal();
        break;
    case UWB_STATUS_DISABLED:
        twr_addr = 0;
        s_master_done_count = 0;
        break;
    case UWB_STATUS_IDLE:
    default:
        twr_addr = 0;
        s_master_done_count = 0;
        break;
    }

    system_state_post(&(system_event_t){
        .id = SYS_EVT_UWB_MODE_APPLIED,
        .arg0 = (uint64_t)status,
    }, 0);
}

static void enter_uwb_rest_state(void)
{
    if (!s_broadcast_device) {
        apply_uwb_mode_context(UWB_STATUS_IDLE, 0, s_active_ranging_channel);
        return;
    }

    /* Ranging may use a different channel and stop_activity masks the IRQ.
     * Restore the time radio configuration before resuming B broadcasts. */
    prepare_uwb_init_channel(UWB_STATUS_CTRL_BASE, UWB_FIXED_TIME_SYNC_CHANNEL);
    uwb_dw1000_init();
    if (s_uwb_radio_enabled)
        apply_uwb_mode_context(UWB_STATUS_CTRL_BASE, 0, UWB_FIXED_TIME_SYNC_CHANNEL);
}

static void request_reset_and_reinit_dw1000(uint32_t reason)
{
    if (!s_uwb_radio_enabled) return;
    int64_t now_us = esp_timer_get_time();

    if (s_reinit_pending) {
        return;
    }

    if ((now_us - s_last_reinit_us) < DW1000_REINIT_COOLDOWN_US) {
        return;
    }

    snapshot_current_uwb_mode_context();
    s_reinit_pending = true;
    if (post_dw1000_event(UWB_FAULT_RECOVER_EVENT, NULL, 0) != ESP_OK) {
        s_reinit_pending = false;
        ESP_LOGW(TAG, "request reinit failed, reason=0x%08" PRIX32, reason);
    }
}

static void twr_result_task(void *arg)
{
    twr_result_msg_t result_msg;

    while (1) {
        if (xQueueReceive(twr_result_queue, &result_msg, pdMS_TO_TICKS(DSS_SLAVE_RESULT_TIMEOUT_MS)) != pdTRUE) {
            if (system_state_get_uwb_status() == UWB_STATUS_RANGING_SLAVE) {
                ESP_LOGI(TAG, "Ranging slave timeout, exit to idle");
                twr_result_task_handle = NULL;
                request_enter_idle_state(UWB_IDLE_REPORT_SLAVE_FAIL, "slave timeout");
                vTaskDelete(NULL);
            }
            continue;
        }

        uint32 poll_tx_ts, resp_rx_ts, final_tx_ts;
        uint32 poll_rx_ts_32, resp_tx_ts_32, final_rx_ts_32;
        double Ra, Rb, Da, Db, tof, distance;
        int64 tof_dtu;
        uint16_t dst_addr;
        int64_t queue_pop_time_us = esp_timer_get_time();
        int64_t calc_done_time_us;
        int64_t done_send_time_us;
        int64_t rx_rearm_post_time_us = 0;

        final_msg_get_ts(&result_msg.rx_buffer[14], &poll_tx_ts);
        final_msg_get_ts(&result_msg.rx_buffer[18], &resp_rx_ts);
        final_msg_get_ts(&result_msg.rx_buffer[22], &final_tx_ts);

        poll_rx_ts_32 = (uint32)result_msg.poll_rx_ts;
        resp_tx_ts_32 = (uint32)result_msg.resp_tx_ts;
        final_rx_ts_32 = (uint32)result_msg.final_rx_ts;
        Ra = (double)(resp_rx_ts - poll_tx_ts);
        Rb = (double)(final_rx_ts_32 - resp_tx_ts_32);
        Da = (double)(final_tx_ts - resp_rx_ts);
        Db = (double)(resp_tx_ts_32 - poll_rx_ts_32);
        tof_dtu = (int64)((Ra * Rb - Da * Db) / (Ra + Rb + Da + Db));

        tof = tof_dtu * DWT_TIME_UNITS;
        distance = tof * 299702547.0;
        dst_addr = (result_msg.rx_buffer[8] << 8) | result_msg.rx_buffer[7];

        twr_last_distance = (float)distance;
        twr_last_dst_addr = dst_addr;
        calc_done_time_us = esp_timer_get_time();
        uwb_trace_stage_record(UWB_TRACE_STAGE_RESULT_TASK, dst_addr, ranging_sus_count, "twr_result_task distance ready");

        ranging_sus_count++;
        ds_TWR_send_done(dst_addr, (uint16_t)ranging_sus_count);
        done_send_time_us = esp_timer_get_time();
        twr_records[ranging_sus_count - 1].distance_m = twr_last_distance;
        twr_records[ranging_sus_count - 1].dst_addr = dst_addr;

        if (ranging_sus_count < DSS_SLAVE_RESULT_TARGET) {
            //ESP_LOGI(TAG, "Ranging result %ld: %f m", ranging_sus_count, twr_last_distance);
            if (system_state_get_uwb_status() == UWB_STATUS_RANGING_SLAVE) {
                test_4_rx();
                rx_rearm_post_time_us = esp_timer_get_time();
            }
            else { twr_result_task_handle = NULL; vTaskDelete(NULL); }

            update_slave_ranging_timing_stats(
                result_msg.poll_rx_time_us,
                result_msg.final_rx_time_us,
                result_msg.queue_push_time_us,
                queue_pop_time_us,
                calc_done_time_us,
                done_send_time_us,
                rx_rearm_post_time_us);
            continue;
        }

        update_slave_ranging_timing_stats(
            result_msg.poll_rx_time_us,
            result_msg.final_rx_time_us,
            result_msg.queue_push_time_us,
            queue_pop_time_us,
            calc_done_time_us,
            done_send_time_us,
            0);

        float distance_sum = 0;
        float distance_max = 0;
        float distance_min = 0;
        for (int i = 0; i < DSS_SLAVE_RESULT_TARGET; i++) {
            distance_sum += twr_records[i].distance_m;
            if (i == 0) {
                distance_max = twr_records[i].distance_m;
                distance_min = twr_records[i].distance_m;
            } else {
                if (twr_records[i].distance_m > distance_max) {
                    distance_max = twr_records[i].distance_m;
                }
                if (twr_records[i].distance_m < distance_min) {
                    distance_min = twr_records[i].distance_m;
                }
            }
        }

        {
            float avg = (distance_sum - distance_max - distance_min) / (float)(DSS_SLAVE_RESULT_TARGET - 2);
            float distance_float = avg;
            uint32_t distance_bits = 0;
            uint64_t uwb_param = 0;
            int64_t upload_call_time_us;

            memcpy(&distance_bits, &distance_float, sizeof(distance_bits));
            uwb_param |= ((uint64_t)uuid_addr & 0xFFFFULL) << 48;
            uwb_param |= ((uint64_t)dst_addr & 0xFFFFULL) << 32;
            uwb_param |= (uint64_t)distance_bits;

            upload_call_time_us = esp_timer_get_time();
            log_slave_ranging_timing_stats(upload_call_time_us);
            esp_send_to_edge(KEY_STA, CMD_UWB, uwb_param, END_EST);
        }

        ranging_sus_count = 0;
        memset(twr_records, 0, sizeof(twr_records));
        reset_slave_ranging_timing_stats();
        twr_result_task_handle = NULL;
        request_enter_idle_state(UWB_IDLE_REPORT_NONE, "slave got enough results");
        vTaskDelete(NULL);
    }
}

// Owned exclusively by the DW event loop. A stale tick can only check the
// current absolute deadlines; it cannot expire a replacement attempt.
static struct {
    uint32_t id, epoch;
    uint16_t peer;
    unsigned n, f, count, polls, misses;
    bool master, started, awaiting;
    int64_t timeout, deadline, next;
    float samples[7];
} fast;
static esp_timer_handle_t fast_timer;

void uwb_fast_report(uint32_t id, uint8_t event, float distance)
{
    uint32_t bits;
    memcpy(&bits, &distance, sizeof(bits));
    esp_send_at_to_edge((const uint8_t *)"UFST", id | ((uint64_t)event << 24) | ((uint64_t)bits << 32));
}

static void fast_tick(void *unused)
{
    (void)unused;
    esp_event_post_to(dw1000_loop_handle, DW1000_EVENT_BASE, UWB_FAST_TICK, NULL, 0, 0);
}

static void fast_end(bool ok)
{
    if (!fast.id) return;
    float result = 0;
    if (ok && !fast.master) {
        double sum = 0;
        for (unsigned i = 0; i < fast.n; ++i) {
            for (unsigned j = i; j && fast.samples[j] < fast.samples[j-1]; --j) {
                float tmp = fast.samples[j];
                fast.samples[j] = fast.samples[j-1];
                fast.samples[j-1] = tmp;
            }
        }
        for (unsigned i = 1; i + 1 < fast.n; ++i) sum += fast.samples[i];
        result = fast.n == 1 ? fast.samples[0] : (float)(sum / (fast.n - 2));
    }
    if (fast.epoch == tcp_protocol_connection_epoch())
        uwb_fast_report(fast.id, fast.master ? (ok ? 3 : 4) : (ok ? 6 : 5), result);
    uwb_dw1000_stop_activity();
    enter_uwb_rest_state();
}

static void fast_poll(void)
{
    fast.polls++;
    fast.awaiting = true;
    ds_TWR_initiate_internal(fast.peer);
    fast.next = esp_timer_get_time() + 10000;
    if (fast_tx_error) fast_end(false);
}

static void fast_rx(void)
{
    dwt_setrxtimeout(0);
    if (dwt_rxenable(DWT_START_RX_IMMEDIATE) == DWT_ERROR) fast_end(false);
}

static void fast_begin(uint64_t p)
{
    unsigned code = (uint16_t)(p >> 16);
    memset(&fast, 0, sizeof fast);
    fast.epoch = tcp_protocol_connection_epoch();
    fast.id = p >> 40;
    fast.peer = (uint16_t)p;
    fast.master = code < 20000;
    fast.n = code / 1000 % 10;
    fast.f = code / 100 % 10;
    fast.timeout = (code % 100) * 10000;
    const esp_timer_create_args_t args = {.callback = fast_tick, .name = "uwb_fast"};
    if (fast.peer == uuid_addr || (!fast_timer && esp_timer_create(&args, &fast_timer) != ESP_OK) ||
        esp_timer_start_periodic(fast_timer, 1000) != ESP_OK) {
        fast_end(false);
        return;
    }
    s_applied_uwb_status = fast.master ? UWB_STATUS_RANGING_MASTER : UWB_STATUS_RANGING_SLAVE;
    s_active_ranging_channel = 4;
    system_state_post(&(system_event_t){.id = SYS_EVT_UWB_MODE_APPLIED, .arg0 = s_applied_uwb_status}, 0);
    if (fast.master) {
        fast.deadline = esp_timer_get_time() + fast.timeout;
        fast_poll();
    } else {
        fast_rx();
        if (!fast.id) return;
        fast.deadline = esp_timer_get_time() + 300000;
        uwb_fast_report(fast.id, 2, 0);
    }
}

static void fast_frame(unsigned len)
{
    if (len < 16 || len > RX_BUF_LEN || (rx_buffer[5] | rx_buffer[6] << 8) != uuid_addr ||
        (rx_buffer[7] | rx_buffer[8] << 8) != fast.peer) {
        fast_rx();
        return;
    }
    int64_t now = esp_timer_get_time();
    if (now >= fast.deadline) { fast_end(false); return; }
    const uint8_t *op = rx_buffer + 10;
    if (fast.master && len == sizeof(ds_TWR_response_msg) && !memcmp(op, "DSRS", 4) && fast.awaiting) {
        fast.awaiting = false;
        ds_TWR_final(fast.peer);
    } else if (fast.master && len == sizeof(ds_done_msg) && !memcmp(op, "DSDN", 4) &&
               rx_buffer[14] > fast.count && rx_buffer[14] <= fast.n) {
        fast.count = rx_buffer[14];
        fast.misses = 0;
        fast.deadline = now + fast.timeout;
        if (fast.count == fast.n) fast_end(true);
        else if (fast.polls >= fast.n * fast.f) fast_end(false);
        else fast_poll();
        return;
    } else if (!fast.master && len == sizeof(ds_TWR_poll_msg) && !memcmp(op, "DSPL", 4)) {
        if (!fast.started) fast.deadline = now + fast.timeout;
        fast.started = fast.awaiting = true;
        poll_rx_ts = get_rx_timestamp_u64();
        ds_TWR_respond(fast.peer);
    } else if (!fast.master && fast.awaiting && len == sizeof(ds_final_msg) && !memcmp(op, "DSFI", 4)) {
        fast.awaiting = false;
        uint32 a, b, c;
        final_msg_get_ts(rx_buffer + 14, &a);
        final_msg_get_ts(rx_buffer + 18, &b);
        final_msg_get_ts(rx_buffer + 22, &c);
        uint32 tx = get_tx_timestamp_u64(), rx = get_rx_timestamp_u64();
        double ra = b-a, rb = rx-tx, da = c-b, db = tx-(uint32)poll_rx_ts;
        double total = ra+rb+da+db;
        double tof = total > 0 ? (ra*rb-da*db)/total : 0;
        float m = (int64_t)tof * DWT_TIME_UNITS * 299702547.0;
        if (!isfinite(m) || m <= 0) { fast_rx(); return; }
        fast.samples[fast.count++] = m;
        fast.deadline = now + fast.timeout;
        ds_TWR_send_done(fast.peer, fast.count);
        // RESPONSE_EXPECTED automatically rearms RX. Do not stop the radio
        // until the last DONE has had a chance to leave the transmitter.
        if (fast.count == fast.n) fast.next = esp_timer_get_time() + 2000;
    } else {
        fast_rx();
        return;
    }
    if (fast_tx_error) fast_end(!fast.master && fast.count == fast.n);
}

static void fast_event(int event)
{
    int64_t now = esp_timer_get_time();
    if (fast.epoch != tcp_protocol_connection_epoch()) { fast_end(false); return; }
    if (fast.count == fast.n) {
        if (now >= fast.next) fast_end(true);
        return;
    }
    if (now >= fast.deadline) { fast_end(false); return; }
    if (event == UWB_FAST_TICK) {
        if (fast.master && now >= fast.next) {
            if (++fast.misses >= fast.f || fast.polls >= fast.n * fast.f) fast_end(false);
            else fast_poll();
        }
        return;
    }
    if (event != IRQ_TRRIGER) return;
    uint32 status = dwt_read32bitreg(SYS_STATUS_ID);
    dwt_write32bitreg(SYS_STATUS_ID, status & (SYS_STATUS_ALL_RX_TO | SYS_STATUS_ALL_RX_ERR | SYS_STATUS_ALL_RX_GOOD | SYS_STATUS_TXFRS));
    if (status == UINT32_MAX) fast_end(false);
    else if (status & (SYS_STATUS_ALL_RX_TO | SYS_STATUS_ALL_RX_ERR)) {
        dwt_forcetrxoff();
        dwt_rxreset();
        fast_rx();
    } else if (status & SYS_STATUS_RXFCG) {
        unsigned len = dwt_read32bitreg(RX_FINFO_ID) & RX_FINFO_RXFL_MASK_1023;
        if (len <= RX_BUF_LEN) dwt_readrxdata(rx_buffer, len, 0);
        fast_frame(len);
    }
    if (fast.id) port_EnableEXT_IRQ();
}

#include "uwb_v2.inc"

void dw1000_irq_trrigger_event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data)
{
   
    if (event_base != DW1000_EVENT_BASE) return;
    if (event_id == UWB_V2_COMMAND) { resident_command(event_data); return; }
    // Reject legacy/fast ranging before an obsolete event can stop an active V2 role.
    if (event_id == GO_RESP || event_id == DS_TWR_INITIATE_EVENT) return;
    if (event_id == RESET_AND_REINIT_DW1000 && event_data &&
        (uint16_t)(*(const uint64_t *)event_data >> 16) > 3) return;
    if (resident.role && event_id != RESET_AND_REINIT_DW1000 && event_id != UWB_DEINIT_EVENT) {
        resident_event(event_id);
        return;
    }
    if (event_id == UWB_V2_TICK) return;

    /* GPIO disable does not remove events already in the loop queue.
     * Ignore stale IRQ/RX/recovery/work events until an explicit init. */
    if (!s_uwb_radio_enabled && !uwb_event_allowed_while_disabled(event_id)) return;

    if (fast.id && event_id != RESET_AND_REINIT_DW1000 && event_id != UWB_DEINIT_EVENT) {
        fast_event(event_id);
        return;
    }
    switch (event_id) {
    case IRQ_TRRIGER:

        uint32 sys_status = dwt_read32bitreg(SYS_STATUS_ID);
        uwb_trace_stage_record(UWB_TRACE_STAGE_IRQ_EVENT, sys_status, (uint32_t)sync_time_local, "IRQ_TRRIGER");
        //根据状态处理后续逻辑
        //接收完成
        //接收超时
        //这里超时和错误放到一个处理逻辑

        if ((sys_status & SYS_STATUS_ALL_RX_TO) || (sys_status & SYS_STATUS_ALL_RX_ERR)) {
            error_count++;
            uwb_trace_stage_record(UWB_TRACE_STAGE_IRQ_RX_ERR, sys_status, error_count, "RX timeout or RX error");
            dwt_write32bitreg(SYS_STATUS_ID, SYS_STATUS_ALL_RX_TO | SYS_STATUS_ALL_RX_ERR);
            dwt_forcetrxoff();
            dwt_rxreset();
            if (error_count >= DW1000_RX_ERROR_REINIT_THRESHOLD) {
                request_reset_and_reinit_dw1000(sys_status);
            } else {
                rx_enable_immediate_internal();
            }
            
        }else if (sys_status & SYS_STATUS_RXFCG) {

        //接收成功   
        uint32 frame_len;
        error_count = 0; 
        dwt_write32bitreg(SYS_STATUS_ID, SYS_STATUS_ALL_RX_GOOD); 
        frame_len = dwt_read32bitreg(RX_FINFO_ID) & RX_FINFO_RXFL_MASK_1023;
        uwb_trace_stage_record(UWB_TRACE_STAGE_IRQ_RX_OK, sys_status, frame_len, "RXFCG");
        if (frame_len <= RX_BUF_LEN)
        {

            dwt_readrxdata(rx_buffer, frame_len, 0);

        }
    
        if (frame_len >= 14) {
            bool is_time_frame =
                rx_buffer[10] == command_TIME[0] &&
                rx_buffer[11] == command_TIME[1] &&
                rx_buffer[12] == command_TIME[2] &&
                rx_buffer[13] == command_TIME[3];
            bool is_ctrl_frame =
                rx_buffer[10] == command_CTRL[0] &&
                rx_buffer[11] == command_CTRL[1] &&
                rx_buffer[12] == command_CTRL[2] &&
                rx_buffer[13] == command_CTRL[3];
            bool is_repl_frame =
                rx_buffer[10] == 'R' && rx_buffer[11] == 'E' && rx_buffer[12] == 'P' && rx_buffer[13] == 'L';
            bool is_dspl_frame =
                rx_buffer[10] == 'D' && rx_buffer[11] == 'S' && rx_buffer[12] == 'P' && rx_buffer[13] == 'L';
            bool is_dsrs_frame =
                rx_buffer[10] == 'D' && rx_buffer[11] == 'S' && rx_buffer[12] == 'R' && rx_buffer[13] == 'S';
            bool is_dsfi_frame =
                rx_buffer[10] == 'D' && rx_buffer[11] == 'S' && rx_buffer[12] == 'F' && rx_buffer[13] == 'I';
            bool is_dsdn_frame =
                rx_buffer[10] == 'D' && rx_buffer[11] == 'S' && rx_buffer[12] == 'D' && rx_buffer[13] == 'N';
            bool is_control_frame = is_time_frame || is_ctrl_frame;
            bool is_ranging_frame = is_repl_frame || is_dspl_frame || is_dsrs_frame || is_dsfi_frame || is_dsdn_frame;

            esp_dss_uwb_status_t current_status = system_state_get_uwb_status();
            if (is_control_frame && !uwb_status_is_control_plane(current_status)) {
                ESP_LOGI(TAG, "Ignore control frame, uwb_status=%d", current_status);
                rx_enable_immediate_internal();
            } else if (is_ranging_frame && !uwb_status_allows_ranging_frame(
                current_status,
                is_dspl_frame,
                is_dsrs_frame,
                is_dsfi_frame,
                is_dsdn_frame)) {
                ESP_LOGI(TAG, "Ignore ranging frame, uwb_status=%d", current_status);
                rx_enable_immediate_internal();
            } else if (is_time_frame) {
                int64_t timestamp = bytes_to_int64_le(rx_buffer, 14);
                ESP_LOGI(TAG, "Received TIME command, timestamp: %lld", timestamp);
                if (system_state_apply_time(TIME_SOURCE_UWB, timestamp - sync_time_local, timestamp)) {
                    last_pps_time = timestamp;
                    last_pps_flag = LAST_PPS_FLAG_UWB;
                    system_state_post(&(system_event_t){ .id = SYS_EVT_PPS_VALID }, 0);
                    LED_trigger_effect(LED2_fast_triple_blink);
                    ESP_LOGI(TAG, "Calculated time offset: %lld", time_offset);
                }
                rmt_parse_t uwb_parse = {
                    .pps_master_time = timestamp,
                    .pps_master_time_SR = 0,
                    .local_rx_time = sync_time_local,
                };
                (void)cpu_drift_submit(CPU_DRIFT_SOURCE_UWB,
                                       uwb_parse.pps_master_time,
                                       uwb_parse.local_rx_time);
                rx_enable_immediate_internal();
            } else if (is_ctrl_frame) {
                uwb_ctrl_slave_placeholder_handle_command(rx_buffer, frame_len);
                rx_enable_immediate_internal();
            } else if (is_dspl_frame) {
          
                poll_rx_ts = get_rx_timestamp_u64();
                s_slave_sample_poll_rx_time_us = esp_timer_get_time();
                    
                uint16_t dst_addr = (rx_buffer[8] << 8) | rx_buffer[7];
                uwb_trace_stage_record(UWB_TRACE_STAGE_RX_DSPL, dst_addr, (uint32_t)poll_rx_ts, "received DS poll");

                ds_TWR_respond(dst_addr);

            } else if (is_dsdn_frame) {
                uint16_t src_addr = (rx_buffer[8] << 8) | rx_buffer[7];
                uint16_t dst_addr = (rx_buffer[6] << 8) | rx_buffer[5];
                uint8_t done_count = rx_buffer[14];

                if (system_state_get_uwb_status() == UWB_STATUS_RANGING_MASTER &&
                    dst_addr == uuid_addr &&
                    src_addr == twr_addr &&
                    dss_ds_twr_task_handle != NULL) {
                    s_master_done_count = done_count;
                    xTaskNotifyGive(dss_ds_twr_task_handle);
                }
                rx_enable_immediate_internal();

            }else if (is_dsrs_frame) {
                uint16_t dst_addr = (rx_buffer[8] << 8) | rx_buffer[7];
                uwb_trace_stage_record(UWB_TRACE_STAGE_RX_DSRS, dst_addr, frame_len, "received DS response");

                ds_TWR_final(dst_addr);

            }else if (is_dsfi_frame) {
                int64_t final_rx_time_us = esp_timer_get_time();
                twr_result_msg_t result_msg = {
                    .poll_rx_ts = poll_rx_ts,
                    .resp_tx_ts = get_tx_timestamp_u64(),
                    .final_rx_ts = get_rx_timestamp_u64(),
                    .poll_rx_time_us = s_slave_sample_poll_rx_time_us,
                    .final_rx_time_us = final_rx_time_us,
                    .queue_push_time_us = esp_timer_get_time(),
                };

                uwb_trace_stage_record(UWB_TRACE_STAGE_RX_DSFI, (uint32_t)result_msg.final_rx_ts, frame_len, "received DS final");

                memcpy(result_msg.rx_buffer, rx_buffer, sizeof(result_msg.rx_buffer));
                if (twr_result_queue == NULL || xQueueSend(twr_result_queue, &result_msg, 0) != pdTRUE) {
                    ESP_LOGW(TAG, "Failed to queue TWR result, drop current sample");
                    request_enter_idle_state(UWB_IDLE_REPORT_SLAVE_FAIL, "queue result failed");
                } else {
                    uint16_t dst_addr = (result_msg.rx_buffer[8] << 8) | result_msg.rx_buffer[7];
                    uwb_trace_stage_record(UWB_TRACE_STAGE_RESULT_QUEUE, dst_addr, ranging_sus_count, "queued DS final result");
                }
            }
        }
    }else if(sys_status & SYS_STATUS_TXFRS){
    
      
        //发送完成
       
            dwt_write32bitreg(SYS_STATUS_ID, SYS_STATUS_TXFRS);         
            uint64_t tx_ts= get_tx_timestamp_u64();
            ss_TWR_t = tx_ts;
            error_count = 0; 
            uwb_trace_stage_record(UWB_TRACE_STAGE_IRQ_TX_DONE, (uint32_t)tx_ts, sys_status, "TXFRS");

        }
       // dwt_setrxtimeout(0);
      //  dwt_rxenable(DWT_START_RX_IMMEDIATE);
      port_EnableEXT_IRQ();
        break;

    case SEND_REQUSET_POLL:
        uint16_t addr = *(uint16_t*)event_data;
        ds_TWR_request_poll(addr);
        break;

    case RESET_AND_REINIT_DW1000: {
        uint16_t mode_command = 0;
        uint16_t mode_target_addr = 0;
        uint8_t requested_channel = s_active_ranging_channel;

        uwb_trace_stage_record(UWB_TRACE_STAGE_RESET_REINIT, 0, 0, "RESET_AND_REINIT_DW1000 event");
        s_reinit_pending = false;
        s_last_reinit_us = esp_timer_get_time();
        uwb_dw1000_stop_activity();
        clear_twr_result_queue();

        if (event_data != NULL) {
            uint64_t mode_switch_request = *(uint64_t *)event_data;
            mode_command = (uint16_t)(mode_switch_request >> 16);
            mode_target_addr = (uint16_t)(mode_switch_request & 0xFFFF);
            requested_channel = uwb_request_get_channel(mode_switch_request);
            if (uwb_fast_valid(mode_switch_request)) {
                prepare_uwb_init_channel(mode_command < 20000 ? UWB_STATUS_RANGING_MASTER : UWB_STATUS_RANGING_SLAVE, 4);
                uwb_dw1000_init();
                if (s_uwb_radio_enabled) fast_begin(mode_switch_request);
                else uwb_fast_report(mode_switch_request >> 40, mode_command < 20000 ? 4 : 5, 0);
                break;
            }
        } else if (s_broadcast_device) {
            mode_command = 2;
        }

        switch (mode_command) {
        case 2:
            prepare_uwb_init_channel(UWB_STATUS_CTRL_BASE, UWB_FIXED_TIME_SYNC_CHANNEL);
            break;
        case 3:
            prepare_uwb_init_channel(UWB_STATUS_CTRL_SLAVE, UWB_FIXED_TIME_SYNC_CHANNEL);
            break;
        case 4:
            prepare_uwb_init_channel(UWB_STATUS_RANGING_MASTER, requested_channel);
            break;
        case 5:
            prepare_uwb_init_channel(UWB_STATUS_RANGING_SLAVE, requested_channel);
            break;
        default:
            prepare_uwb_init_channel(UWB_STATUS_CTRL_SLAVE, UWB_FIXED_TIME_SYNC_CHANNEL);
            break;
        }

        uwb_dw1000_init();

        if (!s_uwb_radio_enabled) break;

        if (event_data != NULL || s_broadcast_device) {
            switch (mode_command) {
            case 2:
                apply_uwb_mode_context(UWB_STATUS_CTRL_BASE, 0, UWB_FIXED_TIME_SYNC_CHANNEL);
                break;
            case 3:
                apply_uwb_mode_context(UWB_STATUS_CTRL_SLAVE, 0, UWB_FIXED_TIME_SYNC_CHANNEL);
                break;
            case 4:
                apply_uwb_mode_context(UWB_STATUS_RANGING_MASTER, mode_target_addr, requested_channel);
                break;
            case 5:
                apply_uwb_mode_context(UWB_STATUS_RANGING_SLAVE, 0, requested_channel);
                break;
            default:
                apply_uwb_mode_context(UWB_STATUS_IDLE, 0, s_active_ranging_channel);
                break;
            }
        } else {
            apply_uwb_mode_context(UWB_STATUS_CTRL_SLAVE, 0, UWB_FIXED_TIME_SYNC_CHANNEL);
        }
        break;
    }

    case UWB_FAULT_RECOVER_EVENT:
        uwb_trace_stage_record(
            UWB_TRACE_STAGE_RESET_REINIT,
            (uint32_t)s_uwb_recovery_context.status,
            s_uwb_recovery_context.target_addr,
            "UWB_FAULT_RECOVER_EVENT"
        );
        s_reinit_pending = false;
        s_last_reinit_us = esp_timer_get_time();
        uwb_dw1000_stop_activity();
        clear_twr_result_queue();
        prepare_uwb_init_channel(s_uwb_recovery_context.status, s_uwb_recovery_context.ranging_channel);
        uwb_dw1000_init();
        if (!s_uwb_radio_enabled) break;
        apply_uwb_mode_context(
            s_uwb_recovery_context.status,
            s_uwb_recovery_context.target_addr,
            s_uwb_recovery_context.ranging_channel);
        break;

    case GO_RESP:
        uwb_trace_stage_record(UWB_TRACE_STAGE_GO_RESP, 0, 0, "GO_RESP event");
        apply_uwb_mode_context(UWB_STATUS_RANGING_SLAVE, 0, s_active_ranging_channel);
        break;

    case UWB_ENTER_IDLE_EVENT:
        uwb_idle_report_t report = UWB_IDLE_REPORT_NONE;
        if (event_data != NULL && sizeof(uwb_idle_report_t) <= sizeof(uwb_idle_report_t)) {
            report = *(uwb_idle_report_t *)event_data;
        }
        uwb_trace_stage_record(UWB_TRACE_STAGE_RESET_REINIT, 0, 0, "UWB_ENTER_IDLE_EVENT");
        clear_twr_result_queue();
        uwb_dw1000_stop_activity();
        enter_uwb_rest_state();
        send_uwb_idle_report(report);
        break;

    case RX_ENABLE_IMMEDIATE:
        uwb_trace_stage_record(UWB_TRACE_STAGE_RX_ENABLE, 0, 0, "RX_ENABLE_IMMEDIATE event");
        rx_enable_immediate_internal();
        break;

    case DS_TWR_INITIATE_EVENT:
        if (event_data != NULL) {
            uint16_t addr = *(uint16_t*)event_data;
            uwb_trace_stage_record(UWB_TRACE_STAGE_EVENT_DS_TWR_INITIATE, addr, 0, "DS_TWR_INITIATE_EVENT");
            ds_TWR_initiate_internal(addr);
        }
        break;

    case SEND_TIME_PACKET:
        send_time_packet_dw1000();
        break;

    case GO_TIME_RECIEVE:
        apply_uwb_mode_context(UWB_STATUS_CTRL_SLAVE, 0, UWB_FIXED_TIME_SYNC_CHANNEL);
        break;

    case UWB_DEINIT_EVENT:
        uwb_dw1000_deinit();
        break;

  
    default:
        break;
    }
    
}


void register_dw1000_event_handler(void){
    //注册事件处理函数
    /*
    esp_event_loop_create_default();
    //修改事件处理使用的核

    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_register(DW1000_EVENT_BASE, ESP_EVENT_ANY_ID, dw1000_irq_trrigger_event_handler, NULL, &instance_any_id);
    */

    esp_err_t ret;

    // 1️⃣ 配置自定义事件循环参数
    esp_event_loop_args_t loop_args = {
        .queue_size = 64,                  // 队列长度
        .task_name = "dw1000_event_task",  // 事件循环任务名称
        .task_priority = 10,                // 优先级
        .task_stack_size = 40000,           // 栈大小
        .task_core_id = 1                 // 固定在 CORE1 运行
    };

    // 2️⃣ 创建自定义事件循环
    ret = esp_event_loop_create(&loop_args, &dw1000_loop_handle);
    if (ret != ESP_OK) {
        ESP_LOGE("DW1000_EVT", "Failed to create event loop: %d", ret);
        return;
    }

    // 3️⃣ 注册事件回调到自定义事件循环
    esp_event_handler_instance_t instance_any_id;
    ret = esp_event_handler_instance_register_with(
        dw1000_loop_handle,                    // 指定事件循环
        DW1000_EVENT_BASE,                     // 事件源
        ESP_EVENT_ANY_ID,                      // 所有事件ID
        dw1000_irq_trrigger_event_handler,     // 回调函数
        NULL,                                  // 用户参数，可传 NULL
        &instance_any_id
    );

    if (ret != ESP_OK) {
        ESP_LOGE("DW1000_EVT", "Failed to register event handler: %d", ret);
    } else {
        ESP_LOGI("DW1000_EVT", "DW1000 event handler registered on CORE%d", loop_args.task_core_id);
    }

    if (twr_result_queue == NULL) {
        twr_result_queue = xQueueCreate(8, sizeof(twr_result_msg_t));
    }

    if (twr_result_queue == NULL) {
        ESP_LOGE(TAG, "Failed to create twr_result_queue");
        return;
    }

}

//简单设计一下，
TaskHandle_t dss_ds_twr_task_handle = NULL;

void dss_ds_twr_task(void *arg){
    uint16_t dst_addr = (uint16_t)(uintptr_t)arg;
    int twr_count = 0;

    s_master_done_count = 0;
    ulTaskNotifyTake(pdTRUE, 0);

    while (twr_count < DSS_DS_TWR_MAX_COUNT) {
        if (s_master_done_count >= DSS_SLAVE_RESULT_TARGET) {
            ESP_LOGI(TAG, "Master got target done_count=%u, stop polling", s_master_done_count);
            break;
        }

        uwb_trace_stage_record(UWB_TRACE_STAGE_DS_TWR_TASK_LOOP, dst_addr, (uint32_t)twr_count, "dss_ds_twr_task iteration");
        uwb_trace_stage_record(UWB_TRACE_STAGE_DS_TWR_POST_INITIATE, dst_addr, 0, "dss_ds_twr_task post DS_TWR_INITIATE_EVENT");
        if (post_dw1000_event(DS_TWR_INITIATE_EVENT, &dst_addr, sizeof(dst_addr)) != ESP_OK) {
            ESP_LOGW(TAG, "Failed to post DS_TWR_INITIATE_EVENT for 0x%04X", dst_addr);
            dss_ds_twr_task_handle = NULL;
            request_enter_idle_state(UWB_IDLE_REPORT_MASTER_FAIL, "master post initiate failed");
            vTaskDelete(NULL);
        }

        twr_count++;

        if (twr_count >= DSS_DS_TWR_MAX_COUNT) {
            ESP_LOGI(TAG, "Master reached max poll count=%d", twr_count);
            break;
        }

        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10));
    }

    log_master_ranging_control_timing();
    dss_ds_twr_task_handle = NULL;
    request_enter_idle_state(
        UWB_IDLE_REPORT_MASTER_DONE,
        s_master_done_count >= DSS_SLAVE_RESULT_TARGET ? "master got target done count" : "master send count reached");
    vTaskDelete(NULL);
}

void go_resp(){
    ranging_sus_count = 0;
    memset(twr_records, 0, sizeof(twr_records));
    uwb_trace_stage_record(UWB_TRACE_STAGE_GO_RESP, 0, 0, "go_resp direct call");
    test_4_rx();
}

//入口函数：创建 ds-TWR 任务，传入测距目标短地址
void dss_ds_twr_start(uint16_t dst_addr){
    if (dss_ds_twr_task_handle != NULL) {
        ESP_LOGW(TAG, "ds_twr task already running");
        return;
    }
    ESP_LOGI(TAG, "Starting ds_twr task, dst_addr=0x%04X", dst_addr);
    xTaskCreatePinnedToCore(dss_ds_twr_task, "ds_twr", 20000, (void *)(uintptr_t)dst_addr, 5, &dss_ds_twr_task_handle, 1);
    //reset_DW1000();
}

void uwb_dw1000_stop_activity(void){
    if (resident.role && resident_timer) (void)esp_timer_stop(resident_timer);
    memset(&resident, 0, sizeof resident);
    if (fast.id && fast_timer) (void)esp_timer_stop(fast_timer);
    fast.id = 0;
    s_applied_uwb_status = UWB_STATUS_DISABLED;
    pause_time_sync_timer();
    if (!s_broadcast_device) s_time_broadcast_enabled = false;

    if (dss_ds_twr_task_handle != NULL) {
        vTaskDelete(dss_ds_twr_task_handle);
        dss_ds_twr_task_handle = NULL;
    }

    ranging_sus_count = 0;
    s_master_done_count = 0;
    memset(twr_records, 0, sizeof(twr_records));
    s_reinit_pending = false;
    error_count = 0;

    port_DisableEXT_IRQ();
    dwt_forcetrxoff();
    dwt_rxreset();
}

void uwb_dw1000_deinit(void){
    s_uwb_radio_enabled = false;
    uwb_trace_stage_record(UWB_TRACE_STAGE_RESET_REINIT, 0, 0, "uwb_dw1000_deinit");
    if (twr_result_task_handle != NULL) {
        vTaskDelete(twr_result_task_handle);
        twr_result_task_handle = NULL;
    }
    uwb_dw1000_stop_activity();
    clear_twr_result_queue();
    dwt_write32bitreg(SYS_MASK_ID, 0);
    dwt_write32bitreg(SYS_STATUS_ID,
                      SYS_STATUS_ALL_RX_GOOD | SYS_STATUS_ALL_RX_TO |
                      SYS_STATUS_ALL_RX_ERR | SYS_STATUS_ALL_TX);
    port_DisableEXT_IRQ();
    save_uwb_mode_context(UWB_STATUS_DISABLED, 0, s_active_ranging_channel);
    system_state_post(&(system_event_t){ .id = SYS_EVT_UWB_MODE_APPLIED, .arg0 = UWB_STATUS_DISABLED }, 0);
    ESP_LOGI(TAG, "UWB disabled: RX/TX stopped, IRQ masked, recovery blocked");
}

void reset_and_reinit_dw1000(void){
    uwb_trace_stage_record(UWB_TRACE_STAGE_RESET_REINIT, 0, 0, "reset_and_reinit_dw1000");
    s_last_reinit_us = esp_timer_get_time();
    s_reinit_pending = false;
    error_count = 0;
    

    //初始化DW1000
    int default_status = s_broadcast_device ? UWB_STATUS_CTRL_BASE : UWB_STATUS_CTRL_SLAVE;
    prepare_uwb_init_channel(default_status, UWB_FIXED_TIME_SYNC_CHANNEL);
    uwb_dw1000_init();
    if (!s_uwb_radio_enabled) return;
    apply_uwb_mode_context(default_status, 0, UWB_FIXED_TIME_SYNC_CHANNEL);

    //dwt_rxenable(DWT_START_RX_IMMEDIATE);
}

void auto_dtr_poll(uint16_t addr){
    //发送20次
    //创建一个任务，里面做这个循环操作，做完自我删除


    for (int i = 0; i < 20; i++) {
        ds_TWR_initiate(addr);
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}


