//基本照搬例程
//稍微修改使其更新GPS合法信息至全局系统结构体
//这低能写这么复杂干鸡毛，就不能写的简明一点吗

#include "gps.h"
#include "system_state.h"
#include "dss_str.h"
#include "LED.h"
#include "sync_test.h"

ESP_EVENT_DEFINE_BASE(ESP_NMEA_EVENT);

static const char *GPS_TAG = "nmea_parser";

#define GPS_PPS_PAIR_MAX_AGE_US 900000LL
#define GPS_UART_RECOVERY_US 8000000LL
static portMUX_TYPE s_pps_lock = portMUX_INITIALIZER_UNLOCKED;


extern int64_t time_offset;
extern int64_t last_pps_time;
extern int32_t last_pps_flag;
//主结构体
typedef struct {
    uint8_t item_pos;                              /*!< Current position in item */
    uint8_t item_num;                              /*!< Current item number */
    uint8_t asterisk;                              /*!< Asterisk detected flag */
    uint8_t crc;                                   /*!< Calculated CRC value */
    uint8_t parsed_statement;                      /*!< OR'd of statements that have been parsed */
    uint8_t sat_num;                               /*!< Satellite number */
    uint8_t sat_count;                             /*!< Satellite count */
    uint8_t cur_statement;                         /*!< Current statement ID */
    uint32_t all_statements;                       /*!< All statements mask */
    char item_str[NMEA_MAX_STATEMENT_ITEM_LENGTH]; /*!< Current item */
    gps_t parent;                                  /*!< Parent class */
    uart_port_t uart_port;                         /*!< Uart port number */
    uint8_t *buffer;                               /*!< Runtime buffer */
    esp_event_loop_handle_t event_loop_hdl;        /*!< Event loop handle */
    TaskHandle_t tsk_hdl;                          /*!< NMEA Parser task handle */
    QueueHandle_t event_queue;                     /*!< UART event queue handle */
    size_t line_length;
    bool collecting_line;
    uint32_t baud_rate;
    int64_t last_rmc_us;
    int64_t probe_started_us;
    int64_t last_pair_utc_us;
} esp_gps_t;

typedef struct {
    gps_t gps;
    int64_t received_us;
} gps_update_event_t;

//----------------------------------------------------------------------------------------------------------------------------------------------------------------------//
//--------------------------------------------------------------------------pps对时部分----------------------------------------------------------------------------------//
//----------------------------------------------------------------------------------------------------------------------------------------------------------------------//

/**
 * @brief  从 esp_gps_t 结构体读取时间并返回微秒级 UTC 时间戳
 * @param  gps: 指向已解析好的 GPS 结构体
 * @return 返回 UTC 时间戳（单位：微秒），若无效返回 0
 */
int64_t gps_get_timestamp_us(const gps_t *gps)
{
    static const uint8_t month_days[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    if (!gps || gps->date.year == 0 || gps->date.year > 99 ||
        gps->date.month < 1 || gps->date.month > 12 || gps->date.day < 1 ||
        gps->tim.hour >= 24 || gps->tim.minute >= 60 || gps->tim.second >= 60 ||
        gps->tim.thousand >= 1000) return 0;
    int year = 2000 + gps->date.year;
    bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    unsigned limit = month_days[gps->date.month - 1] + (gps->date.month == 2 && leap);
    if (gps->date.day > limit) return 0;
    /* Convert UTC directly, independently of the process TZ/mktime setting. */
    int64_t days = 0;
    for (int y = 1970; y < year; ++y)
        days += 365 + (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));
    for (int m = 1; m < gps->date.month; ++m)
        days += month_days[m - 1] + (m == 2 && leap);
    days += gps->date.day - 1;
    return (((days * 24 + gps->tim.hour) * 60 + gps->tim.minute) * 60 +
            gps->tim.second) * 1000000LL + gps->tim.thousand * 1000LL;
}

//pps对时
volatile bool gps_pps_valid = false;
volatile bool utc_valid = false;
int64_t pps_arrival_time_us = 0;
int64_t delay_time_us = 0;
SemaphoreHandle_t pps_semaphore;
gps_time_t lastest_utc_time;
gps_date_t lastest_utc_date;

//pps引脚初始化
esp_err_t pps_gpio_init(void) {
   static bool initialized = false;
   gpio_config_t io_conf = {
       .intr_type = GPIO_INTR_POSEDGE,
       .mode = GPIO_MODE_INPUT,
       .pin_bit_mask = 1ULL << PPS_GPIO,
       .pull_up_en = 1,
   };
   if (!initialized) {
       esp_err_t err = gpio_config(&io_conf);
       if (err != ESP_OK) return err;
       err = gpio_isr_handler_add(PPS_GPIO, pps_isr_handler, NULL);
       if (err != ESP_OK) return err;
       initialized = true;
   }
   return gpio_intr_enable(PPS_GPIO);

}

