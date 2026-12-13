#ifndef ESPNOW_H
#define ESPNOW_H 

#include <string.h>
#include <stdio.h>  

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"

#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"

#include "nvs_flash.h"

#include "lwip/err.h"
#include "lwip/sys.h"
#include "lwip/sockets.h"
#include <lwip/netdb.h>

#include "driver/gpio.h"

#include "net_utils_ls.h"

#include <stdint.h> // Include this at the top of the file if not already included

#include "dss_str.h"

#include "esp_now.h"

#include "esp_timer.h"
#include <soc/timer_group_struct.h>

#include "declaration_of_paramters.h"
#include "esp_mesh.h"
#include "constchar.h"

void espnow_init();

// 声明 NTP 响应处理函数（逻辑3）
void on_espnow_recv_ntp(const esp_now_recv_info_t *esp_now_info, const uint8_t *data, int data_len);

void on_espnow_request_ntp();

#endif