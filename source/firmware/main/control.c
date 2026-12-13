//控制mcu的操作，因为tcp指令和红外命令最后的在mcu端实现的操作相同，同时也可以为了之后的操作预留接口
//通过control_queue来转递指令
//使用dss_ctr_t结构体来传递指令内容

#include "control.h"
#include "dss_str.h"
#include "net_utils_ls.h"
#include "esp_timer.h"
#include "adcvol.h"
#include "rmt.h"
#include "ads1220.h"
#include "tpl0401a.h"
#include "uwb.h"
#include "uwb_dw1000.h"
#include "system_state.h"
#include "cpu_drift.h"
#include "sync_test.h"
//#include "rmt.h"



//-----------------//
//-----全局变量-----//
//-----------------//
static const char *TAG = "CONTROL";
#define SLPC_ERROR_INVALID_DELAY 1ULL
#define SLPC_ERROR_NVS           2ULL
#define SLPC_ERROR_TIMER_CREATE  3ULL
#define SLPC_ERROR_TIMER_START   4ULL
#define SLPC_ERROR_BUSY          5ULL
QueueHandle_t control_queue;
int64_t ntp_t1;
device_status_t g_device_status;

//-----------------//
//-----外部变量-----//
//-----------------//
extern EventGroupHandle_t s_wifi_event_group;
extern TCP_data_queue *tcp_outgoing_queue;
extern uint8_t UUID[32];
//int64_t ntp_t1;
extern int sock;
extern EventGroupHandle_t sd_event_group_t;

extern ads_1220_gain gain;
extern ads_1220_dr dr;
extern char ota_write_path[64];

extern QueueHandle_t led_effect_queue;


extern uint64_t tri_num;
extern int record_num;//触发一次后继续上传5次

extern int64_t time_offset;
extern int64_t last_pps_time;
extern sd_info_t sd_info;
extern volatile bool sdcard_is_writing;

BaseType_t control_queue_send_command(const dss_ctr_t *command, TickType_t timeout, int trigger_led_feedback)
{
    if (control_queue == NULL) {
        ESP_LOGW(TAG, "control_queue not ready, cmd=%d", command ? (int)command->cmd : -1);
        return pdFALSE;
    }

    if (command == NULL) {
        ESP_LOGW(TAG, "control_queue send with null command");
        return pdFALSE;
    }

    BaseType_t queue_ok = xQueueSend(control_queue, command, timeout);
    if (queue_ok == pdTRUE && trigger_led_feedback) {
        LED_trigger_effect(LED1_fast_triple_blink);
    }

    return queue_ok;
}

static void write_u32_be(uint8_t *buffer, size_t *offset, uint32_t value)
{
    buffer[(*offset)++] = (uint8_t)((value >> 24) & 0xFF);
    buffer[(*offset)++] = (uint8_t)((value >> 16) & 0xFF);
    buffer[(*offset)++] = (uint8_t)((value >> 8) & 0xFF);
    buffer[(*offset)++] = (uint8_t)(value & 0xFF);
}

static void write_u64_be(uint8_t *buffer, size_t *offset, uint64_t value)
{
    for (int i = 7; i >= 0; --i) {
        buffer[(*offset)++] = (uint8_t)((value >> (i * 8)) & 0xFF);
    }
}

static size_t serialize_device_status(const device_status_t *status, uint8_t *buffer, size_t buffer_size)
{
    size_t offset = 0;

    /*
     * STA v2 wire layout (49 bytes):
     * STA\0, five one-byte flags, battery_mv, sdcard_free_bytes,
     * ADS1220 PGA, TPL0401/TPL1401 gain and offset, state_word,
     * startup_time_us, last_pps_time_us, EST.
     */
    if (buffer_size < 49) {
        return 0;
    }

    memcpy(&buffer[offset], STA_header, 4);
    offset += 4;

    buffer[offset++] = status->is_sampling;
    buffer[offset++] = status->is_ntp;
    buffer[offset++] = status->is_pps;
    buffer[offset++] = status->is_uploading;
    buffer[offset++] = status->is_writing_sdcard;
    write_u32_be(buffer, &offset, status->battery_mv);
    write_u64_be(buffer, &offset, status->sdcard_free_bytes);
    buffer[offset++] = status->ads1220_pga_gain;
    buffer[offset++] = status->tpl0401_gain_wiper;
    buffer[offset++] = status->tpl1401_gain_position;
    buffer[offset++] = status->tpl0401_offset_wiper;
    buffer[offset++] = status->tpl1401_offset_position;
    write_u32_be(buffer, &offset, status->state_word);
    write_u64_be(buffer, &offset, (uint64_t)status->startup_time_us);
    write_u64_be(buffer, &offset, (uint64_t)status->last_pps_time_us);

    memcpy(&buffer[offset], EST_ender, 3);
    offset += 3;

    return offset;
}

//-----------------//
//-----结构函数-----//
//-----------------//
//写一个打包函数以供调用
void send_to_edge(){
    
}

//解析ctr的函数
/*
int type_confirm(char str[]){
    if(strncmp(str, "WIFI", 4) == 0){
        return 0;
    }else if(strncmp(str, "TCP", 3) == 0){
        return 1;
    }else if(strncmp(str, "STAG",4) == 0){
        return 2;
    }else if(strncmp(str, "STA",3) == 0){
        return 3;
    }else if(strncmp(str, "RM",2) == 0){
        return 4;
    }else if(strncmp(str, "MAC",3) == 0){
        return 5;
    }else if(strncmp(str, "GPS",3) == 0){
        return 6;
    }else if(strncmp(str, "DATA",4) == 0){
        return 7;
    }else if(strncmp(str, "FLIE",4) == 0){
        return 8;
    }else if(strncmp(str, "ADSR",4) == 0){
        return 9;
    }else if(strncmp(str, "ADS",3) == 0){
        return 10;
    }else if(strncmp(str, "NTP",3) == 0){
        return 11;
    }else{
        return 12;
    }

}
    */