//PPS上升沿触发中断函数
//总而言之，这个中断要进行哪些操作
void IRAM_ATTR pps_isr_handler(void* arg) {
   int64_t arrival_us = esp_timer_get_time();
   sync_test_capture_from_isr(arrival_us);
   /* In SYNC_TEST the edge is diagnostic only. */
   if (!system_state_is_gps_initialized_from_isr()) {
       return;
   }
   portENTER_CRITICAL_ISR(&s_pps_lock);
   pps_arrival_time_us = arrival_us;
   gps_pps_valid = true;
   portEXIT_CRITICAL_ISR(&s_pps_lock);
   system_state_gps_pps_from_isr();
   /* An edge alone is not an absolute clock. Publish PPS_VALID after RMC pairing. */

}

/*

//定义RMC解析完毕后提取时间并true标志,此函数放在解析函数后
void on_rmc_parsed(esp_gps_t * esp_gps) {
   int64_t now_time_us = esp_timer_get_time();
   //ESP_LOGI(GPS_TAG, "RMC parsed, time: %lld us", now_time_us);
   delay_time_us = now_time_us - pps_arrival_time_us;

   lastest_utc_time = esp_gps->parent.tim;
   lastest_utc_time.thousand += delay_time_us/1000;
   lastest_utc_date = esp_gps->parent.date;
   utc_valid = true;
   if (pps_valid) {
       xSemaphoreGive(pps_semaphore);  // 条件满足，解除阻塞
   }
}
*/
//对时函数，将utc时间转化为时间戳，同步给系统
void update_system_time_from_utc(gps_time_t *tim,gps_date_t *date)
{
   printf("UTC_us:%lld\n", (long long)tim->thousand);
   struct tm tm_time = {
       .tm_year = 2000 + date->year - 1900,  // tm_year = 年份 - 1900
       .tm_mon  = date->month - 1,           // tm_mon  = 月份 [0-11]
       .tm_mday = date->day,
       .tm_hour = tim->hour,
       .tm_min  = tim->minute,
       .tm_sec  = tim->second,
   };

   time_t t = mktime(&tm_time); // 转换为 time_t 秒数
   if (t == -1) {
       ESP_LOGE("settime", "Invalid UTC time for system update.");
       return;
   }

   struct timeval tv = {
       .tv_sec = t,
       .tv_usec = tim->thousand < 1000 ? tim->thousand * 1000 : 999000,
   };

   settimeofday(&tv, NULL); // 设置系统时间
   
   struct timeval now;
   gettimeofday(&now,NULL); 
   printf("Current timestamp: %lld.%06ld\n", (long long)now.tv_sec, (long)now.tv_usec);//看看时间是否更新

   ESP_LOGI("settime", "System time updated to: %04d-%02d-%02d %02d:%02d:%02d.%06ld/delaytime: %lld us",
       date->year + 2000, date->month, date->day,
       tim->hour, tim->minute, tim->second, (long)tv.tv_usec,
       delay_time_us);
}

/*
void PPS_set_time_task(void* arg) {
   pps_semaphore = xSemaphoreCreateBinary();
   if (pps_semaphore == NULL) {
       ESP_LOGE("init", "Failed to create PPS semaphore");
   }
   ESP_LOGI("settime","waiting for PPS signal & UTC time");
   while (1) {
       // 阻塞等待 PPS 信号，调用中获得了xSemaphoreGiveFromISR(pps_semaphore, NULL)才会取消阻塞
       if (xSemaphoreTake(pps_semaphore, portMAX_DELAY) == pdTRUE) {
           // PPS 到来，执行对时
           if (pps_valid && utc_valid) {
               update_system_time_from_utc(&lastest_utc_time, &lastest_utc_date);  // settimeofday()
               pps_valid = false;
               utc_valid = false;
           }
       }
   }
}

*/

//-----------------------------------------------------------------------------------------------------------------------------------------------------------------------------//
//--------------------------------------------------------------------解析语句部分----------------------------------------------------------------------------------------------//
//-----------------------------------------------------------------------------------------------------------------------------------------------------------------------------//
static float parse_lat_long(esp_gps_t *esp_gps)
{
    float ll = strtof(esp_gps->item_str, NULL);
    if (!isfinite(ll) || ll < 0 || ll > 18000) return 0;
    int deg = ((int)ll) / 100;
    float min = ll - (deg * 100);
    ll = deg + min / 60.0f;
    return ll;
}

static inline uint8_t convert_two_digit2number(const char *digit_char)
{
    return 10 * (digit_char[0] - '0') + (digit_char[1] - '0');
}

static bool decimal_digits(const char *text, size_t count)
{
    for (size_t i = 0; i < count; ++i)
        if (text[i] < '0' || text[i] > '9') return false;
    return true;
}


