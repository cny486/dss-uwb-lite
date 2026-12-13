#include <stdint.h>

#define ESP_WIFI_SSID      "ls_office" //CONFIG_ESP_WIFI_SSID
#define ESP_WIFI_PASS      "28q94@C7"//CONFIG_ESP_WIFI_PASSWORD
#define ESP_MAXIMUM_RETRY  10         //CONFIG_ESP_MAXIMUM_RETRY

#define CONFIG_IPV4 

#if defined(CONFIG_IPV4)
#define HOST_IP_ADDR "192.168.137.201"
#endif
#define PORT 55321

//#define TAG "ESP32 :"

typedef uint16_t u16; // define u16 as uint16_t
typedef uint32_t u32; // define u32 as uint32_t

// define freeRTOS bits
#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1
#define TCP_EVENT_CONNECTED    BIT2
#define TCP_EVENT_DISCONNECTED BIT3



// bits to trigger adc read
#define ISR_EVENT_TRIGGERED BIT4

// bits to cpy seismic data to queue
#define SEISMIC_DATA_READY BIT5

// bits to remove data from the queue
#define TCP_EVENT_QUEUE_REMOVE BIT6

#define GEN_TIMING_Pulse BIT7 // bits to generate timing pulse

// ack bit
#define ack_bit BIT8


#define tcp_closed_bit_1 BIT10
#define tcp_closed_bit_2 BIT11


// Set IO pin 1 for pulse generation
#define PULSE_IO 1
//#define RDY_IO 2    // currently RDY dose not work - no pull-up resistor
//#define LED1 2
//#define LED2 3
#define RDY_IO 47   // ADS RDY/ALERT


// timing pulse generation
#define GPIO_INPUT_PIN_SEL  (1ULL<<RDY_IO)  // 配置GPIO_IN位寄存器
#define GPIO_OUTPUT_PIN_SEL  (1ULL<<PULSE_IO) | (1ULL<<LED1) | (1ULL<<LED2)   // 配置GPIO_OUT位寄存器

#define pulse_t1 10 // first pulse happens 10 ms after triggering
#define pulse_t2 20 // second pulse happens 20 ms after triggering
#define pulse_t3 30 // third pulse happens 30 ms after triggering
#define pulse_t4 50 // fourth pulse happens 50 ms after triggering
#define pulse_t5 80 // fifth pulse happens 80 ms after triggering

