/*! ----------------------------------------------------------------------------
 * @file    dw1000.c
 * @brief   DW1000 中间件实现
 *          封装DW1000驱动层，为业务层提供简洁的API接口
 *
 * @attention
 *
 * 基于 Decawave examples ex_05a (initiator) 和 ex_05b (responder) 实现
 * 适配 ESP32-S3 平台
 *
 * @author  Middleware Layer
 */

#include "dw1000.h"
#include "deca_device_api.h"
#include "deca_regs.h"
#include "deca_spi.h"
#include "port.h"

#include <string.h>
#include <stdio.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

/****************************************************************************//**
 *                              常量定义
 *******************************************************************************/
static const char *TAG = "DW1000_MW";

/// UWB微秒(uus)转设备时间单位(dtu)的转换因子
/// 1 uus = 512 / 499.2 us, 1 us = 499.2 * 128 dtu
#define UUS_TO_DWT_TIME 65536

/// 光速 (米/秒)
#define SPEED_OF_LIGHT 299702547.0

/// 默认天线延迟 (64MHz PRF)
#define DEFAULT_TX_ANT_DLY 16436
#define DEFAULT_RX_ANT_DLY 16436

/****************************************************************************//**
 *                              帧格式定义
 *******************************************************************************/
/// 帧公共部分长度 (帧控制到功能码)
#define ALL_MSG_COMMON_LEN 10
/// 帧序列号索引
#define ALL_MSG_SN_IDX 2

/// Final消息中时间戳的索引
#define FINAL_MSG_POLL_TX_TS_IDX 10
#define FINAL_MSG_RESP_RX_TS_IDX 14
#define FINAL_MSG_FINAL_TX_TS_IDX 18
#define FINAL_MSG_TS_LEN 4

/// PPS消息中各字段的索引
#define PPS_MSG_UTC_SEC_IDX 10
#define PPS_MSG_UTC_SUBSEC_IDX 14
#define PPS_MSG_TX_TS_IDX 18

/// 接收缓冲区长度
#define RX_BUF_LEN 32

/****************************************************************************//**
 *                              帧模板定义
 *******************************************************************************/
/// Poll消息 (发起端发送)
static uint8_t tx_poll_msg[] = {0x41, 0x88, 0, 0xCA, 0xDE, 'W', 'A', 'V', 'E', 0x21, 0, 0};

/// Response消息 (响应端发送)
static uint8_t tx_resp_msg[] = {0x41, 0x88, 0, 0xCA, 0xDE, 'V', 'E', 'W', 'A', 0x10, 0x02, 0, 0, 0, 0};

/// Final消息 (发起端发送)
static uint8_t tx_final_msg[] = {0x41, 0x88, 0, 0xCA, 0xDE, 'W', 'A', 'V', 'E', 0x23, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};

/// 期望接收的Poll消息 (响应端匹配用)
static uint8_t rx_poll_msg[] = {0x41, 0x88, 0, 0xCA, 0xDE, 'W', 'A', 'V', 'E', 0x21, 0, 0};

/// 期望接收的Response消息 (发起端匹配用)
static uint8_t rx_resp_msg[] = {0x41, 0x88, 0, 0xCA, 0xDE, 'V', 'E', 'W', 'A', 0x10, 0x02, 0, 0, 0, 0};

/// 期望接收的Final消息 (响应端匹配用)
static uint8_t rx_final_msg[] = {0x41, 0x88, 0, 0xCA, 0xDE, 'W', 'A', 'V', 'E', 0x23, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};

/// PPS广播消息
/// 格式: [帧控制2B][序列号1B][PAN ID 2B][目的地址2B][源地址2B][功能码1B][UTC秒4B][UTC亚秒4B][TX时间戳5B][CRC 2B]
static uint8_t tx_pps_msg[] = {0x41, 0x88, 0, 0xCA, 0xDE, 0xFF, 0xFF, 'P', 'P', 0x50, 
                               0, 0, 0, 0,  /* UTC seconds */
                               0, 0, 0, 0,  /* UTC subseconds */
                               0, 0, 0, 0, 0, /* TX timestamp (filled by sender) */
                               0, 0};

/// 期望接收的PPS消息
static uint8_t rx_pps_msg[] = {0x41, 0x88, 0, 0xCA, 0xDE, 0xFF, 0xFF, 'P', 'P', 0x50};

/****************************************************************************//**
 *                              模块状态
 *******************************************************************************/
/// 模块状态结构体
typedef struct {
    bool initialized;                   ///< 是否已初始化
    bool ranging_running;               ///< 测距任务是否运行中
    bool pps_tx_running;                ///< PPS发送是否运行中
    bool pps_rx_running;                ///< PPS接收是否运行中
    dw1000_role_t current_role;         ///< 当前角色
    uint8_t frame_seq_nb;               ///< 帧序列号
    dw1000_config_t config;             ///< 当前配置
    dw1000_ranging_cb_t ranging_cb;     ///< 测距回调
    dw1000_pps_rx_cb_t pps_rx_cb;       ///< PPS接收回调
    uint32_t ranging_interval_ms;       ///< 测距间隔
    uint32_t pps_interval_ms;           ///< PPS间隔
    TaskHandle_t ranging_task_handle;   ///< 测距任务句柄
    TaskHandle_t pps_tx_task_handle;    ///< PPS发送任务句柄
    TaskHandle_t pps_rx_task_handle;    ///< PPS接收任务句柄
} dw1000_state_t;

