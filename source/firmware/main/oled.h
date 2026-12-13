//#include "ssd1306.h"
//#include "driver/gpio.h"
#ifndef _OLED_H_
#define _OLED_H_

#include "ssd1306.h"

#include "dss_str.h"
#include <string.h>
#include <stdio.h>  

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"

#include "esp_system.h"

#include "esp_event.h"
#include "esp_log.h"


#include "driver/gpio.h"
#include "esp_timer.h"
#include <soc/timer_group_struct.h>
#include "constchar.h"

#define I2C_BUS_PORT  1 //i2c总线

#define LCD_PIXEL_CLOCK_HZ    (400 * 1000)
#define PIN_NUM_SDA           6
#define PIN_NUM_SCL           5
#define PIN_NUM_RST           -1
#define I2C_HW_ADDR           0x3C
#define LV_DISP_ROT_NONE      0

bool oled_ssd1306_init();

void ssd1306_print_dev_info();

void show_init_info();

void oled_module_init();

#endif 

//这种纯调包函数感觉没什么