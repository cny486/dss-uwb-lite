#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h> 
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "driver/gpio.h"
#include "esp_timer.h"

#include <time.h>
#include <sys/time.h>

#include "esp_types.h"
#include "esp_event.h"
#include "esp_err.h"
#include "driver/uart.h"

#include "rmt.h"
#define GPS_MAX_SATELLITES_IN_USE (12)
#define GPS_MAX_SATELLITES_IN_VIEW (16)

#define NMEA_PARSER_RUNTIME_BUFFER_SIZE (NMEA_PARSER_RING_BUFFER_SIZE / 2)
#define NMEA_MAX_STATEMENT_ITEM_LENGTH (16)
#define NMEA_EVENT_LOOP_QUEUE_SIZE (16)

//接口设置
#define NMEA_PARSER_UART_RXD 18
#define NMEA_PARSER_UART_TXD 17
#define PPS_GPIO  4

//解析设置
#define NMEA_PARSER_RING_BUFFER_SIZE (1024)
#define NMEA_PARSER_TASK_STACK_SIZE (4096)
#define NMEA_PARSER_TASK_PRIORITY (10)

//解析内容设置,默认只解析rmc语句
#define CONFIG_NMEA_STATEMENT_GGA (false)
#define CONFIG_NMEA_STATEMENT_GSA (false)
#define CONFIG_NMEA_STATEMENT_GSV (false)
#define CONFIG_NMEA_STATEMENT_RMC (true)
#define CONFIG_NMEA_STATEMENT_GLL (false)
#define CONFIG_NMEA_STATEMENT_VTG (false)

//事件声明
ESP_EVENT_DECLARE_BASE(ESP_NMEA_EVENT);

//fix type
typedef enum {
    GPS_FIX_INVALID, /*!< Not fixed */
    GPS_FIX_GPS,     /*!< GPS */
    GPS_FIX_DGPS,    /*!< Differential GPS */
} gps_fix_t;

//fix mode
typedef enum {
    GPS_MODE_INVALID = 1, /*!< Not fixed */
    GPS_MODE_2D,          /*!< 2D GPS */
    GPS_MODE_3D           /*!< 3D GPS */
} gps_fix_mode_t;

//卫星信息
typedef struct {
    uint8_t num;       /*!< Satellite number */
    uint8_t elevation; /*!< Satellite elevation */
    uint16_t azimuth;  /*!< Satellite azimuth */
    uint8_t snr;       /*!< Satellite signal noise ratio */
} gps_satellite_t;

//时间结构体（time）
typedef struct {
    uint8_t hour;      /*!< Hour */
    uint8_t minute;    /*!< Minute */
    uint8_t second;    /*!< Second */
    uint16_t thousand; /*!< Thousand */
} gps_time_t;

//时间结构体（date)
typedef struct {
    uint8_t day;   /*!< Day (start from 1) */
    uint8_t month; /*!< Month (start from 1) */
    uint16_t year; /*!< Year (start from 2000) */
} gps_date_t;

//关键字枚举体
typedef enum {
    STATEMENT_UNKNOWN = 0, /*!< Unknown statement */
    STATEMENT_GGA,         /*!< GGA */
    STATEMENT_GSA,         /*!< GSA */
    STATEMENT_RMC,         /*!< RMC */
    STATEMENT_GSV,         /*!< GSV */
    STATEMENT_GLL,         /*!< GLL */
    STATEMENT_VTG          /*!< VTG */
} nmea_statement_t;

//object
typedef struct {
    float latitude;                                                /*!< Latitude (degrees) */
    float longitude;                                               /*!< Longitude (degrees) */
    float altitude;                                                /*!< Altitude (meters) */
    gps_fix_t fix;                                                 /*!< Fix status */
    uint8_t sats_in_use;                                           /*!< Number of satellites in use */
    gps_time_t tim;                                                /*!< time in UTC */
    gps_fix_mode_t fix_mode;                                       /*!< Fix mode */
    uint8_t sats_id_in_use[GPS_MAX_SATELLITES_IN_USE];             /*!< ID list of satellite in use */
    float dop_h;                                                   /*!< Horizontal dilution of precision */
    float dop_p;                                                   /*!< Position dilution of precision  */
    float dop_v;                                                   /*!< Vertical dilution of precision  */
    uint8_t sats_in_view;                                          /*!< Number of satellites in view */
    gps_satellite_t sats_desc_in_view[GPS_MAX_SATELLITES_IN_VIEW]; /*!< Information of satellites in view */
    gps_date_t date;                                               /*!< Fix date */
    bool valid;                                                    /*!< GPS validity */
    float speed;                                                   /*!< Ground speed, unit: m/s */
    float cog;                                                     /*!< Course over ground */
    float variation;                                               /*!< Magnetic variation */
} gps_t;

//解析器设置。包括波特率，接口号，以及一些具体的信号参数
typedef struct {
    struct {
        uart_port_t uart_port;        /*!< UART port number */
        uint32_t rx_pin;              /*!< UART Rx Pin number */
        uint32_t baud_rate;           /*!< UART baud rate */
        uart_word_length_t data_bits; /*!< UART data bits length */
        uart_parity_t parity;         /*!< UART parity */
        uart_stop_bits_t stop_bits;   /*!< UART stop bits length */
        uint32_t event_queue_size;    /*!< UART event queue size */
    } uart;                           /*!< UART specific configuration */
} nmea_parser_config_t;


//显示GPS信息
typedef void *nmea_parser_handle_t;

extern char gps_info_time[512];

extern char gps_info_loc[512];


//PPS对时
//用于逻辑判断
//extern volatile bool pps_valid;
//extern volatile bool utc_valid;

extern int64_t pps_arrival_time_us;

extern gps_time_t lastest_utc_time;
extern gps_date_t lastest_utc_date;

extern int64_t delay_time_us;

extern SemaphoreHandle_t pps_semaphore;


//默认解析设置
#define NMEA_PARSER_CONFIG_DEFAULT()              \
    {                                             \
        .uart = {                                 \
            .uart_port = UART_NUM_1,              \
            .rx_pin = NMEA_PARSER_UART_RXD,       \
            .baud_rate = 9600,                  \
            .data_bits = UART_DATA_8_BITS,        \
            .parity = UART_PARITY_DISABLE,        \
            .stop_bits = UART_STOP_BITS_1,        \
            .event_queue_size = 16                \
        }                                         \
    }


typedef enum {
    GPS_UPDATE, /*!< GPS information has been updated */
    GPS_UNKNOWN /*!< Unknown statements detected */
} nmea_event_id_t;

nmea_parser_handle_t nmea_parser_init(const nmea_parser_config_t *config);

esp_err_t nmea_parser_deinit(nmea_parser_handle_t nmea_hdl);

esp_err_t nmea_parser_add_handler(nmea_parser_handle_t nmea_hdl, esp_event_handler_t event_handler, void *handler_args);

esp_err_t nmea_parser_remove_handler(nmea_parser_handle_t nmea_hdl, esp_event_handler_t event_handler);


void GPS_info_task(void *Para_GPS);

esp_err_t pps_gpio_init(void);

void pps_isr_handler(void* arg);

void PPS_set_time_task(void* arg);

void gps_init();
void gps_deinit();

#ifdef __cplusplus
}
#endif
