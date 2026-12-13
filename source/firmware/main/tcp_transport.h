#ifndef TCP_TRANSPORT_H
#define TCP_TRANSPORT_H

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/stream_buffer.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define TCP_RX_STREAM_CAPACITY  (64U * 1024U)
#define TCP_RX_READ_CHUNK_SIZE  4096U
#define TCP_RX_PARSE_CAPACITY   (32U * 1024U)

typedef enum {
    TCP_PARSE_NEED_MORE_DATA = 0,
    TCP_PARSE_FRAME_READY,
    TCP_PARSE_INVALID_BYTE,
    TCP_PARSE_BLOCKED
} tcp_parse_result_t;

typedef struct {
    int sock;
    bool requested;
    bool connected;
    uint32_t generation;
    SemaphoreHandle_t socket_mutex;
    StreamBufferHandle_t rx_stream;
    TaskHandle_t rx_task;
    TaskHandle_t parser_task;
    TaskHandle_t tx_task;
} tcp_link_t;

esp_err_t tcp_module_start(void);
void tcp_module_stop(void);
void tcp_module_restart(void);
bool tcp_module_is_connected(void);
bool tcp_module_is_requested(void);
StreamBufferHandle_t tcp_module_rx_stream(void);
void tcp_module_reset_rx(void);
int tcp_module_socket_snapshot(void);
void tcp_module_parser_finished(void);
void tcp_module_notify_tx(void);
bool tcp_module_is_waiting_for_udp(void);
void tcp_module_resume_from_udp(void);
void tcp_module_wait_for_udp(void);

#endif
