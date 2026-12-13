#ifndef _ADS1220_H_
#define _ADS1220_H_

#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "esp_err.h"
#include "net_utils_ls.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "soc/soc_caps.h"
#include "esp_log.h"
#include "dss_str.h"
#include "constchar.h"
#include "nvs.h"

#define ADS1220_SPI_HOST      SPI2_HOST   // ESP32 默认 SPI2
#define ADS1220_MISO_PIN      12
#define ADS1220_MOSI_PIN      11
#define ADS1220_SCLK_PIN      13
#define ADS1220_CS_PIN        14
#define ADS1220_DRDY_PIN      47           // 数据就绪信号

// ADS1220 指令
#define ADS1220_CMD_RESET     0x06
#define ADS1220_CMD_START     0x08
#define ADS1220_CMD_POWERDOWN 0x02
#define ADS1220_CMD_RDATA     0x10          //0001 0000
#define ADS1220_CMD_RREG      0x21          //0010 0000 //0010 0001
#define ADS1220_CMD_WREG      0x40


//GAIN
typedef enum{
    ADS1220_GAIN_1 = 0,
    ADS1220_GAIN_2,
    ADS1220_GAIN_4,
    ADS1220_GAIN_8,
    ADS1220_GAIN_16,
    ADS1220_GAIN_32,
    ADS1220_GAIN_64,
    ADS1220_GAIN_128,
}ads_1220_gain;

//DR,前者为正常模式，后者为turbo模式
typedef enum{
    ADS1220_DR_20_40 = 0,
    ADS1220_DR_45_90,
    ADS1220_DR_90_180,
    ADS1220_DR_175_350,
    ADS1220_DR_330_660,
    ADS1220_DR_600_1200,
    ADS1220_DR_1000_2000,
}ads_1220_dr;

#define ADS1220_GAIN_1      0x00
#define ADS1220_GAIN_2      0x02
#define ADS1220_GAIN_4      0x04
#define ADS1220_GAIN_8      0x06
#define ADS1220_GAIN_16     0x08
#define ADS1220_GAIN_32     0x0A
#define ADS1220_GAIN_64     0x0C
#define ADS1220_GAIN_128    0x0E




void ss_1220_task(void *arg);
esp_err_t ads1220_buffer_init();
esp_err_t ads1220_spi_init();
void reset_1220();
void set_1220_ss();
void start_1220();
void ss_1220_test_init();
int32_t ads1220_read_data();
esp_err_t ads1220_init();
void set_1220(ads_1220_gain gain, ads_1220_dr dr);

void read_one_data();
void ads1220_single_sample_once(void);


void ads1220_buffer_deinit();

void ads1220_stop_sample();
void ads1220_start_sample();
/* Synchronous hardware state, independent of queued system-state events. */
bool ads1220_is_sampling(void);
/* Drop pending calibration samples and mark the offset as invalid. */
void ads1220_calibration_invalidate(void);
/* Recollect a mean after a reference change; preserve initial full calibration. */
void ads1220_request_stage2_calibration(void);
void change_sample_rate(uint64_t para);
/* First 100 successful samples after calibration and a 100 ms settling delay.
 * Returns INVALID_STATE before calibration/stopped, NOT_FOUND while collecting. */
esp_err_t ads1220_get_average_result(int64_t *out_average);
void check_hour(uint64_t d_time_stamp_t);

#endif