//随机产生一个台站ID
void generate_random_3digit_string() {
    // 预留实现
}

void update_device_status_snapshot(void)
{
    system_state_snapshot_t state_snapshot;
    nvs_param_t persistent;
    memset(&g_device_status, 0, sizeof(g_device_status));

    read_battery_vol();

    system_state_get_snapshot(&state_snapshot);
    g_device_status.is_sampling = system_state_is_sampling();
    g_device_status.is_ntp = state_snapshot.time == TIME_NTP_VALID;
    g_device_status.is_pps = state_snapshot.time == TIME_PPS_VALID;
    g_device_status.is_uploading = system_state_is_upload_enabled();
    g_device_status.is_writing_sdcard = sdcard_is_writing ? 1 : 0;
    g_device_status.battery_mv = state_snapshot.battery_mv;
    g_device_status.ads1220_pga_gain = (uint8_t)gain;
    if (system_state_get_persistent(&persistent) == ESP_OK) {
        g_device_status.tpl0401_gain_wiper = persistent.tpl_v1;
    }
    g_device_status.tpl1401_gain_position = tpl1401_gain_position_current;
    g_device_status.tpl0401_offset_wiper = state_snapshot.tpl0401_offset_wiper;
    g_device_status.tpl1401_offset_position = state_snapshot.tpl1401_offset_position;
    g_device_status.state_word = system_state_encode(&state_snapshot);
    g_device_status.startup_time_us = esp_timer_get_time();
    g_device_status.last_pps_time_us = last_pps_time;

    if (state_snapshot.storage != STORE_UNAVAILABLE) {
        check_sd_info();
        g_device_status.sdcard_free_bytes = sd_info.free_bytes;
    }
}

void send_state_to_tcp()
{
    uint8_t buffer[64];
    size_t len;

    update_device_status_snapshot();
    len = serialize_device_status(&g_device_status, buffer, sizeof(buffer));
    if (len == 0) {
        ESP_LOGE("control", "serialize_device_status failed");
        return;
    }

    add_to_tcp_queue(&tcp_outgoing_queue, buffer, (int)len);
}

void send_cpu_drift_status_to_tcp(void)
{
    uint8_t buffer[sizeof(cpu_drift_status_packet_t)];
    size_t length = cpu_drift_serialize_status(buffer, sizeof(buffer));
    if (length == 0) {
        ESP_LOGE("control", "serialize CPU drift status failed");
        return;
    }
    if (!add_to_tcp_queue(&tcp_outgoing_queue, buffer, (int)length)) {
        ESP_LOGE("control", "queue CPU drift status failed");
    }
}

/* TEST sync sample: TEST + state + device_time + time_offset + source +
 * last_sync_time + EST.  All multi-byte fields are big-endian. */
void send_sync_test_sample_to_tcp(const sync_test_sample_t *sample)
{
    uint8_t buffer[36];
    size_t offset = 0;

    if (sample == NULL) {
        return;
    }
    memcpy(&buffer[offset], command_TEST, 4);
    offset += 4;
    buffer[offset++] = (uint8_t)SYNC_TEST;
    write_u64_be(buffer, &offset, (uint64_t)sample->device_time_us);
    write_u64_be(buffer, &offset, (uint64_t)sample->time_offset_us);
    write_u32_be(buffer, &offset, (uint32_t)sample->last_sync_source);
    write_u64_be(buffer, &offset, (uint64_t)sample->last_sync_time_us);
    memcpy(&buffer[offset], EST_ender, 3);
    offset += 3;

    if (!add_to_tcp_queue(&tcp_outgoing_queue, buffer, (int)offset)) {
        ESP_LOGW(TAG, "queue SYNC_TEST sample failed");
    }
}



uint64_t hex_str_to_uint64(const char *hex_str) {
    // 检查字符串是否以 "0x" 或 "0X" 开头
    if (hex_str == NULL || strlen(hex_str) < 3 || !(hex_str[0] == '0' && (hex_str[1] == 'x' || hex_str[1] == 'X'))) {
        return 0; // 非法输入，返回0
    }

    // 使用 strtoull 将十六进制字符串转成 uint64_t
    return strtoull(hex_str, NULL, 16);
}

//NTP处理
void NTP_send_request(){
    //int64_t t1 ;
    ntp_t1 = esp_timer_get_time()/1000;//us -> ms

    char NTP_REQ[10];
    NTP_REQ[0] = 0xAA;
    NTP_REQ[1] = 0x55;

    // 将 int64_t 转换为大端序
    for (int i = 0; i < 8; i++) {
        NTP_REQ[2 + i] = (ntp_t1 >> (56 - i * 8)) & 0xFF;
    }
    printf("send t1\n");
    add_to_tcp_queue(&tcp_outgoing_queue, NTP_REQ, sizeof(NTP_REQ));
    ESP_LOGI("test", "TCP queue pending=%u, sock=%d",
             (unsigned)tcp_data_queue_pending(tcp_outgoing_queue), sock);
    printf("add sus!\n");

}

