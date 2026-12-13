#include "tcp_transport.h"
#include "tcp_protocol.h"
#include "sd_tx_diagnostics.h"
#include "net_utils_ls.h"
#include "system_state.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include <sys/time.h>
#include <errno.h>
#include <string.h>

static const char *TAG = "TCP_TRANSPORT";
#define TCP_RECEIVE_POLL_TIMEOUT_SEC 1
#define TCP_SEND_TIMEOUT_SEC 5
#if 0 /* 暂停设备侧心跳超时检测；恢复时一并启用下方的时间戳记录和超时分支。 */
#define TCP_HEARTBEAT_TIMEOUT_SEC 15
#endif
#define TCP_CONNECT_MAX_FAILURES 5

extern volatile bool s_wifi_has_ip;
extern volatile bool s_tcp_requested;
extern uint32_t s_wifi_gateway_addr;
extern SemaphoreHandle_t TCP_semaphore;
extern int sock;
extern TaskHandle_t tcp_reciever_handle;
extern TaskHandle_t TCP_send_response_handle;
extern TaskHandle_t UDP_receive_task_t;

static StreamBufferHandle_t s_rx_stream;
static StaticStreamBuffer_t s_rx_stream_struct;
static uint8_t *s_rx_storage;
static TaskHandle_t s_parser_task;
static volatile bool s_tcp_connected;
static volatile bool s_tcp_waiting_for_udp;
static uint32_t s_generation;

static bool make_destination(const esp_dss_config_t *config,
                             struct sockaddr_in *destination)
{
    if (!config || !destination || config->config_host_port == 0 ||
        config->config_host_port > UINT16_MAX) return false;

    char host[sizeof(config->config_host_ip) + 1];
    memcpy(host, config->config_host_ip, sizeof(config->config_host_ip));
    host[sizeof(config->config_host_ip)] = '\0';
    memset(destination, 0, sizeof(*destination));
    destination->sin_family = AF_INET;
    destination->sin_port = htons((uint16_t)config->config_host_port);
    if (inet_pton(AF_INET, host, &destination->sin_addr) != 1) return false;
    if (destination->sin_addr.s_addr == htonl(INADDR_ANY)) {
        if (s_wifi_gateway_addr == 0) return false;
        destination->sin_addr.s_addr = s_wifi_gateway_addr;
    }
    return true;
}

static void close_socket_locked(const char *reason)
{
    int old = -1;
    if (TCP_semaphore) xSemaphoreTake(TCP_semaphore, portMAX_DELAY);
    if (sock >= 0) {
        old = sock;
        sock = -1;
        shutdown(old, SHUT_RDWR);
        close(old);
    }
    s_tcp_connected = false;
    if (TCP_semaphore) xSemaphoreGive(TCP_semaphore);
    sd_tx_diag_disconnected();
    if (old >= 0) ESP_LOGW(TAG, "TCP socket closed (%s)", reason ? reason : "unknown");
}

static bool configure_socket(int active_socket)
{
    struct timeval receive_timeout = {
        .tv_sec = TCP_RECEIVE_POLL_TIMEOUT_SEC,
        .tv_usec = 0,
    };
    struct timeval send_timeout = {
        .tv_sec = TCP_SEND_TIMEOUT_SEC,
        .tv_usec = 0,
    };
    return setsockopt(active_socket, SOL_SOCKET, SO_RCVTIMEO,
                      &receive_timeout, sizeof(receive_timeout)) == 0 &&
           setsockopt(active_socket, SOL_SOCKET, SO_SNDTIMEO,
                      &send_timeout, sizeof(send_timeout)) == 0;
}

static int create_connected_socket(void)
{
    esp_dss_config_t config = {0};
    (void)system_state_get_config(&config);
    struct sockaddr_in destination;
    if (!make_destination(&config, &destination)) {
        ESP_LOGE(TAG, "invalid TCP server address or port");
        return -1;
    }

    int active_socket = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (active_socket < 0) {
        ESP_LOGE(TAG, "TCP socket creation failed: errno=%d", errno);
        return -1;
    }
    if (!configure_socket(active_socket)) {
        ESP_LOGE(TAG, "TCP socket configuration failed: errno=%d", errno);
        close(active_socket);
        return -1;
    }
    if (connect(active_socket, (struct sockaddr *)&destination,
                sizeof(destination)) != 0) {
        ESP_LOGW(TAG, "TCP connect failed: errno=%d", errno);
        close(active_socket);
        return -1;
    }
    return active_socket;
}

static void start_udp_listener(void)
{
    if (UDP_receive_task_t == NULL && s_wifi_has_ip &&
        xTaskCreatePinnedToCore(udp_receiver_task, "udp_receiver_task",
                                8182, NULL, 3, &UDP_receive_task_t, 0) != pdPASS) {
        ESP_LOGE(TAG, "failed to create UDP wakeup listener");
    }
}

