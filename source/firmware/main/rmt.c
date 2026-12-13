//解析NEC红外帧
//处理红外命令
//红外NTP主从机对时
//发送红外per five seconds pps信号
//根据主机红外信号计算CPU偏移
//主机和接力机的pfs时间错开，用地址区分
#include "rmt.h"
#include "system_state.h"
#include "dss_str.h"
#include "LED.h"
#include "net_utils_ls.h"
#include "control.h"
#include "cpu_drift.h"
#include "sdcard.h"
#include "esp_rom_sys.h"
#include "driver/rtc_io.h"
#include "esp_rtc_time.h"

#define TIMER_DIVIDER 80
#define TIMER_INTERVAL_US 1000000


extern volatile int64_t sync_time_local;


//------------------------------//
//-----全局变量和外部变量声明-----//
//------------------------------//
static const char *TAG = "RMT";

static const char *rmt_state_name(rmt_state_t state)
{
    switch (state) {
    case RMT_STATE_DISABLED:
        return "disabled";
    case RMT_STATE_CMD_ONLY:
        return "cmd_only";
    case RMT_STATE_CMD_AND_TIME_RX:
        return "cmd_time_rx";
    case RMT_STATE_CMD_AND_TIME_TX:
        return "cmd_time_tx";
    default:
        return "unknown";
    }
}

//外部状态
extern int64_t time_offset;                //时间偏移量
extern QueueHandle_t control_queue;        //控制队列
extern int64_t last_pps_time;              // 上一次授时时间
extern int32_t last_pps_flag;              // 上次授时来源



//红外收发解析和命令处理
bool retrans = 0;                           //是否转发命令
rmt_symbol_word_t raw_symbols[256];         //存储解析得到的符号
static rmt_channel_handle_t rx_channel = NULL;      //
static QueueHandle_t receive_queue = NULL;          //
static rmt_receive_config_t receive_config = {      //
    .signal_range_min_ns = 1250,     
    .signal_range_max_ns = 12000000, 
};
static volatile uint16_t s_nec_code_address;                 //保存解析得到的地址
static volatile uint16_t s_nec_code_command;                 //保存解析得到的命令
static volatile uint16_t pps_master_address;                 //这个保留
static volatile uint16_t pps_master_address_t;               //收到的pps时间包地址
static volatile int64_t pps_master_time;                     //接收到的pps时间包
static volatile bool pps_get_master_time = 0;                //接到pps时间包后置位
static rmt_channel_handle_t tx_channel = NULL;      
static rmt_transmit_config_t transmit_config;               //红外发射设置
static rmt_encoder_handle_t nec_encoder;                    //红外编码器句柄

static rmt_encoder_handle_t my_nec82_encoder = NULL;        //自定义nec80编码器句柄



//红外NTP
bool ntp_master = 0;
bool ntp_slave = 0;
bool slave_get_ntp = 0;                                     //完成了从机的
int64_t slave_t1 = 0;




//红外pfs信号
volatile bool is_master = 0;                //pps主机标志
volatile bool is_slave = 0;                 //pps从机标志
volatile bool is_relay_device = 0;          //默认不作为接力机，避免授时帧自收转发
volatile bool pps_trans = 0;                //是否转发？（未实现）

static volatile int64_t ntp_master_time_esp;                 //pps主机时间
//volatile int64_t sync_time_local;                        //pps从机时间
static volatile int64_t pps_send_recv_offset;            //pps发送接收偏移
static volatile int64_t slave_get_time;

static volatile int64_t send_time;

static esp_timer_handle_t relay_sec_timer = NULL;

static esp_timer_handle_t five_sec_timer = NULL;
static esp_timer_handle_t create_timer_timer = NULL;

const esp_timer_create_args_t create_timer_timer_args = {
    .callback = &create_timer_timer_cb,
    .name = "create_timer_timer"
};

const esp_timer_create_args_t five_sec_pps_timer_args = {
    .callback = &pfs_timer_cb,
    .name = "five_sec_pps_timer"
};




//其它
int trriger_times;                          //测试红外发是否被触发
int intr_num = 0;

gpio_config_t rx_conf = {
    .intr_type = GPIO_INTR_DISABLE,         // 禁用中断
    .mode = GPIO_MODE_INPUT,                // 配置为输入模式（如果需要输出可以改成 GPIO_MODE_OUTPUT）
    .pin_bit_mask = (1ULL << 5),            // GPIO5
    .pull_down_en = GPIO_PULLDOWN_DISABLE,  // 不使能下拉
    .pull_up_en = GPIO_PULLUP_DISABLE,      // 不使能上拉
};

static rmt_handle_state_t rmt_handle_state = HANDLE_SINGER;    //全局状态

char sta_num_buf[4] = {0}; // 用于存储台站号

int64_t rmt_arrival_time_us = 0;
SemaphoreHandle_t rmt_semaphore = NULL;
static BaseType_t xHigherPriorityTaskWoken = pdFALSE;
static SemaphoreHandle_t s_rmt_state_mutex = NULL;
static volatile rmt_state_t s_rmt_state = RMT_STATE_DISABLED;
static volatile rmt_state_t s_rmt_resume_state = RMT_STATE_CMD_ONLY;
static volatile bool s_rmt_module_ready = false;
static volatile bool s_rmt_rx_armed = false;
static volatile bool s_time_rx_window_open = false;
static volatile bool s_gpio_isr_installed = false;
static volatile uint32_t s_dbg_loopback_hit_count = 0;

static void rmt_reset_parse_queues(void);
static void rmt_stop_activity_locked(void);
static void rmt_apply_state_locked(rmt_state_t state);
static void rmt_update_legacy_flags_locked(void);
static bool rmt_state_is_enabled(rmt_state_t state);
static bool rmt_state_allows_time_frames(rmt_state_t state);
static void rmt_arm_receive_locked(void);
static void rmt_set_time_rx_window_locked(bool enabled);
static void rmt_clear_ntp_state_locked(void);
static void rmt_arm_loopback_measurement(void);
void create_five_sec_timer(void);



//------------------------------//
//------红外收发解析命令处理------//
//------------------------------//

//判断脉冲宽度是否在合理范围内
static inline bool nec_check_in_range(uint32_t signal_duration, uint32_t spec_duration)
{
    return (signal_duration < (spec_duration + EXAMPLE_IR_NEC_DECODE_MARGIN)) &&
           (signal_duration > (spec_duration - EXAMPLE_IR_NEC_DECODE_MARGIN));
}

//判断symbol是逻辑0还是逻辑1
static bool nec_parse_logic0(rmt_symbol_word_t *rmt_nec_symbols)
{
    return nec_check_in_range(rmt_nec_symbols->duration0, NEC_PAYLOAD_ZERO_DURATION_0) &&
           nec_check_in_range(rmt_nec_symbols->duration1, NEC_PAYLOAD_ZERO_DURATION_1);
}
static bool nec_parse_logic1(rmt_symbol_word_t *rmt_nec_symbols)
{
    return nec_check_in_range(rmt_nec_symbols->duration0, NEC_PAYLOAD_ONE_DURATION_0) &&
           nec_check_in_range(rmt_nec_symbols->duration1, NEC_PAYLOAD_ONE_DURATION_1);
}

static void encode_bit(bool bit, rmt_symbol_word_t *sym) {
    sym->level0 = 1;
    sym->level1 = 0;
    if (bit) {
        // 逻辑 1
        sym->duration0 = NEC_PAYLOAD_ONE_DURATION_0;
        sym->duration1 = NEC_PAYLOAD_ONE_DURATION_1;
    } else {
        // 逻辑 0
        sym->duration0 = NEC_PAYLOAD_ZERO_DURATION_0;
        sym->duration1 = NEC_PAYLOAD_ZERO_DURATION_1;
    }
};

static void my_nec80_build_symbols(const my_nec80_frame_t *frame, rmt_symbol_word_t *symbols, size_t *symbol_num){
    size_t idx = 0;

    // 1. 引导码：9ms high + 4.5ms low
    symbols[idx].level0    = 1;
    symbols[idx].duration0 = NEC_LEADING_CODE_DURATION_0;
    symbols[idx].level1    = 0;
    symbols[idx].duration1 = NEC_LEADING_CODE_DURATION_1;
    idx++;



    // 2. 先编码 16bit header（LSB first）
    uint16_t h = frame->header;
    for (int i = 0; i < 16; ++i) {
        bool bit = (h >> i) & 0x1;
        encode_bit(bit, &symbols[idx]);
        idx++;
    }

    // 3. 再编码 64bit payload（LSB first）
    int64_t p = (int64_t)frame->payload;
    for (int i = 0; i < 64; ++i) {
        bool bit = (p >> i) & 0x1;
        encode_bit(bit, &symbols[idx]);
        idx++;
    }

    symbols[idx].level0    = 1;
    symbols[idx].duration0 = NEC_PAYLOAD_ZERO_DURATION_0;  // 例如 560us 高
    symbols[idx].level1    = 0;
    symbols[idx].duration1 = 40000;                        // 例如 40ms 低，作帧结束间隔
    idx++;

    *symbol_num = idx; // 应该为 1 + 16 + 64 + 1 = 82
}