/*因为这玩意儿涉及到这个rx_buffer，所以先就这样好了
void NTP_recv_handle(){
    int64_t t1=0, t2=0, t3=0;
    for (int i=0; i<8; i++) {
    t1      = (t1 << 8)      | rx_buffer[i];
    t2      = (t2 << 8)      | rx_buffer[8 + i];
    t3      = (t3 << 8)      | rx_buffer[16 + i];
    }
    // 这里可以加简单合理性检测，比如 t1_resp、t2、t3 不为0或时间范围判断
    ESP_LOGI(TAG, "NTP pacekt recv :T1=%lld, T2=%lld, T3=%lld", t1, t2, t3);
    if(t1 == ntp_t1){
    printf("correct t1 check, ntp start\n");
    uint64_t t4 = esp_timer_get_time()/1000;//us -> ms
    uint64_t delay = ((t4 - t1) - (t3 - t2)) / 2;
    uint64_t offset = ((t2 - t1) + (t3 - t4)) / 2;
    //uint64_t new_time = t4 + offset;
    time_offset = offset;//更新time_offset
 
    }else{
        printf("wrong t1 check, ntp failed\n");
        }


}
*/
void offset_control(uint64_t para){
    printf("change offset to\n");
    offset_change_resistance(para);

}

void LED_control(uint64_t para){
    led_effect_t led_effect;
    switch(para){
        case 0:
        led_effect = LED_both_blink;
        break;

        case 1:
        led_effect = LED1_triple_blink;
        break;

        case 2:
        led_effect = LED2_triple_blink;
        break;

        case 3:
        led_effect = LED2_fast_triple_blink;
        break;

        default:
        return;

    }

    LED_trigger_effect(led_effect);

}
extern esp_event_loop_handle_t dw1000_loop_handle;

//BaseType_t xHigherPriorityTaskWoken = pdFALSE;
// UWB 控制
void uwb_control(uint64_t para)
{
    uint16_t target_addr;
    uint16_t command_code;
    uint32_t remain_para;
    uint64_t mode_switch_request;
    uint8_t requested_channel;
    //在这里将para分解成上面的参数，比如说高16位是目标地址，次高16位是命令码，剩下的32位是保留参数
    target_addr = para  & 0xFFFF;
    command_code = (para >> 16) & 0xFFFF;
    remain_para = (para >> 32) & 0xFFFFFFFF;
    requested_channel = (uint8_t)(remain_para & 0xFF);
    //打印这三个参数
       // printf("uwb_control: target_addr=0x%04X, command_code=%u, remain_para=%ld\n", target_addr, command_code, remain_para);

    if (dw1000_loop_handle == NULL) {
        printf("uwb_control: dw1000 loop not ready\n");
        return;
    }
    
    if (command_code == 7 && !target_addr && !requested_channel && (para >> 40)) {
        uwb_fast_report(para >> 40, 1, 0);
        return;
    }
    if (uwb_fast_valid(para)) {
        if (esp_event_post_to(dw1000_loop_handle, DW1000_EVENT_BASE, RESET_AND_REINIT_DW1000,
                              &para, sizeof(para), pdMS_TO_TICKS(10)) != ESP_OK) {
            uwb_fast_report(para >> 40, command_code < 20000 ? 4 : 5, 0);
            system_state_post(&(system_event_t){.id = SYS_EVT_UWB_MODE_APPLIED, .arg0 = UWB_STATUS_IDLE}, 0);
        }
        return;
    }
    switch (command_code) {
        case 0: // deinit uwb
            /* SWITCHING maps to the legacy DISABLED status. Always queue
             * the idempotent hardware shutdown; the snapshot is not proof
             * that RX and IRQ have actually been disabled. */
            if (esp_event_post_to(
                dw1000_loop_handle,
                DW1000_EVENT_BASE,
                UWB_DEINIT_EVENT,
                NULL,
                0,
                pdMS_TO_TICKS(10)
            ) == ESP_OK) {
                printf("uwb_control: deinit queued\n");
            } else {
                printf("uwb_control: deinit post failed\n");
            }
            break;

        case 1: // reset uwb -> idle
            if (esp_event_post_to(
                dw1000_loop_handle,
                DW1000_EVENT_BASE,
                RESET_AND_REINIT_DW1000,
                NULL,
                0,
                pdMS_TO_TICKS(10)
            ) == ESP_OK) {
                printf("uwb_control: reset queued\n");
            } else {
                printf("uwb_control: reset post failed\n");
            }
            break;

        case 2: // 进入控制基站状态
            mode_switch_request = para;
            if (esp_event_post_to(
                dw1000_loop_handle,
                DW1000_EVENT_BASE,
                RESET_AND_REINIT_DW1000,
                &mode_switch_request,
                sizeof(mode_switch_request),
                pdMS_TO_TICKS(10)
            ) == ESP_OK) {
                printf("uwb_control: switch to ctrl base queued, target_addr=0x%04X, channel=%u\n",
                    target_addr,
                    (unsigned)requested_channel);
            } else {
                printf("uwb_control: ctrl base switch failed\n");
            }
            break;

        case 3: // 进入控制从机状态
            mode_switch_request = para;
            if (esp_event_post_to(
                dw1000_loop_handle,
                DW1000_EVENT_BASE,
                RESET_AND_REINIT_DW1000,
                &mode_switch_request,
                sizeof(mode_switch_request),
                pdMS_TO_TICKS(10)
            ) == ESP_OK) {
                printf("uwb_control: switch to ctrl slave queued, target_addr=0x%04X, channel=%u\n",
                    target_addr,
                    (unsigned)requested_channel);
            } else {
                printf("uwb_control: ctrl slave switch failed\n");
            }
            break;

        case 4: // 进入测距发起端
            mode_switch_request = para;
            uwb_note_ranging_command_received(command_code, target_addr);
            if (esp_event_post_to(
                dw1000_loop_handle,
                DW1000_EVENT_BASE,
                RESET_AND_REINIT_DW1000,
                &mode_switch_request,
                sizeof(mode_switch_request),
                pdMS_TO_TICKS(10)
            ) == ESP_OK) {
                printf("uwb_control: switch to ranging master queued, target_addr=0x%04X, channel=%u\n",
                    target_addr,
                    (unsigned)requested_channel);
            } else {
                printf("uwb_control: ranging master switch failed\n");
            }
            break;

        case 5: // 进入测距接收端
            mode_switch_request = para;
            uwb_note_ranging_command_received(command_code, target_addr);
            if (esp_event_post_to(
                dw1000_loop_handle,
                DW1000_EVENT_BASE,
                RESET_AND_REINIT_DW1000,
                &mode_switch_request,
                sizeof(mode_switch_request),
                pdMS_TO_TICKS(10)
            ) == ESP_OK) {
                printf("uwb_control: switch to ranging slave queued, target_addr=0x%04X, channel=%u\n",
                    target_addr,
                    (unsigned)requested_channel);
            } else {
                printf("uwb_control: ranging slave switch failed\n");
            }
            break;

        case 6: // 调试：查询当前配置
            print_debug_timestamps();
            break;

        default:
            printf("invalid uwb control para: %llu\n", (unsigned long long)para);
            break;
    }
}

