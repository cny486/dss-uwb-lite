/*! ----------------------------------------------------------------------------
 * @file    dw1000.h
 * @brief   DW1000 中间件头文件
 *          封装DW1000驱动层，为业务层提供简洁的API接口
 *
 * @attention
 *
 * 功能模块：
 * 1. 初始化与配置
 * 2. DS-TWR测距 (发起端/响应端)
 * 3. PPS授时广播与接收
 *
 * @author  Middleware Layer
 */

#ifndef _DW1000_MW_H_
#define _DW1000_MW_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stdbool.h>
#include "deca_device_api.h"

/****************************************************************************//**
 *                              错误码定义
 *******************************************************************************/
typedef enum {
    DW1000_OK = 0,              ///< 操作成功
    DW1000_ERR_INIT,            ///< 初始化失败
    DW1000_ERR_SPI,             ///< SPI通信错误
    DW1000_ERR_TIMEOUT,         ///< 操作超时
    DW1000_ERR_TX,              ///< 发送失败
    DW1000_ERR_RX,              ///< 接收失败
    DW1000_ERR_PARAM,           ///< 参数错误
    DW1000_ERR_NOT_INIT,        ///< 未初始化
    DW1000_ERR_BUSY,            ///< 设备忙
} dw1000_err_t;

/****************************************************************************//**
 *                              角色定义
 *******************************************************************************/
typedef enum {
    DW1000_ROLE_INITIATOR = 0,  ///< 测距发起端
    DW1000_ROLE_RESPONDER,      ///< 测距响应端
} dw1000_role_t;

/****************************************************************************//**
 *                              时序参数配置结构体
 *******************************************************************************/
typedef struct {
    uint16_t poll_tx_to_resp_rx_dly_uus;    ///< Poll发送后到开启RX的延迟 (UUS)
    uint16_t resp_rx_to_final_tx_dly_uus;   ///< 收到Response后到发送Final的延迟 (UUS)
    uint16_t poll_rx_to_resp_tx_dly_uus;    ///< 收到Poll后到发送Response的延迟 (UUS)
    uint16_t resp_tx_to_final_rx_dly_uus;   ///< Response发送后到开启RX等Final的延迟 (UUS)
    uint32_t resp_rx_timeout_uus;           ///< 等待Response的超时 (UUS)
    uint32_t final_rx_timeout_uus;          ///< 等待Final的超时 (UUS)
    uint16_t preamble_timeout;              ///< 前导码超时 (PAC单位)，0=禁用
} dw1000_timing_t;

/****************************************************************************//**
 *                              完整配置结构体
 *******************************************************************************/
typedef struct {
    dwt_config_t    rf_config;      ///< 射频配置 (信道、PRF、前导码等)
    dwt_txconfig_t  tx_config;      ///< 发送功率配置
    uint16_t        tx_ant_dly;     ///< 发送天线延迟
    uint16_t        rx_ant_dly;     ///< 接收天线延迟
    dw1000_timing_t timing;         ///< 时序参数
} dw1000_config_t;

/****************************************************************************//**
 *                              测距结果结构体
 *******************************************************************************/
typedef struct {
    double distance_m;              ///< 距离 (米)
    double tof_s;                   ///< 飞行时间 (秒)
    uint8_t seq_num;                ///< 帧序列号
    bool valid;                     ///< 结果是否有效
} dw1000_ranging_result_t;

/****************************************************************************//**
 *                              PPS时间同步消息结构体
 *******************************************************************************/
typedef struct {
    uint64_t tx_timestamp;          ///< 发送时的DW1000时间戳 (40-bit)
    uint64_t rx_timestamp;          ///< 接收时的DW1000时间戳 (40-bit)
    uint32_t utc_seconds;           ///< UTC秒数 (可选，用于绝对时间同步)
    uint32_t utc_subseconds;        ///< UTC亚秒 (可选)
    uint8_t  seq_num;               ///< 序列号
    bool     valid;                 ///< 数据是否有效
} dw1000_pps_msg_t;