static void parse_utc_time(esp_gps_t *esp_gps)
{
    const char *text = esp_gps->item_str;
    size_t length = strlen(text);
    esp_gps->parent.tim = (gps_time_t){ .hour = UINT8_MAX };
    if (length < 6 || !decimal_digits(text, 6)) return;
    uint16_t fraction = 0;
    if (length > 6) {
        if (text[6] != '.' || length == 7 || !decimal_digits(text + 7, length - 7)) return;
        /* Normalize .1/.12/.123456 to milliseconds rather than interpreting all digits. */
        for (size_t i = 0; i < 3; ++i)
            fraction = fraction * 10 + (7 + i < length ? text[7 + i] - '0' : 0);
    }
    esp_gps->parent.tim.hour = convert_two_digit2number(esp_gps->item_str + 0);
    esp_gps->parent.tim.minute = convert_two_digit2number(esp_gps->item_str + 2);
    esp_gps->parent.tim.second = convert_two_digit2number(esp_gps->item_str + 4);
    esp_gps->parent.tim.thousand = fraction;
}

//解析GGA字段
#if CONFIG_NMEA_STATEMENT_GGA

static void parse_gga(esp_gps_t *esp_gps)
{
    /* Process GGA statement */
    switch (esp_gps->item_num) {
    case 1: /* Process UTC time */
        parse_utc_time(esp_gps);
        break;
    case 2: /* Latitude */
        esp_gps->parent.latitude = parse_lat_long(esp_gps);
        break;
    case 3: /* Latitude north(1)/south(-1) information */
        if (esp_gps->item_str[0] == 'S' || esp_gps->item_str[0] == 's') {
            esp_gps->parent.latitude *= -1;
        }
        break;
    case 4: /* Longitude */
        esp_gps->parent.longitude = parse_lat_long(esp_gps);
        break;
    case 5: /* Longitude east(1)/west(-1) information */
        if (esp_gps->item_str[0] == 'W' || esp_gps->item_str[0] == 'w') {
            esp_gps->parent.longitude *= -1;
        }
        break;
    case 6: /* Fix status */
        esp_gps->parent.fix = (gps_fix_t)strtol(esp_gps->item_str, NULL, 10);
        break;
    case 7: /* Satellites in use */
        esp_gps->parent.sats_in_use = (uint8_t)strtol(esp_gps->item_str, NULL, 10);
        break;
    case 8: /* HDOP */
        esp_gps->parent.dop_h = strtof(esp_gps->item_str, NULL);
        break;
    case 9: /* Altitude */
        esp_gps->parent.altitude = strtof(esp_gps->item_str, NULL);
        break;
    case 11: /* Altitude above ellipsoid */
        esp_gps->parent.altitude += strtof(esp_gps->item_str, NULL);
        break;
    default:
        break;
    }
}
#endif

//解析GSA字段
#if CONFIG_NMEA_STATEMENT_GSA

static void parse_gsa(esp_gps_t *esp_gps)
{
    /* Process GSA statement */
    switch (esp_gps->item_num) {
    case 2: /* Process fix mode */
        esp_gps->parent.fix_mode = (gps_fix_mode_t)strtol(esp_gps->item_str, NULL, 10);
        break;
    case 15: /* Process PDOP */
        esp_gps->parent.dop_p = strtof(esp_gps->item_str, NULL);
        break;
    case 16: /* Process HDOP */
        esp_gps->parent.dop_h = strtof(esp_gps->item_str, NULL);
        break;
    case 17: /* Process VDOP */
        esp_gps->parent.dop_v = strtof(esp_gps->item_str, NULL);
        break;
    default:
        /* Parse satellite IDs */
        if (esp_gps->item_num >= 3 && esp_gps->item_num <= 14) {
            esp_gps->parent.sats_id_in_use[esp_gps->item_num - 3] = (uint8_t)strtol(esp_gps->item_str, NULL, 10);
        }
        break;
    }
}
#endif

//解析GSV字段
#if CONFIG_NMEA_STATEMENT_GSV

static void parse_gsv(esp_gps_t *esp_gps)
{
    /* Process GSV statement */
    switch (esp_gps->item_num) {
    case 1: /* total GSV numbers */
        esp_gps->sat_count = (uint8_t)strtol(esp_gps->item_str, NULL, 10);
        break;
    case 2: /* Current GSV statement number */
        esp_gps->sat_num = (uint8_t)strtol(esp_gps->item_str, NULL, 10);
        break;
    case 3: /* Process satellites in view */
        esp_gps->parent.sats_in_view = (uint8_t)strtol(esp_gps->item_str, NULL, 10);
        break;
    default:
        if (esp_gps->item_num >= 4 && esp_gps->item_num <= 19) {
            uint8_t item_num = esp_gps->item_num - 4; /* Normalize item number from 4-19 to 0-15 */
            uint8_t index;
            uint32_t value;
            index = 4 * (esp_gps->sat_num - 1) + item_num / 4; /* Get array index */
            if (index < GPS_MAX_SATELLITES_IN_VIEW) {
                value = strtol(esp_gps->item_str, NULL, 10);
                switch (item_num % 4) {
                case 0:
                    esp_gps->parent.sats_desc_in_view[index].num = (uint8_t)value;
                    break;
                case 1:
                    esp_gps->parent.sats_desc_in_view[index].elevation = (uint8_t)value;
                    break;
                case 2:
                    esp_gps->parent.sats_desc_in_view[index].azimuth = (uint16_t)value;
                    break;
                case 3:
                    esp_gps->parent.sats_desc_in_view[index].snr = (uint8_t)value;
                    break;
                default:
                    break;
                }
            }
        }
        break;
    }
}
#endif