static dw1000_state_t s_state = {0};

/// 接收缓冲区
static uint8_t rx_buffer[RX_BUF_LEN];

/****************************************************************************//**
 *                              内部工具函数
 *******************************************************************************/

/**
 * @brief 获取TX时间戳 (64位)
 */
static uint64_t get_tx_timestamp_u64(void)
{
    uint8_t ts_tab[5];
    uint64_t ts = 0;
    dwt_readtxtimestamp(ts_tab);
    for (int i = 4; i >= 0; i--) {
        ts <<= 8;
        ts |= ts_tab[i];
    }
    return ts;
}

/**
 * @brief 获取RX时间戳 (64位)
 */
static uint64_t get_rx_timestamp_u64(void)
{
    uint8_t ts_tab[5];
    uint64_t ts = 0;
    dwt_readrxtimestamp(ts_tab);
    for (int i = 4; i >= 0; i--) {
        ts <<= 8;
        ts |= ts_tab[i];
    }
    return ts;
}

/**
 * @brief 将时间戳写入消息缓冲区 (低字节在前)
 */
static void msg_set_ts(uint8_t *ts_field, uint64_t ts)
{
    for (int i = 0; i < FINAL_MSG_TS_LEN; i++) {
        ts_field[i] = (uint8_t)ts;
        ts >>= 8;
    }
}

/**
 * @brief 从消息缓冲区读取时间戳
 */
static void msg_get_ts(const uint8_t *ts_field, uint32_t *ts)
{
    *ts = 0;
    for (int i = 0; i < FINAL_MSG_TS_LEN; i++) {
        *ts += ((uint32_t)ts_field[i]) << (i * 8);
    }
}

/**
 * @brief 将5字节时间戳写入消息
 */
static void msg_set_ts_5bytes(uint8_t *ts_field, uint64_t ts)
{
    for (int i = 0; i < 5; i++) {
        ts_field[i] = (uint8_t)ts;
        ts >>= 8;
    }
}

/**
 * @brief 从消息读取5字节时间戳
 */
static uint64_t msg_get_ts_5bytes(const uint8_t *ts_field)
{
    uint64_t ts = 0;
    for (int i = 4; i >= 0; i--) {
        ts <<= 8;
        ts |= ts_field[i];
    }
    return ts;
}

/**
 * @brief 等待TX完成
 */
static bool wait_tx_done(uint32_t timeout_ms)
{
    uint32_t start = xTaskGetTickCount();
    uint32_t status_reg;
    
    while (1) {
        status_reg = dwt_read32bitreg(SYS_STATUS_ID);
        if (status_reg & SYS_STATUS_TXFRS) {
            dwt_write32bitreg(SYS_STATUS_ID, SYS_STATUS_TXFRS);
            return true;
        }
        if (timeout_ms > 0 && (xTaskGetTickCount() - start) > pdMS_TO_TICKS(timeout_ms)) {
            return false;
        }
        vTaskDelay(1);
    }
}

/**
 * @brief 等待RX完成或超时/错误
 * @return 状态寄存器值
 */
static uint32_t wait_rx_event(uint32_t timeout_ms)
{
    uint32_t start = xTaskGetTickCount();
    uint32_t status_reg;
    
    while (1) {
        status_reg = dwt_read32bitreg(SYS_STATUS_ID);
        if (status_reg & (SYS_STATUS_RXFCG | SYS_STATUS_ALL_RX_TO | SYS_STATUS_ALL_RX_ERR)) {
            return status_reg;
        }
        if (timeout_ms > 0 && (xTaskGetTickCount() - start) > pdMS_TO_TICKS(timeout_ms)) {
            return 0; // 软件超时
        }
        vTaskDelay(1);
    }
}

/****************************************************************************//**
 *                              初始化与配置实现
 *******************************************************************************/

void dw1000_get_default_config(dw1000_config_t *config)
{
    if (config == NULL) return;
    
    // 默认RF配置: Channel 4, PRF 64M, 110K, 1024 preamble
    config->rf_config.chan = 4;
    config->rf_config.prf = DWT_PRF_64M;
    config->rf_config.txPreambLength = DWT_PLEN_1024;
    config->rf_config.rxPAC = DWT_PAC32;
    config->rf_config.txCode = 9;
    config->rf_config.rxCode = 9;
    config->rf_config.nsSFD = 1;  // 使用非标准SFD
    config->rf_config.dataRate = DWT_BR_110K;
    config->rf_config.phrMode = DWT_PHRMODE_STD;
    config->rf_config.sfdTO = (1025 + 64 - 32);  // SFD超时
    
    // 默认TX功率配置
    config->tx_config.PGdly = 0x95;
    config->tx_config.power = 0x9A9A9A9A;
    
    // 默认天线延迟
    config->tx_ant_dly = DEFAULT_TX_ANT_DLY;
    config->rx_ant_dly = DEFAULT_RX_ANT_DLY;
    
    // 默认时序参数 (针对110K速率优化)
    config->timing.poll_tx_to_resp_rx_dly_uus = 300;
    config->timing.resp_rx_to_final_tx_dly_uus = 4650;
    config->timing.poll_rx_to_resp_tx_dly_uus = 5200;
    config->timing.resp_tx_to_final_rx_dly_uus = 1000;
    config->timing.resp_rx_timeout_uus = 27000;
    config->timing.final_rx_timeout_uus = 33000;
    config->timing.preamble_timeout = 0;  // 禁用前导码超时
}