static void my_nec82_encoder_init(void)
{
    if (my_nec82_encoder != NULL) {
        return;
    }
    rmt_copy_encoder_config_t cfg = { 0 };
    ESP_ERROR_CHECK(rmt_new_copy_encoder(&cfg, &my_nec82_encoder));
}


// 构建 16 + 64 + 64 = 144 bit 的 symbol 序列
static void my_nec144_build_symbols(const my_nec144_frame_t *frame,
                                    rmt_symbol_word_t *symbols,
                                    size_t *symbol_num)
{
    size_t idx = 0;

    // 1. 引导码：9ms high + 4.5ms low
    symbols[idx].level0    = 1;
    symbols[idx].duration0 = NEC_LEADING_CODE_DURATION_0;
    symbols[idx].level1    = 0;
    symbols[idx].duration1 = NEC_LEADING_CODE_DURATION_1;
    idx++;

    // 2. 16bit header（LSB first）
    uint16_t h = frame->header;
    for (int i = 0; i < 16; i++) {
        bool bit = (h >> i) & 0x1;
        encode_bit(bit, &symbols[idx]);
        idx++;
    }

    // 3. payload1：64bit（LSB first）
    int64_t p1 = frame->payload1;
    for (int i = 0; i < 64; i++) {
        bool bit = (p1 >> i) & 0x1;
        encode_bit(bit, &symbols[idx]);
        idx++;
    }

    // 4. payload2：64bit（LSB first）
    int64_t p2 = frame->payload2;
    for (int i = 0; i < 64; i++) {
        bool bit = (p2 >> i) & 0x1;
        encode_bit(bit, &symbols[idx]);
        idx++;
    }

    // 5. 结束间隔
    symbols[idx].level0    = 1;
    symbols[idx].duration0 = NEC_PAYLOAD_ZERO_DURATION_0;  // 560us 高
    symbols[idx].level1    = 0;
    symbols[idx].duration1 = 40000;                        // 40ms 低
    idx++;

    // 总 symbol 数：1 + 16 + 64 + 64 + 1 = 146
    *symbol_num = idx;
}

// 发送 16 + 64 + 64 帧
void send_nec144_16_64_64(uint16_t header, int64_t payload1, int64_t payload2)
{
    my_nec82_encoder_init();  // 复用原来的 copy encoder

    my_nec144_frame_t frame = {
        .header  = header,
        .payload1 = payload1,
        .payload2 = payload2,
    };

    // 146 个 symbol 足够
    rmt_symbol_word_t symbols[146];
    size_t symbol_num = 0;
    my_nec144_build_symbols(&frame, symbols, &symbol_num);

    rmt_transmit_config_t cfg = {
        .loop_count = 0,
    };
    ESP_ERROR_CHECK(rmt_transmit(tx_channel,
                                 my_nec82_encoder,
                                 symbols,
                                 symbol_num * sizeof(rmt_symbol_word_t),
                                 &cfg));
}

/**
 * @brief 发送一个自定义 16+64bit 帧（一次性发完，不拆多帧）
 */
void send_nec80_16_64(uint16_t header, int64_t payload)
{
    my_nec82_encoder_init();

    my_nec80_frame_t frame = {
        .header  = header,
        .payload = payload,
    };

    // 82 个 symbol 足够：1 引导 + 16 + 64 + 1结束
    rmt_symbol_word_t symbols[82];
    size_t symbol_num = 0;
    my_nec80_build_symbols(&frame, symbols, &symbol_num);

    rmt_transmit_config_t cfg = {
        .loop_count = 0,
    };
    ESP_ERROR_CHECK(rmt_transmit(tx_channel,
                                 my_nec82_encoder,
                                 symbols,
                                 symbol_num * sizeof(rmt_symbol_word_t),
                                 &cfg));
}

static bool nec_parse_time_frame(rmt_symbol_word_t *rmt_nec_symbols)
{
    rmt_symbol_word_t *cur = rmt_nec_symbols;
    uint16_t master_address = 0;
    uint64_t master_time_u  = 0;  // 用无符号累加

    //检查引导码
    bool valid_leading_code = nec_check_in_range(cur->duration0, NEC_LEADING_CODE_DURATION_0) &&
                              nec_check_in_range(cur->duration1, NEC_LEADING_CODE_DURATION_1);
    if (!valid_leading_code) {
        return false;
    }
    cur++;

    //检查前十六位地址码（LSB first）
    for (int i = 0; i < 16; i++) {
        if (nec_parse_logic1(cur)) {
            master_address |= (uint16_t)(1U << i);
        } else if (nec_parse_logic0(cur)) {
            // bit=0，保持 0 即可
        } else {
            return false;
        }
        cur++;
    }

    //检查后64位（LSB first）
    for (int i = 0; i < 64; i++) {
        if (nec_parse_logic1(cur)) {
            master_time_u |= (1ULL << i);   // 注意用 1ULL
        } else if (nec_parse_logic0(cur)) {
            // bit=0，保持 0
        } else {
            return false;
        }
        cur++;
    }

    // save address and time
    pps_master_address_t = master_address;
    pps_master_time      = (int64_t)master_time_u;
    pps_get_master_time  = 1;
    return true;
}

int64_t pps_master_time_SR = 0;                     //接收到的pps时间包带SR时间

static bool nec_parse_time_frame_144(rmt_symbol_word_t *rmt_nec_symbols)
{
    rmt_symbol_word_t *cur = rmt_nec_symbols;
    uint16_t addr = 0;
    uint64_t p1_u = 0;
    uint64_t p2_u = 0;

    // 1. 检查引导码
    bool valid_leading_code = nec_check_in_range(cur->duration0, NEC_LEADING_CODE_DURATION_0) &&
                              nec_check_in_range(cur->duration1, NEC_LEADING_CODE_DURATION_1);
    if (!valid_leading_code) {
        return false;
    }
    cur++;

    // 2. 解析 16bit address（LSB first）
    for (int i = 0; i < 16; i++) {
        if (nec_parse_logic1(cur)) {
            addr |= (uint16_t)(1U << i);
        } else if (nec_parse_logic0(cur)) {
            // bit=0，保持 0 即可
        } else {
            return false;
        }
        cur++;
    }

    // 3. 解析第一个 64bit payload1（LSB first）
    for (int i = 0; i < 64; i++) {
        if (nec_parse_logic1(cur)) {
            p1_u |= (1ULL << i);
        } else if (nec_parse_logic0(cur)) {
            // bit=0，保持 0
        } else {
            return false;
        }
        cur++;
    }

    // 4. 解析第二个 64bit payload2（LSB first）
    for (int i = 0; i < 64; i++) {
        if (nec_parse_logic1(cur)) {
            p2_u |= (1ULL << i);
        } else if (nec_parse_logic0(cur)) {
            // bit=0，保持 0
        } else {
            return false;
        }
        cur++;
    }

    // 5. 填结果
    pps_master_address_t = addr;
    pps_master_time_SR   = (int64_t)p1_u;
    pps_master_time      = (int64_t)p2_u;

    return true;
}

//---------------------------------------------------------//

//解析一个完整的NEC帧，将一个RMT数组解析为16位地址和16位命令
static bool nec_parse_frame(rmt_symbol_word_t *rmt_nec_symbols)
{
    rmt_symbol_word_t *cur = rmt_nec_symbols;
    uint16_t address = 0;
    uint16_t command = 0;
    //检查第一个symbol是否是合法的引导码
    bool valid_leading_code = nec_check_in_range(cur->duration0, NEC_LEADING_CODE_DURATION_0) &&
                              nec_check_in_range(cur->duration1, NEC_LEADING_CODE_DURATION_1);
    if (!valid_leading_code) {
        return false;
    }
    cur++;
    //检查前16位
    for (int i = 0; i < 16; i++) {
        if (nec_parse_logic1(cur)) {
            address |= 1 << i;
        } else if (nec_parse_logic0(cur)) {
            address &= ~(1 << i);
        } else {
            return false;
        }
        cur++;
    }
    //检查后16位
    for (int i = 0; i < 16; i++) {
        if (nec_parse_logic1(cur)) {
            command |= 1 << i;
        } else if (nec_parse_logic0(cur)) {
            command &= ~(1 << i);
        } else {
            return false;
        }
        cur++;
    }
    // 要不在这发
    s_nec_code_address = address;
    s_nec_code_command = command;
    return true;
}

//检测重复帧，即检查长按操作
static bool nec_parse_frame_repeat(rmt_symbol_word_t *rmt_nec_symbols)
{
    return nec_check_in_range(rmt_nec_symbols->duration0, NEC_REPEAT_CODE_DURATION_0) &&
           nec_check_in_range(rmt_nec_symbols->duration1, NEC_REPEAT_CODE_DURATION_1);
}