//解析RMC字段
#if CONFIG_NMEA_STATEMENT_RMC

static void parse_rmc(esp_gps_t *esp_gps)
{
    /* Process GPRMC statement */
    switch (esp_gps->item_num) {
    case 1:/* Process UTC time */
        parse_utc_time(esp_gps);
        break;
    case 2: /* Process valid status */
        esp_gps->parent.valid = (strcmp(esp_gps->item_str, "A") == 0);
        break;
    case 3:/* Latitude */
        esp_gps->parent.latitude = parse_lat_long(esp_gps);
        break;
    case 4: /* Latitude north(1)/south(-1) information */
        if (esp_gps->item_str[0] == 'S' || esp_gps->item_str[0] == 's') {
            esp_gps->parent.latitude *= -1;
        }
        break;
    case 5: /* Longitude */
        esp_gps->parent.longitude = parse_lat_long(esp_gps);
        break;
    case 6: /* Longitude east(1)/west(-1) information */
        if (esp_gps->item_str[0] == 'W' || esp_gps->item_str[0] == 'w') {
            esp_gps->parent.longitude *= -1;
        }
        break;
    case 7: /* Process ground speed in unit m/s */
        esp_gps->parent.speed = strtof(esp_gps->item_str, NULL) * 0.514444;
        break;
    case 8: /* Process true course over ground */
        esp_gps->parent.cog = strtof(esp_gps->item_str, NULL);
        break;
    case 9: /* Process date */
        if (strlen(esp_gps->item_str) != 6 || !decimal_digits(esp_gps->item_str, 6)) break;
        esp_gps->parent.date.day = convert_two_digit2number(esp_gps->item_str + 0);
        esp_gps->parent.date.month = convert_two_digit2number(esp_gps->item_str + 2);
        esp_gps->parent.date.year = convert_two_digit2number(esp_gps->item_str + 4);
        break;
    case 10: /* Process magnetic variation */
        esp_gps->parent.variation = strtof(esp_gps->item_str, NULL);
        break;
    default:
        break;
    }
}
#endif

//解析GLL字段
#if CONFIG_NMEA_STATEMENT_GLL

static void parse_gll(esp_gps_t *esp_gps)
{
    /* Process GPGLL statement */
    switch (esp_gps->item_num) {
    case 1:/* Latitude */
        esp_gps->parent.latitude = parse_lat_long(esp_gps);
        break;
    case 2: /* Latitude north(1)/south(-1) information */
        if (esp_gps->item_str[0] == 'S' || esp_gps->item_str[0] == 's') {
            esp_gps->parent.latitude *= -1;
        }
        break;
    case 3: /* Longitude */
        esp_gps->parent.longitude = parse_lat_long(esp_gps);
        break;
    case 4: /* Longitude east(1)/west(-1) information */
        if (esp_gps->item_str[0] == 'W' || esp_gps->item_str[0] == 'w') {
            esp_gps->parent.longitude *= -1;
        }
        break;
    case 5:/* Process UTC time */
        parse_utc_time(esp_gps);
        break;
    case 6: /* Process valid status */
        esp_gps->parent.valid = (esp_gps->item_str[0] == 'A');
        break;
    default:
        break;
    }
}
#endif

//解析VTG字段
#if CONFIG_NMEA_STATEMENT_VTG

static void parse_vtg(esp_gps_t *esp_gps)
{
    /* Process GPVGT statement */
    switch (esp_gps->item_num) {
    case 1: /* Process true course over ground */
        esp_gps->parent.cog = strtof(esp_gps->item_str, NULL);
        break;
    case 3:/* Process magnetic variation */
        esp_gps->parent.variation = strtof(esp_gps->item_str, NULL);
        break;
    case 5:/* Process ground speed in unit m/s */
        esp_gps->parent.speed = strtof(esp_gps->item_str, NULL) * 0.514444;//knots to m/s
        break;
    case 7:/* Process ground speed in unit m/s */
        esp_gps->parent.speed = strtof(esp_gps->item_str, NULL) / 3.6;//km/h to m/s
        break;
    default:
        break;
    }
}
#endif