dw1000_err_t dw1000_init(void)
{
    dw1000_config_t default_config;
    dw1000_get_default_config(&default_config);
    return dw1000_init_with_config(&default_config);
}

dw1000_err_t dw1000_init_with_config(const dw1000_config_t *config)
{
    if (config == NULL) {
        return DW1000_ERR_PARAM;
    }
    
    ESP_LOGI(TAG, "Initializing DW1000...");
    
    // 初始化外设
    if (peripherals_init() != 0) {
        ESP_LOGE(TAG, "Peripheral init failed");
        return DW1000_ERR_INIT;
    }
    
    // 读取复位前的Device ID (调试用)
    uint32_t dev_id = dwt_readdevid();
    ESP_LOGI(TAG, "[PRE-RESET] DEV_ID: 0x%08lX", dev_id);
    
    // 复位DW1000
    ESP_LOGI(TAG, "Resetting DW1000...");
    reset_DW1000();
    Sleep(10);  // 等待晶振稳定
    
    // 应用SPI bug fix
    dw1000_spi_fix_bug();
    
    // 设置慢速SPI用于初始化
    port_set_dw1000_slowrate();
    
    // 验证复位后的Device ID
    dev_id = dwt_readdevid();
    ESP_LOGI(TAG, "[POST-RESET] DEV_ID: 0x%08lX", dev_id);
    
    if (dev_id != DWT_DEVICE_ID) {
        ESP_LOGE(TAG, "Device ID mismatch! Expected 0x%08X", DWT_DEVICE_ID);
        return DW1000_ERR_SPI;
    }
    
    // 初始化DW1000并加载微码
    ESP_LOGI(TAG, "Calling dwt_initialise...");
    if (dwt_initialise(DWT_LOADUCODE) == DWT_ERROR) {
        ESP_LOGE(TAG, "DW1000 init failed");
        return DW1000_ERR_INIT;
    }
    
    // 切换到快速SPI
    port_set_dw1000_fastrate();
    ESP_LOGI(TAG, "DW1000 Init OK");
    
    // 保存配置
    memcpy(&s_state.config, config, sizeof(dw1000_config_t));
    
    // 应用配置
    dw1000_err_t err = dw1000_apply_config(config);
    if (err != DW1000_OK) {
        return err;
    }
    
    // 初始化状态
    s_state.initialized = true;
    s_state.frame_seq_nb = 0;
    s_state.ranging_running = false;
    s_state.pps_tx_running = false;
    s_state.pps_rx_running = false;
    
    ESP_LOGI(TAG, "DW1000 initialization complete");
    
    return DW1000_OK;
}

dw1000_err_t dw1000_set_rf_config(const dwt_config_t *rf_config)
{
    if (!s_state.initialized) return DW1000_ERR_NOT_INIT;
    if (rf_config == NULL) return DW1000_ERR_PARAM;
    
    dwt_configure((dwt_config_t*)rf_config);
    memcpy(&s_state.config.rf_config, rf_config, sizeof(dwt_config_t));
    
    return DW1000_OK;
}

dw1000_err_t dw1000_set_tx_config(const dwt_txconfig_t *tx_config)
{
    if (!s_state.initialized) return DW1000_ERR_NOT_INIT;
    if (tx_config == NULL) return DW1000_ERR_PARAM;
    
    dwt_configuretxrf((dwt_txconfig_t*)tx_config);
    memcpy(&s_state.config.tx_config, tx_config, sizeof(dwt_txconfig_t));
    
    return DW1000_OK;
}

dw1000_err_t dw1000_set_antenna_delay(uint16_t tx_delay, uint16_t rx_delay)
{
    if (!s_state.initialized) return DW1000_ERR_NOT_INIT;
    
    dwt_settxantennadelay(tx_delay);
    dwt_setrxantennadelay(rx_delay);
    s_state.config.tx_ant_dly = tx_delay;
    s_state.config.rx_ant_dly = rx_delay;
    
    return DW1000_OK;
}

dw1000_err_t dw1000_set_timing(const dw1000_timing_t *timing)
{
    if (!s_state.initialized) return DW1000_ERR_NOT_INIT;
    if (timing == NULL) return DW1000_ERR_PARAM;
    
    memcpy(&s_state.config.timing, timing, sizeof(dw1000_timing_t));
    
    // 前导码超时可以立即设置
    dwt_setpreambledetecttimeout(timing->preamble_timeout);
    
    return DW1000_OK;
}