//解析NEC信号
static void example_parse_nec_frame(rmt_symbol_word_t *rmt_nec_symbols, size_t symbol_num)
{
    printf("NEC frame start---\r\n");
    for (size_t i = 0; i < symbol_num; i++) {
        printf("{%d:%d},{%d:%d}\r\n", rmt_nec_symbols[i].level0, rmt_nec_symbols[i].duration0,
               rmt_nec_symbols[i].level1, rmt_nec_symbols[i].duration1);
    }
    printf("---NEC frame end: ");

    // decode RMT symbols
    switch (symbol_num) {
    case 34: // NEC normal frame
        if (nec_parse_frame(rmt_nec_symbols)) {
            printf("Address=%04X, Command=%04X\r\n\r\n", s_nec_code_address, s_nec_code_command);
        }
        break;
    case 2: // NEC repeat frame
        if (nec_parse_frame_repeat(rmt_nec_symbols)) {
            printf("Address=%04X, Command=%04X, repeat\r\n\r\n", s_nec_code_address, s_nec_code_command);
        }
        break;
    case 82:
        if (nec_parse_time_frame(rmt_nec_symbols)) {
            printf("master address=%d, time=%lld\r\n\r\n", pps_master_address_t, pps_master_time);
        }
        break;
    case 146:
        if (nec_parse_time_frame_144(rmt_nec_symbols)) {
            printf("address=%d, time=%lld\r\n\r\n", pps_master_address_t, pps_master_time);
        }
        break;

    default:
        printf("Unknown NEC frame\r\n\r\n");
        s_nec_code_address = 0x0000;
        s_nec_code_command = 0x0000;
        break;
    }
}

//发送到队列
QueueHandle_t rmt_parse_queue = NULL;

static void parse_nec_frame_to_queue(rmt_symbol_word_t *rmt_nec_symbols,
                                     size_t symbol_num,
                                     int64_t local_rx_time)
{
    rmt_parse_t parsed_data = {0};
    

    printf("NEC frame start---\r\n");
    for (size_t i = 0; i < symbol_num; i++) {
        printf("{%d:%d},{%d:%d}\r\n", rmt_nec_symbols[i].level0, rmt_nec_symbols[i].duration0,
               rmt_nec_symbols[i].level1, rmt_nec_symbols[i].duration1);
    }
    printf("---NEC frame end: \r\n");
    

    // decode RMT symbols
    switch (symbol_num) {
    case 34: // NEC normal frame
        if (nec_parse_frame(rmt_nec_symbols)) {
            printf("Address=%04X, Command=%04X\r\n\r\n", s_nec_code_address, s_nec_code_command);
            parsed_data.command_type = 1; // normal command
            parsed_data.command_code = s_nec_code_command;
            parsed_data.address_code = s_nec_code_address;
            xQueueSend(rmt_parse_queue, &parsed_data, pdMS_TO_TICKS(1000));
            //xQueuesend();
        }else{
            printf("symbol num=34 but nec_parse_frame failed\r\n");
        }
        break;
    case 2: // NEC repeat frame
        if (nec_parse_frame_repeat(rmt_nec_symbols)) {
            printf("Address=%04X, Command=%04X, repeat\r\n\r\n", s_nec_code_address, s_nec_code_command);
        }
        break;
    case 82:
        if (nec_parse_time_frame(rmt_nec_symbols)) {
            printf("master address=%d, time=%lld\r\n\r\n", pps_master_address_t, pps_master_time);
            parsed_data.command_type = 2; // pps time command
            parsed_data.pps_master_time = pps_master_time;
            parsed_data.address_code = pps_master_address_t;
            parsed_data.local_rx_time = local_rx_time;
            xQueueSend(rmt_parse_queue, &parsed_data, pdMS_TO_TICKS(1000));
            //xQueuesend();
        }
        break;
    case 146:
        if (nec_parse_time_frame_144(rmt_nec_symbols)) {
            printf("master address=%d, time=%lld, SR = %lld\r\n\r\n", pps_master_address_t, pps_master_time, pps_master_time_SR);
            parsed_data.command_type = 3; // pps time command
            parsed_data.pps_master_time = pps_master_time;
            parsed_data.address_code = pps_master_address_t;
            parsed_data.pps_master_time_SR = pps_master_time_SR;
            parsed_data.local_rx_time = local_rx_time;
            xQueueSend(rmt_parse_queue, &parsed_data, pdMS_TO_TICKS(1000));
        }
        break;

    default:
        printf("Unknown NEC frame\r\n\r\n");
        printf("symbol num: %d\r\n", symbol_num);
        s_nec_code_address = 0x0000;
        s_nec_code_command = 0x0000;
        break;
    }
}

static void rmt_reset_parse_queues(void)
{
    if (receive_queue != NULL) {
        rmt_rx_done_event_data_t dropped_rx_data;
        while (xQueueReceive(receive_queue, &dropped_rx_data, 0) == pdTRUE) {
        }
    }

    if (rmt_parse_queue != NULL) {
        rmt_parse_t dropped_parse_data;
        while (xQueueReceive(rmt_parse_queue, &dropped_parse_data, 0) == pdTRUE) {
        }
    }
}

static bool rmt_state_is_enabled(rmt_state_t state)
{
    return state == RMT_STATE_CMD_ONLY || state == RMT_STATE_CMD_AND_TIME_RX || state == RMT_STATE_CMD_AND_TIME_TX;
}

static bool rmt_state_allows_time_frames(rmt_state_t state)
{
    return state == RMT_STATE_CMD_AND_TIME_RX;
}

static void rmt_clear_ntp_state_locked(void)
{
    ntp_master = 0;
    ntp_slave = 0;
    slave_get_ntp = 0;
    slave_t1 = 0;
}

static void rmt_update_legacy_flags_locked(void)
{
    is_master = (s_rmt_state == RMT_STATE_CMD_AND_TIME_TX);
    is_slave = (s_rmt_state == RMT_STATE_CMD_AND_TIME_RX);
}

static void rmt_set_time_rx_window_locked(bool enabled)
{
    s_time_rx_window_open = enabled;

    if (!s_gpio_isr_installed) {
        return;
    }

    if (enabled && s_rmt_state == RMT_STATE_CMD_AND_TIME_RX) {
        gpio_intr_enable(EXAMPLE_IR_RX_GPIO_NUM);
    } else {
        gpio_intr_disable(EXAMPLE_IR_RX_GPIO_NUM);
    }
}

static void rmt_arm_loopback_measurement(void)
{
    if (!s_gpio_isr_installed) {
        return;
    }

    gpio_intr_enable(EXAMPLE_IR_RX_GPIO_NUM);
}

static void rmt_arm_receive_locked(void)
{
    if (!s_rmt_module_ready || !rmt_state_is_enabled(s_rmt_state) || rx_channel == NULL || s_rmt_rx_armed) {
        return;
    }

    ESP_ERROR_CHECK(rmt_receive(rx_channel, raw_symbols, sizeof(raw_symbols), &receive_config));
    s_rmt_rx_armed = true;
}

static void rmt_stop_activity_locked(void)
{
    if (create_timer_timer != NULL) {
        esp_timer_stop(create_timer_timer);
        esp_timer_delete(create_timer_timer);
        create_timer_timer = NULL;
    }

    if (five_sec_timer != NULL) {
        esp_timer_stop(five_sec_timer);
        esp_timer_delete(five_sec_timer);
        five_sec_timer = NULL;
    }

    timer_pause(TIMER_GROUP_1, TIMER_0);
    timer_pause(TIMER_GROUP_1, TIMER_1);

    if (s_gpio_isr_installed) {
        gpio_intr_disable(EXAMPLE_IR_RX_GPIO_NUM);
    }

    if (rx_channel != NULL) {
        rmt_disable(rx_channel);
    }
    if (tx_channel != NULL) {
        rmt_disable(tx_channel);
    }

    s_rmt_rx_armed = false;
    system_state_post(&(system_event_t){ .id = SYS_EVT_PPS_LOST }, 0);
    rmt_set_time_rx_window_locked(false);
    rmt_clear_ntp_state_locked();
    rmt_reset_parse_queues();
}

static void rmt_apply_state_locked(rmt_state_t state)
{
    s_rmt_state = state;
    rmt_update_legacy_flags_locked();

    if (!s_rmt_module_ready || state == RMT_STATE_DISABLED) {
        return;
    }

    if (tx_channel != NULL) {
        ESP_ERROR_CHECK(rmt_enable(tx_channel));
    }
    if (rx_channel != NULL) {
        ESP_ERROR_CHECK(rmt_enable(rx_channel));
    }

    switch (state) {
    case RMT_STATE_CMD_ONLY:
        rmt_set_time_rx_window_locked(false);
        rmt_arm_receive_locked();
        break;
    case RMT_STATE_CMD_AND_TIME_RX:
        rmt_set_time_rx_window_locked(true);
        rmt_arm_receive_locked();
        break;
    case RMT_STATE_CMD_AND_TIME_TX:
        rmt_set_time_rx_window_locked(false);
        rmt_arm_receive_locked();
        create_five_sec_timer();
        break;
    case RMT_STATE_DISABLED:
    default:
        break;
    }
}

rmt_state_t rmt_get_state(void)
{
    return s_rmt_state;
}