//判断语句并调用相应的解析函数
static esp_err_t parse_item(esp_gps_t *esp_gps)
{
    esp_err_t err = ESP_OK;
    /* start of a statement */
    if (esp_gps->item_num == 0 && esp_gps->item_str[0] == '$') {
        if (0) {
        }
#if CONFIG_NMEA_STATEMENT_GGA
        else if (strstr(esp_gps->item_str, "GGA")) {
            esp_gps->cur_statement = STATEMENT_GGA;
        }
#endif
#if CONFIG_NMEA_STATEMENT_GSA
        else if (strstr(esp_gps->item_str, "GSA")) {
            esp_gps->cur_statement = STATEMENT_GSA;
        }
#endif
#if CONFIG_NMEA_STATEMENT_RMC
        else if (strstr(esp_gps->item_str, "RMC")) {
            esp_gps->cur_statement = STATEMENT_RMC;
        }
#endif
#if CONFIG_NMEA_STATEMENT_GSV
        else if (strstr(esp_gps->item_str, "GSV")) {
            esp_gps->cur_statement = STATEMENT_GSV;
        }
#endif
#if CONFIG_NMEA_STATEMENT_GLL
        else if (strstr(esp_gps->item_str, "GLL")) {
            esp_gps->cur_statement = STATEMENT_GLL;
        }
#endif
#if CONFIG_NMEA_STATEMENT_VTG
        else if (strstr(esp_gps->item_str, "VTG")) {
            esp_gps->cur_statement = STATEMENT_VTG;
        }
#endif
        else {
            esp_gps->cur_statement = STATEMENT_UNKNOWN;
        }
        goto out;
    }
    /* Parse each item, depend on the type of the statement */
    if (esp_gps->cur_statement == STATEMENT_UNKNOWN) {
        goto out;
    }
#if CONFIG_NMEA_STATEMENT_GGA
    else if (esp_gps->cur_statement == STATEMENT_GGA) {
        parse_gga(esp_gps);
    }
#endif
#if CONFIG_NMEA_STATEMENT_GSA
    else if (esp_gps->cur_statement == STATEMENT_GSA) {
        parse_gsa(esp_gps);
    }
#endif
#if CONFIG_NMEA_STATEMENT_GSV
    else if (esp_gps->cur_statement == STATEMENT_GSV) {
        parse_gsv(esp_gps);
    }
#endif
#if CONFIG_NMEA_STATEMENT_RMC
    else if (esp_gps->cur_statement == STATEMENT_RMC) {
        parse_rmc(esp_gps);//gacha-----------------------------------------------------------------------------------------------------------解析RMC语句并将时间存入全局变量latest_utc_time中
        //on_rmc_parsed(esp_gps);

    }
#endif
#if CONFIG_NMEA_STATEMENT_GLL
    else if (esp_gps->cur_statement == STATEMENT_GLL) {
        parse_gll(esp_gps);
    }
#endif
#if CONFIG_NMEA_STATEMENT_VTG
    else if (esp_gps->cur_statement == STATEMENT_VTG) {
        parse_vtg(esp_gps);
    }
#endif
    else {
        err =  ESP_FAIL;
    }
out:
    return err;
}

//解析整个语句
static int nmea_hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static esp_err_t gps_decode(esp_gps_t *esp_gps, size_t len)
{
    char *line = (char *)esp_gps->buffer;
    if (len < 10 || line[0] != '$' || line[len - 3] != '*') return ESP_ERR_INVALID_RESPONSE;
    int hi = nmea_hex_digit(line[len - 2]);
    int lo = nmea_hex_digit(line[len - 1]);
    if (hi < 0 || lo < 0) return ESP_ERR_INVALID_RESPONSE;
    uint8_t crc = 0;
    for (size_t i = 1; i < len - 3; ++i) crc ^= (uint8_t)line[i];
    if (crc != (uint8_t)((hi << 4) | lo)) return ESP_ERR_INVALID_CRC;
    /* Other NMEA sentences/command acknowledgments never change the RMC snapshot. */
    if (line[6] != ',' || !isalpha((unsigned char)line[1]) ||
        !isalpha((unsigned char)line[2]) || memcmp(line + 3, "RMC", 3) != 0) return ESP_OK;

    line[len - 3] = '\0';
    esp_gps->parent = (gps_t){ .tim.hour = UINT8_MAX };
    esp_gps->item_num = 0;
    esp_gps->cur_statement = STATEMENT_UNKNOWN;
    char *field = line;
    for (;;) {
        char *comma = strchr(field, ',');
        size_t field_len = comma ? (size_t)(comma - field) : strlen(field);
        if (field_len >= sizeof(esp_gps->item_str)) return ESP_ERR_INVALID_SIZE;
        memcpy(esp_gps->item_str, field, field_len);
        esp_gps->item_str[field_len] = '\0';
        if (parse_item(esp_gps) != ESP_OK) return ESP_ERR_INVALID_RESPONSE;
        if (++esp_gps->item_num > 32) return ESP_ERR_INVALID_SIZE;
        if (!comma) break;
        field = comma + 1;
    }
    if (esp_gps->item_num < 10) return ESP_ERR_INVALID_RESPONSE;
    esp_gps->last_rmc_us = esp_timer_get_time();
    if (!system_state_is_gps_initialized()) return ESP_OK;
    gps_update_event_t update = {
        .gps = esp_gps->parent,
        .received_us = esp_gps->last_rmc_us,
    };
    return esp_event_post_to(esp_gps->event_loop_hdl, ESP_NMEA_EVENT, GPS_UPDATE,
                             &update, sizeof(update), 0);
}