dw1000_err_t dw1000_apply_config(const dw1000_config_t *config)
{
    if (config == NULL) return DW1000_ERR_PARAM;
    
    // 配置RF参数
    dwt_configure((dwt_config_t*)&config->rf_config);
    
    // 配置TX功率
    dwt_configuretxrf((dwt_txconfig_t*)&config->tx_config);
    
    // 配置天线延迟
    dwt_setrxantennadelay(config->rx_ant_dly);
    dwt_settxantennadelay(config->tx_ant_dly);
    
    // 配置前导码超时
    dwt_setpreambledetecttimeout(config->timing.preamble_timeout);
    
    // 保存配置
    memcpy(&s_state.config, config, sizeof(dw1000_config_t));
    
    ESP_LOGI(TAG, "Config applied: CH%d, PRF%s, %s, Preamble %d",
             config->rf_config.chan,
             config->rf_config.prf == DWT_PRF_64M ? "64M" : "16M",
             config->rf_config.dataRate == DWT_BR_110K ? "110K" : 
             config->rf_config.dataRate == DWT_BR_850K ? "850K" : "6M8",
             1 << (config->rf_config.txPreambLength >> 2));
    
    return DW1000_OK;
}

uint32_t dw1000_read_device_id(void)
{
    return dwt_readdevid();
}

bool dw1000_is_ready(void)
{
    return s_state.initialized && (dwt_readdevid() == DWT_DEVICE_ID);
}

/****************************************************************************//**
 *                              测距实现 - 发起端
 *******************************************************************************/

dw1000_err_t dw1000_ranging_initiator_once(uint32_t timeout_ms)
{
    if (!s_state.initialized) return DW1000_ERR_NOT_INIT;
    
    uint32_t status_reg;
    uint64_t poll_tx_ts, resp_rx_ts, final_tx_ts;
    
    // 准备Poll消息
    tx_poll_msg[ALL_MSG_SN_IDX] = s_state.frame_seq_nb;
    dwt_writetxdata(sizeof(tx_poll_msg), tx_poll_msg, 0);
    dwt_writetxfctrl(sizeof(tx_poll_msg), 0, 1); // ranging=1
    
    // 发送Poll
    dwt_starttx(DWT_START_TX_IMMEDIATE);
    
    // 等待TX完成
    if (!wait_tx_done(timeout_ms)) {
        ESP_LOGW(TAG, "Poll TX timeout");
        return DW1000_ERR_TX;
    }
    
    // 配置RX等待Response
    dwt_setrxtimeout(s_state.config.timing.resp_rx_timeout_uus);
    dwt_rxenable(DWT_START_RX_IMMEDIATE);
    
    // 等待Response
    status_reg = wait_rx_event(timeout_ms);
    
    s_state.frame_seq_nb++;
    
    if (status_reg & SYS_STATUS_RXFCG) {
        // 清除标志
        dwt_write32bitreg(SYS_STATUS_ID, SYS_STATUS_RXFCG | SYS_STATUS_TXFRS);
        
        // 读取帧
        uint32_t frame_len = dwt_read32bitreg(RX_FINFO_ID) & RX_FINFO_RXFLEN_MASK;
        if (frame_len <= RX_BUF_LEN) {
            dwt_readrxdata(rx_buffer, frame_len, 0);
        }
        
        // 验证Response消息
        rx_buffer[ALL_MSG_SN_IDX] = 0;
        if (memcmp(rx_buffer, rx_resp_msg, ALL_MSG_COMMON_LEN) != 0) {
            ESP_LOGD(TAG, "Not a response message");
            return DW1000_ERR_RX;
        }
        
        // 获取时间戳
        poll_tx_ts = get_tx_timestamp_u64();
        resp_rx_ts = get_rx_timestamp_u64();
        
        // 计算Final发送时间
        uint32_t final_tx_time = (resp_rx_ts + (s_state.config.timing.resp_rx_to_final_tx_dly_uus * UUS_TO_DWT_TIME)) >> 8;
        dwt_setdelayedtrxtime(final_tx_time);
        
        // 计算Final TX时间戳
        final_tx_ts = (((uint64_t)(final_tx_time & 0xFFFFFFFEUL)) << 8) + s_state.config.tx_ant_dly;
        
        // 填充Final消息中的时间戳
        msg_set_ts(&tx_final_msg[FINAL_MSG_POLL_TX_TS_IDX], poll_tx_ts);
        msg_set_ts(&tx_final_msg[FINAL_MSG_RESP_RX_TS_IDX], resp_rx_ts);
        msg_set_ts(&tx_final_msg[FINAL_MSG_FINAL_TX_TS_IDX], final_tx_ts);
        
        // 发送Final
        tx_final_msg[ALL_MSG_SN_IDX] = s_state.frame_seq_nb;
        dwt_writetxdata(sizeof(tx_final_msg), tx_final_msg, 0);
        dwt_writetxfctrl(sizeof(tx_final_msg), 0, 1);
        
        int ret = dwt_starttx(DWT_START_TX_DELAYED);
        if (ret == DWT_SUCCESS) {
            if (wait_tx_done(timeout_ms)) {
                s_state.frame_seq_nb++;
                ESP_LOGD(TAG, "Ranging TX complete, seq=%d", s_state.frame_seq_nb);
                return DW1000_OK;
            }
        }
        
        ESP_LOGW(TAG, "Final TX failed");
        return DW1000_ERR_TX;
    } else {
        // RX错误或超时
        dwt_write32bitreg(SYS_STATUS_ID, SYS_STATUS_ALL_RX_TO | SYS_STATUS_ALL_RX_ERR);
        dwt_rxreset();
        
        if (status_reg & SYS_STATUS_ALL_RX_TO) {
            ESP_LOGD(TAG, "Response RX timeout");
        } else {
            ESP_LOGW(TAG, "Response RX error: 0x%08lX", status_reg);
        }
        return DW1000_ERR_TIMEOUT;
    }
}

