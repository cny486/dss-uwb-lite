#ifndef UWB_H
#define UWB_H

#include "driver/uart.h"
#include "driver/gpio.h"
#include "net_utils_ls.h"

// UWB UART 配置
// 请根据实际硬件修改引脚
#define UWB_UART_NUM        UART_NUM_2
#define UWB_TX_PIN          GPIO_NUM_18
#define UWB_RX_PIN          GPIO_NUM_17
#define UWB_BAUD_RATE       115200
#define UWB_BUF_SIZE        1024

// 初始化 UWB 模块（UART + 透传任务）
void uwb_module_init(void);

int uwb_read_and_print(int timeout_ms);

int uwb_send_cmd(const char *cmd);

int uwb_send_multi_cmd(const char *buf);

extern const char uwb_cmd_AT[];
extern const char uwb_cmd_CJ[];
extern const char uwb_cmd_all[];

#endif // UWB_H