void BROD_control(uint64_t para)
{
    /* B devices may remember broadcast on/off while ranging or disabled;
     * sending still requires time-master mode and a valid clock. */
    if (system_state_get_uwb_status() != UWB_STATUS_CTRL_BASE &&
        !(uwb_is_broadcast_device() && (para == 1 || para == 2))) {
        printf("BROD ignored: UWB is not ctrl base\n");
        return;
    }

    switch (para) {
        case 1:
            uwb_time_sync_master_timer_start();
            printf("BROD enable 5s UWB time broadcast (time-master mode and valid time required)\n");
            break;

        case 2:
            uwb_time_sync_master_timer_stop();
            printf("BROD stop 5s UWB time broadcast timer\n");
            break;

        case 3:
        case 4:
        case 5:
        case 6:
        case 7:
        case 8:
        case 9:
        case 10:
        case 11:
            send_ctrl_packet_dw1000(para);
            break;

        default:
            printf("invalid BROD para=%llu\n", (unsigned long long)para);
            break;
    }
}

//wifi相关控制函数
//参数

//extern int wifi_ssid_flag;
void wifi_control(uint64_t para){
    nvs_param_t persistent;
    switch(para){
        case 0:
        wifi_off();
        break;

        case 1:
        system_state_get_persistent(&persistent); persistent.flag3 = 1; system_state_set_persistent(&persistent);
        wifi_reconnect();
        break;

        case 2:
        system_state_get_persistent(&persistent); persistent.flag3 = 2; system_state_set_persistent(&persistent);
        wifi_reconnect();
        break;

        case 3:
        system_state_get_persistent(&persistent); persistent.flag3 = 3; system_state_set_persistent(&persistent);
        wifi_reconnect();
        break;

        case 4:
        system_state_get_persistent(&persistent); persistent.flag3 = 4; system_state_set_persistent(&persistent);
        wifi_reconnect();
        break;

        case 5:
        system_state_get_persistent(&persistent); persistent.flag3 = 5; system_state_set_persistent(&persistent);
        wifi_reconnect();
        break;

        case 6:
        system_state_get_persistent(&persistent); persistent.flag3 = 6; system_state_set_persistent(&persistent);
        wifi_reconnect();
        break;

        case 7:
        system_state_get_persistent(&persistent); persistent.flag3 = 7; system_state_set_persistent(&persistent);
        wifi_reconnect();
        break;

        case 8:
        system_state_get_persistent(&persistent); persistent.flag3 = 8; system_state_set_persistent(&persistent);
        wifi_reconnect();
        break;

        case 9:
        system_state_get_persistent(&persistent); persistent.flag3 = 9; system_state_set_persistent(&persistent);
        wifi_reconnect();
        break;

        case 10:
        system_state_get_persistent(&persistent); persistent.flag3 = 0; system_state_set_persistent(&persistent);
        wifi_reconnect();
        break;

        case 11:
        wifi_on();
        break;



        default:
        break;

    }
}

void tcp_control(uint64_t para){
    switch(para){
        case 0:
        close_tcp_connection();
        break;

        case 1:
        restart_tcp_connection();
        break;
        default:
        break;
    }
    
}

void data_control(uint64_t para){
    switch(para){
        case 0://停止采样并释放内存
        free_sample_cpu_mem();
        break;

        case 1://分配内存并开始采样
        restart_sample_cpu_mem();
        break;

        case 2:
        //单纯停止上传
        system_state_set_upload_enabled(false);
        break;

        case 3:
        //单纯开启上传
        system_state_set_upload_enabled(true);
        break;

        // 采样运行时扩展参数预留
        case 4:
        printf("data control para 4 is reserved for ADS1220 extension\n");
        break;


        default:
        printf("invalid data control para!\n");
        break;

    }
}