void rmt_set_state(rmt_state_t state)
{
    if (s_rmt_state_mutex == NULL) {
        s_rmt_state_mutex = xSemaphoreCreateMutex();
        assert(s_rmt_state_mutex != NULL);
    }

    xSemaphoreTake(s_rmt_state_mutex, portMAX_DELAY);
    if (state != s_rmt_state) {
        ESP_LOGI(TAG, "DBG state change: %s -> %s", rmt_state_name(s_rmt_state), rmt_state_name(state));
        rmt_stop_activity_locked();
        rmt_apply_state_locked(state);
    } else {
        ESP_LOGI(TAG, "DBG state unchanged: %s", rmt_state_name(state));
    }
    xSemaphoreGive(s_rmt_state_mutex);
}

void rmt_set_relay_enabled(bool enabled)
{
    is_relay_device = enabled;
}

bool rmt_get_relay_enabled(void)
{
    return is_relay_device;
}

//将信号送入队列
static bool example_rmt_rx_done_callback(rmt_channel_handle_t channel, const rmt_rx_done_event_data_t *edata, void *user_data)
{
    BaseType_t high_task_wakeup = pdFALSE;
    QueueHandle_t receive_queue = (QueueHandle_t)user_data;
    // send the received RMT symbols to the parser task
    xQueueSendFromISR(receive_queue, edata, &high_task_wakeup);
    return high_task_wakeup == pdTRUE;
}

/* Stricter boot filter: normal NEC frames only, active-low marks, complete
 * stop mark, and all 32 data bits. Address is intentionally unrestricted until
 * the physical remote's address has been measured. */
static bool wake_nec_command_matches(const rmt_rx_done_event_data_t *frame,
                                     uint16_t expected)
{
    if (frame->num_symbols != 34) return false;
    rmt_symbol_word_t *symbols = frame->received_symbols;
    if (!nec_check_in_range(symbols[0].duration0, NEC_LEADING_CODE_DURATION_0) ||
        !nec_check_in_range(symbols[0].duration1, NEC_LEADING_CODE_DURATION_1)) {
        return false;
    }
    for (size_t i = 0; i < 33; ++i) {
        if (symbols[i].level0 != 0 || symbols[i].level1 != 1) return false;
    }
    if (symbols[33].level0 != 0 ||
        !nec_check_in_range(symbols[33].duration0, NEC_PAYLOAD_ZERO_DURATION_0)) {
        return false;
    }
    uint16_t address = 0;
    uint16_t command = 0;
    for (size_t bit = 0; bit < 32; ++bit) {
        bool one = nec_parse_logic1(&symbols[bit + 1]);
        if (!one && !nec_parse_logic0(&symbols[bit + 1])) return false;
        if (one) {
            if (bit < 16) address |= (uint16_t)(1U << bit);
            else command |= (uint16_t)(1U << (bit - 16));
        }
    }
    if (command != expected) return false;
    ESP_LOGI(TAG, "Wake confirmation: address=%04X command=%04X", address, command);
    return true;
}

