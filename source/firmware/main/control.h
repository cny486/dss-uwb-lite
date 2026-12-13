#ifndef _CONTROL_H_
#define _CONTROL_H_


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
#include "sync_test.h"
#include "device_status.h"

//#include "driver/timer.h"
#include "esp_timer.h"
#include <soc/timer_group_struct.h>

#include "sdcard.h"
#include "constchar.h"
#include "OTA.h"
#include "LED.h"
#include "sleep.h"
/* below are headers files I wrote */
//定义一个结构体来处理命令
//大类
//参数



void dss_control_task(void *arg);
void control_module_init();
void free_sample_cpu_mem();
void restart_sample_cpu_mem();

int deserialize_config(uint8_t *buffer, int buffer_len, esp_dss_config_t *cfg);
void update_device_status_snapshot(void);
void send_state_to_tcp(void);
void send_cpu_drift_status_to_tcp(void);
void send_sync_test_sample_to_tcp(const sync_test_sample_t *sample);

void tcp_control(uint64_t para);
void wifi_control(uint64_t para);
BaseType_t control_queue_send_command(const dss_ctr_t *command, TickType_t timeout, int trigger_led_feedback);

extern device_status_t g_device_status;

#endif
