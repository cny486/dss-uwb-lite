#ifndef _LED_H_
#define _LED_H_
/* 
for distributed seismic sensor, the ESP32 will be used to read data from the ADC, and send the data to the server
developed by: Luyi Shen shenluyi@cug.edu.cn
*/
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
#include "esp_mac.h"

//#include "driver/timer.h"
#include "esp_timer.h"
#include <soc/timer_group_struct.h>

/* below are headers files I wrote */
#include "net_utils_ls.h"
#include "declaration_of_paramters.h"

#include "seismic_data_util.h"
//#include "ssd1306.h"
#include "sdcard.h"
#include "dss_str.h"
#include "gps.h"
#include "rmt.h"
//#include "oled.h"
#include "control.h"
#include "nvs.h"
#include "adcvol.h"
#include "nonadc.h"
#include "constchar.h"
#include "ads1220.h"
#include "OTA.h"


#define LED1 33
#define LED2 34

// LED feedback effects for RMT commands
typedef enum {
	LEDE_NONE = 0,
	LEDE_KNOWN_OK = 1,   // known command enqueued successfully
	LEDE_KNOWN_FAIL = 2, // known command enqueue failed
	LEDE_UNKNOWN = 3 ,    // unknown command received
	LED_both_blink = 4,
	LED1_triple_blink = 5,
	LED2_triple_blink = 6,
	LED2_fast_triple_blink = 7,
	LED1_fast_triple_blink = 8
} led_effect_t;

void LED_module_init();
void LED_trigger_effect(led_effect_t effect);

#endif