/// 发起端连续测距任务
static void ranging_initiator_task(void *arg)
{
    while (s_state.ranging_running) {
        dw1000_ranging_initiator_once(100);
        vTaskDelay(pdMS_TO_TICKS(s_state.ranging_interval_ms));
    }
    
    s_state.ranging_task_handle = NULL;
    vTaskDelete(NULL);
}

dw1000_err_t dw1000_ranging_initiator_start(uint32_t interval_ms)
{
    if (!s_state.initialized) return DW1000_ERR_NOT_INIT;
    if (s_state.ranging_running) return DW1000_ERR_BUSY;
    
    s_state.ranging_interval_ms = interval_ms;
    s_state.ranging_running = true;
    s_state.current_role = DW1000_ROLE_INITIATOR;
    
    BaseType_t ret = xTaskCreate(ranging_initiator_task, "dw_init", 4096, NULL, 5, &s_state.ranging_task_handle);
    if (ret != pdPASS) {
        s_state.ranging_running = false;
        return DW1000_ERR_INIT;
    }
    
    ESP_LOGI(TAG, "Initiator ranging started, interval=%lu ms", interval_ms);
    return DW1000_OK;
}

dw1000_err_t dw1000_ranging_initiator_stop(void)
{
    if (!s_state.ranging_running) return DW1000_OK;
    
    s_state.ranging_running = false;
    
    // 等待任务结束
    int timeout = 100;
    while (s_state.ranging_task_handle != NULL && timeout-- > 0) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    
    ESP_LOGI(TAG, "Initiator ranging stopped");
    return DW1000_OK;
}

/****************************************************************************//**
 *                              测距实现 - 响应端
 *******************************************************************************/

dw1000_err_t dw1000_ranging_responder_once(dw1000_ranging_result_t *result, uint32_t timeout_ms)
{
    if (!s_state.initialized) return DW1000_ERR_NOT_INIT;
    
    uint32_t status_reg;
    uint64_t poll_rx_ts, resp_tx_ts, final_rx_ts;
    
    if (result) {
        result->valid = false;
    }
    
    // 清除超时，无限等待Poll
    dwt_setrxtimeout(timeout_ms == 0 ? 0 : (timeout_ms * 1000)); // 粗略转换
    dwt_rxenable(DWT_START_RX_IMMEDIATE);
    
    // 等待Poll
    status_reg = wait_rx_event(timeout_ms);
    
    if (!(status_reg & SYS_STATUS_RXFCG)) {
        dwt_write32bitreg(SYS_STATUS_ID, SYS_STATUS_ALL_RX_TO | SYS_STATUS_ALL_RX_ERR);
        dwt_rxreset();
        return (status_reg & SYS_STATUS_ALL_RX_TO) ? DW1000_ERR_TIMEOUT : DW1000_ERR_RX;
    }
    
    // 清除标志并读取帧
    dwt_write32bitreg(SYS_STATUS_ID, SYS_STATUS_RXFCG);
    
    uint32_t frame_len = dwt_read32bitreg(RX_FINFO_ID) & RX_FINFO_RXFL_MASK_1023;
    if (frame_len <= RX_BUF_LEN) {
        dwt_readrxdata(rx_buffer, frame_len, 0);
    }
    
    // 验证Poll消息
    rx_buffer[ALL_MSG_SN_IDX] = 0;
    if (memcmp(rx_buffer, rx_poll_msg, ALL_MSG_COMMON_LEN) != 0) {
        ESP_LOGD(TAG, "Not a poll message");
        return DW1000_ERR_RX;
    }
    
    // 获取Poll接收时间戳
    poll_rx_ts = get_rx_timestamp_u64();
    
    // 延迟一下让发起端有时间开启RX
    Sleep(5);
    
    // 配置Final接收参数
    dwt_setrxaftertxdelay(s_state.config.timing.resp_tx_to_final_rx_dly_uus);
    dwt_setrxtimeout(s_state.config.timing.final_rx_timeout_uus);
    
    // 发送Response
    tx_resp_msg[ALL_MSG_SN_IDX] = s_state.frame_seq_nb;
    dwt_writetxdata(sizeof(tx_resp_msg), tx_resp_msg, 0);
    dwt_writetxfctrl(sizeof(tx_resp_msg), 0, 1);
    
    int ret = dwt_starttx(DWT_START_TX_IMMEDIATE);
    if (ret == DWT_ERROR) {
        ESP_LOGW(TAG, "Response TX failed");
        return DW1000_ERR_TX;
    }
    
    // 等待TX完成
    if (!wait_tx_done(100)) {
        return DW1000_ERR_TX;
    }
    
    // 手动开启RX等待Final
    dwt_setrxtimeout(s_state.config.timing.final_rx_timeout_uus);
    dwt_rxenable(DWT_START_RX_IMMEDIATE);
    
    // 等待Final
    status_reg = wait_rx_event(500); // 软件超时500ms
    
    s_state.frame_seq_nb++;
    
    if (!(status_reg & SYS_STATUS_RXFCG)) {
        dwt_write32bitreg(SYS_STATUS_ID, SYS_STATUS_ALL_RX_TO | SYS_STATUS_ALL_RX_ERR);
        dwt_rxreset();
        ESP_LOGW(TAG, "Final RX failed: 0x%08lX", status_reg);
        return DW1000_ERR_TIMEOUT;
    }
    
    // 清除标志并读取Final
    dwt_write32bitreg(SYS_STATUS_ID, SYS_STATUS_RXFCG | SYS_STATUS_TXFRS);
    
    frame_len = dwt_read32bitreg(RX_FINFO_ID) & RX_FINFO_RXFLEN_MASK;
    if (frame_len <= RX_BUF_LEN) {
        dwt_readrxdata(rx_buffer, frame_len, 0);
    }
    
    // 验证Final消息
    rx_buffer[ALL_MSG_SN_IDX] = 0;
    if (memcmp(rx_buffer, rx_final_msg, ALL_MSG_COMMON_LEN) != 0) {
        ESP_LOGD(TAG, "Not a final message");
        return DW1000_ERR_RX;
    }
    
    // 获取本地时间戳
    resp_tx_ts = get_tx_timestamp_u64();
    final_rx_ts = get_rx_timestamp_u64();
    
    // 从Final消息中提取远端时间戳
    uint32_t poll_tx_ts_32, resp_rx_ts_32, final_tx_ts_32;
    msg_get_ts(&rx_buffer[FINAL_MSG_POLL_TX_TS_IDX], &poll_tx_ts_32);
    msg_get_ts(&rx_buffer[FINAL_MSG_RESP_RX_TS_IDX], &resp_rx_ts_32);
    msg_get_ts(&rx_buffer[FINAL_MSG_FINAL_TX_TS_IDX], &final_tx_ts_32);
    
    // 计算ToF
    uint32_t poll_rx_ts_32 = (uint32_t)poll_rx_ts;
    uint32_t resp_tx_ts_32 = (uint32_t)resp_tx_ts;
    uint32_t final_rx_ts_32 = (uint32_t)final_rx_ts;
    
    double Ra = (double)(resp_rx_ts_32 - poll_tx_ts_32);
    double Rb = (double)(final_rx_ts_32 - resp_tx_ts_32);
    double Da = (double)(final_tx_ts_32 - resp_rx_ts_32);
    double Db = (double)(resp_tx_ts_32 - poll_rx_ts_32);
    
    int64_t tof_dtu = (int64_t)((Ra * Rb - Da * Db) / (Ra + Rb + Da + Db));
    double tof = tof_dtu * DWT_TIME_UNITS;
    double distance = tof * SPEED_OF_LIGHT;
    
    ESP_LOGI(TAG, "Distance: %.2f m", distance);
    
    if (result) {
        result->distance_m = distance;
        result->tof_s = tof;
        result->seq_num = s_state.frame_seq_nb - 1;
        result->valid = true;
    }
    
    return DW1000_OK;
}