static void tcp_rx_task(void *arg)
{
    (void)arg;
    uint8_t buffer[TCP_RX_READ_CHUNK_SIZE];
#if 0 /* 心跳超时检测已暂停。 */
    int64_t last_activity_us = esp_timer_get_time();
#endif
    int connect_failures = 0;

    while (s_tcp_requested) {
        if (!s_wifi_has_ip) {
            vTaskDelay(pdMS_TO_TICKS(250));
            continue;
        }

        if (s_tcp_waiting_for_udp) {
            start_udp_listener();
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
            if (!s_tcp_waiting_for_udp) connect_failures = 0;
            continue;
        }

        int active_socket = create_connected_socket();
        if (active_socket < 0) {
            if (!s_tcp_requested || !s_wifi_has_ip) continue;
            ++connect_failures;
            ESP_LOGW(TAG, "TCP connection attempt %d/%d failed",
                     connect_failures, TCP_CONNECT_MAX_FAILURES);
            if (connect_failures >= TCP_CONNECT_MAX_FAILURES) {
                s_tcp_waiting_for_udp = true;
                system_state_post(&(system_event_t){.id = SYS_EVT_TCP_DISCONNECTED}, 0);
                ESP_LOGW(TAG, "TCP retries paused; waiting for UDP TCPCONNECT on port 12345");
                start_udp_listener();
            } else {
                vTaskDelay(pdMS_TO_TICKS(1000));
            }
            continue;
        }
        connect_failures = 0;

        if (!s_tcp_requested || !s_wifi_has_ip) {
            close(active_socket);
            continue;
        }

        if (TCP_semaphore) xSemaphoreTake(TCP_semaphore, portMAX_DELAY);
        sock = active_socket;
        s_tcp_connected = true;
        ++s_generation;
        if (TCP_semaphore) xSemaphoreGive(TCP_semaphore);
        sd_tx_diag_connection(active_socket);
        system_state_post(&(system_event_t){.id = SYS_EVT_TCP_CONNECTED}, 0);
#if 0 /* 心跳超时检测已暂停。 */
        last_activity_us = esp_timer_get_time();
#endif

        while (s_tcp_requested && s_wifi_has_ip) {
            sd_tx_diag_stage(SD_DIAG_RX, "recv");
            int n = recv(active_socket, buffer, sizeof(buffer), 0);
            int diagnostic_errno = n < 0 ? errno : 0;
            sd_tx_diag_recv_return(n, diagnostic_errno);
            if (n > 0) {
#if 0 /* 心跳超时检测已暂停。 */
                last_activity_us = esp_timer_get_time();
#endif
                sd_tx_diag_stage(SD_DIAG_RX, "stream_write");
                if (s_rx_stream == NULL ||
                    xStreamBufferSend(s_rx_stream, buffer, (size_t)n,
                                      pdMS_TO_TICKS(1000)) != (size_t)n) {
                    close_socket_locked("RX stream unavailable/full");
                    break;
                }
                continue;
            }
            if (n < 0 && (diagnostic_errno == EAGAIN || diagnostic_errno == EWOULDBLOCK)) {
#if 0 /* 暂停按心跳超时主动断开 TCP。接收轮询超时仍继续等待数据。 */
                if (system_state_is_heartbeat_enabled() &&
                    esp_timer_get_time() - last_activity_us >=
                        (int64_t)TCP_HEARTBEAT_TIMEOUT_SEC * 1000000LL) {
                    close_socket_locked("heartbeat timeout");
                    system_state_post(&(system_event_t){.id = SYS_EVT_TCP_DISCONNECTED}, 0);
                    break;
                }
#endif
                continue;
            }
            ESP_LOGW("RXDBG", "EXIT sock=%d ret=%d errno=%d", active_socket, n, diagnostic_errno);
            sd_tx_diag_stage(SD_DIAG_RX, "close_socket");
            close_socket_locked(n == 0 ? "peer closed" : "recv error");
            system_state_post(&(system_event_t){.id = SYS_EVT_TCP_DISCONNECTED}, 0);
            break;
        }

        if (s_tcp_connected) close_socket_locked("RX loop ended");
        xStreamBufferReset(s_rx_stream);
        tcp_protocol_reset();
        if (s_tcp_requested) vTaskDelay(pdMS_TO_TICKS(1000));
    }

    s_tcp_connected = false;
    tcp_reciever_handle = NULL;
    vTaskDelete(NULL);
}