static void gps_request_rmc_output(esp_gps_t *esp_gps)
{
    /* Keep the module's baud rate unchanged; a valid RMC confirms the selected rate. */
    static const char command[] = "$PCAS03,0,0,0,0,1,0,0,0*03\r\n";
    int sent = uart_write_bytes(esp_gps->uart_port, command, sizeof(command) - 1);
    esp_err_t err = uart_wait_tx_done(esp_gps->uart_port, pdMS_TO_TICKS(100));
    if (sent != sizeof(command) - 1 || err != ESP_OK)
        ESP_LOGW(GPS_TAG, "RMC output request failed at %lu baud: sent=%d, err=%s",
                 (unsigned long)esp_gps->baud_rate, sent, esp_err_to_name(err));
}

static void gps_recover_uart_if_needed(esp_gps_t *esp_gps)
{
    if (!system_state_is_gps_initialized()) return;
    int64_t now = esp_timer_get_time();
    int64_t reference = esp_gps->last_rmc_us > esp_gps->probe_started_us ?
                        esp_gps->last_rmc_us : esp_gps->probe_started_us;
    if (now - reference < GPS_UART_RECOVERY_US) return;
    uint32_t next_baud = esp_gps->baud_rate == 9600 ? 115200 : 9600;
    esp_gps->probe_started_us = now;
    esp_err_t err = uart_set_baudrate(esp_gps->uart_port, next_baud);
    if (err != ESP_OK) {
        ESP_LOGW(GPS_TAG, "Cannot change GPS UART baud: %s", esp_err_to_name(err));
        return;
    }
    esp_gps->baud_rate = next_baud;
    uart_flush_input(esp_gps->uart_port);
    xQueueReset(esp_gps->event_queue);
    esp_gps->line_length = 0;
    esp_gps->collecting_line = false;
    ESP_LOGW(GPS_TAG, "No checksum-valid RMC for 8 s; probing %lu baud",
             (unsigned long)next_baud);
    gps_request_rmc_output(esp_gps);
}

static void gps_drain_uart(esp_gps_t *esp_gps)
{
    uint8_t bytes[128];
    /* Bound each pass so continuous noise cannot starve other tasks. */
    for (int chunk = 0; chunk < 8; ++chunk) {
        int count = uart_read_bytes(esp_gps->uart_port, bytes, sizeof(bytes), 0);
        if (count <= 0) break;
        for (int i = 0; i < count; ++i) {
            uint8_t c = bytes[i];
            if (c == '$') {
                esp_gps->line_length = 0;
                esp_gps->collecting_line = true;
            } else if (c == '\r' || c == '\n') {
                if (esp_gps->collecting_line) {
                    esp_gps->buffer[esp_gps->line_length] = '\0';
                    (void)gps_decode(esp_gps, esp_gps->line_length);
                    /* Handle each sample promptly; never pair a queued old RMC with a later PPS. */
                    esp_event_loop_run(esp_gps->event_loop_hdl, 0);
                }
                esp_gps->collecting_line = false;
                esp_gps->line_length = 0;
                continue;
            } else if (c < 0x20 || c > 0x7e) {
                esp_gps->collecting_line = false;
            }
            if (!esp_gps->collecting_line) continue;
            if (esp_gps->line_length >= NMEA_PARSER_RUNTIME_BUFFER_SIZE - 1) {
                esp_gps->collecting_line = false;
                esp_gps->line_length = 0;
                continue;
            }
            esp_gps->buffer[esp_gps->line_length++] = c;
        }
        esp_event_loop_run(esp_gps->event_loop_hdl, 0);
    }
}