/// 响应端连续测距任务
static void ranging_responder_task(void *arg)
{
    dw1000_ranging_result_t result;
    
    while (s_state.ranging_running) {
        dw1000_err_t err = dw1000_ranging_responder_once(&result, 0);
        
        if (err == DW1000_OK && s_state.ranging_cb && result.valid) {
            s_state.ranging_cb(&result);
        }
    }
    
    s_state.ranging_task_handle = NULL;
    vTaskDelete(NULL);
}

dw1000_err_t dw1000_ranging_responder_start(dw1000_ranging_cb_t callback)
{
    if (!s_state.initialized) return DW1000_ERR_NOT_INIT;
    if (s_state.ranging_running) return DW1000_ERR_BUSY;
    
    s_state.ranging_cb = callback;
    s_state.ranging_running = true;
    s_state.current_role = DW1000_ROLE_RESPONDER;
    
    BaseType_t ret = xTaskCreate(ranging_responder_task, "dw_resp", 4096, NULL, 5, &s_state.ranging_task_handle);
    if (ret != pdPASS) {
        s_state.ranging_running = false;
        return DW1000_ERR_INIT;
    }
    
    ESP_LOGI(TAG, "Responder ranging started");
    return DW1000_OK;
}

dw1000_err_t dw1000_ranging_responder_stop(void)
{
    if (!s_state.ranging_running) return DW1000_OK;
    
    s_state.ranging_running = false;
    
    // 等待任务结束
    int timeout = 100;
    while (s_state.ranging_task_handle != NULL && timeout-- > 0) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    
    ESP_LOGI(TAG, "Responder ranging stopped");
    return DW1000_OK;
}

/****************************************************************************//**
 *                              PPS 授时实现
 *******************************************************************************/

