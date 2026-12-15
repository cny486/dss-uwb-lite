#ifndef NET_UTILS_LS_H
#define NET_UTILS_LS_H

#include <string.h>
#include <stdio.h>  

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"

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

//#include "driver/timer.h"
#include "esp_timer.h"
#include <soc/timer_group_struct.h>


#include "declaration_of_paramters.h"

#include "dss_str.h"

#include "nvs.h"
#include "constchar.h"
#include "sdcard.h"

#include "espnow.h"

#include "uwb.h"
#include "tcp_transport.h"
typedef struct TCP_data_queue TCP_data_queue;
typedef struct TCP_packet TCP_packet;

/* One byte ring per TCP connection; all message types share its capacity. */
#include "freertos/semphr.h"
#include "tcp_ring.h"
#define TCP_MAIN_TX_CAPACITY (192U * 1024U)
#define TCP_MAIN_TX_RECORDS  128U
#define TCP_UPLOAD_MAX_FRAME (16U * 1024U)

struct TCP_packet {
    bool upload_abort_alert;
    bool session_bound;
    uint32_t epoch;
    size_t offset;
    size_t length;
    int64_t enqueue_call_time_us;
    int64_t enqueue_done_time_us;
};

struct TCP_data_queue {
    uint8_t *buffer_pool;
    tcp_ring ring;
    SemaphoreHandle_t mutex;
    QueueHandle_t ready_queue;
    bool uses_psram;
};

struct TCP_send_packet {
    uint8_t *data; // pointer to the data
    int size;
};

void init_TCP_data_queue(struct TCP_data_queue **head);
bool init_TCP_data_queue_sized(struct TCP_data_queue **head,
                               size_t capacity,
                               uint16_t record_count);

void wifi_init_sta();

//void send_out_data(int sock, TCP_data_queue *head);

void net_event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data);
bool tcp_queue_session_frame(const void *data, size_t length, uint32_t epoch);
int add_to_tcp_queue(struct TCP_data_queue **head, const void *data, int size_of_data);
void add_high_priority_to_tcp_queue(struct TCP_data_queue **head, const void *data, int size_of_data);

void TCP_send_response_task(void *parm);
void tcp_reciever_task(void *parm);
size_t tcp_data_queue_pending(const TCP_data_queue *queue);
bool tcp_data_queue_is_idle(const TCP_data_queue *queue);
esp_err_t tcp_data_queue_wait_until_idle(const TCP_data_queue *queue,
                                         TickType_t timeout);
/* On success the producer owns the reservation until commit succeeds or it
 * calls release. Failed commit leaves ownership with the producer. */
bool tcp_data_queue_acquire(TCP_data_queue *queue, size_t length,
                            size_t *offset, TickType_t timeout);
bool tcp_data_queue_write(TCP_data_queue *queue, size_t offset,
                          size_t position, const void *data, size_t length);
size_t tcp_data_queue_free_bytes(TCP_data_queue *queue);
bool tcp_data_queue_commit(TCP_data_queue *queue, size_t offset,
                           size_t length, bool high_priority);
void tcp_data_queue_release(TCP_data_queue *queue, size_t offset);

void wifi_off();
void wifi_on();
void tcp_off();
void wifi_reconnect();

void net_module_init();
void esp_send_to_edge(esp_key_t key,esp_cmd_t cmd, uint64_t para, esp_end_t end);
void esp_send_at_to_edge(const uint8_t cmd[4], uint64_t para);
/* Retain the existing ERR/FILE/0/EST alert until the sender accepts it. */
void tcp_report_sd_upload_abort(void);

void restart_tcp_connection();
void close_tcp_connection();

void udp_receiver_task(void *arg);

#endif // NET_UTILS_LS_H