//可以写一个函数了，释放采样任务所占的CPU和内存
void free_sample_cpu_mem(){
    ads1220_stop_sample();
}

//与之相对应的还有一个重启采样函数
void restart_sample_cpu_mem(){
    ads1220_start_sample();

}

//还有个数目控制
bool file_control(uint64_t para){
    //uint64_t para = hex_str_to_uint64(ctr_para);
    if(para == 0){
        //删除所有文件
        remove_all_file();
        return 1;
    }else if(para == 1){

        return 1;
    }else if(para == 0x1FFFFFFFFFFFFFFF){
        printf("update all file!/n");
        if (!sdcard_start_upload()) {
            ESP_LOGW(TAG, "Reject duplicate or unavailable SD upload");
            ESP_LOGE(TAG, "Failed to create SD upload task");
            return 0;
        }
        //restart_sample_cpu_mem();
        return 1;
    }else if(para == 0x0FFFFFFFFFFFFFFF){
        //上传所有文件并删除所有文件
        return 1;
    }
    return 0;
}

bool gps_control(uint64_t para){
    //uint64_t para = hex_str_to_uint64(ctr_para);
    if(para == 0){
        //上报gps状态
        system_state_snapshot_t state;
        system_state_get_snapshot(&state);
        if(state.gps_info.linked == 1){
            
        }
        return 1;
    }else if(para == 1){
        //上报坐标
        return 1;
    }else if(para == 2){
        //上报RTC时间
        return 1;
    }else if(para == 3){
        //上报鸡毛
        return 1;
    }
    return 0;
}
//修改ADS设置，切换trriger模式放在哪里呢
void ads_control(uint64_t para){
    if(para <= 4000){
        //printf("fix tri num to %lld\n", para);
        esp_dss_config_t config;
        system_state_get_config(&config);
        config.config_tri_num = para;
        system_state_submit_config(&config);
        printf("fix tri num to %lld\n", (long long)config.config_tri_num);
    }else{
        printf("invalid tri num!\n");
    }
}

//batery voltage
bool battery_control(){
    read_battery_vol();
    // 通过统一协议上报电压（mV）到上位机
    esp_send_to_edge(KEY_STA, CMD_BAT, system_state_get_battery_mv(), END_EST);
    return 1;
}

//change gain for 1220
void gain_control(uint64_t para){
    uint32_t mode = (uint32_t)(para & 0xFFFFFFFF);
    uint32_t par = (uint32_t)((para >> 32) & 0xFFFFFFFF);
    bool was_sampling = ads1220_is_sampling();

    if(mode == 0){
        if (gain == (ads_1220_gain)par) return;
        gain = (ads_1220_gain)par;
        if (was_sampling) {
            ads1220_stop_sample();
            ads1220_start_sample();
        }
    }else if(mode == 1){
        uint8_t applied_wiper = (uint8_t)(par < 16 ? 16 : (par > 127 ? 127 : par));
        if (gain_change_resistance(applied_wiper) == ESP_OK) {
            nvs_param_t persistent;
            if (system_state_get_persistent(&persistent) == ESP_OK) {
                persistent.tpl_v1 = applied_wiper;
                system_state_set_persistent(&persistent);
                save_params_to_nvs();
            }
        }
    }else if(mode == 2){
        offset_change_resistance((uint8_t)par);
    }else if(mode == 3){
        const bool gain_changed = par != tpl1401_gain_position_current;
        if (par > UINT8_MAX) {
            ESP_LOGW(TAG, "invalid TPL1401 gain position: %lu",
                     (unsigned long)par);
        } else if (tpl1401_set_gain_position((uint8_t)par) == ESP_OK) {
            if (gain_changed) {
                ads1220_request_stage2_calibration();
            }
            nvs_param_t persistent;
            if (system_state_get_persistent(&persistent) == ESP_OK) {
                persistent.flag2 = true;
                persistent.tpl_v2 = (uint8_t)par;
                system_state_set_persistent(&persistent);
                save_params_to_nvs();
            }
        }
    }else if(mode == 4){
        tpl1401_set_offset_position((uint8_t)par);
    }else if(mode == 5){
        esp_send_to_edge(KEY_STA, CMD_GAIN, tpl1401_gain_position_current, END_EST);
    }else{
        printf("invalid gain control mode: %lu\n", (unsigned long)mode);
    }
}

