//定义了系统全局结构体
//存储当前mcu状态（wifi是否开等）
//存储相关设置内容
//存储GPS信息

#ifndef _DSS_STR_H_
#define _DSS_STR_H_

#include <time.h>
#include "nvs.h"

#define ADS1220 0
#define TEST 1
#define TEST_mode 2

//结构体存储内容
//任务模式
//wifi初始化设置
typedef struct{
    char config_tim[9];
    char config_wifi_ssid[17];
    char config_wifi_password[9];
    char config_host_ip[46];
    int config_host_port;
    int config_tri_mode;       //tri模式置位
    uint64_t config_tri_num;   //触发阈值
    int config_record_num;     //触发窗口
    int config_sample_rate;           //采样率
    int data_mode;             //数据模式，0 为 DAT0，2 为 DAT2

}esp_dss_config_t;

typedef struct{
    int linked;          //是否连接(0为未连接，1为已连接)
    char time_str[40];  //RTC时间
    char loc_str[96];   //位置信息
}esp_dss_gps_t;

typedef struct{
    int is_uwb;             //是否有uwb固件(0为未连接，1为已连接)
    int is_uwb_connected;   //是否与服务器建立了tcp连接
    int is_uwb_master;      //是否为uwb主机
    char MADDR[4];          //主机地址
    char SADDR0[4];         //从机地址0
    char SADDR1[4];         //从机地址1
    char SADDR2[4];         //从机地址2
    char PERIOD[3];         //测距周期
}esp_dss_uwb_t;

typedef enum {
    UWB_STATUS_DISABLED = 0,        // 禁用：未初始化或资源已释放
    UWB_STATUS_IDLE = 1,            // 空闲：已初始化，无授时或测距任务
    UWB_STATUS_CTRL_BASE = 2,       // 控制基站：用于广播时间包和后续控制指令
    UWB_STATUS_CTRL_SLAVE = 3,      // 控制从机：用于接收时间包和后续控制指令
    UWB_STATUS_RANGING_MASTER = 4,  // 测距主机
    UWB_STATUS_RANGING_SLAVE = 5    // 测距从机
} esp_dss_uwb_status_t;



typedef struct {
    volatile unsigned int sd :   1;
    volatile unsigned int oled : 1;
    volatile unsigned int gps :  1;
    volatile unsigned int is_uploading : 1;                        //当前运行模式，0为上传，1为存储
    volatile unsigned int is_wifi_on : 1;                   //当前wifi模式，0为sta-ap模式，1为mesh模式
    volatile unsigned int is_tcp_on : 1;                 //当前wifi连接状态，（当然，状态也可以用枚举体表示，但是似乎没什么必要）
    volatile unsigned int is_mesh_on : 1;
    volatile unsigned int is_espnow_on : 1;
    volatile unsigned int is_ntp : 1;
    volatile unsigned int is_pps : 1;
    volatile unsigned int is_pps_valid : 1;
    volatile unsigned int is_storage : 1;
    volatile unsigned int uuid : 1;
    volatile unsigned int is_sampling : 1;
    volatile unsigned int is_wifi_connected : 1;
    volatile unsigned int is_tcp_connected : 1;
    volatile unsigned int is_trrigger : 1;
    volatile unsigned int tri_mode : 1;
    volatile unsigned int is_average : 1;
    volatile unsigned int is_calibration : 1;
    volatile unsigned int is_uwb : 1;
    int ADC_type;                       //使用的ADC型号
    char sta_uuid[3];                   //台站UUID
    esp_dss_gps_t gps_info;             //管理gps相关信息     
    esp_dss_config_t cfg;               //设置结构体
    uint8_t mac[6];                     //MAC地址
    int voltage;                        //当前电量
    int uwb_status;                     //当前UWB状态，见 esp_dss_uwb_status_t
    nvs_param_t nvs_param;
}esp_dss_t;


typedef struct{
    int data_file_num;
    uint64_t total_bytes;
    uint64_t free_bytes;
}sd_info_t;

typedef struct {
    uint8_t is_sampling;
    uint8_t is_ntp;
    uint8_t is_pps;
    uint8_t is_uploading;
    uint8_t is_writing_sdcard;
    uint32_t battery_mv;
    uint64_t sdcard_free_bytes;
    /* Gain controls are independent: ADS1220 PGA, TPL0401A and TPL1401. */
    uint8_t ads1220_pga_gain;
    uint8_t tpl0401_gain_wiper;
    uint8_t tpl1401_gain_position;
    uint8_t tpl0401_offset_wiper;
    uint8_t tpl1401_offset_position;
    uint32_t state_word;
    int64_t startup_time_us;
    int64_t last_pps_time_us;
} device_status_t;

//GUI队列命令结构
typedef struct {
    int cmd;
    int64_t data;
} gui_message_t;

//-----------------//
//-----指令相关-----//
//-----------------//

//key,（0-3）
typedef enum{
    KEY_FILE = 0,
    KEY_DATA,
    KEY_STA,
    KEY_AT,
    KEY_BD,
    KEY_UUID,
    KEY_ERR
}esp_key_t;

//cmd，（4-7）
typedef enum{
    CMD_UUID = 0,
    CMD_GPS,
    CMD_LON,
    CMD_LAT,
    CMD_BAT,
    CMD_TF,
    CMD_FILE,
    CMD_TIME,
    CMD_PPS,
    CMD_SR,
    CMD_GAIN,
    CMD_WIFI,
    CMD_TCP,
    CMD_DATA,
    CMD_STA,
    CMD_STAG,
    CMD_SLEP,
    CMD_REC,
    CMD_NTP,
    CMD_RM,
    CMD_ADS,
    CMD_REQ,
    CMD_OTA,
    CMD_LED,
    CMD_CFG,
    CMD_OFS,
    CMD_RST,
    CMD_UWB,  // UWB 控制命令
    CMD_BROD, // 控制基站广播控制命令
    CMD_CDRF, // CPU drift status request
    CMD_TEST, // TEST state-domain control
    CMD_SLPC, // persistent sleep configuration; append-only enum entry
    CMD_TSRC, // accepted clock sources: NTP/RMT/UWB/GPS in bits 0..3
    CMD_IRWK  // persistent IR GPIO deep-sleep wakeup: 0=off, 1=on, 2=query
}esp_cmd_t;

//end，（16-18）
typedef enum{
    END_EFI = 0,
    END_EOF,
    END_EST,
    END_EAT,
    END_EBD,
    END_EOE
}esp_end_t;

typedef struct dss_ctr_t {
    esp_key_t key;      //
    esp_cmd_t cmd;      //
    uint64_t para;
    esp_end_t end;
}dss_ctr_t;

#endif