esp_err_t tcp_module_start(void)
{
    if (s_rx_stream == NULL) {
        s_rx_storage = heap_caps_malloc(TCP_RX_STREAM_CAPACITY,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_rx_storage == NULL) {
            s_rx_storage = heap_caps_malloc(TCP_RX_STREAM_CAPACITY,
                                            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        }
        if (s_rx_storage != NULL) {
            s_rx_stream = xStreamBufferCreateStatic(TCP_RX_STREAM_CAPACITY, 1,
                                                     s_rx_storage,
                                                     &s_rx_stream_struct);
        }
        if (s_rx_stream == NULL) {
            if (s_rx_storage != NULL) {
                heap_caps_free(s_rx_storage);
                s_rx_storage = NULL;
            }
            ESP_LOGE(TAG, "RX stream allocation failed (%u bytes), free heap=%lu",
                     (unsigned)TCP_RX_STREAM_CAPACITY,
                     (unsigned long)esp_get_free_heap_size());
            return ESP_ERR_NO_MEM;
        }
    }
    if (!s_tcp_requested) s_tcp_waiting_for_udp = false;
    s_tcp_requested = true;
    if (tcp_reciever_handle == NULL &&
        xTaskCreatePinnedToCore(tcp_rx_task, "tcp_rx_task", 13312, NULL, 5,
                                &tcp_reciever_handle, 0) != pdPASS) {
        s_tcp_requested = false;
        ESP_LOGE(TAG, "failed to create tcp_rx_task, free heap=%lu",
                 (unsigned long)esp_get_free_heap_size());
        return ESP_FAIL;
    }
    if (s_parser_task == NULL &&
        xTaskCreatePinnedToCore(tcp_protocol_task, "tcp_protocol_task", 12288,
                                NULL, 5, &s_parser_task, 0) != pdPASS) {
        tcp_module_stop();
        ESP_LOGE(TAG, "failed to create tcp_protocol_task, free heap=%lu",
                 (unsigned long)esp_get_free_heap_size());
        return ESP_FAIL;
    }
    if (TCP_send_response_handle == NULL &&
        xTaskCreatePinnedToCore(TCP_send_response_task,
                                "tcp_send_response_task", 8182, NULL, 5,
                                &TCP_send_response_handle, 0) != pdPASS) {
        tcp_module_stop();
        ESP_LOGE(TAG, "failed to create TCP_send_response_task, free heap=%lu",
                 (unsigned long)esp_get_free_heap_size());
        return ESP_FAIL;
    }
    return ESP_OK;
}

void tcp_module_stop(void)
{
    bool was_connected = s_tcp_connected;
    s_tcp_requested = false;
    s_tcp_waiting_for_udp = false;
    close_socket_locked("module stop");
    if (s_rx_stream) xStreamBufferReset(s_rx_stream);
    tcp_protocol_reset();
    if (was_connected) {
        system_state_post(&(system_event_t){.id = SYS_EVT_TCP_DISCONNECTED}, 0);
    }
}

void tcp_module_restart(void)
{
    tcp_module_stop();
    for (int i = 0; i < 100 &&
                    (tcp_reciever_handle != NULL || s_parser_task != NULL ||
                     TCP_send_response_handle != NULL); ++i) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    (void)tcp_module_start();
}

bool tcp_module_is_connected(void)
{
    return s_tcp_connected;
}

bool tcp_module_is_requested(void)
{
    return s_tcp_requested;
}

StreamBufferHandle_t tcp_module_rx_stream(void)
{
    return s_rx_stream;
}

void tcp_module_reset_rx(void)
{
    if (s_rx_stream) xStreamBufferReset(s_rx_stream);
    tcp_protocol_reset();
}

int tcp_module_socket_snapshot(void)
{
    int value;
    if (TCP_semaphore) xSemaphoreTake(TCP_semaphore, portMAX_DELAY);
    value = sock;
    if (TCP_semaphore) xSemaphoreGive(TCP_semaphore);
    return value;
}

void tcp_module_parser_finished(void)
{
    s_parser_task = NULL;
}

void tcp_module_notify_tx(void)
{
    if (TCP_send_response_handle != NULL) {
        xTaskNotifyGive(TCP_send_response_handle);
    }
}

bool tcp_module_is_waiting_for_udp(void)
{
    return s_tcp_waiting_for_udp && s_wifi_has_ip;
}

void tcp_module_resume_from_udp(void)
{
    if (!tcp_module_is_waiting_for_udp()) return;
    s_tcp_waiting_for_udp = false;
    if (s_tcp_requested && tcp_reciever_handle != NULL) {
        xTaskNotifyGive(tcp_reciever_handle);
    } else {
        tcp_module_restart();
    }
}

void tcp_module_wait_for_udp(void)
{
    if (!s_wifi_has_ip) return;
    s_tcp_waiting_for_udp = true;
    start_udp_listener();
}