//
void OTA_control(uint64_t para){
    switch(para){
        case 0:
        send_firmware_version();
        //check
        break;
        
        case 1:
        free_sample_cpu_mem();
        snprintf(ota_write_path, sizeof(ota_write_path), "/sdcard/V1.bin");
        xTaskCreatePinnedToCore(ota_tcp_to_sd_task, "ota_tcp_to_sd_task", 8192, NULL, 3, NULL, 1);
        //restart_sample_cpu_mem();
        break;

        case 2:
        free_sample_cpu_mem();
        snprintf(ota_write_path, sizeof(ota_write_path), "/sdcard/V2.bin");
        xTaskCreatePinnedToCore(ota_tcp_to_sd_task, "ota_tcp_to_sd_task", 8192, NULL, 3, NULL, 1);
        //restart_sample_cpu_mem();

        break;

        case 3:
        free_sample_cpu_mem();
        snprintf(ota_write_path, sizeof(ota_write_path), "/sdcard/V3.bin");
        xTaskCreatePinnedToCore(ota_tcp_to_sd_task, "ota_tcp_to_sd_task", 8192, NULL, 3, NULL, 1);
        //restart_sample_cpu_mem();

        break;

        case 4:
        free_sample_cpu_mem();
        snprintf(ota_write_path, sizeof(ota_write_path), "/sdcard/V4.bin");
        xTaskCreatePinnedToCore(ota_tcp_to_sd_task, "ota_tcp_to_sd_task", 8192, NULL, 3, NULL, 1);
        //restart_sample_cpu_mem();

        break;

        case 5:
        free_sample_cpu_mem();
        snprintf(ota_write_path, sizeof(ota_write_path), "/sdcard/V5.bin");
        xTaskCreatePinnedToCore(ota_tcp_to_sd_task, "ota_tcp_to_sd_task", 8192, NULL, 3, NULL, 1);
        //restart_sample_cpu_mem();

        break;

        case 6:
        snprintf(ota_write_path, sizeof(ota_write_path), "/sdcard/V1.bin");
        sd_ota_upgrade();
        break;

        case 7:
        snprintf(ota_write_path, sizeof(ota_write_path), "/sdcard/V2.bin");
        sd_ota_upgrade();
        break;

        case 8:
        snprintf(ota_write_path, sizeof(ota_write_path), "/sdcard/V3.bin");
        sd_ota_upgrade();
        break;

        case 9:
        snprintf(ota_write_path, sizeof(ota_write_path), "/sdcard/V4.bin");
        sd_ota_upgrade();
        break;

        case 10:
        snprintf(ota_write_path, sizeof(ota_write_path), "/sdcard/V5.bin");
        sd_ota_upgrade();
        break;

        default: printf("invalid OTA para!\n"); //return 0;
         break;

        //return 1;
    }
    //return 1;
}

//打包设置
int serialize_config(esp_dss_config_t *cfg, uint8_t *buffer) {
    int offset = 0;
    
    // 字符串直接拷贝
    memcpy(buffer + offset, cfg->config_tim, 9);
    offset += 9;
    
    memcpy(buffer + offset, cfg->config_wifi_ssid, 17);
    offset += 17;
    
    memcpy(buffer + offset, cfg->config_wifi_password, 9);
    offset += 9;
    
    memcpy(buffer + offset, cfg->config_host_ip, 46);
    offset += 46;
    
    // int 类型转大端序
    uint32_t port = htonl(cfg->config_host_port);
    memcpy(buffer + offset, &port, 4);
    offset += 4;
    
    uint32_t tri_mode = htonl(cfg->config_tri_mode);
    memcpy(buffer + offset, &tri_mode, 4);
    offset += 4;
    
    // uint64_t 转大端序
    uint64_t tri_num = cfg->config_tri_num;
    for (int i = 7; i >= 0; i--) {
        buffer[offset++] = (tri_num >> (i * 8)) & 0xFF;
    }
    
    uint32_t record_num = htonl(cfg->config_record_num);
    memcpy(buffer + offset, &record_num, 4);
    offset += 4;
    
    // 添加 config_sample_rate 字段
    uint32_t sample_rate = htonl(cfg->config_sample_rate);
    memcpy(buffer + offset, &sample_rate, 4);
    offset += 4;

    uint32_t data_mode = htonl(cfg->data_mode);
    memcpy(buffer + offset, &data_mode, 4);
    offset += 4;
    
    return offset;
}

// 发送配置
void send_config_to_tcp() {
    uint8_t buffer[128];
    esp_dss_config_t config;
    if (system_state_get_config(&config) != ESP_OK) return;
    int len = serialize_config(&config, buffer);
    
    add_to_tcp_queue(&tcp_outgoing_queue, buffer, len);
}

//解包设置
int deserialize_config(uint8_t *buffer, int buffer_len, esp_dss_config_t *cfg) {
    int offset = 0;
    
    // 字符串直接拷贝
    memcpy(cfg->config_tim, buffer + offset, 9);
    offset += 9;
    
    memcpy(cfg->config_wifi_ssid, buffer + offset, 17);
    offset += 17;
    
    memcpy(cfg->config_wifi_password, buffer + offset, 9);
    offset += 9;
    
    memcpy(cfg->config_host_ip, buffer + offset, 46);
    offset += 46;
    
    // int 类型从大端序转换
    uint32_t port;
    memcpy(&port, buffer + offset, 4);
    cfg->config_host_port = ntohl(port);
    offset += 4;
    
    uint32_t tri_mode;
    memcpy(&tri_mode, buffer + offset, 4);
    cfg->config_tri_mode = ntohl(tri_mode);
    offset += 4;
    
    // uint64_t 从大端序转换
    cfg->config_tri_num = 0;
    for (int i = 0; i < 8; i++) {
        cfg->config_tri_num = (cfg->config_tri_num << 8) | buffer[offset++];
    }
    
    uint32_t record_num;
    memcpy(&record_num, buffer + offset, 4);
    cfg->config_record_num = ntohl(record_num);
    offset += 4;
    
    // 添加 config_sample_rate 字段
    uint32_t sample_rate;
    memcpy(&sample_rate, buffer + offset, 4);
    cfg->config_sample_rate = ntohl(sample_rate);
    offset += 4;

    if (buffer_len >= offset + 4) {
        uint32_t data_mode;
        memcpy(&data_mode, buffer + offset, 4);
        cfg->data_mode = ntohl(data_mode);
        offset += 4;
    }
    
    return offset;
}