dw1000_err_t dw1000_pps_tx_once(uint32_t utc_seconds, uint32_t utc_subseconds)
{
    if (!s_state.initialized) return DW1000_ERR_NOT_INIT;
    
    // 填充UTC时间
    tx_pps_msg[PPS_MSG_UTC_SEC_IDX] = (uint8_t)(utc_seconds);
    tx_pps_msg[PPS_MSG_UTC_SEC_IDX + 1] = (uint8_t)(utc_seconds >> 8);
    tx_pps_msg[PPS_MSG_UTC_SEC_IDX + 2] = (uint8_t)(utc_seconds >> 16);
    tx_pps_msg[PPS_MSG_UTC_SEC_IDX + 3] = (uint8_t)(utc_seconds >> 24);
    
    tx_pps_msg[PPS_MSG_UTC_SUBSEC_IDX] = (uint8_t)(utc_subseconds);
    tx_pps_msg[PPS_MSG_UTC_SUBSEC_IDX + 1] = (uint8_t)(utc_subseconds >> 8);
    tx_pps_msg[PPS_MSG_UTC_SUBSEC_IDX + 2] = (uint8_t)(utc_subseconds >> 16);
    tx_pps_msg[PPS_MSG_UTC_SUBSEC_IDX + 3] = (uint8_t)(utc_subseconds >> 24);
    
    // 序列号
    tx_pps_msg[ALL_MSG_SN_IDX] = s_state.frame_seq_nb;
    
    // 写入数据
    dwt_writetxdata(sizeof(tx_pps_msg), tx_pps_msg, 0);
    dwt_writetxfctrl(sizeof(tx_pps_msg), 0, 0); // ranging=0 for PPS
    
    // 发送
    dwt_starttx(DWT_START_TX_IMMEDIATE);
    
    if (!wait_tx_done(100)) {
        ESP_LOGW(TAG, "PPS TX timeout");
        return DW1000_ERR_TX;
    }
    
    // 获取实际TX时间戳，填入消息供接收端参考 (下一次发送时更新)
    // 注意：由于是立即发送，接收端通过RX时间戳即可同步
    uint64_t tx_ts = get_tx_timestamp_u64();
    msg_set_ts_5bytes(&tx_pps_msg[PPS_MSG_TX_TS_IDX], tx_ts);
    
    s_state.frame_seq_nb++;
    
    ESP_LOGD(TAG, "PPS TX done, seq=%d, ts=%llu", s_state.frame_seq_nb - 1, tx_ts);
    
    return DW1000_OK;
}

/// PPS发送任务
static void pps_tx_task(void *arg)
{
    while (s_state.pps_tx_running) {
        // 获取当前时间 (这里简化处理，实际应用中应从RTC或其他时间源获取)
        uint32_t utc_sec = xTaskGetTickCount() / configTICK_RATE_HZ;
        uint32_t utc_subsec = (xTaskGetTickCount() % configTICK_RATE_HZ) * (1000000 / configTICK_RATE_HZ);
        
        dw1000_pps_tx_once(utc_sec, utc_subsec);
        
        vTaskDelay(pdMS_TO_TICKS(s_state.pps_interval_ms));
    }
    
    s_state.pps_tx_task_handle = NULL;
    vTaskDelete(NULL);
}

dw1000_err_t dw1000_pps_tx_start(uint32_t interval_ms)
{
    if (!s_state.initialized) return DW1000_ERR_NOT_INIT;
    if (s_state.pps_tx_running) return DW1000_ERR_BUSY;
    
    s_state.pps_interval_ms = interval_ms;
    s_state.pps_tx_running = true;
    
    BaseType_t ret = xTaskCreate(pps_tx_task, "dw_pps_tx", 4096, NULL, 5, &s_state.pps_tx_task_handle);
    if (ret != pdPASS) {
        s_state.pps_tx_running = false;
        return DW1000_ERR_INIT;
    }
    
    ESP_LOGI(TAG, "PPS TX started, interval=%lu ms", interval_ms);
    return DW1000_OK;
}

dw1000_err_t dw1000_pps_tx_stop(void)
{
    if (!s_state.pps_tx_running) return DW1000_OK;
    
    s_state.pps_tx_running = false;
    
    int timeout = 100;
    while (s_state.pps_tx_task_handle != NULL && timeout-- > 0) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    
    ESP_LOGI(TAG, "PPS TX stopped");
    return DW1000_OK;
}

dw1000_err_t dw1000_pps_rx_once(dw1000_pps_msg_t *msg, uint32_t timeout_ms)
{
    if (!s_state.initialized) return DW1000_ERR_NOT_INIT;
    if (msg == NULL) return DW1000_ERR_PARAM;
    
    msg->valid = false;
    
    // 配置RX
    dwt_setrxtimeout(timeout_ms == 0 ? 0 : (timeout_ms * 1000));
    dwt_rxenable(DWT_START_RX_IMMEDIATE);
    
    // 等待接收
    uint32_t status_reg = wait_rx_event(timeout_ms);
    
    if (!(status_reg & SYS_STATUS_RXFCG)) {
        dwt_write32bitreg(SYS_STATUS_ID, SYS_STATUS_ALL_RX_TO | SYS_STATUS_ALL_RX_ERR);
        dwt_rxreset();
        return (status_reg & SYS_STATUS_ALL_RX_TO) ? DW1000_ERR_TIMEOUT : DW1000_ERR_RX;
    }
    
    // 清除标志
    dwt_write32bitreg(SYS_STATUS_ID, SYS_STATUS_RXFCG);
    
    // 读取帧
    uint32_t frame_len = dwt_read32bitreg(RX_FINFO_ID) & RX_FINFO_RXFL_MASK_1023;
    if (frame_len <= RX_BUF_LEN) {
        dwt_readrxdata(rx_buffer, frame_len, 0);
    }
    
    // 验证PPS消息
    rx_buffer[ALL_MSG_SN_IDX] = 0;
    if (memcmp(rx_buffer, rx_pps_msg, ALL_MSG_COMMON_LEN) != 0) {
        ESP_LOGD(TAG, "Not a PPS message");
        return DW1000_ERR_RX;
    }
    
    // 获取RX时间戳
    msg->rx_timestamp = get_rx_timestamp_u64();
    
    // 解析消息内容
    msg->utc_seconds = rx_buffer[PPS_MSG_UTC_SEC_IDX] |
                       ((uint32_t)rx_buffer[PPS_MSG_UTC_SEC_IDX + 1] << 8) |
                       ((uint32_t)rx_buffer[PPS_MSG_UTC_SEC_IDX + 2] << 16) |
                       ((uint32_t)rx_buffer[PPS_MSG_UTC_SEC_IDX + 3] << 24);
    
    msg->utc_subseconds = rx_buffer[PPS_MSG_UTC_SUBSEC_IDX] |
                          ((uint32_t)rx_buffer[PPS_MSG_UTC_SUBSEC_IDX + 1] << 8) |
                          ((uint32_t)rx_buffer[PPS_MSG_UTC_SUBSEC_IDX + 2] << 16) |
                          ((uint32_t)rx_buffer[PPS_MSG_UTC_SUBSEC_IDX + 3] << 24);
    
    msg->tx_timestamp = msg_get_ts_5bytes(&rx_buffer[PPS_MSG_TX_TS_IDX]);
    msg->seq_num = rx_buffer[ALL_MSG_SN_IDX];
    msg->valid = true;
    
    ESP_LOGD(TAG, "PPS RX: UTC=%lu.%06lu, rx_ts=%llu", 
             msg->utc_seconds, msg->utc_subseconds, msg->rx_timestamp);
    
    return DW1000_OK;
}