/****************************************************************************//**
 *                              回调函数类型定义
 *******************************************************************************/
/// 测距完成回调 (响应端使用)
typedef void (*dw1000_ranging_cb_t)(const dw1000_ranging_result_t *result);

/// PPS消息接收回调
typedef void (*dw1000_pps_rx_cb_t)(const dw1000_pps_msg_t *msg);

/****************************************************************************//**
 *                              初始化与配置 API
 *******************************************************************************/

/**
 * @brief 初始化DW1000模块
 *        包括：外设初始化、SPI配置、DW1000复位和基本配置
 *
 * @return dw1000_err_t 错误码
 */
dw1000_err_t dw1000_init(void);

/**
 * @brief 使用指定配置初始化DW1000
 *
 * @param config 配置结构体指针
 * @return dw1000_err_t 错误码
 */
dw1000_err_t dw1000_init_with_config(const dw1000_config_t *config);

/**
 * @brief 获取默认配置
 *        返回的配置为 Channel 4, PRF 64M, 110K, 1024 preamble
 *
 * @param config 用于存储默认配置的结构体指针
 */
void dw1000_get_default_config(dw1000_config_t *config);

/**
 * @brief 配置射频参数
 *
 * @param rf_config 射频配置结构体指针
 * @return dw1000_err_t 错误码
 */
dw1000_err_t dw1000_set_rf_config(const dwt_config_t *rf_config);

/**
 * @brief 配置发送功率
 *
 * @param tx_config 发送配置结构体指针
 * @return dw1000_err_t 错误码
 */
dw1000_err_t dw1000_set_tx_config(const dwt_txconfig_t *tx_config);

/**
 * @brief 配置天线延迟
 *
 * @param tx_delay 发送天线延迟
 * @param rx_delay 接收天线延迟
 * @return dw1000_err_t 错误码
 */
dw1000_err_t dw1000_set_antenna_delay(uint16_t tx_delay, uint16_t rx_delay);

/**
 * @brief 配置时序参数
 *
 * @param timing 时序参数结构体指针
 * @return dw1000_err_t 错误码
 */
dw1000_err_t dw1000_set_timing(const dw1000_timing_t *timing);

/**
 * @brief 应用完整配置
 *
 * @param config 完整配置结构体指针
 * @return dw1000_err_t 错误码
 */
dw1000_err_t dw1000_apply_config(const dw1000_config_t *config);

/**
 * @brief 读取设备ID (用于验证通信)
 *
 * @return uint32_t 设备ID，正确值应为 0xDECA0130
 */
uint32_t dw1000_read_device_id(void);

/**
 * @brief 检查DW1000是否已初始化并准备就绪
 *
 * @return bool true=就绪, false=未就绪
 */
bool dw1000_is_ready(void);

/****************************************************************************//**
 *                              测距 API - 发起端
 *******************************************************************************/

/**
 * @brief 执行一次DS-TWR测距 (作为发起端)
 *        阻塞函数，直到完成一次测距交换或超时
 *
 * @param timeout_ms 超时时间(毫秒)
 * @return dw1000_err_t 错误码 (DW1000_OK表示成功发送了Final)
 */
dw1000_err_t dw1000_ranging_initiator_once(uint32_t timeout_ms);

/**
 * @brief 启动连续测距 (作为发起端)
 *        非阻塞，启动后台任务持续发起测距
 *
 * @param interval_ms 测距间隔(毫秒)
 * @return dw1000_err_t 错误码
 */
dw1000_err_t dw1000_ranging_initiator_start(uint32_t interval_ms);

/**
 * @brief 停止连续测距 (发起端)
 *
 * @return dw1000_err_t 错误码
 */
dw1000_err_t dw1000_ranging_initiator_stop(void);