//设置
//添加一个指令，将当前设备状态上传（pps ntp）
void CFG_control(uint64_t para){
    switch(para){
        case 0://读取本机设置并发给上位机
        send_config_to_tcp();
        break;
        case 1://将本机当前设置刷写进sd卡
        sdcard_update_config();
        break;
        case 2://将sd卡设置刷入本机
        {
            esp_dss_config_t config;
            if (sdcard_load_config(&config) == ESP_OK) {
                bool was_sampling = ads1220_is_sampling();
                if (was_sampling) free_sample_cpu_mem();
                system_state_submit_config(&config);
                change_sample_rate(config.config_sample_rate);
                if (was_sampling) restart_sample_cpu_mem();
            }
        }
        break;
        case 3:
        //上传设备状态
        send_state_to_tcp();
        break;
        default:
        break;
    }
}

extern bool is_slave;
extern bool is_relay_device;
extern bool is_master;
extern int64_t ntp_time_esp;

void pps_control(uint64_t para){
    if (para <= (uint64_t)RMT_STATE_CMD_AND_TIME_TX) {
        ESP_LOGI("control", "DBG pps_control para=%llu -> state=%llu",
                 (unsigned long long)para,
                 (unsigned long long)para);
        rmt_set_state((rmt_state_t)para);
    } else {
        printf("invalid rmt state para=%llu\n", (unsigned long long)para);
    }
}

void  sleep_control(uint64_t para){
    uint32_t delay_before_sleep_s = (uint32_t)((para >> 32) & 0xFFFFFFFFULL);
    uint32_t wakeup_after_sleep_s = (uint32_t)(para & 0xFFFFFFFFULL);

    dss_2_sleep_deep(delay_before_sleep_s, wakeup_after_sleep_s);
    printf("sleep control: delay_before_sleep_s=%lu, wakeup_after_sleep_s=%lu\n",
           (unsigned long)delay_before_sleep_s,
           (unsigned long)wakeup_after_sleep_s);
}

static void ir_wakeup_control(uint64_t para)
{
    if (para > 2) {
        esp_send_to_edge(KEY_ERR, CMD_IRWK, 1, END_EOE);
        return;
    }
    if (para != 2) {
        esp_err_t err = nvs_set_ir_wakeup_enabled(para == 1);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to save IR wakeup configuration: %s",
                     esp_err_to_name(err));
            esp_send_to_edge(KEY_ERR, CMD_IRWK, 2, END_EOE);
            return;
        }
    }
    esp_send_to_edge(KEY_STA, CMD_IRWK, nvs_ir_wakeup_enabled() ? 1 : 0, END_EST);
}

static void sleep_nvs_control(uint64_t para)
{
    uint32_t sleep_after_boot_s = (uint32_t)(para >> 32);
    uint32_t wakeup_after_sleep_s = (uint32_t)para;

    if (sleep_after_boot_s > 0 &&
        sleep_after_boot_s < DSS_PERSISTENT_SLEEP_MIN_S) {
        esp_send_to_edge(KEY_ERR, CMD_SLPC, SLPC_ERROR_INVALID_DELAY, END_EOE);
        return;
    }

    nvs_param_t old_persistent;
    if (system_state_get_persistent(&old_persistent) != ESP_OK) {
        esp_send_to_edge(KEY_ERR, CMD_SLPC, SLPC_ERROR_NVS, END_EOE);
        return;
    }

    nvs_param_t new_persistent = old_persistent;
    new_persistent.flag2 = true;
    new_persistent.sleep_after_boot_s = sleep_after_boot_s;
    new_persistent.wakeup_after_sleep_s = wakeup_after_sleep_s;

    esp_err_t err = system_state_set_persistent(&new_persistent);
    if (err == ESP_OK) {
        err = save_params_to_nvs();
    }
    if (err != ESP_OK) {
        (void)system_state_set_persistent(&old_persistent);
        ESP_LOGE(TAG, "Failed to save persistent sleep configuration: %s",
                 esp_err_to_name(err));
        esp_send_to_edge(KEY_ERR, CMD_SLPC, SLPC_ERROR_NVS, END_EOE);
        return;
    }

    err = dss_sleep_state_apply(sleep_after_boot_s != 0,
                                sleep_after_boot_s,
                                wakeup_after_sleep_s);
    if (err != ESP_OK) {
        uint64_t error_code = err == ESP_ERR_INVALID_STATE
            ? SLPC_ERROR_BUSY
            : (err == ESP_ERR_NO_MEM
                ? SLPC_ERROR_TIMER_CREATE
                : SLPC_ERROR_TIMER_START);
        ESP_LOGE(TAG, "Persistent sleep configuration saved but not armed: %s",
                 esp_err_to_name(err));
        esp_send_to_edge(KEY_ERR, CMD_SLPC, error_code, END_EOE);
        return;
    }

    esp_send_to_edge(KEY_STA, CMD_SLPC, para, END_EST);
}

void reset_control(uint64_t para){
    switch(para){
        case 0://软重启
        esp_restart();
        break;

        case 1://恢复出厂设置
        nvs_flash_erase();
        file_control(0);//删除所有数据文件
        sdcard_reset_config();
        esp_restart();                                                                                   
        break;

        
    
        default:
        break;
    }

}
static bool uwb_profile_command_disabled(const dss_ctr_t *command)
{
    switch (command->cmd) {
        case CMD_DATA:
        case CMD_REC:
            return command->para != 0;
        case CMD_GPS:
            return command->para == 1;
        case CMD_FILE:
        case CMD_RM:
        case CMD_ADS:
        case CMD_SR:
        case CMD_GAIN:
        case CMD_OFS:
        case CMD_TEST:
            return true;
        default:
            return false;
    }
}