esp_err_t rmt_wait_nec_wake_command(uint16_t command, uint32_t timeout_ms,
                                   uint64_t rtc_deadline_us)
{
    rmt_channel_handle_t channel = NULL;
    QueueHandle_t queue = NULL;
    rmt_symbol_word_t symbols[64];
    bool enabled = false;
    bool led_ready = false;
    esp_err_t result = ESP_ERR_TIMEOUT;
    esp_err_t err;
    if (s_rmt_module_ready || rx_channel != NULL) return ESP_ERR_INVALID_STATE;

    const gpio_config_t led = {
        .pin_bit_mask = 1ULL << LED1,
        .mode = GPIO_MODE_OUTPUT,
    };
    const gpio_config_t input = {
        .pin_bit_mask = 1ULL << EXAMPLE_IR_RX_GPIO_NUM,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    const rmt_rx_channel_config_t config = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = EXAMPLE_IR_RESOLUTION_HZ,
        .mem_block_symbols = 64,
        .gpio_num = EXAMPLE_IR_RX_GPIO_NUM,
    };
    const rmt_rx_event_callbacks_t callbacks = {
        .on_recv_done = example_rmt_rx_done_callback,
    };
    err = gpio_config(&led);
    if (err != ESP_OK) { result = err; goto cleanup; }
    led_ready = true;
    gpio_set_level(LED1, 0);
    err = rtc_gpio_deinit(EXAMPLE_IR_RX_GPIO_NUM);
    if (err != ESP_OK) { result = err; goto cleanup; }
    err = gpio_config(&input);
    if (err != ESP_OK) { result = err; goto cleanup; }
    queue = xQueueCreate(1, sizeof(rmt_rx_done_event_data_t));
    if (queue == NULL) { result = ESP_ERR_NO_MEM; goto cleanup; }
    err = rmt_new_rx_channel(&config, &channel);
    if (err != ESP_OK) { result = err; goto cleanup; }
    err = rmt_rx_register_event_callbacks(channel, &callbacks, queue);
    if (err != ESP_OK) { result = err; goto cleanup; }
    err = rmt_enable(channel);
    if (err != ESP_OK) { result = err; goto cleanup; }
    enabled = true;
    err = rmt_receive(channel, symbols, sizeof(symbols), &receive_config);
    if (err != ESP_OK) { result = err; goto cleanup; }

    /* Both the indicator and the fixed confirmation window start after RX is armed. */
    int64_t expires_us = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    gpio_set_level(LED1, 1);
    ESP_LOGI(TAG, "IR RX ready: release key, then press 9 within %lu ms",
             (unsigned long)timeout_ms);
    while (esp_timer_get_time() < expires_us &&
           (rtc_deadline_us == 0 || esp_rtc_get_time_us() < rtc_deadline_us)) {
        rmt_rx_done_event_data_t frame;
        if (xQueueReceive(queue, &frame, pdMS_TO_TICKS(20)) != pdTRUE) continue;
        if (esp_timer_get_time() >= expires_us ||
            (rtc_deadline_us != 0 && esp_rtc_get_time_us() >= rtc_deadline_us)) break;
        if (wake_nec_command_matches(&frame, command)) {
            result = ESP_OK;
            break;
        }
        /* Ignore repeats, other commands and time frames without extending the window. */
        err = rmt_receive(channel, symbols, sizeof(symbols), &receive_config);
        if (err != ESP_OK) { result = err; break; }
    }

cleanup:
    if (led_ready) gpio_set_level(LED1, 0);
    /* Free the interrupt/channel before its queue and stack buffer. If driver
     * teardown fails, remain in this boot gate rather than return with live ISR
     * references or restart (a software reset would bypass deep-sleep gating). */
    if (enabled) {
        while ((err = rmt_disable(channel)) != ESP_OK) {
            ESP_LOGE(TAG, "Wake RX disable failed: %s", esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }
    if (channel != NULL) {
        while ((err = rmt_del_channel(channel)) != ESP_OK) {
            ESP_LOGE(TAG, "Wake RX delete failed: %s", esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }
    if (queue != NULL) vQueueDelete(queue);
    return result;
}

//建立按键映射表
typedef struct {
    uint16_t command;
    const char *text;
} command_map_t;

command_map_t cmd_map[] = {
    {0xBA45, "A"},
    {0xB946, "B"},
    {0xB847, "C"},
    {0xBB44, "D"},
    {0xBC43, "E"},
    {0xF20D, "F"},
    {0xBF40, "up"},
    {0xF807, "left"},
    {0xF609, "right"},
    {0xE619, "down"},
    {0xEA15, "setting"},
    {0xE916, "0"},
    {0xF30C, "1"},
    {0xE718, "2"},
    {0xA15E, "3"},
    {0xF708, "4"},
    {0xE31C, "5"},
    {0xA55A, "6"},
    {0xBD42, "7"},
    {0xAD52, "8"},
    {0xB54A, "9"},
};



//用状态机实现台站码输入
void handle_num_of_sta(uint16_t command_code)
{
    int i;
    switch (rmt_handle_state)
    {
    case HANDLE_SET_STA_NUM_FIRST:  i = 0; break;
    case HANDLE_SET_STA_NUM_SECOND: i = 1; break;
    case HANDLE_SET_STA_NUM_THIRD:  i = 2; break;
    default:
        printf("Invalid state in handle_num_of_sta\n");
        return;
    }
    switch (command_code)
    {
    case CMD_NUM_0: sta_num_buf[i] = '0'; break;
    case CMD_NUM_1: sta_num_buf[i] = '1'; break;
    case CMD_NUM_2: sta_num_buf[i] = '2'; break;
    case CMD_NUM_3: sta_num_buf[i] = '3'; break;
    case CMD_NUM_4: sta_num_buf[i] = '4'; break;
    case CMD_NUM_5: sta_num_buf[i] = '5'; break;
    case CMD_NUM_6: sta_num_buf[i] = '6'; break;
    case CMD_NUM_7: sta_num_buf[i] = '7'; break;
    case CMD_NUM_8: sta_num_buf[i] = '8'; break;
    case CMD_NUM_9: sta_num_buf[i] = '9'; break;
    default:
        printf("Invalid input in sta num\n");
        rmt_handle_state = HANDLE_SINGER;
        return;
    }
}

//状态机组成函数其一
void handle_sta_num_first(uint16_t command_code)
{
    handle_num_of_sta(command_code);
    if (rmt_handle_state == HANDLE_SINGER) {
        return;
    } else {
        rmt_handle_state = HANDLE_SET_STA_NUM_SECOND;
    }
}

//状态机组成函数其二
void handle_sta_num_second(uint16_t command_code)
{
    handle_num_of_sta(command_code);
    if (rmt_handle_state == HANDLE_SINGER) {
        return;
    } else {
        rmt_handle_state = HANDLE_SET_STA_NUM_THIRD;
    }
}

//状态机组成函数其三
void handle_sta_num_third(uint16_t command_code)
{
    handle_num_of_sta(command_code);
    if (rmt_handle_state == HANDLE_SINGER) {
        return;
    } else {
        // now we have the full sta_num_buf
        printf("sta_num_buf: %s\n", sta_num_buf);
        rmt_handle_state = HANDLE_SINGER;
    }
}




void pps_master(bool if_trans){};

//状态机函数其最顶层
void handle_rmt_command(uint16_t command_code)
{
    switch (rmt_handle_state) {
    case HANDLE_SINGER:
        printf("block 7\n");
        //handle_singer_command(command_code);
        break;

    case HANDLE_SET_STA_NUM_FIRST:
        handle_sta_num_first(command_code);
        break;

    case HANDLE_SET_STA_NUM_SECOND:
        handle_sta_num_second(command_code);
        break;

    case HANDLE_SET_STA_NUM_THIRD:
        handle_sta_num_third(command_code);
        break;

    default:
        printf("unknown state\n");
        //ssd1306_display_text(&dev, 0, "unknow rmt command", 14, false);
        break;
    }
}

//处理rmt命令 type1
void handle_rmt_command_v2(rmt_parse_t rmt_parse)
{
    dss_ctr_t ctr = {0};
    //printf("block 8\n");
    switch (rmt_parse.command_code) {
    case CMD_A:
        ctr.cmd = CMD_RST;
        ctr.para = 0;
        control_queue_send_command(&ctr, pdMS_TO_TICKS(1000), 1);
        break;

    case CMD_B:
        ctr.cmd = CMD_RST;
        ctr.para = 1;
        control_queue_send_command(&ctr, pdMS_TO_TICKS(1000), 1);
        break;

    case CMD_NUM_1:
        ctr.cmd = CMD_WIFI;
        ctr.para = 0;
        control_queue_send_command(&ctr, pdMS_TO_TICKS(1000), 1);
        break;

    case CMD_NUM_2:
        ctr.cmd = CMD_WIFI;
        ctr.para = 11;
        control_queue_send_command(&ctr, pdMS_TO_TICKS(1000), 1);
        break;

    case CMD_NUM_3:     //重启tcp
        ctr.cmd = CMD_TCP;
        ctr.para = 1;
        control_queue_send_command(&ctr, pdMS_TO_TICKS(1000), 1);
        break;

    case CMD_NUM_4:     //关闭tcp
        ctr.cmd = CMD_TCP;
        ctr.para = 0;
        control_queue_send_command(&ctr, pdMS_TO_TICKS(1000), 1);
        break;

    case CMD_SET:
        rmt_handle_state = HANDLE_SET_STA_NUM_FIRST;
        break;

    case CMD_NUM_5:
        ctr.cmd = CMD_FILE;
        ctr.para = 0x1FFFFFFFFFFFFFFFULL;
        control_queue_send_command(&ctr, pdMS_TO_TICKS(1000), 1);
        break;

    case CMD_NUM_7:
        ctr.cmd = CMD_OTA;
        ctr.para = 10;
        control_queue_send_command(&ctr, pdMS_TO_TICKS(1000), 1);
        break;

    case CMD_NUM_9:     //key for test
        break;

    case CMD_NUM_8:     //remove all file
        ctr.cmd = CMD_FILE;
        ctr.para = 0;
        control_queue_send_command(&ctr, pdMS_TO_TICKS(1000), 1);
        break;

    case CMD_NUM_6:     //read battery vol
        ctr.cmd = CMD_BAT;
        control_queue_send_command(&ctr, pdMS_TO_TICKS(1000), 1);
        break;

    case 0x1111:
        //打赢中断中更新的时间ntp_esp_time,以及一秒定时器回调中保存的时间
        //pps_send_recv_offset = sync_time_local -send_time;
        printf("send time = %lld,recv time = %lld, the offset = %lld\n", send_time, sync_time_local, sync_time_local - send_time);
        break;

    default:
        printf("unknown command\n");
        break;
    }

    if (retrans == 1) {
        //需要修改
        retrans_nec_command(rmt_parse.command_code);
    }
}


//发送NEC命令
void send_nec_command(uint16_t address, uint16_t command)
{
    //rmt_disable(rx_channel);
    ir_nec_scan_code_t cmd_code = {
        .address = address,
        .command = command,
    };

    ESP_ERROR_CHECK(rmt_transmit(tx_channel, nec_encoder, &cmd_code, sizeof(cmd_code), &transmit_config));
    //rmt_enable(rx_channel);
}

//转发命令
void retrans_nec_command(uint16_t command)
{
    rmt_disable(rx_channel);
    ir_nec_scan_code_t cmd_code = {
        .address = 0x0440,
        .command = command,
    };
    ESP_ERROR_CHECK(rmt_transmit(tx_channel, nec_encoder, &cmd_code, sizeof(cmd_code), &transmit_config));
    vTaskDelay(pdMS_TO_TICKS(500));
    rmt_enable(rx_channel);
}

//创建rx channel & tx channel 并 enable
void rmt_receive_and_send_init()
{
    if (rx_channel != NULL || tx_channel != NULL) {
        ESP_LOGW(TAG, "rmt_receive_and_send_init called more than once, reuse existing channels");
        return;
    }

    gpio_reset_pin(EXAMPLE_IR_RX_GPIO_NUM);  // 例如 GPIO9
    gpio_set_direction(EXAMPLE_IR_RX_GPIO_NUM, GPIO_MODE_INPUT);
    gpio_pullup_en(EXAMPLE_IR_RX_GPIO_NUM);

    ESP_LOGI(TAG, "create RMT RX channel");
    rmt_rx_channel_config_t rx_channel_cfg = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = EXAMPLE_IR_RESOLUTION_HZ,
        .mem_block_symbols = 146, // amount of RMT symbols that the channel can store at a time
        .gpio_num = EXAMPLE_IR_RX_GPIO_NUM,
        .flags.with_dma = 0,
    };
    rx_channel = NULL;
    ESP_ERROR_CHECK(rmt_new_rx_channel(&rx_channel_cfg, &rx_channel));

    // 注册RX回调函数，回调只是将数据放进队列
    ESP_LOGI(TAG, "register RX done callback");
    receive_queue = xQueueCreate(1, sizeof(rmt_rx_done_event_data_t));
    assert(receive_queue);
    rmt_rx_event_callbacks_t cbs = {
        .on_recv_done = example_rmt_rx_done_callback,
    };
    ESP_ERROR_CHECK(rmt_rx_register_event_callbacks(rx_channel, &cbs, receive_queue));

    // 初始化TX
    ESP_LOGI(TAG, "create RMT TX channel");
    rmt_tx_channel_config_t tx_channel_cfg = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = EXAMPLE_IR_RESOLUTION_HZ,
        .mem_block_symbols = 146, // amount of RMT symbols that the channel can store at a time
        .trans_queue_depth = 4,  // number of transactions that allowed to pending in the background, this example won't queue multiple transactions, so queue depth > 1 is sufficient
        .gpio_num = EXAMPLE_IR_TX_GPIO_NUM,
    };

    ESP_ERROR_CHECK(rmt_new_tx_channel(&tx_channel_cfg, &tx_channel));

    ESP_LOGI(TAG, "modulate carrier to TX channel");
    rmt_carrier_config_t carrier_cfg = {
        .duty_cycle = 0.33,
        .frequency_hz = 38000, // 38KHz
    };
    ESP_ERROR_CHECK(rmt_apply_carrier(tx_channel, &carrier_cfg));

    // this example won't send NEC frames in a loop
    transmit_config.loop_count = 0; // no loop

    ESP_LOGI(TAG, "install IR NEC encoder");
    ir_nec_encoder_config_t nec_encoder_cfg = {
        .resolution = EXAMPLE_IR_RESOLUTION_HZ,
    };

    ESP_ERROR_CHECK(rmt_new_ir_nec_encoder(&nec_encoder_cfg, &nec_encoder));

    my_nec82_encoder_init();

    //激活RX通道
    ESP_LOGI(TAG, "enable RMT RX and TX channels");
    ESP_ERROR_CHECK(rmt_enable(tx_channel));
    ESP_ERROR_CHECK(rmt_enable(rx_channel));
}

void rmt_receive_task(void *pvParameters)
{
    rmt_rx_done_event_data_t rx_data;

    while (1) {
        if (!rmt_state_is_enabled(s_rmt_state) || receive_queue == NULL) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        if (!s_rmt_rx_armed) {
            if (s_rmt_state_mutex != NULL && xSemaphoreTake(s_rmt_state_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
                rmt_arm_receive_locked();
                xSemaphoreGive(s_rmt_state_mutex);
            }
        }

        // wait for RX done signal
        if (xQueueReceive(receive_queue, &rx_data, pdMS_TO_TICKS(1000)) == pdPASS) {
            s_rmt_rx_armed = false;

            /*
             * GPIO ISR records the first edge and disables itself.  RX-done
             * hands GPIO ownership back to the next frame.  Copy the value
             * first, because the next edge may overwrite sync_time_local.
             */
            int64_t local_rx_time = sync_time_local;
            if (s_rmt_state_mutex != NULL &&
                xSemaphoreTake(s_rmt_state_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
                if (s_rmt_state == RMT_STATE_CMD_AND_TIME_RX &&
                    s_time_rx_window_open) {
                    gpio_intr_enable(EXAMPLE_IR_RX_GPIO_NUM);
                }
                xSemaphoreGive(s_rmt_state_mutex);
            }

            // Parse the completed frame. Only time frames consume local_rx_time.
            parse_nec_frame_to_queue(rx_data.received_symbols,
                                     rx_data.num_symbols,
                                     local_rx_time);

            if (s_rmt_state_mutex != NULL && xSemaphoreTake(s_rmt_state_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
                rmt_arm_receive_locked();
                xSemaphoreGive(s_rmt_state_mutex);
            }
        }
    }
}

void rmt_handle_task(void *pvParameters)
{
    rmt_parse_t parsed_data;

    while (1) {
        // wait for parsed RMT data
        if (xQueueReceive(rmt_parse_queue, &parsed_data, portMAX_DELAY) == pdPASS) {
            rmt_state_t state = rmt_get_state();
            if (state == RMT_STATE_DISABLED) {
                continue;
            }

            switch (parsed_data.command_type) {
            case 1:
                handle_rmt_command_v2(parsed_data);
                break;
            case 2:
            case 3:
                if (rmt_state_allows_time_frames(state) && s_time_rx_window_open) {
                    slave_handle_rmt_v2(parsed_data);
                }
                break;
            default:
                printf("Unknown command type\r\n");
                break;
            }
            //从机模式下
            //slave_handle_rmt(parsed_data.address_code,parsed_data.command_code);
        }
    }
}


//------------------------------//
//-------------pfs--------------//
//------------------------------//
//记录红外到达时间
void IRAM_ATTR rx_gpio_isr_handler(void* arg)
{
    sync_time_local = esp_timer_get_time();
    s_dbg_loopback_hit_count++;

    if (s_rmt_state == RMT_STATE_CMD_AND_TIME_TX || (is_relay_device == 1 && s_time_rx_window_open == 0)) {
        pps_send_recv_offset = sync_time_local + time_offset - send_time;
        esp_rom_printf("[RMT-DBG] loopback hit count=%lu t=%lld delta=%lld\n",
                       (unsigned long)s_dbg_loopback_hit_count,
                       (long long)sync_time_local,
                       (long long)pps_send_recv_offset);
    }
    //intr_num++;
    gpio_intr_disable(EXAMPLE_IR_RX_GPIO_NUM);
}

//接力机修改一下
static void relay_timer_cb(void* arg)
{
    rmt_arm_loopback_measurement();
    send_time = esp_timer_get_time() + time_offset;
    // uint8_t d1 = get_second_ones_from_us(send_time + time_offset);
    // uint16_t d3 = (uint16_t)(pps_send_recv_offset);
    send_nec80_16_64((uint16_t)(pps_send_recv_offset), send_time);
}

//从机接收并处理主机的psf信号
void slave_handle_rmt_v2(rmt_parse_t rmt_parse)
{
    switch (rmt_parse.command_type) {
    case 1:
        //unpack_digit3_and_digit1_u16(rmt_parse.command_code);
        //gpio_intr_enable(5);
        //解析command
        /*
        switch(rmt_parse.command_code){
           case 0x0000:
            if(rmt_parse.address_code != pps_master_address){
                printf("the sign is not from master!\n");
                esp_send_to_edge(KEY_ERR,CMD_PPS,2,END_EST);
                is_slave = 0;

            }else{
                printf("sign trriger!\n");
            }
            //printf("slave enable!\n");
            break;

           

            default:
            printf("error trriger sign other!\n");
            esp_send_to_edge(KEY_ERR,CMD_PPS,2,END_EST);
            break;


        }
            */
        break;

    case 2:
        if (system_state_apply_time(TIME_SOURCE_RMT,
                rmt_parse.pps_master_time + (int64_t)rmt_parse.address_code - rmt_parse.local_rx_time,
                rmt_parse.pps_master_time)) {
            last_pps_time = rmt_parse.pps_master_time;
            last_pps_flag = 3;
            system_state_post(&(system_event_t){ .id = SYS_EVT_PPS_VALID }, 0);
            LED_trigger_effect(LED2_fast_triple_blink);
            printf("pps trriger: master send time=%lld,master send delay time =%lld, new time_offset=%lld\n",
                   rmt_parse.pps_master_time, (long long)(int64_t)rmt_parse.address_code, (long long)time_offset);
        }

        (void)cpu_drift_submit(CPU_DRIFT_SOURCE_RMT,
                               rmt_parse.pps_master_time + (int64_t)rmt_parse.address_code,
                               rmt_parse.local_rx_time);
        if (is_relay_device == 1) {
            //创建一个1s后触发的定时器，其中操作和主机一样
            //也就是说，在接收到主机信号后1s触发一次主机操作
            //esp_timer_start_once(relay_sec_timer, 1000000);
        }

        //打印关键信息
        break;

    case 3:
        if (system_state_apply_time(TIME_SOURCE_RMT,
                rmt_parse.pps_master_time + rmt_parse.pps_master_time_SR - rmt_parse.local_rx_time,
                rmt_parse.pps_master_time)) {
            last_pps_time = rmt_parse.pps_master_time;
            last_pps_flag = 3;
            system_state_post(&(system_event_t){ .id = SYS_EVT_PPS_VALID }, 0);
            LED_trigger_effect(LED2_fast_triple_blink);
            printf("pps trriger: master send time=%lld,master send delay time =%lld, new time_offset=%lld\n",
                   rmt_parse.pps_master_time, (long long)(int64_t)rmt_parse.address_code, (long long)time_offset);
        }

        (void)cpu_drift_submit(CPU_DRIFT_SOURCE_RMT,
                               rmt_parse.pps_master_time + rmt_parse.pps_master_time_SR,
                               rmt_parse.local_rx_time);
        if (is_relay_device == 1) {
            //vTaskDelay(pdMS_TO_TICKS(1000));
            rmt_arm_loopback_measurement();
            send_time = esp_timer_get_time() + time_offset;
            // uint8_t d1 = get_second_ones_from_us(send_time + time_offset);
            // uint16_t d3 = (uint16_t)(pps_send_recv_offset);
            printf("send packet: send time =%lld,psrf = %lld\n", (long long)send_time, (long long)pps_send_recv_offset);

            send_nec144_16_64_64(0x0000, pps_send_recv_offset, send_time);
            //创建一个1s后触发的定时器，其中操作和主机一样
            //也就是说，在接收到主机信号后1s触发一次主机操作
            //esp_timer_start_once(relay_sec_timer, 1000000);
        }

        //打印关键信息
        break;

    default:
        printf("undefined command!\n");
        break;
    }
}

//从机状态重置
static bool IRAM_ATTR pps_timer_isr_callback(void *args)
{
    //xEventGroupSetBitsFromISR(rmt_event_group_t, SC_BIT, &xHigherPriorityTaskWoken);//位操作
    BaseType_t woken = pdFALSE;
    system_state_post_from_isr(&(system_event_t){ .id = SYS_EVT_PPS_LOST }, &woken);
    if (woken) portYIELD_FROM_ISR();
    // 采样任务通知占位
    //convert_num++;
    //single_convert();
    timer_pause(TIMER_GROUP_1, TIMER_0);
    return pdFALSE;
}
//将从机标志位设置为0
static bool IRAM_ATTR slave_timer_isr_callback(void *args)
{
    //xEventGroupSetBitsFromISR(rmt_event_group_t, SC_BIT, &xHigherPriorityTaskWoken);//位操作
    s_time_rx_window_open = (s_rmt_state == RMT_STATE_CMD_AND_TIME_RX);
    if (s_time_rx_window_open) {
        gpio_intr_enable(EXAMPLE_IR_RX_GPIO_NUM);
    }
    BaseType_t woken = pdFALSE;
    system_state_post_from_isr(&(system_event_t){ .id = SYS_EVT_PPS_LOST }, &woken);
    if (woken) portYIELD_FROM_ISR();
    // 采样任务通知占位
    //convert_num++;
    //single_convert();
    timer_pause(TIMER_GROUP_1, TIMER_1);
    return pdFALSE;
}

void pps_hard_timer_init()
{
    ESP_LOGI(TAG, "Init pps valid hardware timer every %dus", TIMER_INTERVAL_US);

    // 1. 配置定时器
    timer_config_t config = {
        .divider = TIMER_DIVIDER,            // 1 tick = 1us
        .counter_dir = TIMER_COUNT_UP,       // 向上计数
        .counter_en = TIMER_PAUSE,           // 先暂停
        .alarm_en = TIMER_ALARM_EN,          // 启用报警
        .auto_reload = true,                 // 自动重装载
    };
    timer_init(TIMER_GROUP_1, TIMER_0, &config);
    timer_init(TIMER_GROUP_1, TIMER_1, &config);

    // 2. 设置初始值 & 报警周期
    timer_set_counter_value(TIMER_GROUP_1, TIMER_0, 0);
    timer_set_alarm_value(TIMER_GROUP_1, TIMER_0, 30 * 1000 * 1000);//5min重置pps_valid

    timer_set_counter_value(TIMER_GROUP_1, TIMER_1, 0);
    timer_set_alarm_value(TIMER_GROUP_1, TIMER_1, 4  * 1000 * 1000);//4s重置从机标志以接收下一次pps信号

    // 3. 注册中断回调
    timer_isr_callback_add(TIMER_GROUP_1, TIMER_0, pps_timer_isr_callback, NULL, 0);

    timer_isr_callback_add(TIMER_GROUP_1, TIMER_1, slave_timer_isr_callback, NULL, 0);
}

void rmt_module_init_v2()
{
    printf(">>> rmt_module_init_v2 ENTER <<<\n");
    rmt_receive_and_send_init();
    gpio_config(&rx_conf);
    ESP_ERROR_CHECK(gpio_set_intr_type(EXAMPLE_IR_RX_GPIO_NUM, GPIO_INTR_NEGEDGE));//GPIO_INTR_POSEDGE//这里应该用下降沿
    ESP_ERROR_CHECK(gpio_isr_handler_add(EXAMPLE_IR_RX_GPIO_NUM, rx_gpio_isr_handler, NULL));
    s_gpio_isr_installed = true;
    pps_hard_timer_init();
    rmt_parse_queue = xQueueCreate(16, sizeof(rmt_parse_t));
    assert(rmt_parse_queue);
    s_rmt_state_mutex = xSemaphoreCreateMutex();
    assert(s_rmt_state_mutex != NULL);

    const esp_timer_create_args_t relay_sec_args = {
        .callback = &relay_timer_cb,
        .name = "sec_timer"
    };
    ESP_ERROR_CHECK(esp_timer_create(&relay_sec_args, &relay_sec_timer));
    //gpio_intr_enable(5);

    xTaskCreatePinnedToCore(rmt_receive_task, "rmt_receive_task", 4096, NULL, 1, NULL, 0);
    xTaskCreatePinnedToCore(rmt_handle_task, "rmt_receive_task", 4096, NULL, 1, NULL, 0);
    s_rmt_module_ready = true;
    rmt_set_state(RMT_STATE_CMD_ONLY);
}

// 暂停 RMT，释放 GPIO 资源给休眠唤醒使用
void rmt_suspend(void)
{
    s_rmt_resume_state = s_rmt_state;
    rmt_set_state(RMT_STATE_DISABLED);
}

// 恢复 RMT
void rmt_resume(void)
{
    rmt_set_state(s_rmt_resume_state);
}

int64_t pfs_division = 5000000LL;

void create_timer_timer_cb(void* arg)
{
    ESP_ERROR_CHECK(esp_timer_create(&five_sec_pps_timer_args, &five_sec_timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(five_sec_timer,pfs_division));
    //执行完上述操作后关闭create_timer_timer
    if (create_timer_timer != NULL) {
        esp_timer_stop(create_timer_timer);
        esp_timer_delete(create_timer_timer);
        printf("Stopped and deleted create_timer_timer\n");
        create_timer_timer = NULL;
    }
}

void pfs_timer_cb(void* arg)
{
    if (s_rmt_state == RMT_STATE_CMD_AND_TIME_TX) {
        ESP_LOGI(TAG, "DBG pfs_timer_cb fired: state=%s loopback_hits=%lu",
                 rmt_state_name(s_rmt_state),
                 (unsigned long)s_dbg_loopback_hit_count);
        // 主机态发送时间包前重新打开 RX GPIO 中断，保留自发自收延时测量。
        rmt_arm_loopback_measurement();
        send_time = esp_timer_get_time() + time_offset;
        // uint8_t d1 = get_second_ones_from_us(send_time + time_offset);
        // uint16_t d3 = (uint16_t)(pps_send_recv_offset);
        printf("send packet: send time =%lld,psrf = %lld\n", (long long)send_time, (long long)pps_send_recv_offset);
        send_nec144_16_64_64(0x0000, pps_send_recv_offset, send_time);

    }

}

void relay_pfs_timer_cb(void* arg)
{
    if (s_rmt_state == RMT_STATE_CMD_AND_TIME_TX) {
        rmt_arm_loopback_measurement();
        send_time = esp_timer_get_time() + time_offset;
        // uint8_t d1 = get_second_ones_from_us(send_time + time_offset);
        // uint16_t d3 = (uint16_t)(pps_send_recv_offset);
        printf("send packet: send time =%lld,psrf = %lld\n", (long long)send_time, (long long)pps_send_recv_offset);
        send_nec144_16_64_64(0x0001, pps_send_recv_offset, send_time);

    }

}

void create_five_sec_timer()
{
    if (create_timer_timer != NULL) {
        ESP_LOGI(TAG, "DBG create_five_sec_timer skipped: creator already active");
        // 如果有可能被 stop，可以在这里确保已启动：
        // esp_timer_start_periodic(five_sec_timer, 5000000);
        return;
    }
    int64_t create_time;
    int64_t delay ;
    
    //这里可不可以让定时器在当前时间的5整秒启动
    if (s_rmt_state == RMT_STATE_CMD_AND_TIME_TX) {
        create_time = (esp_timer_get_time() + time_offset) / 1000000LL * 1000000LL;//获得整秒
        delay = 5000000LL - create_time % 5000000LL;
        ESP_LOGI(TAG, "DBG schedule tx timer: state=%s create_time=%lld delay=%lld",
                 rmt_state_name(s_rmt_state),
                 (long long)create_time,
                 (long long)delay);
        //打印delay，create_time
        printf("create master five sec timer, create_time=%lld us\n", (long long)create_time);
        printf("create master five sec timer, delay=%lld us\n", (long long)delay);
        
        ESP_ERROR_CHECK(esp_timer_create(&create_timer_timer_args, &create_timer_timer));
        ESP_ERROR_CHECK(esp_timer_start_once(create_timer_timer, delay));
    } else if (is_relay_device == 1) {
        create_time = (esp_timer_get_time() + time_offset) / 1000000LL * 1000000LL;//获得整秒
        delay = 6000000LL - create_time % 5000000LL;
        printf("create master five sec timer, create_time=%lld us\n", (long long)create_time);
        printf("create master five sec timer, delay=%lld us\n", (long long)delay);
        ESP_ERROR_CHECK(esp_timer_create(&create_timer_timer_args, &create_timer_timer));
        ESP_ERROR_CHECK(esp_timer_start_once(create_timer_timer, delay));
        

    }

}

void create_relay_five_sec_timer(){
    if (create_timer_timer != NULL) {
        // 如果有可能被 stop，可以在这里确保已启动：
        // esp_timer_start_periodic(five_sec_timer, 5000000);
        return;
    }
    

    //这里可不可以让定时器在当前时间的5整秒启动
    int64_t create_time = (esp_timer_get_time() + time_offset) / 1000000LL * 1000000LL;//获得整秒
    int64_t delay = 5000000LL - create_time % 5000000LL;

    ESP_ERROR_CHECK(esp_timer_start_once(create_timer_timer, delay + 1000000LL));

}

void start_pps_master()
{
    rmt_set_state(RMT_STATE_CMD_AND_TIME_TX);
}

void stop_pps_master()
{
    rmt_set_state(RMT_STATE_CMD_ONLY);
}

int64_t return_gps_device_status(){
    //根据当前设备状态返回值
    int64_t status = 0;
    rmt_state_t state = rmt_get_state();

    // 用 bit 表示各种状态
    if (state == RMT_STATE_CMD_AND_TIME_TX) status |= (1LL << 0);  // bit0: 周期发时间包
    if (state == RMT_STATE_CMD_AND_TIME_RX) status |= (1LL << 1);  // bit1: 处理时间包
    if (state != RMT_STATE_DISABLED)        status |= (1LL << 5);  // bit5: 红外命令通道可用
    if (is_relay_device)  status |= (1LL << 2);  // bit2: relay
    system_state_snapshot_t snapshot;
    system_state_get_snapshot(&snapshot);
    if (snapshot.time == TIME_NTP_VALID) status |= (1LL << 3);  // bit3: NTP 已开启
    if (snapshot.time == TIME_PPS_VALID) status |= (1LL << 4);  // bit4: PPS 有效

    // 预留更多 bit：
    // if (xxx) status |= (1LL << 5);

    return status;
}

//------------------------------------//
//------------CPU漂移计算-------------//
//-----------------------------------//

#if 0 /* Replaced by cpu_drift.c; retained temporarily as implementation history. */
void calculate_master_slave_cpu_offset_task(void *arg)
{
    cal_queue = xQueueCreate(10, sizeof(rmt_parse_t));
    rmt_parse_t parsed_data;
    int64_t NTR_2 = 0;
    int64_t NTR_1 = 0;
    int64_t MT_2 = 0;
    int64_t MT_1 = 0;

    double drift_now[5] = {0.0};
    uint64_t offset_count = 0;

    printf("Calculate master-slave cpu offset task started!\n");
    //在while1 中接收一个队列
    //将这个循环改为重复11次并按是否是第零次分类
    //这里是计算首次平均偏移量

    //calulate_average_offset = 0;//计算完成，关闭标志位
    //在这里实现继续计算漂移值
    while (1) {
        //接收新的数据包
        if (xQueueReceive(cal_queue, &parsed_data, portMAX_DELAY) == pdPASS) {
            //处理数据包

            if (offset_count == 0) {
                NTR_1 = parsed_data.local_rx_time;
                MT_1 = (int64_t)parsed_data.pps_master_time;
                printf("calculation round %llu: local_1=%lld master_1=%lld offset_1=%lld\n",
                       (unsigned long long)offset_count,
                       (long long)NTR_1,
                       (long long)MT_1,
                       (long long)(MT_1 - NTR_1));
            }

            if (offset_count != 0 && offset_count % 10 == 0 && offset_count / 10 <= 4) {
                NTR_2 = parsed_data.local_rx_time;
                MT_2 = (int64_t)parsed_data.pps_master_time;

                if (NTR_2 == NTR_1) {
                    printf("calculation round %llu: local delta is zero, discard\n",
                           (unsigned long long)offset_count);
                    MT_1 = MT_2;
                    offset_count--;
                    continue;
                }

                int64_t local_delta = NTR_2 - NTR_1;
                int64_t master_delta = MT_2 - MT_1;
                int64_t offset_1 = MT_1 - NTR_1;
                int64_t offset_2 = MT_2 - NTR_2;
                int64_t offset_delta = offset_2 - offset_1;
                double drift_ratio = (double)offset_delta / (double)local_delta;
                double drift_ppm = drift_ratio * 1000000.0;

                drift_now[((offset_count / 10) - 1) % 5] = drift_ppm;
                printf("calculation round %llu: local_1=%lld master_1=%lld offset_1=%lld local_2=%lld master_2=%lld offset_2=%lld local_delta=%lld master_delta=%lld offset_delta=%lld drift_ratio=%.12e drift_ppm=%.9f\n",
                       (unsigned long long)offset_count,
                       (long long)NTR_1,
                       (long long)MT_1,
                       (long long)offset_1,
                       (long long)NTR_2,
                       (long long)MT_2,
                       (long long)offset_2,
                       (long long)local_delta,
                       (long long)master_delta,
                       (long long)offset_delta,
                       drift_ratio,
                       drift_ppm);

                NTR_1 = NTR_2;
                MT_1 = MT_2;
            }

            if (offset_count % 10 == 0 && offset_count / 10 > 4) {//开始计算最新的五次漂移值

                NTR_2 = parsed_data.local_rx_time;
                MT_2 = (int64_t)parsed_data.pps_master_time;

                if (NTR_2 == NTR_1) {
                    printf("calculation round %llu: local delta is zero, discard\n",
                           (unsigned long long)offset_count);
                    MT_1 = MT_2;
                    offset_count--;
                    continue;
                }

                int64_t local_delta = NTR_2 - NTR_1;
                int64_t master_delta = MT_2 - MT_1;
                int64_t offset_1 = MT_1 - NTR_1;
                int64_t offset_2 = MT_2 - NTR_2;
                int64_t offset_delta = offset_2 - offset_1;
                double drift_ratio = (double)offset_delta / (double)local_delta;
                double drift_ppm = drift_ratio * 1000000.0;

                drift_now[((offset_count / 10) - 1) % 5] = drift_ppm;

                double sum = drift_now[0];
                double min_drift = drift_now[0];
                double max_drift = drift_now[0];
                for (int i = 1; i < 5; i++) {
                    sum += drift_now[i];
                    if (drift_now[i] < min_drift) {
                        min_drift = drift_now[i];
                    }
                    if (drift_now[i] > max_drift) {
                        max_drift = drift_now[i];
                    }
                }

                double avg_drift = (sum - min_drift - max_drift) / 3.0;
                master_slave_cpu_average_offset = avg_drift;
                printf("calculation round %llu: local_1=%lld master_1=%lld offset_1=%lld local_2=%lld master_2=%lld offset_2=%lld local_delta=%lld master_delta=%lld offset_delta=%lld drift_ratio=%.12e drift_ppm=%.9f avg_drift_ppm=%.9f min_ppm=%.9f max_ppm=%.9f\n",
                       (unsigned long long)offset_count,
                       (long long)NTR_1,
                       (long long)MT_1,
                       (long long)offset_1,
                       (long long)NTR_2,
                       (long long)MT_2,
                       (long long)offset_2,
                       (long long)local_delta,
                       (long long)master_delta,
                       (long long)offset_delta,
                       drift_ratio,
                       drift_ppm,
                       avg_drift,
                       min_drift,
                       max_drift);

                NTR_1 = NTR_2;
                MT_1 = MT_2;
            }
            offset_count++;
        }
        //vTaskDelete(NULL);
    }
}

#endif

/*
void apply_new_cpu_offset_to_relay(){
    pfs_division += master_slave_cpu_average_offset;
    printf("apply_new_cpu_offset_to_relay: new pfs_division=%lld\n", (long long)pfs_division);
    
}

void restart_pfs_timer_with_new_division(){
    if (five_sec_timer != NULL) {
        esp_timer_stop(five_sec_timer);
        esp_timer_delete(five_sec_timer);
        five_sec_timer = NULL;
        create_five_sec_timer();
        
    }
    
}
*/

//------------------------------------//
//-------------红外NTP----------------//
//-----------------------------------//
void ntp_slave_send()
{
    //红外发送本机发送时间
    rmt_arm_loopback_measurement();
    send_time = esp_timer_get_time() + time_offset;
    // uint8_t d1 = get_second_ones_from_us(send_time + time_offset);
    // uint16_t d3 = (uint16_t)(pps_send_recv_offset);
    send_nec144_16_64_64(0x0001, 0x0000, send_time);
    slave_t1 = send_time;
    printf("send  ntp t1 packet: send t1 =%lld,psrf = %lld\n", (long long)send_time, (long long)pps_send_recv_offset);
}

void be_ntp_master()
{
    printf("IR NTP mode is not wired into the state machine now\n");
}

void be_ntp_slave()
{
    printf("IR NTP mode is not wired into the state machine now\n");
}

void stop_ntp_mode()
{
    printf("IR NTP mode is not wired into the state machine now\n");
}

void handle_ntp_packet(rmt_parse_t rmt_parse)
{
    switch (rmt_parse.address_code) {
    case 0x0001:
        if (ntp_master == 0 && ntp_slave == 1) {
            //slave receive t1
            //我是从机收到了自己发送的t1包，处理
            //发送t1包
            //ntp_slave_send();
            printf("reable gpio5\n");
            rmt_arm_loopback_measurement();
            return;
        }

        if (ntp_master == 1 && ntp_slave == 0) {
            //master send t1
            //我是主机收到了从机发送的t1包，处理
            send_time = esp_timer_get_time() + time_offset;
            send_nec144_16_64_64(0x0002, sync_time_local + time_offset, send_time);
            printf("send ntp t2 packet: send t2 =%lld,t3 = %lld\n", (long long)sync_time_local, (long long)send_time);

            return;
        }
        break;

    case 0x0002:
        //主机的t2包
        if (ntp_master == 1 && ntp_slave == 0) {
            //master receive t2
            //我是主机收到了自己发送的t2包，处理
            printf("reable gpio5\n");
            rmt_arm_loopback_measurement();
            return;
        }
        if (ntp_master == 0 && ntp_slave == 1) {
            //slave receive t2
            //我是从机收到了主机发送的t2包，处理
            int64_t t1 = slave_t1;
            int64_t t2 = rmt_parse.pps_master_time_SR;
            int64_t t3 = rmt_parse.pps_master_time;
            int64_t t4 = sync_time_local + time_offset;
            //计算delay
            int64_t delay = ((t4 - t1) - (t3 - t2));
            //计算offset
            int64_t offset = ((t2 - t1) - (t4 - t3)) / 2LL;
            if (!system_state_apply_time(TIME_SOURCE_RMT, time_offset + offset, t4 + offset)) {
                ntp_master = 0;
                ntp_slave = 0;
                return;
            }
            //打印delay
            printf("ntp_slave: calculated delay=%lld\n", (long long)delay);
            printf("ntp_slave: received t2 packet, t1=%lld,t2=%lld,t3=%lld,t4=%lld, calculated offset=%lld, new time_offset=%lld\n",
                   (long long)t1, (long long)t2, (long long)t3, (long long)t4, (long long)offset, (long long)time_offset);

            ntp_master = 0;
            ntp_slave = 0;
            return;
        }
        break;

    default:
        break;
    }
}