/// PPS接收任务
static void pps_rx_task(void *arg)
{
    dw1000_pps_msg_t msg;
    
    while (s_state.pps_rx_running) {
        dw1000_err_t err = dw1000_pps_rx_once(&msg, 0);
        
        if (err == DW1000_OK && s_state.pps_rx_cb && msg.valid) {
            s_state.pps_rx_cb(&msg);
        }
    }
    
    s_state.pps_rx_task_handle = NULL;
    vTaskDelete(NULL);
}

dw1000_err_t dw1000_pps_rx_start(dw1000_pps_rx_cb_t callback)
{
    if (!s_state.initialized) return DW1000_ERR_NOT_INIT;
    if (s_state.pps_rx_running) return DW1000_ERR_BUSY;
    
    s_state.pps_rx_cb = callback;
    s_state.pps_rx_running = true;
    
    BaseType_t ret = xTaskCreate(pps_rx_task, "dw_pps_rx", 4096, NULL, 5, &s_state.pps_rx_task_handle);
    if (ret != pdPASS) {
        s_state.pps_rx_running = false;
        return DW1000_ERR_INIT;
    }
    
    ESP_LOGI(TAG, "PPS RX started");
    return DW1000_OK;
}

dw1000_err_t dw1000_pps_rx_stop(void)
{
    if (!s_state.pps_rx_running) return DW1000_OK;
    
    s_state.pps_rx_running = false;
    
    int timeout = 100;
    while (s_state.pps_rx_task_handle != NULL && timeout-- > 0) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    
    ESP_LOGI(TAG, "PPS RX stopped");
    return DW1000_OK;
}

/****************************************************************************//**
 *                              辅助函数实现
 *******************************************************************************/

uint8_t dw1000_get_seq_num(void)
{
    return s_state.frame_seq_nb;
}

dw1000_err_t dw1000_soft_reset(void)
{
    if (!s_state.initialized) return DW1000_ERR_NOT_INIT;
    
    dwt_softreset();
    Sleep(10);
    
    // 重新初始化
    port_set_dw1000_slowrate();
    if (dwt_initialise(DWT_LOADUCODE) == DWT_ERROR) {
        return DW1000_ERR_INIT;
    }
    port_set_dw1000_fastrate();
    
    // 重新应用配置
    return dw1000_apply_config(&s_state.config);
}

dw1000_err_t dw1000_enter_sleep(void)
{
    if (!s_state.initialized) return DW1000_ERR_NOT_INIT;
    
    // 配置唤醒参数
    dwt_configuresleep(DWT_CONFIG | DWT_PRESRV_SLEEP, DWT_WAKE_CS | DWT_SLP_EN);
    dwt_entersleep();
    
    return DW1000_OK;
}

dw1000_err_t dw1000_wakeup(void)
{
    port_wakeup_dw1000();
    Sleep(5);
    
    // 验证唤醒成功
    if (dwt_readdevid() != DWT_DEVICE_ID) {
        return DW1000_ERR_INIT;
    }
    
    return DW1000_OK;
}

const char* dw1000_err_to_str(dw1000_err_t err)
{
    switch (err) {
        case DW1000_OK:           return "OK";
        case DW1000_ERR_INIT:     return "Init failed";
        case DW1000_ERR_SPI:      return "SPI error";
        case DW1000_ERR_TIMEOUT:  return "Timeout";
        case DW1000_ERR_TX:       return "TX error";
        case DW1000_ERR_RX:       return "RX error";
        case DW1000_ERR_PARAM:    return "Invalid parameter";
        case DW1000_ERR_NOT_INIT: return "Not initialized";
        case DW1000_ERR_BUSY:     return "Device busy";
        default:                  return "Unknown error";
    }
}