//控制函数本体
//这个里加功能即可
void dss_control_task(void *arg)
{
   //处理命令的局部变量
   dss_ctr_t ctr;
   while(1){
    //用队列好了
    xQueueReceive(control_queue, &ctr, portMAX_DELAY); 

    if (uwb_profile_command_disabled(&ctr)) {
        esp_send_to_edge(KEY_ERR, ctr.cmd, 255, END_EOE);
        continue;
    }

    /* Commands that create or extend an SD file must perform the capacity
     * recovery check before their normal implementation path. */
    bool sd_write_command =
        (ctr.cmd == CMD_REC && ctr.para != 0) ||
        (ctr.cmd == CMD_CFG && ctr.para == 1) ||
        (ctr.cmd == CMD_OTA && ctr.para >= 1 && ctr.para <= 5);
    if (sd_write_command && !sdcard_prepare_write_command()) {
        continue;
    }

    //printf(ctr.key);
    if (system_state_dispatch_command(&ctr)) {
        continue;
    }

    switch(ctr.cmd){
        case CMD_WIFI:
            wifi_control(ctr.para);
            break;

        case CMD_TCP:
            tcp_control(ctr.para);
            break;
        
        case CMD_DATA:
            data_control(ctr.para);
            break;

        case CMD_FILE:
            printf("file get!\n");
            file_control(ctr.para);//if test file update fail ,this is wrong
            //xEventGroupSetBits(sd_event_group_t,edge_rdy);
           
            break;

        case CMD_RM:
            file_control(0);
            break;

        case CMD_GPS://(NTP)
            printf("GPS\n");
            break;

        case CMD_STA:
            if ((uint32_t)(ctr.para >> 32) == 0) {
                send_state_to_tcp();
            } else if ((uint32_t)(ctr.para >> 32) == 3 && (uint32_t)ctr.para != 0) {
                esp_err_t result = send_state_v3_to_tcp((uint32_t)ctr.para);
                if (result != ESP_OK) ESP_LOGW(TAG, "STS3 query failed: %s", esp_err_to_name(result));
            } else {
                ESP_LOGW(TAG, "Invalid STA query parameters");
            }
            break;

        case CMD_STAG:
            //随机产生一个ID
            break;

        case CMD_UUID:
            printf("update uuid!\n");//改成确认UUID
            nvs_read_uuid();
            //加上UUID作为头和EST结尾
            uint8_t PACK_UUID[39];
            memcpy(&PACK_UUID[0],command_UUID, 4);
            memcpy(&PACK_UUID[4], &UUID[0], 32);
            memcpy(&PACK_UUID[36], EST_ender, 3);
            add_to_tcp_queue(&tcp_outgoing_queue, &PACK_UUID[0], 39);
            //上传UUID
            break;

        case CMD_ADS:
            //修改ADS config
            ads_control(ctr.para);
            printf("change ADS config\n");
            break;

        case CMD_SR:
            //修改采样率
            //这个得跟1220适配一下
            change_sample_rate(ctr.para);
            printf("change SR\n");
            break;

        case CMD_GAIN:
            //修改ADC增益
            gain_control(ctr.para);
            printf("change ADC for what\n");
            break;

        case CMD_SLEP:
            sleep_control(ctr.para);
            //睡眠

            break;

        case CMD_REC:
            //开始记录数据（storage）
            system_state_set_storage_enabled(true);
            break;

        case CMD_SLPC:
            sleep_nvs_control(ctr.para);
            break;

        case CMD_IRWK:
            ir_wakeup_control(ctr.para);
            break;

        case CMD_BAT:
            battery_control();
            break;
        
        case CMD_NTP:
            printf("111\n");
            NTP_send_request();//发送NTP请求
            break;

        case CMD_PPS:
            printf("pps master trriger!\n");
            pps_control(ctr.para);
            //pps_master();//pps主机程序
        break;

        case CMD_LED:
            LED_control(ctr.para);
        break;

        case CMD_OTA:
            OTA_control(ctr.para);
        break;

        case CMD_CFG:
            CFG_control(ctr.para);
            break;
        
        case CMD_OFS:
            offset_control(ctr.para);
            break;
        
        case CMD_RST:
            reset_control(ctr.para);
            break;

        case CMD_UWB:
            uwb_control(ctr.para);
            break;

        case CMD_BROD:
            BROD_control(ctr.para);
            break;

        case CMD_CDRF:
            send_cpu_drift_status_to_tcp();
            break;

        case CMD_TSRC:
            if (system_state_set_time_source_mask(ctr.para))
                esp_send_to_edge(KEY_STA, CMD_TSRC, system_state_get_time_source_mask(), END_EST);
            else
                esp_send_to_edge(KEY_ERR, CMD_TSRC, 1, END_EOE);
            break;

        default:break;

    }
    //处理完毕后，根据返回值决定是否处理成功，这一部分需要和tcp控制任务配合使用
    //问题在于某些tcp指令往往需要返回值而红外则不需要（存疑）


   }
}
   
//这样可以处理连续的指令，也就是可以缓存指令
void control_module_init(){
        //控制模块
        control_queue = xQueueCreate(10, sizeof(dss_ctr_t));
        xTaskCreatePinnedToCore(dss_control_task, "dss_control", 4096, NULL, 2, NULL, 0);
}