/****************************************************************************//**
 *                              测距 API - 响应端
 *******************************************************************************/

/**
 * @brief 执行一次DS-TWR响应 (作为响应端)
 *        阻塞函数，等待Poll并完成响应流程
 *
 * @param result 用于存储测距结果的结构体指针 (可为NULL)
 * @param timeout_ms 超时时间(毫秒)，0表示无限等待
 * @return dw1000_err_t 错误码
 */
dw1000_err_t dw1000_ranging_responder_once(dw1000_ranging_result_t *result, uint32_t timeout_ms);

/**
 * @brief 启动连续响应 (作为响应端)
 *        非阻塞，启动后台任务持续响应测距请求
 *
 * @param callback 测距完成回调函数
 * @return dw1000_err_t 错误码
 */
dw1000_err_t dw1000_ranging_responder_start(dw1000_ranging_cb_t callback);

/**
 * @brief 停止连续响应 (响应端)
 *
 * @return dw1000_err_t 错误码
 */
dw1000_err_t dw1000_ranging_responder_stop(void);

/****************************************************************************//**
 *                              PPS 授时广播 API
 *******************************************************************************/

/**
 * @brief 发送一次PPS时间同步广播
 *        发送带有当前时间戳的广播消息
 *
 * @param utc_seconds 可选的UTC秒数 (0表示不使用)
 * @param utc_subseconds 可选的UTC亚秒数
 * @return dw1000_err_t 错误码
 */
dw1000_err_t dw1000_pps_tx_once(uint32_t utc_seconds, uint32_t utc_subseconds);

/**
 * @brief 启动周期性PPS广播 (作为PPS发送端/主站)
 *
 * @param interval_ms 广播间隔(毫秒)
 * @return dw1000_err_t 错误码
 */
dw1000_err_t dw1000_pps_tx_start(uint32_t interval_ms);

/**
 * @brief 停止PPS广播
 *
 * @return dw1000_err_t 错误码
 */
dw1000_err_t dw1000_pps_tx_stop(void);

/**
 * @brief 接收一次PPS时间同步消息
 *        阻塞函数，等待接收PPS广播
 *
 * @param msg 用于存储接收到的PPS消息的结构体指针
 * @param timeout_ms 超时时间(毫秒)，0表示无限等待
 * @return dw1000_err_t 错误码
 */
dw1000_err_t dw1000_pps_rx_once(dw1000_pps_msg_t *msg, uint32_t timeout_ms);

/**
 * @brief 启动连续PPS接收 (作为PPS接收端/从站)
 *
 * @param callback 接收回调函数
 * @return dw1000_err_t 错误码
 */
dw1000_err_t dw1000_pps_rx_start(dw1000_pps_rx_cb_t callback);

/**
 * @brief 停止PPS接收
 *
 * @return dw1000_err_t 错误码
 */
dw1000_err_t dw1000_pps_rx_stop(void);

/****************************************************************************//**
 *                              辅助工具函数
 *******************************************************************************/

/**
 * @brief 获取当前帧序列号
 *
 * @return uint8_t 当前序列号
 */
uint8_t dw1000_get_seq_num(void);

/**
 * @brief 软复位DW1000
 *
 * @return dw1000_err_t 错误码
 */
dw1000_err_t dw1000_soft_reset(void);

/**
 * @brief 进入低功耗模式
 *
 * @return dw1000_err_t 错误码
 */
dw1000_err_t dw1000_enter_sleep(void);

/**
 * @brief 唤醒DW1000
 *
 * @return dw1000_err_t 错误码
 */
dw1000_err_t dw1000_wakeup(void);

/**
 * @brief 获取最后一次错误的描述字符串
 *
 * @param err 错误码
 * @return const char* 错误描述字符串
 */
const char* dw1000_err_to_str(dw1000_err_t err);

#ifdef __cplusplus
}
#endif

#endif /* _DW1000_MW_H_ */
