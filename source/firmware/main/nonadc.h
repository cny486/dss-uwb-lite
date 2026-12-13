#ifndef _NONADC_H_
#define _NONADC_H_

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include "esp_timer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "driver/gpio.h"
#include "idf_compat_timer.h"
#include <inttypes.h>
#include "esp_timer.h"
#include "esp_task_wdt.h"
#include "sdcard.h"
#include "dss_str.h"
#include "constchar.h"
#include "net_utils_ls.h"

#define PI 3.14159265358979323846
#define FREQ 100       // 固定正弦波频率 100Hz
#define AMPLITUDE 1500 // 振幅范围 -1500 ~ +1500

//------------------//
//-----e2e常量-----//
//-----------------//
extern const char DATA_header[];
extern const char FILE_header[];
extern const char STA_header[];

extern const char command_WIFI[];
extern const char command_TCP[];
extern const char command_DATA[];
extern const char command_FILE[];
extern const char command_RM[];
extern const char command_GPS[];
extern const char command_STA[];
extern const char command_STAG[];
extern const char command_UUID[];
extern const char command_ADS[];
extern const char command_SR[];
extern const char command_GAIN[];
extern const char command_SLEP[];
extern const char command_REC[];
extern const char command_BAT[];
extern const char command_NTP[];
extern const char command_REQ[];

extern const char command_LON[];      // {LON}
extern const char command_LAT[];      // {LAT}
extern const char command_TF[];       // {TF}
extern const char command_PPS[];      // {PPS}
extern const char command_TIME[];     // {TIME}


extern const char EAT_ender[];         // {EAT}
extern const char EBD_ender[];         // {EBD}
extern const char EFI_ender[];         // {EFI}
extern const char EOF_ender[];         // {EOF}
extern const char EST_ender[];         // {EST}
extern const char EOU_ender[];


#endif

void init_2_buffer();
void fill_buffer();
void send_fake_info_task(void *arg);