static void nmea_parser_task_entry(void *arg)
{
    esp_gps_t *esp_gps = (esp_gps_t *)arg;
    uart_event_t event;
    for (;;) {
        if (xQueueReceive(esp_gps->event_queue, &event, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (event.type == UART_FIFO_OVF || event.type == UART_BUFFER_FULL) {
                ESP_LOGW(GPS_TAG, "GPS UART overflow; discarding partial sentence");
                uart_flush_input(esp_gps->uart_port);
                xQueueReset(esp_gps->event_queue);
                esp_gps->line_length = 0;
                esp_gps->collecting_line = false;
            }
        }
        /* Also drain on timeout in case an overflow dropped a UART_DATA event. */
        gps_drain_uart(esp_gps);
        gps_recover_uart_if_needed(esp_gps);
        vTaskDelay(1);
    }
}

nmea_parser_handle_t nmea_parser_init(const nmea_parser_config_t *config)
{
    if (config == NULL) return NULL;
    esp_gps_t *esp_gps = calloc(1, sizeof(esp_gps_t));
    if (!esp_gps) {
        ESP_LOGE(GPS_TAG, "calloc memory for esp_fps failed");
        goto err_gps;
    }
    esp_gps->buffer = calloc(1, NMEA_PARSER_RUNTIME_BUFFER_SIZE);
    if (!esp_gps->buffer) {
        ESP_LOGE(GPS_TAG, "calloc memory for runtime buffer failed");
        goto err_buffer;
    }

    esp_gps->all_statements |= (1 << STATEMENT_RMC);

    /* Set attributes */
    esp_gps->uart_port = config->uart.uart_port;
    esp_gps->baud_rate = config->uart.baud_rate;
    esp_gps->probe_started_us = esp_timer_get_time();
    esp_gps->all_statements &= 0xFE;
    /* Install UART friver */
    uart_config_t uart_config = {
        .baud_rate = config->uart.baud_rate,
        .data_bits = config->uart.data_bits,
        .parity = config->uart.parity,
        .stop_bits = config->uart.stop_bits,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    if (uart_driver_install(esp_gps->uart_port, NMEA_PARSER_RING_BUFFER_SIZE, 0,
                            config->uart.event_queue_size, &esp_gps->event_queue, 0) != ESP_OK) {
        ESP_LOGE(GPS_TAG, "install uart driver failed");
        goto err_buffer;
    }
    if (uart_param_config(esp_gps->uart_port, &uart_config) != ESP_OK) {
        ESP_LOGE(GPS_TAG, "config uart parameter failed");
        goto err_uart_config;
    }
    if (uart_set_pin(esp_gps->uart_port, NMEA_PARSER_UART_TXD, config->uart.rx_pin,
                     UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE) != ESP_OK) {
        ESP_LOGE(GPS_TAG, "config uart gpio failed");
        goto err_uart_config;
    }


    gps_request_rmc_output(esp_gps);
    /* Create Event loop */
    esp_event_loop_args_t loop_args = {
        .queue_size = NMEA_EVENT_LOOP_QUEUE_SIZE,
        .task_name = NULL
    };
    if (esp_event_loop_create(&loop_args, &esp_gps->event_loop_hdl) != ESP_OK) {
        ESP_LOGE(GPS_TAG, "create event loop failed");
        goto err_eloop;
    }
    /* Create NMEA Parser task */
    BaseType_t err = xTaskCreate(
                         nmea_parser_task_entry,
                         "nmea_parser",
                         NMEA_PARSER_TASK_STACK_SIZE,
                         esp_gps,
                         NMEA_PARSER_TASK_PRIORITY,
                         &esp_gps->tsk_hdl);
    if (err != pdTRUE) {
        ESP_LOGE(GPS_TAG, "create NMEA Parser task failed");
        goto err_task_create;
    }
    ESP_LOGI(GPS_TAG, "NMEA Parser init OK");
    return esp_gps;
    /*Error Handling*/
err_task_create:
    esp_event_loop_delete(esp_gps->event_loop_hdl);
err_eloop:
err_uart_config:
    uart_driver_delete(esp_gps->uart_port);
err_buffer:
    free(esp_gps->buffer);
err_gps:
    free(esp_gps);
    return NULL;
}





/**
 * @brief Deinit NMEA Parser
 *
 * @param nmea_hdl handle of NMEA parser
 * @return esp_err_t ESP_OK on success,ESP_FAIL on error
 */
esp_err_t nmea_parser_deinit(nmea_parser_handle_t nmea_hdl)
{
    esp_gps_t *esp_gps = (esp_gps_t *)nmea_hdl;
    vTaskDelete(esp_gps->tsk_hdl);
    esp_event_loop_delete(esp_gps->event_loop_hdl);
    esp_err_t err = uart_driver_delete(esp_gps->uart_port);
    free(esp_gps->buffer);
    free(esp_gps);
    return err;
}

/**
 * @brief Add user defined handler for NMEA parser
 *
 * @param nmea_hdl handle of NMEA parser
 * @param event_handler user defined event handler
 * @param handler_args handler specific arguments
 * @return esp_err_t
 *  - ESP_OK: Success
 *  - ESP_ERR_NO_MEM: Cannot allocate memory for the handler
 *  - ESP_ERR_INVALIG_ARG: Invalid combination of event base and event id
 *  - Others: Fail
 */
esp_err_t nmea_parser_add_handler(nmea_parser_handle_t nmea_hdl, esp_event_handler_t event_handler, void *handler_args)
{
    esp_gps_t *esp_gps = (esp_gps_t *)nmea_hdl;
    return esp_event_handler_register_with(esp_gps->event_loop_hdl, ESP_NMEA_EVENT, ESP_EVENT_ANY_ID,
                                           event_handler, handler_args);
}

/**
 * @brief Remove user defined handler for NMEA parser
 *
 * @param nmea_hdl handle of NMEA parser
 * @param event_handler user defined event handler
 * @return esp_err_t
 *  - ESP_OK: Success
 *  - ESP_ERR_INVALIG_ARG: Invalid combination of event base and event id
 *  - Others: Fail
 */
esp_err_t nmea_parser_remove_handler(nmea_parser_handle_t nmea_hdl, esp_event_handler_t event_handler)
{
    esp_gps_t *esp_gps = (esp_gps_t *)nmea_hdl;
    return esp_event_handler_unregister_with(esp_gps->event_loop_hdl, ESP_NMEA_EVENT, ESP_EVENT_ANY_ID, event_handler);
}


static const char *TAG = "gps_demo";

#define TIME_ZONE (+8)   //Beijing Time
#define YEAR_BASE (2000) //date in GPS starts from 2000

/**
* @brief GPS Event Handler
*
* @param event_handler_arg handler specific arguments
* @param event_base event base, here is fixed to ESP_NMEA_EVENT
* @param event_id event id
* @param event_data event specific arguments
*/

char gps_info_time[512] = {0};
char gps_info_loc[512] = {0};

//extern bool pps_valid;
static void gps_event_handler(void *event_handler_arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    if (event_id != GPS_UPDATE || event_data == NULL || event_handler_arg == NULL ||
        !system_state_is_gps_initialized()) return;
    esp_gps_t *parser = (esp_gps_t *)event_handler_arg;
    const gps_update_event_t *update = (const gps_update_event_t *)event_data;
    const gps_t *gps = &update->gps;
    int64_t utc_us = gps_get_timestamp_us(gps);
    bool valid_time = gps->valid && utc_us > 0;
    bool used_pps = false;
    int64_t paired_pps_us = 0;

    /* Pair whole-second RMC only, at most once per new UTC second.
     * The module must output that second's RMC within 900 ms after its PPS. */
    if (valid_time && gps->tim.thousand == 0 && utc_us > parser->last_pair_utc_us) {
        portENTER_CRITICAL(&s_pps_lock);
        if (gps_pps_valid && pps_arrival_time_us <= update->received_us) {
            paired_pps_us = pps_arrival_time_us;
            gps_pps_valid = false;
            used_pps = update->received_us - paired_pps_us <= GPS_PPS_PAIR_MAX_AGE_US;
        }
        portEXIT_CRITICAL(&s_pps_lock);
        if (used_pps && esp_timer_get_time() - paired_pps_us > GPS_PPS_PAIR_MAX_AGE_US)
            used_pps = false;
    }
    system_state_gps_update(valid_time, used_pps);
    if (used_pps) {
        parser->last_pair_utc_us = utc_us;
        if (system_state_apply_time(TIME_SOURCE_GPS, utc_us - paired_pps_us, utc_us)) {
            last_pps_time = utc_us;
            last_pps_flag = TIME_SOURCE_GPS;
            system_state_post(&(system_event_t){ .id = SYS_EVT_PPS_VALID }, 0);
            LED_trigger_effect(LED2_fast_triple_blink);
            ESP_LOGD(TAG, "GPS paired UTC=%lld, PPS age=%lld us",
                     (long long)utc_us, (long long)(update->received_us - paired_pps_us));
        }
    }

    esp_dss_gps_t gps_info = { .linked = valid_time };
    if (utc_us > 0) {
        time_t display_seconds = (time_t)(utc_us / 1000000LL + TIME_ZONE * 3600);
        struct tm display;
        gmtime_r(&display_seconds, &display);
        strftime(gps_info.time_str, sizeof(gps_info.time_str),
                 "Date:%Y/%m/%d\nTime:%H:%M:%S", &display);
    }
    snprintf(gps_info.loc_str, sizeof(gps_info.loc_str),
             "LAT:%.05foN\nLON:%.05foE\nALT:%.02fm\nSPD:%fm/s",
             gps->latitude, gps->longitude, gps->altitude, gps->speed);
    system_state_set_gps_info(&gps_info);
}

static portMUX_TYPE s_gps_task_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_gps_task_started;

void GPS_info_task(void *Para_GPS)
{
   for (;;) {
       if (system_state_is_gps_initialized()) {
           nmea_parser_config_t config = NMEA_PARSER_CONFIG_DEFAULT();
           nmea_parser_handle_t nmea_hdl = nmea_parser_init(&config);
           if (nmea_hdl != NULL &&
               nmea_parser_add_handler(nmea_hdl, gps_event_handler, nmea_hdl) == ESP_OK) {
               /* The parser owns UART processing; this bootstrap task is no longer needed. */
               vTaskDelete(NULL);
               return;
           }
           if (nmea_hdl != NULL) nmea_parser_deinit(nmea_hdl);
           system_state_gps_init_failed();
           ESP_LOGW(TAG, "GPS initialization failed; retrying in 5 s");
       }
       vTaskDelay(pdMS_TO_TICKS(5000));
   }
}

void gps_init(void)
{
   if (pps_gpio_init() != ESP_OK) {
       system_state_gps_init_failed();
       return;
   }
   portENTER_CRITICAL(&s_gps_task_lock);
   bool start_task = !s_gps_task_started;
   if (start_task) s_gps_task_started = true;
   portEXIT_CRITICAL(&s_gps_task_lock);
   if (start_task) {
       if (xTaskCreate(GPS_info_task, "GPS_info_task", 4096, NULL, 5, NULL) != pdPASS) {
           portENTER_CRITICAL(&s_gps_task_lock);
           s_gps_task_started = false;
           portEXIT_CRITICAL(&s_gps_task_lock);
           system_state_gps_init_failed();
       }
   }
   //xTaskCreate(PPS_set_time_task, "PPS_set_time_task", 4096, NULL, 5, NULL); //创建PPS对时任务
}

void gps_deinit(void)
{
   gpio_intr_disable(PPS_GPIO);
   portENTER_CRITICAL(&s_pps_lock);
   gps_pps_valid = false;
   pps_arrival_time_us = 0;
   portEXIT_CRITICAL(&s_pps_lock);
}
