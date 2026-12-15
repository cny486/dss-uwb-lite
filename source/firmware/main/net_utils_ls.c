//初始化wifi连接，建立tcp连接，维护一个tcp收发队列，以及对tcp信息的初步处理
/*
*   -建立wifi连接
*   -建立TCP连接
*   -处理TCP信息（指令及相关数据）
*   -控制espnow逻辑
*   -建立UDP客户端
*
*/

//连接逻辑:
//开启wifi，尝试连接NVS中ssid_flag指向的wifi -> 成功，尝试建立TCP连接 -> 成功 -> done！
//                                         -                       -
//                                         -                       -> 失败，尝试连接5次，若全部失败则打开UDP客户端监听UDP广播，可以被控制启动tcp重连
//                                         -
//                                         -> 失败，尝试连接5次，若失败则通过espnow广播NTP请求（1220在请求后会清空重连次数以继续重连）
#include "net_utils_ls.h"
#include "control.h"
#include "system_state.h"
#include "esp_heap_caps.h"
#include <stdatomic.h>
#include "sd_tx_diagnostics.h"

/* 0=none, 1=pending, 2=queued/in flight. Coalesce repeated abort reports. */
static atomic_int s_upload_abort_alert;

void tcp_report_sd_upload_abort(void)
{
    int expected = 0;
    (void)atomic_compare_exchange_strong(&s_upload_abort_alert, &expected, 1);
}

static const char *TAG = "NET";
#define TCP_SEND_TRACE_ENABLED 0
#if TCP_SEND_TRACE_ENABLED
#define TCP_SEND_TRACE(...) ESP_LOGI(TAG, __VA_ARGS__)
#else
#define TCP_SEND_TRACE(...) ((void)0)
#endif
/* These flags only control task lifetime.  Connection state itself is owned
 * by system_state and is changed exclusively by network events. */
static volatile bool s_wifi_enabled = true;
volatile bool s_tcp_requested;
volatile bool s_wifi_has_ip;
/* TCP is a byte stream: an SD upload control frame can be split across recv()
 * calls (or several frames can arrive together).  Keep a bounded reassembly
 * buffer for the small control frames; DATA_PACKET frames are device->host. */
#define SD_RX_FRAME_BUFFER_SIZE 32768U
static uint8_t s_sd_rx_frame[SD_RX_FRAME_BUFFER_SIZE];
static size_t s_sd_rx_frame_len;

static bool handle_sd_upload_stream(const uint8_t *data, size_t length)
{
    if (s_sd_rx_frame_len == 0) {
        if (length < 2 || data[0] != 0x53 || data[1] != 0x44) return false;
    }
    if (length > sizeof(s_sd_rx_frame) - s_sd_rx_frame_len) {
        s_sd_rx_frame_len = 0;
        return true;
    }
    memcpy(s_sd_rx_frame + s_sd_rx_frame_len, data, length);
    s_sd_rx_frame_len += length;
    while (s_sd_rx_frame_len >= 24) {
        uint32_t payload_len = ((uint32_t)s_sd_rx_frame[6] << 24) |
                               ((uint32_t)s_sd_rx_frame[7] << 16) |
                               ((uint32_t)s_sd_rx_frame[8] << 8) |
                               s_sd_rx_frame[9];
        size_t frame_len = 24U + payload_len;
        if (frame_len > sizeof(s_sd_rx_frame)) { s_sd_rx_frame_len = 0; break; }
        if (s_sd_rx_frame_len < frame_len) break;
        (void)sdcard_upload_handle_frame(s_sd_rx_frame, frame_len);
        s_sd_rx_frame_len -= frame_len;
        if (s_sd_rx_frame_len) memmove(s_sd_rx_frame, s_sd_rx_frame + frame_len, s_sd_rx_frame_len);
    }
    return true;
}
/* A configured server address of 0.0.0.0 means the host bound all local
 * interfaces. The client connects to the gateway learned from DHCP. */
uint32_t s_wifi_gateway_addr;

#define TCP_RECEIVE_POLL_TIMEOUT_SEC 1
#define TCP_SEND_TIMEOUT_SEC 5
#define TCP_HEARTBEAT_TIMEOUT_SEC 15
static esp_dss_config_t net_config_snapshot(void)
{
    esp_dss_config_t config = {0};
    (void)system_state_get_config(&config);
    return config;
}
static nvs_param_t net_persistent_snapshot(void)
{
    nvs_param_t persistent = {0};
    (void)system_state_get_persistent(&persistent);
    return persistent;
}

static bool make_tcp_destination(const esp_dss_config_t *config,
                                 uint16_t port,
                                 struct sockaddr_in *destination,
                                 const char *connection_name)
{
    char host_ip[sizeof(config->config_host_ip) + 1];

    if (config == NULL || destination == NULL || port == 0) {
        ESP_LOGE(TAG, "%s TCP has an invalid server configuration",
                 connection_name);
        return false;
    }
    memcpy(host_ip, config->config_host_ip, sizeof(config->config_host_ip));
    host_ip[sizeof(config->config_host_ip)] = '\0';
    memset(destination, 0, sizeof(*destination));
    destination->sin_family = AF_INET;
    destination->sin_port = htons(port);

    int parsed = inet_pton(AF_INET, host_ip, &destination->sin_addr);
    if (parsed != 1) {
        ESP_LOGE(TAG,
                 "%s TCP server IP '%s' is invalid",
                 connection_name, host_ip);
        return false;
    }
    if (destination->sin_addr.s_addr == htonl(INADDR_ANY)) {
        if (s_wifi_gateway_addr == 0) {
            ESP_LOGE(TAG, "%s TCP cannot resolve 0.0.0.0: DHCP gateway is unavailable",
                     connection_name);
            return false;
        }
        destination->sin_addr.s_addr = s_wifi_gateway_addr;
        char resolved_ip[INET_ADDRSTRLEN] = {0};
        inet_ntop(AF_INET, &destination->sin_addr, resolved_ip,
                  sizeof(resolved_ip));
        ESP_LOGI(TAG, "%s TCP resolves configured 0.0.0.0 to gateway %s:%u",
                 connection_name, resolved_ip, (unsigned)port);
        return true;
    }
    ESP_LOGI(TAG, "%s TCP target %s:%u", connection_name, host_ip,
             (unsigned)port);
    return true;
}

static int wifi_ssid_flag = 0; //0 for default cny486, 1 for 481...
static const char *wifi_ssid_1 = "cny481";
static const char *wifi_ssid_2 = "cny482";
static const char *wifi_ssid_3 = "cny483";
static const char *wifi_ssid_4 = "cny484";
static const char *wifi_ssid_5 = "cny485";
static const char *wifi_ssid_6 = "cny486";
static const char *wifi_ssid_7 = "cny487";
static const char *wifi_ssid_8 = "cny488";
static const char *wifi_ssid_9 = "cny489";
static const char *wifi_ssid_0 = "cny480";
//-----------------//
//-----全局变量-----//
//-----------------//
SemaphoreHandle_t TCP_semaphore;            //TCP互斥锁
int s_retry_num = 0;                        //重连次数
int sock = -1;                              //tcp sock
TCP_data_queue *tcp_incoming_queue;         //收队列
TCP_data_queue *tcp_outgoing_queue;         //发队列

TaskHandle_t UDP_receive_task_t = NULL;


EventGroupHandle_t s_wifi_event_group; // Declare the variable as external
uint8_t e2e_buffer[19];
int tcp_retry_count = 0;                    // tcp重连次数

//----------------//
//-----外部变量----//
//----------------//
extern QueueHandle_t control_queue;     //控制队列
extern int sample_rate;                 //采样率 persecond
extern int timer_period;                //单次调试显示时间
extern int64_t ntp_t1;                  //ntp相关
extern int64_t time_offset;
extern uint8_t UUID[32]; 
extern EventGroupHandle_t sd_event_group_t;

//----------------//
//------shit------//
//----------------//
extern char *payload; // Declare the variable as external
extern esp_event_base_t TCP_queue_removal; // Declare the variable as external

extern esp_event_base_t TCP_connection; // Declare the variable as external
extern TaskHandle_t tcp_reciever_handle; // Declare the variable as external
extern TaskHandle_t TCP_send_response_handle;//

extern char *ack_message; // Declare the variable as external
// 所有收到的消息分为两类，一类是ack类（即确认收到发出的消息），剩下为其他类

extern uint8_t ack_num_recieved;

struct timeval timeout;

/* Close and invalidate the main TCP socket atomically with respect to the
 * sender task. Closing it also wakes a receiver blocked in recv(). */
static void close_main_tcp_socket(const char *reason)
{
    int socket_to_close = -1;

    if (TCP_semaphore != NULL) {
        xSemaphoreTake(TCP_semaphore, portMAX_DELAY);
    }

    if (sock >= 0) {
        socket_to_close = sock;
        sock = -1;
        shutdown(socket_to_close, SHUT_RDWR);
        close(socket_to_close);
    }

    if (TCP_semaphore != NULL) {
        xSemaphoreGive(TCP_semaphore);
    }

    if (socket_to_close >= 0) {
        ESP_LOGW(TAG, "Closed TCP socket (%s)", reason != NULL ? reason : "no reason");
    }
}


//------------------//
//-----主要函数-----//
//-----------------//
//
void initialize_timeout() {
    timeout.tv_sec = TCP_RECEIVE_POLL_TIMEOUT_SEC;
    timeout.tv_usec = 0;
    // Apply the timeout to the socket
    if (setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0) {
        ESP_LOGE(TAG, "Failed to set socket receive timeout: errno %d", errno);
    }
    struct timeval send_timeout = {
        .tv_sec = TCP_SEND_TIMEOUT_SEC,
        .tv_usec = 0,
    };
    if (setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO,
                   &send_timeout, sizeof(send_timeout)) < 0) {
        int saved_errno = errno;
        ESP_LOGE(TAG, "Failed to set socket send timeout: errno %d", saved_errno);
        close(sock);
        sock = -1;
        errno = saved_errno;
        return;
    }
    ESP_LOGI(TAG, "TCP send timeout configured: %d seconds", TCP_SEND_TIMEOUT_SEC);
}



bool init_TCP_data_queue_sized(TCP_data_queue **head,
                               size_t capacity,
                               uint16_t record_count)
{
    if (head == NULL || capacity == 0 || record_count == 0) {
        return false;
    }
    if (*head != NULL) {
        return true;
    }

    TCP_data_queue *queue = calloc(1, sizeof(*queue));
    if (queue == NULL) {
        ESP_LOGE(TAG, "Unable to allocate TCP queue state");
        return false;
    }

    size_t pool_size = capacity;
#if CONFIG_SPIRAM
    queue->buffer_pool = heap_caps_malloc(pool_size,
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    queue->uses_psram = queue->buffer_pool != NULL;
#else
    /* This fallback keeps non-PSRAM test builds usable. Production hardware
     * enables CONFIG_SPIRAM and never silently falls back after a PSRAM
     * allocation failure. */
    if (queue->buffer_pool == NULL) {
        queue->buffer_pool = heap_caps_malloc(pool_size,
                                              MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        queue->uses_psram = false;
    }
#endif
    if (queue->buffer_pool == NULL) {
        ESP_LOGE(TAG, "Unable to allocate %u-byte TCP buffer pool",
                 (unsigned)pool_size);
        free(queue);
        return false;
    }

    queue->ready_queue = xQueueCreate(record_count, sizeof(TCP_packet));
    queue->mutex = xSemaphoreCreateMutex();
    queue->ring.records = calloc(record_count, sizeof(tcp_ring_record));
    if (!queue->ready_queue || !queue->mutex || !queue->ring.records) {
        if (queue->ready_queue) vQueueDelete(queue->ready_queue);
        if (queue->mutex) vSemaphoreDelete(queue->mutex);
        free(queue->ring.records);
        heap_caps_free(queue->buffer_pool);
        free(queue);
        return false;
    }
    queue->ring.capacity = capacity;
    queue->ring.record_capacity = record_count;
    *head = queue;
    ESP_LOGI(TAG, "TCP ring ready: %u bytes, %u records in %s",
             (unsigned)capacity, (unsigned)record_count,
             queue->uses_psram ? "PSRAM" : "internal RAM");
    if (!queue->uses_psram) {
        ESP_LOGW(TAG, "PSRAM is unavailable; TCP pool is using internal RAM");
    }
    return true;
}

void init_TCP_data_queue(TCP_data_queue **head)
{
    (void)init_TCP_data_queue_sized(head, TCP_MAIN_TX_CAPACITY,
                                    TCP_MAIN_TX_RECORDS);
}

size_t tcp_data_queue_pending(const TCP_data_queue *queue)
{
    return queue != NULL && queue->ready_queue != NULL
               ? (size_t)uxQueueMessagesWaiting(queue->ready_queue)
               : 0;
}

bool tcp_data_queue_is_idle(const TCP_data_queue *queue)
{
    if (!queue) return true;
    xSemaphoreTake(queue->mutex, portMAX_DELAY);
    bool idle = queue->ring.count == 0;
    xSemaphoreGive(queue->mutex);
    return idle;
}

size_t tcp_data_queue_free_bytes(TCP_data_queue *queue)
{
    if (!queue) return 0;
    xSemaphoreTake(queue->mutex, portMAX_DELAY);
    size_t free_bytes = queue->ring.capacity - queue->ring.used_bytes;
    xSemaphoreGive(queue->mutex);
    return free_bytes;
}

esp_err_t tcp_data_queue_wait_until_idle(const TCP_data_queue *queue,
                                         TickType_t timeout)
{
    TickType_t start = xTaskGetTickCount();
    while (!tcp_data_queue_is_idle(queue)) {
        if (timeout != portMAX_DELAY &&
            (xTaskGetTickCount() - start) >= timeout) {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return ESP_OK;
}

bool tcp_data_queue_acquire(TCP_data_queue *queue, size_t length,
                            size_t *offset, TickType_t timeout)
{
    if (!queue || !offset || !length || length > queue->ring.capacity) return false;
    TickType_t start = xTaskGetTickCount();
    for (;;) {
        TickType_t elapsed = xTaskGetTickCount() - start;
        TickType_t remaining = timeout == portMAX_DELAY ? portMAX_DELAY :
                               (elapsed < timeout ? timeout - elapsed : 0);
        if (xSemaphoreTake(queue->mutex, remaining) == pdTRUE) {
            bool ok = tcp_ring_reserve(&queue->ring, length, offset);
            xSemaphoreGive(queue->mutex);
            if (ok) return true;
        }
        if (timeout != portMAX_DELAY && xTaskGetTickCount() - start >= timeout) return false;
        /* Bounded polling also lets upload callers observe cancellation. */
        vTaskDelay(1);
    }
}

bool tcp_data_queue_write(TCP_data_queue *queue, size_t offset,
                          size_t position, const void *data, size_t length)
{
    if (!queue || (!data && length)) return false;
    xSemaphoreTake(queue->mutex, portMAX_DELAY);
    tcp_ring_record *r = tcp_ring_find(&queue->ring, offset);
    bool valid = r && r->state == TCP_RING_RESERVED && position <= r->length &&
                 length <= r->length - position;
    xSemaphoreGive(queue->mutex);
    if (!valid) return false;
    if (!length) return true;
    /* The producer exclusively owns this reservation until commit/release. */
    size_t begin = (offset + position) % queue->ring.capacity;
    size_t first = queue->ring.capacity - begin;
    if (first > length) first = length;
    memcpy(queue->buffer_pool + begin, data, first);
    if (length > first) memcpy(queue->buffer_pool, (const uint8_t *)data + first, length - first);
    return true;
}

void tcp_data_queue_release(TCP_data_queue *queue, size_t offset)
{
    if (!queue) return;
    xSemaphoreTake(queue->mutex, portMAX_DELAY);
    tcp_ring_release(&queue->ring, offset);
    xSemaphoreGive(queue->mutex);
}

#include "tcp_protocol.h"

static bool tcp_data_queue_commit_internal(TCP_data_queue *queue, size_t offset,
                           size_t length, bool high_priority, bool upload_abort_alert,
                           const uint32_t *session)
{
    if (!queue) return false;
    xSemaphoreTake(queue->mutex, portMAX_DELAY);
    tcp_ring_record *r = tcp_ring_find(&queue->ring, offset);
    bool ok = false;
    if (r && r->state == TCP_RING_RESERVED && length == r->length) {
        TCP_packet packet = {
            .upload_abort_alert = upload_abort_alert,
            .session_bound = session != NULL, .epoch = session ? *session : 0,
            .offset = offset, .length = length,
            .enqueue_call_time_us = esp_timer_get_time(),
            .enqueue_done_time_us = esp_timer_get_time(),
        };
        r->state = TCP_RING_QUEUED;
        ok = (high_priority ? xQueueSendToFront(queue->ready_queue, &packet, 0)
                            : xQueueSend(queue->ready_queue, &packet, 0)) == pdTRUE;
        if (!ok) r->state = TCP_RING_RESERVED;
    }
    xSemaphoreGive(queue->mutex);
    return ok;
}

bool tcp_data_queue_commit(TCP_data_queue *queue, size_t offset,
                           size_t length, bool high_priority)
{
    return tcp_data_queue_commit_internal(queue, offset, length, high_priority, false, NULL);
}

static void tcp_queue_pending_upload_alert(TCP_data_queue *queue)
{
    if (atomic_load(&s_upload_abort_alert) != 1) return;
    /* Existing 19-byte KEY_ERR/CMD_FILE/para=0/END_EST wire format. */
    static const uint8_t alert[19] = {
        0x45, 0x52, 0x52, 0x00, 0x46, 0x49, 0x4c, 0x45,
        0, 0, 0, 0, 0, 0, 0, 0, 0x45, 0x53, 0x54
    };
    size_t offset;
    if (!tcp_data_queue_acquire(queue, sizeof(alert), &offset, 0)) return;
    if (tcp_data_queue_write(queue, offset, 0, alert, sizeof(alert)) &&
        tcp_data_queue_commit_internal(queue, offset, sizeof(alert), true, true, NULL)) {
        atomic_store(&s_upload_abort_alert, 2);
    } else {
        tcp_data_queue_release(queue, offset);
    }
}

//通过事件回调实现wifi重连和tcp任务自动创建
void net_event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        //ESP_LOGI(TAG,"connect to the AP fail");
        system_state_post(&(system_event_t){ .id = SYS_EVT_WIFI_DISCONNECTED }, 0);
        s_wifi_has_ip = false;
        s_wifi_gateway_addr = 0;
        tcp_module_stop();
        printf("wifi disconected!\n");
        if (s_wifi_enabled && s_retry_num < 5) {
            // Reconnection settings come from the configuration snapshot.
            /*
            wifi_config_t sta_cfg = {0};
            strncpy((char *)sta_cfg.sta.ssid,
                    net_config_snapshot().config_wifi_ssid,
                    sizeof(sta_cfg.sta.ssid) - 1);
            sta_cfg.sta.ssid[sizeof(sta_cfg.sta.ssid) - 1] = '\0';

            strncpy((char *)sta_cfg.sta.password,
                    net_config_snapshot().config_wifi_password,
                    sizeof(sta_cfg.sta.password) - 1);
            sta_cfg.sta.password[sizeof(sta_cfg.sta.password) - 1] = '\0';

            ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg));
            */

            esp_wifi_connect();
            s_retry_num++;
            //ESP_LOGI(TAG, "retry to connect to the AP");
        } else {
            if(!system_state_is_time_valid()){
                on_espnow_request_ntp();
                //printf("request ntp from espnow!\n");
            }
            //esp_wifi_stop();//重连5s后停止wifi
            //
            s_retry_num = 0;
            nvs_param_t persistent = net_persistent_snapshot();
            if(persistent.flag3 != 6){
                printf("connect wifi%d fail,come back to default wifi6!\n",persistent.flag3);
                persistent.flag3 = 6;
                system_state_set_persistent(&persistent);
                wifi_reconnect();
            }else{

            // Reconnection settings come from the configuration snapshot.
            /*
            wifi_config_t sta_cfg = {0};
            strncpy((char *)sta_cfg.sta.ssid,
                    net_config_snapshot().config_wifi_ssid,
                    sizeof(sta_cfg.sta.ssid) - 1);
            sta_cfg.sta.ssid[sizeof(sta_cfg.sta.ssid) - 1] = '\0';

            strncpy((char *)sta_cfg.sta.password,
                    net_config_snapshot().config_wifi_password,
                    sizeof(sta_cfg.sta.password) - 1);
            sta_cfg.sta.password[sizeof(sta_cfg.sta.password) - 1] = '\0';

            ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg));
            */
            printf("connected default wifi6 5 times fail ,clear retry num and retry!\n");
            esp_wifi_connect();
            //printf("connected 5 times fail ,clear retry num!\n");
            //xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);
        }
        }
       // ESP_LOGI(TAG,"connect to the AP fail");
    } else if(event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_CONNECTED){
        system_state_post(&(system_event_t){ .id = SYS_EVT_WIFI_CONNECTED }, 0);
        //连上该wifi后将当前wifi flag设置写进nvs
        save_params_to_nvs();
    }else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {//这里意味着连上了热点
        ip_event_got_ip_t* event = (ip_event_got_ip_t*) event_data;
        ESP_LOGI(TAG, "got ip:" IPSTR " netmask:" IPSTR " gateway:" IPSTR,
                 IP2STR(&event->ip_info.ip), IP2STR(&event->ip_info.netmask),
                 IP2STR(&event->ip_info.gw));
        system_state_post(&(system_event_t){ .id = SYS_EVT_IP_ACQUIRED }, 0);
        s_wifi_has_ip = true;
        s_wifi_gateway_addr = event->ip_info.gw.addr;
        s_retry_num = 0;
        //xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
        tcp_retry_count = 0;
        /* Start the transport only after DHCP has supplied a usable route. */
        if (tcp_module_start() != ESP_OK) {
            ESP_LOGE(TAG, "failed to start TCP module after DHCP");
        }
    } 
       /*
    if (event_base == TCP_connection) {
        if (event_id == TCP_EVENT_CONNECTED) {
            ESP_LOGI(TAG, "TCP connected");
        }else if (event_id == TCP_EVENT_DISCONNECTED) {
            ESP_LOGI(TAG, "TCP disconnected");
            if(system_state_is_tcp_connected()){
                system_state_post(&(system_event_t){ .id = SYS_EVT_TCP_DISCONNECTED }, 0);
                restart_tcp_connection();               
            }
                
        } 
    }
        */
    
}
//解析命令部分,共十六种指令
dss_ctr_t parse_tcp_cmd(const char *input){

    printf("parse trriger\n");
    dss_ctr_t parsed;

    //比较函数
    // UUID
    if (memcmp(input + 4, command_UUID, 4) == 0) {parsed.cmd  = CMD_UUID;parsed.para = *(uint64_t*)(input + 8);}
    // GPS
    else if (memcmp(input + 4, command_GPS, 4) == 0) {parsed.cmd  = CMD_GPS;parsed.para = *(uint64_t*)(input + 8);}
    // BAT
    else if (memcmp(input + 4, command_BAT, 4) == 0) {parsed.cmd  = CMD_BAT;parsed.para = *(uint64_t*)(input + 8);}
    // FILE
    else if (memcmp(input + 4, command_FILE, 4) == 0) {parsed.cmd  = CMD_FILE;parsed.para = *(uint64_t*)(input + 8);}
    // SR
    else if (memcmp(input + 4, command_SR, 4) == 0) {parsed.cmd  = CMD_SR;parsed.para = *(uint64_t*)(input + 8);}
    // GAIN
    else if (memcmp(input + 4, command_GAIN, 4) == 0) {parsed.cmd  = CMD_GAIN;parsed.para = *(uint64_t*)(input + 8);}
    // WIFI
    else if (memcmp(input + 4, command_WIFI, 4) == 0) {parsed.cmd  = CMD_WIFI;parsed.para = *(uint64_t*)(input + 8);}
    // TCP
    else if (memcmp(input + 4, command_TCP, 4) == 0) {parsed.cmd  = CMD_TCP;parsed.para = *(uint64_t*)(input + 8);}
    // DATA
    else if (memcmp(input + 4, command_DATA, 4) == 0) {parsed.cmd  = CMD_DATA;parsed.para = *(uint64_t*)(input + 8);}
    // STA
    else if (memcmp(input + 4, command_STA, 4) == 0) {
        parsed.cmd = CMD_STA;
        parsed.para = 0;
        for (unsigned i = 0; i < 8; ++i)
            parsed.para |= (uint64_t)(uint8_t)input[8 + i] << (8 * i);
    }
    // STAG
    else if (memcmp(input + 4, command_STAG, 4) == 0) {parsed.cmd  = CMD_STAG;parsed.para = *(uint64_t*)(input + 8);}
    // SLEP
    else if (memcmp(input + 4, command_SLEP, 4) == 0) {parsed.cmd  = CMD_SLEP;parsed.para = *(uint64_t*)(input + 8);}
    // SLPC: persistent sleep configuration
    else if (memcmp(input + 4, command_SLPC, 4) == 0) {parsed.cmd  = CMD_SLPC;memcpy(&parsed.para, input + 8, sizeof(parsed.para));}
    else if (memcmp(input + 4, command_IRWK, 4) == 0) {
        parsed.cmd = CMD_IRWK;
        parsed.para = 0;
        for (unsigned i = 0; i < 8; ++i)
            parsed.para |= (uint64_t)(uint8_t)input[8 + i] << (8 * i);
    }
    // REC
    else if (memcmp(input + 4, command_REC, 4) == 0) {parsed.cmd  = CMD_REC;parsed.para = *(uint64_t*)(input + 8);}
    // NTP
    else if (memcmp(input + 4, command_NTP, 4) == 0) {parsed.cmd  = CMD_NTP;parsed.para = *(uint64_t*)(input + 8);}
    //RM
    else if (memcmp(input + 4, command_RM, 4) == 0) {parsed.cmd  = CMD_RM;parsed.para = *(uint64_t*)(input + 8);}
    //ADS
    else if (memcmp(input + 4, command_ADS, 4) == 0) {parsed.cmd  = CMD_ADS;parsed.para = *(uint64_t*)(input + 8);}
    //PPS
    else if (memcmp(input + 4, command_PPS, 4) == 0) {parsed.cmd  = CMD_PPS;parsed.para = *(uint64_t*)(input + 8);}
    //LED
    else if (memcmp(input + 4, command_LED, 4) == 0) {parsed.cmd  = CMD_LED;parsed.para = *(uint64_t*)(input + 8);}
    //OTA
    else if (memcmp(input + 4, command_OTA, 4) == 0) {parsed.cmd  = CMD_OTA;parsed.para = *(uint64_t*)(input + 8);}
    //CFG
    else if (memcmp(input + 4, command_CFG, 4) == 0) {parsed.cmd  = CMD_CFG;parsed.para = *(uint64_t*)(input + 8);}
    //offset
    else if (memcmp(input + 4, command_offset, 4) == 0) {parsed.cmd  = CMD_OFS;parsed.para = *(uint64_t*)(input + 8);}
    //rst
    else if (memcmp(input + 4, command_restart, 4) == 0) {parsed.cmd  = CMD_RST;parsed.para = *(uint64_t*)(input + 8);}
    //uwb
    else if (memcmp(input + 4, command_UWB, 4) == 0) {parsed.cmd  = CMD_UWB;parsed.para = *(uint64_t*)(input + 8);}
    //brod
    else if (memcmp(input + 4, command_BROD, 4) == 0) {parsed.cmd  = CMD_BROD;parsed.para = *(uint64_t*)(input + 8);}
    else if (memcmp(input + 4, command_CDRF, 4) == 0) {parsed.cmd  = CMD_CDRF;parsed.para = *(uint64_t*)(input + 8);}
    else if (memcmp(input + 4, command_TSRC, 4) == 0) {
        parsed.cmd = CMD_TSRC;
        parsed.para = 0;
        for (unsigned i = 0; i < 8; ++i)
            parsed.para |= (uint64_t)(uint8_t)input[8 + i] << (8 * i);
    }
    else if (memcmp(input + 4, command_TEST, 4) == 0) {parsed.cmd  = CMD_TEST;parsed.para = *(uint64_t*)(input + 8);}
    return parsed;
}

/* Legacy monolithic receiver retained below only as historical reference;
 * production entry points use tcp_transport + tcp_protocol. */
#if 0
// tcp接收任务，创建socket，监听tcp指令并做初步分析
// 两个while(1)嵌套，外层负责重连，内层负责接收tcp消息
void tcp_reciever_task(void *parm)
{
    (void)parm; // Explicitly ignore the parameter to avoid warnings
    ESP_LOGI(TAG, "tcp_client_task started");

    char tcp_cmd[32];
    dss_ctr_t tcp_cmd_parsed;
    char rx_buffer[6144]; // for now use this size, later we can change it to a dynamic size
    int addr_family = 0;
    int ip_protocol = 0;
    //这里还有一个while1，
    while (1) {
      
        printf("tcp_reciever_task first loop\n");

        // 关闭本任务
        if (!s_tcp_requested) {
            ESP_LOGI(TAG, "TCP is turned off, tcp_reciever_task exiting gracefully");
            xTaskCreatePinnedToCore(udp_receiver_task, "udp_receiver_task", 8182, NULL, 3, &UDP_receive_task_t, 0); 
            ESP_LOGI(TAG, "TCP is turned off, create UDP!");

            if (sock >= 0) {
                xSemaphoreTake(TCP_semaphore, portMAX_DELAY);
                shutdown(sock, SHUT_RDWR);
                close(sock);
                sock = -1;
                xSemaphoreGive(TCP_semaphore);
            }
            
            // 清空任务句柄
            tcp_reciever_handle = NULL;
            vTaskDelete(NULL);  // 自删除
            return;
        }

        /* Wait for a usable station address instead of consuming all TCP
         * retries while WiFi is disconnected. */
        if (!s_wifi_has_ip) {
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        // 一些局部变量
        esp_dss_config_t config = net_config_snapshot();
        struct sockaddr_in dest_addr;
        int err = -1;
        int retry_count = 0;
        const int max_retries = 5;
        if (config.config_host_port <= 0 || config.config_host_port > UINT16_MAX ||
            !make_tcp_destination(&config, (uint16_t)config.config_host_port,
                                  &dest_addr, "Main")) {
            system_state_post(&(system_event_t){ .id = SYS_EVT_TCP_DISCONNECTED }, 0);
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }

        // 重连逻辑
        do {
            if (!s_wifi_has_ip) {
                break;
            }
        #if defined(CONFIG_IPV4)
            addr_family = AF_INET;
            ip_protocol = IPPROTO_IP;
        #endif
            xSemaphoreTake(TCP_semaphore, portMAX_DELAY );//pdMS_TO_TICKS(500) portMAX_DELAY
            sock =  socket(addr_family, SOCK_STREAM, ip_protocol);
            if (sock >= 0) {
                initialize_timeout();
            }
            xSemaphoreGive(TCP_semaphore);
            if (sock < 0) {
                ESP_LOGE(TAG, "Unable to create socket: errno %d", errno);
                err = -1;
            } else {
                xSemaphoreTake(TCP_semaphore,portMAX_DELAY  );
                err = connect(sock, (struct sockaddr *)&dest_addr, sizeof(dest_addr));
                xSemaphoreGive(TCP_semaphore);
            }
            //ESP_LOGI(TAG, "Connection attempt %d", tcp_retry_count + 1);

            if (err != 0) {
                int connect_errno = errno;
                system_state_post(&(system_event_t){ .id = SYS_EVT_TCP_DISCONNECTED }, 0);
                ESP_LOGE(TAG, "TCP connect failed: errno=%d (%s), retry %d/%d",
                         connect_errno, strerror(connect_errno),
                         tcp_retry_count + 1, max_retries);
                close_main_tcp_socket("connect failed");
                //printf("3\n");
                vTaskDelay(pdMS_TO_TICKS(1000)); // Wait 1 second before retrying
               // printf("4\n");
                tcp_retry_count++;
            }
        } while (err != 0 && tcp_retry_count < max_retries && s_tcp_requested && s_wifi_has_ip);

       

        if (err != 0) {
            tcp_retry_count = 0;
            if (s_wifi_has_ip) {
                ESP_LOGE(TAG, "Failed to connect after %d retries; retrying in 5 seconds", max_retries);
                vTaskDelay(pdMS_TO_TICKS(5000));
            } else {
                ESP_LOGI(TAG, "TCP reconnect paused until WiFi gets an IP");
            }
            continue;
        }else{
            system_state_post(&(system_event_t){ .id = SYS_EVT_TCP_CONNECTED }, 0);
            ESP_LOGI(TAG, "TCP Successfully connected!");          
        }

        int64_t last_activity_us = esp_timer_get_time();

        // tcp信息处理逻辑
        while (1) {
            // 在内层接收循环中也检查状态            
            if (!s_tcp_requested) {
                ESP_LOGI(TAG, "TCP turned off during data reception, exiting");
                xTaskCreatePinnedToCore(udp_receiver_task, "udp_receiver_task", 8182, NULL, 3, &UDP_receive_task_t, 0); 
                ESP_LOGI(TAG, "TCP is turned off, create UDP!");
                
                // 关闭socket
                if (sock >= 0) {
                    xSemaphoreTake(TCP_semaphore, portMAX_DELAY);
                    shutdown(sock, SHUT_RDWR);
                    close(sock);
                    sock = -1;
                    xSemaphoreGive(TCP_semaphore);
                }
                
                tcp_reciever_handle = NULL;
                vTaskDelete(NULL);
                return;
            }
                



            int len = recv(sock, rx_buffer, sizeof(rx_buffer) - 1, 0);
            if(len > 0) {
                last_activity_us = esp_timer_get_time();
                rx_buffer[len] = '\0';
                const int dump_len = len < 64 ? len : 64;
                printf("TCP RX (%d bytes): ", len);
                for (int i = 0; i < dump_len; i++) {
                    printf("%02X ", (unsigned char)rx_buffer[i]);
                }
                if (dump_len < len) {
                    printf("... ");
                }
                printf("\n");
                /* SD upload control frames use a length-delimited binary
                 * envelope.  Handle them before the legacy ASCII command
                 * parser; unrelated frames are left for the existing path. */
                if (handle_sd_upload_stream((const uint8_t *)rx_buffer,
                                            (size_t)len)) {
                    continue;
                }
            }
            //ESP_LOGI(TAG, "Received %d bytes from %s:", len, host_ip);
            //ESP_LOGI(TAG, "%s", rx_buffer);
            // check if the message is an ack message
            if (len == 0) {
                ESP_LOGW(TAG, "TCP peer closed the connection");
                close_main_tcp_socket("peer closed connection");
                system_state_post(&(system_event_t){ .id = SYS_EVT_TCP_DISCONNECTED }, 0);
                break;
            } else if (len < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    if (!system_state_is_heartbeat_enabled()) {
                        /* Suppressed periods may legitimately be silent. Give
                         * the connection a fresh timeout window on resume. */
                        last_activity_us = esp_timer_get_time();
                        continue;
                    }
                    int64_t idle_us = esp_timer_get_time() - last_activity_us;
                    if (idle_us < (int64_t)TCP_HEARTBEAT_TIMEOUT_SEC * 1000000LL) {
                        continue;
                    }

                    ESP_LOGW(TAG, "TCP heartbeat timeout after %d seconds",
                             TCP_HEARTBEAT_TIMEOUT_SEC);
                    close_main_tcp_socket("heartbeat timeout");
                } else {
                    ESP_LOGE(TAG, "recv failed: errno %d", errno);
                    close_main_tcp_socket("receive error");
                }
                system_state_post(&(system_event_t){ .id = SYS_EVT_TCP_DISCONNECTED }, 0);
                break;
            //心跳检测
            } else if (len >= (int)sizeof(heartbeat_chk) &&
                       memcmp(rx_buffer, heartbeat_chk, sizeof(heartbeat_chk)) == 0)
            {
                if (!system_state_is_heartbeat_enabled()) {
                    ESP_LOGI(TAG, "TCP RX heartbeat HRT; ALE response suppressed by system state");
                    continue;
                }

                ESP_LOGI(TAG, "TCP RX heartbeat HRT; queueing ALE response");
                add_high_priority_to_tcp_queue(&tcp_outgoing_queue,
                                               heartbeak_resp,
                                               sizeof(heartbeak_resp));
            
            // ack 信息
            } else if (rx_buffer[1] == ACK_header[0] && rx_buffer[2] == ACK_header[1] && rx_buffer[3] == ACK_header[2]) // check if it is an ack message
            {
               
                ESP_LOGI(TAG, "Received ACK message");
               
            // AT指令处理
            } else if (rx_buffer[0] == AT_header[0] && rx_buffer[1] == AT_header[1] && rx_buffer[2] == AT_header[2] && rx_buffer[3] == AT_header[3]) 
            {
                ESP_LOGI(TAG,"Received AT command\n");
                if(rx_buffer[16] == EAT_ender[0] && rx_buffer[17] == EAT_ender[1] && rx_buffer[18] == EAT_ender[2] ){
                    ESP_LOGI(TAG,"Received FULL AT command\n");
                    memcpy(tcp_cmd,rx_buffer, 19); //将整条指令复制警tcp_cmd缓冲中
                    tcp_cmd[19] = '\0';
                   // printf(tcp_cmd);
                    tcp_cmd_parsed = parse_tcp_cmd(tcp_cmd);
                    control_queue_send_command(&tcp_cmd_parsed, pdMS_TO_TICKS(1000), 1);

                }else{
                    ESP_LOGI(TAG,"not Received full AT command\n");
                }
                
            // NTP包
            } else if(rx_buffer[0] == 'T' && rx_buffer[1] == 'I' && rx_buffer[2] == 'M' && rx_buffer[3] == 'E'){//其实要改很简单，把这个24改成32就行
                ESP_LOGI(TAG,"Received NTP packet\n");
                if(rx_buffer[28] == EOF_ender[0] && rx_buffer[29] == EOF_ender[1] && rx_buffer[30] == EOF_ender[2] ){
                    int64_t t1=0, t2=0, t3=0;
                    for (int i=4; i<12; i++) {
                    t1      = (t1 << 8)      | rx_buffer[i];
                    t2      = (t2 << 8)      | rx_buffer[8 + i];
                    t3      = (t3 << 8)      | rx_buffer[16 + i];
                    }
                // 这里可以加简单合理性检测，比如 t1_resp、t2、t3 不为0或时间范围判断
                ESP_LOGI(TAG, "NTP pacekt recv :T1=%lld, T2=%lld, T3=%lld\n", t1, t2, t3);
                if(t1 == ntp_t1){
                    printf("correct t1 check, ntp start\n");
                    int64_t t4 = esp_timer_get_time()/1000;//us -> ms
                    int64_t delay = ((t4 - t1) - (t3 - t2)) / 2;
                    int64_t offset = ((t2 - t1) + (t3 - t4)) / 2;
                    //uint64_t new_time = t4 + offset;
                    time_offset = offset*1000;//更新time_offset，ms->us
                    system_state_set_last_sync(4, t4 * 1000 + time_offset);
                    system_state_post(&(system_event_t){ .id = SYS_EVT_NTP_VALID }, 0);
                    ESP_LOGI(TAG, "timeoffset : %lld\n", time_offset);
                }else{
                    printf("wrong t1 check, ntp failed\n");
                }
                }else{
                    ESP_LOGI(TAG,"not Received full NTP packet\n");
                }
            
            // CFG包
            }else if(rx_buffer[0] == 'C' && rx_buffer[1] == 'F' && rx_buffer[2] == 'G' && rx_buffer[3] == '\0'){
                ESP_LOGI(TAG,"Received CFG packet\n");
                int config_len = 0;
                if (rx_buffer[113] == 'E' && rx_buffer[114] == 'O' && rx_buffer[115] == 'C') {
                    config_len = 109;
                } else if (rx_buffer[109] == 'E' && rx_buffer[110] == 'O' && rx_buffer[111] == 'C') {
                    config_len = 105;
                }

                if(config_len != 0){
                    esp_dss_config_t temp_cfg = net_config_snapshot();
                    int parsed = deserialize_config((uint8_t *)(rx_buffer + 4), config_len, &temp_cfg);
                    
                    if (parsed != config_len) {
                        printf("Config parse failed: only %d bytes parsed\n", parsed);
                        //return false;
                    }else{
                        system_state_submit_config(&temp_cfg);
                        //free_sample_cpu_mem();
                        //restart_sample_cpu_mem();
                        change_sample_rate(temp_cfg.config_sample_rate);
                        printf("Config updated successfully:\n");
                        printf("  TIM: %.9s\n", temp_cfg.config_tim);
                        printf("  SSID: %.17s\n", temp_cfg.config_wifi_ssid);
                        printf("  IP: %.46s\n", temp_cfg.config_host_ip);
                        printf("  Port: %d\n", temp_cfg.config_host_port);
                        printf("  Tri Mode: %d\n", temp_cfg.config_tri_mode);
                        printf("  Tri Num: %llu\n", temp_cfg.config_tri_num);
                        printf("  Record Num: %d\n", temp_cfg.config_record_num);
                        printf("  Sample Rate: %d\n", temp_cfg.config_sample_rate);
                        printf("  Data Mode: %d\n", temp_cfg.data_mode);
                    }

                }else{
                    ESP_LOGI(TAG,"not Received full CFG packet\n");
                }

            // UUID包
            } else if(rx_buffer[0] == command_UUID[0] && rx_buffer[1] == command_UUID[1] && rx_buffer[2] == command_UUID[2] && rx_buffer[3] == command_UUID[3]){
                if(rx_buffer[36] == EOU_ender[0] && rx_buffer[37] == EOU_ender[1] && rx_buffer[38] == EOU_ender[2]){
                    printf("123\n");
                    memcpy(UUID, rx_buffer + 4 , 32);//先放在全局变量中
                    nvs_write_uuid();//写进NVS
                    ESP_LOGI(TAG,"Received UUID and write in NVS");
                    //打印收到的UUID
                    printf("Received UUID: ");
                    for (int i = 0; i < 32; i++) {
                        printf("%02x", UUID[i]);
                    }
                    printf("\n");
                    //add_to_tcp_queue(&tcp_outgoing_queue,UUID,32);//再发回UUID
                    //ESP_LOGI(TAG,"send UUID to edge\n");

                }else{
                    printf("1234\n");
                    //memcpy(UUID, rx_buffer + 3 , 32);//先放在全局变量中
                    //nvs_write_uuid();//写进NVS
                    //ESP_LOGI(TAG,"Received UUID and write in NVS");
                    ESP_LOGI(TAG,"not Received full UUID");
                }
            
            //  OTA包
            }else if(rx_buffer[0] == command_OTA[0] && rx_buffer[1] == command_OTA[1] && rx_buffer[2] == command_OTA[2] && rx_buffer[3] == command_OTA[3]){
                ESP_LOGI(TAG, "Received OTA packet");
                
                // 校验包长度（至少要有头4字节 + 序号4字节 + 尾3字节 = 11字节）
                if (len < 11) {
                    ESP_LOGW(TAG, "OTA packet too short: %d bytes (minimum 11 bytes)", len);
                    continue;
                }
                // 若上位机按 5120 字节一包发送，则将当前包聚合到 5120 字节
                if (len < 5120) {
                    int need = 5120 - len;

                    // 保存并临时提高 socket 接收超时为 200ms，聚合结束后恢复
                    struct timeval old_to = {0};
                    socklen_t optlen = sizeof(old_to);
                    if (getsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &old_to, &optlen) != 0) {
                        old_to.tv_sec = timeout.tv_sec;      // 回退到全局记录
                        old_to.tv_usec = timeout.tv_usec;
                    }
                    struct timeval tmp_to = { .tv_sec = 0, .tv_usec = 200000 }; // 200ms
                    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tmp_to, sizeof(tmp_to));

                    // 设定聚合的最大等待时长（例如 300ms）
                    int64_t start_us = esp_timer_get_time();
                    const int64_t max_wait_us = 300000; // 300ms

                    while (need > 0) {
                        int n2 = recv(sock, rx_buffer + len, need, 0);
                        if (n2 <= 0) {
                            int64_t elapsed = esp_timer_get_time() - start_us;
                            if (elapsed >= max_wait_us) {
                                ESP_LOGW(TAG, "OTA aggregation timeout after %lld us, total=%d", (long long)elapsed, len);
                                break; // 超时退出聚合
                            }
                            // 未超时则继续尝试，recv 受 SO_RCVTIMEO 保护（200ms）
                            continue;
                        }
                        len += n2;
                        need -= n2;
                    }

                    // 恢复原超时
                    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &old_to, sizeof(old_to));

                    if (len < (int)sizeof(rx_buffer)) {
                        rx_buffer[len] = 0; // 维护字符串结尾（尽管后面按二进制处理）
                    }
                    ESP_LOGI(TAG, "OTA aggregated len=%d", len);
                }
                // 校验尾部标识 EOO
                if (rx_buffer[len-3] == EOO_ender[0] && 
                    rx_buffer[len-2] == EOO_ender[1] && 
                    rx_buffer[len-1] == EOO_ender[2]) {
                    
                    ESP_LOGI(TAG, "Received FULL OTA packet with valid EOO ender");
                    
                    // 提取包序号（4字节，小端序）
                    uint32_t packet_seq = (uint32_t)(rx_buffer[4]) | 
                                         ((uint32_t)(rx_buffer[5]) << 8) | 
                                         ((uint32_t)(rx_buffer[6]) << 16) | 
                                         ((uint32_t)(rx_buffer[7]) << 24);
                    
                    ESP_LOGI(TAG, "OTA packet sequence number: %lu", packet_seq);
                    
                    // 声明静态变量保存上次接收的包序号
                    static uint32_t last_ota_seq = 0xFFFFFFFF;  // 初始值为最大值，表示未接收过
                    
                    if (packet_seq == 0 && last_ota_seq != 0xFFFFFFFF) {
                        ESP_LOGW(TAG, "OTA: detected new session start (seq=0), reset last_ota_seq");
                        last_ota_seq = 0xFFFFFFFF;
                    }

                    // 检查包序号的合理性
                    if (last_ota_seq != 0xFFFFFFFF) {
                        // 不是第一个包，检查序号
                        if (packet_seq == last_ota_seq) {
                            ESP_LOGW(TAG, "Duplicate OTA packet detected (seq=%lu), ignoring", packet_seq);
                            continue;
                        } else if (packet_seq < last_ota_seq) {
                            ESP_LOGW(TAG, "Out-of-order OTA packet (seq=%lu, expected > %lu), ignoring", 
                                     packet_seq, last_ota_seq);
                            continue;
                        } else if (packet_seq != last_ota_seq + 1 && packet_seq != 0xFFFFFFFF) {
                            ESP_LOGW(TAG, "Missing OTA packets detected (received seq=%lu, expected seq=%lu)", 
                                     packet_seq, last_ota_seq + 1);
                            // 这里可以选择：
                            // 选项1：继续处理（允许丢包）
                            // 选项2：拒绝处理（严格模式）
                            // 当前选择：继续处理但记录警告
                        } else if(packet_seq == 0xFFFFFFFF){
                            ESP_LOGW(TAG, "receive last packet!");
                        }
                    } else {
                        // 第一个包，检查是否从0开始
                        if (packet_seq != 0) {
                            ESP_LOGW(TAG, "First OTA packet should start from 0, but got %lu", packet_seq);
                        }
                    }
                    
                    // 更新上次接收的包序号
                    last_ota_seq = packet_seq;
                    
                    // 计算有效数据长度（去掉头部4字节和序号4字节）
                    int payload_len = len - 4 - 4 - 3;
                    
                    if (payload_len > 0) {
                        // 如果 ota_buf 未分配，先分配内存
                        if (ota_buf == NULL) {
                            ota_buf = (uint8_t *)malloc(6144);
                            if (ota_buf == NULL) {
                                ESP_LOGE(TAG, "Failed to allocate OTA buffer");
                                continue;
                            }
                            ESP_LOGI(TAG, "OTA buffer allocated (1024 bytes)");
                        }
                        
                        // 检查有效载荷长度是否超过缓冲区
                        if (payload_len > 6144) {
                            ESP_LOGW(TAG, "OTA payload too large: %d bytes, truncating to 1024", payload_len);
                            payload_len = 6144;
                        }
                        
                        // 将数据拷贝到 ota_buf（跳过头部4字节和序号4字节）
                        memcpy(ota_buf, rx_buffer + 8, payload_len);
                        
                        ESP_LOGI(TAG, "Copied %d bytes OTA data to buffer (seq=%lu)", payload_len, packet_seq);
                        ESP_LOG_BUFFER_HEX_LEVEL(TAG, ota_buf, 
                                                 payload_len > 64 ? 64 : payload_len, 
                                                 ESP_LOG_INFO);
                        
                        // 数据拷贝完成后，向 OTA 队列发送当前包序号
                        last_ota_payload_len = payload_len;
                        if (ota_tcp_t != NULL) {
                            if (xQueueSend(ota_tcp_t, &packet_seq, pdMS_TO_TICKS(100)) == pdPASS) {
                                ESP_LOGI(TAG, "Sent packet seq=%lu to OTA queue", packet_seq);
                            } else {
                                ESP_LOGW(TAG, "Failed to send packet seq=%lu to OTA queue (queue full?)", packet_seq);
                            }
                        } else {
                            ESP_LOGW(TAG, "OTA queue not initialized, skipping notification");
                        }
                        
                    } else {
                        ESP_LOGW(TAG, "OTA packet has no payload data (seq=%lu)", packet_seq);
                        if (ota_tcp_t != NULL) {
                            if (xQueueSend(ota_tcp_t, &packet_seq, pdMS_TO_TICKS(100)) == pdPASS) {
                                ESP_LOGI(TAG, "Sent packet seq=%lu to OTA queue", packet_seq);
                            } else {
                                ESP_LOGW(TAG, "Failed to send packet seq=%lu to OTA queue (queue full?)", packet_seq);
                            }
                        } else {
                            ESP_LOGW(TAG, "OTA queue not initialized, skipping notification");
                        }
                    }
                    
                } else {
                    ESP_LOGW(TAG, "OTA packet missing EOO ender");
                    ESP_LOGW(TAG, "Last 3 bytes: %02X %02X %02X (expected: 45 4F 4F)", 
                             rx_buffer[len-3], rx_buffer[len-2], rx_buffer[len-1]);
                }

            }
            /* really don't know why this is here*/
            //问题在于，这里break
            if (sock == -1) {
                ESP_LOGE(TAG, "SOCK down");
                xSemaphoreTake(TCP_semaphore, portMAX_DELAY );
                shutdown(sock, 0);
                xSemaphoreGive(TCP_semaphore);
                close(sock);
                break; 
            }
        }
    }
}

//生成ackmsg
uint32_t generate_randome_ack_msg()
{
    // a byte array, start witha randown uint8 numbers, followed by the ACK_header
    uint32_t ack_msg_sent = 0;
    uint8_t rng_number = rand() %128;
    if (rng_number == 0) {
        rng_number = 1; // make sure the number is not zero
    }
    ack_msg_sent = rng_number | ACK_header[0] << 8 | ACK_header[1] << 16 | ACK_header[2]<<24;
    return ack_msg_sent;
}


#endif /* end legacy monolithic receiver */

/* Compatibility symbol for old modules; it never creates a second receiver. */
void tcp_reciever_task(void *parm)
{
    (void)parm;
    (void)tcp_module_start();
    vTaskDelete(NULL);
}

// Send a complete application packet. TCP send() may accept only a prefix.
// Checked under TCP_semaphore, including retries and ring wrap-around.
static bool packet_current(const TCP_packet *packet, int fd)
{
    return !packet->session_bound || (fd == sock && tcp_module_is_connected() &&
            packet->epoch == tcp_protocol_connection_epoch());
}

static bool tcp_send_all(int active_socket, const uint8_t *data, size_t length, const TCP_packet *packet)
{
    const TickType_t retry_delay = pdMS_TO_TICKS(10U);
    const int64_t no_progress_timeout_ms = 0; /* Zero: retry backpressure without a deadline. */
    int send_flags = 0;
#ifdef MSG_DONTWAIT
    send_flags = MSG_DONTWAIT;
#endif
    size_t sent_total = 0;
    unsigned retry_count = 0;
    int64_t last_progress_us = esp_timer_get_time();
    while (sent_total < length) {
        TCP_SEND_TRACE("TCP send enter: sock=%d sent=%u segment_len=%u request=%u",
                       active_socket, (unsigned)sent_total, (unsigned)length,
                       (unsigned)(length - sent_total));
#if TCP_SEND_TRACE_ENABLED
        int64_t call_start_us = esp_timer_get_time();
#endif
#if SD_TX_DIAGNOSTICS_ENABLED
        sd_tx_diag_stage(SD_DIAG_TX, "wait_socket_lock");
#endif
        xSemaphoreTake(TCP_semaphore, portMAX_DELAY);
#if SD_TX_DIAGNOSTICS_ENABLED
        sd_tx_diag_send_enter(active_socket, length - sent_total, send_flags);
#endif
        if (!packet_current(packet, active_socket)) {
            xSemaphoreGive(TCP_semaphore);
            return false;
        }
        int sent = send(active_socket, data + sent_total,
                        length - sent_total, send_flags);
        int send_errno = sent < 0 ? errno : 0;
#if SD_TX_DIAGNOSTICS_ENABLED
        sd_tx_diag_send_return(sent, send_errno);
#endif
        xSemaphoreGive(TCP_semaphore);
#if TCP_SEND_TRACE_ENABLED
        int64_t call_elapsed_us = esp_timer_get_time() - call_start_us;
        TCP_SEND_TRACE("TCP send return: sock=%d ret=%d errno=%d elapsed_ms=%lld",
                       active_socket, sent, send_errno,
                       (long long)(call_elapsed_us / 1000));
#endif
        if (sent > 0) {
            sent_total += (size_t)sent;
            retry_count = 0;
            last_progress_us = esp_timer_get_time();
            continue;
        }
        if (sent < 0 && send_errno == EINTR) {
            continue;
        }
        if (sent < 0 && (send_errno == EAGAIN || send_errno == EWOULDBLOCK)) {
            ++retry_count;
            int64_t no_progress_ms =
                (esp_timer_get_time() - last_progress_us) / 1000;
            if (no_progress_timeout_ms > 0 && no_progress_ms >= no_progress_timeout_ms) {
                ESP_LOGE(TAG,
                         "TCP nonblocking send timeout at %u/%u bytes: "
                         "retries=%u no_progress_ms=%lld errno=%d",
                         (unsigned)sent_total, (unsigned)length, retry_count,
                         (long long)no_progress_ms, send_errno);
                return false;
            }
            if (retry_count == 1U || retry_count % 100U == 0U) {
                ESP_LOGI(TAG,
                         "TCP send backpressure at %u/%u bytes: "
                         "retry=%u no_progress_ms=%lld errno=%d",
                         (unsigned)sent_total, (unsigned)length, retry_count,
                         (long long)no_progress_ms, send_errno);
            }
            TCP_SEND_TRACE("TCP send backpressure: sent=%u/%u retry=%u no_progress_ms=%lld errno=%d",
                           (unsigned)sent_total, (unsigned)length, retry_count,
                           (long long)no_progress_ms, send_errno);
#if SD_TX_DIAGNOSTICS_ENABLED
            sd_tx_diag_stage(SD_DIAG_TX, "backpressure");
#endif
            vTaskDelay(retry_delay > 0 ? retry_delay : 1);
            continue;
        }
        ESP_LOGE(TAG, "TCP send stopped at %u/%u bytes: errno=%d",
                 (unsigned)sent_total, (unsigned)length, send_errno);
        return false;
    }
    return true;
}

static bool tcp_send_one_queued_packet(TCP_data_queue *queue,
                                       int active_socket,
                                       const char *connection_name)
{
    TCP_packet packet;
#if SD_TX_DIAGNOSTICS_ENABLED
    sd_tx_diag_stage(SD_DIAG_TX, "queue_wait");
#endif
    if (queue == NULL || queue->ready_queue == NULL ||
        xQueueReceive(queue->ready_queue, &packet,
                      pdMS_TO_TICKS(100)) != pdTRUE) {
        return false;
    }

    TCP_SEND_TRACE("TCP packet dequeued: conn=%s sock=%d offset=%u len=%u; waiting ring mutex",
                   connection_name, active_socket, (unsigned)packet.offset,
                   (unsigned)packet.length);
#if SD_TX_DIAGNOSTICS_ENABLED
    sd_tx_diag_frame(packet.length);
    sd_tx_diag_stage(SD_DIAG_TX, "wait_ring_lock");
#endif
    xSemaphoreTake(queue->mutex, portMAX_DELAY);
    tcp_ring_record *record = tcp_ring_find(&queue->ring, packet.offset);
    bool valid = record && record->state == TCP_RING_QUEUED && record->length == packet.length;
    xSemaphoreGive(queue->mutex);
    bool sent_ok = false;
#if TCP_SEND_TRACE_ENABLED
    int64_t send_us = 0;
#endif
    if (valid) {
#if TCP_SEND_TRACE_ENABLED
        int64_t send_start_us = esp_timer_get_time();
#endif
        size_t first = queue->ring.capacity - packet.offset;
        if (first > packet.length) first = packet.length;
        sent_ok = tcp_send_all(active_socket, queue->buffer_pool + packet.offset, first, &packet);
        if (sent_ok && packet.length > first)
            sent_ok = tcp_send_all(active_socket, queue->buffer_pool, packet.length - first, &packet);
#if TCP_SEND_TRACE_ENABLED
        send_us = esp_timer_get_time() - send_start_us;
#endif
        if (!sent_ok) {
            /* A partial frame cannot be followed by another frame on this
             * stream. Wake the receiver to perform its existing close/retry. */
#if SD_TX_DIAGNOSTICS_ENABLED
            sd_tx_diag_stage(SD_DIAG_TX, "shutdown");
#endif
            xSemaphoreTake(TCP_semaphore, portMAX_DELAY);
            if (packet_current(&packet, active_socket)) shutdown(active_socket, SHUT_RDWR);
            xSemaphoreGive(TCP_semaphore);
        }
    } else {
        ESP_LOGE(TAG, "%s TCP queue contained an invalid buffer offset",
                 connection_name);
    }
#if TCP_SEND_TRACE_ENABLED
    TCP_SEND_TRACE("TCP send %s: len=%u send_ms=%lld",
                   sent_ok ? "success" : "failed", (unsigned)packet.length,
                   (long long)(send_us / 1000));
#endif

    if (packet.upload_abort_alert)
        atomic_store(&s_upload_abort_alert, sent_ok ? 0 : 1);
#if SD_TX_DIAGNOSTICS_ENABLED
    sd_tx_diag_stage(SD_DIAG_TX, "release_ring");
#endif
    if (valid) tcp_data_queue_release(queue, packet.offset);
    TCP_SEND_TRACE("TCP ring released: offset=%u len=%u free_bytes=%u",
                   (unsigned)packet.offset, (unsigned)packet.length,
                   (unsigned)tcp_data_queue_free_bytes(queue));
    return sent_ok;
}

//发送outgoing队列中的数据
void TCP_send_response_task(void *parm)
{
    ESP_LOGI(TAG, "TCP_send_response_task started");
    
    while(1){
        // 检查 TCP 开关状态，如果关闭则自删除
        if (!s_tcp_requested) {
            ESP_LOGI(TAG, "TCP is turned off, TCP_send_response_task exiting gracefully");
            
            // 清空任务句柄
            TCP_send_response_handle = NULL;
            sd_tx_diag_stage(SD_DIAG_TX, "stopped");
            vTaskDelete(NULL);  // 自删除
            return;
        }

        sd_tx_diag_stage(SD_DIAG_TX, "socket_snapshot");
        int active_socket = tcp_module_socket_snapshot();
        if (tcp_outgoing_queue != NULL && active_socket >= 0 &&
            tcp_module_is_connected()) {
            sd_tx_diag_stage(SD_DIAG_TX, "abort_alert");
            tcp_queue_pending_upload_alert(tcp_outgoing_queue);
            (void)tcp_send_one_queued_packet(tcp_outgoing_queue, active_socket, "main");
            /* Temporarily disabled to measure SD upload throughput without
             * the one-tick (10 ms at 100 Hz) per-frame send gap. */
            // const TickType_t send_gap = pdMS_TO_TICKS(1);
            // vTaskDelay(send_gap > 0 ? send_gap : 1);
        } else {
            sd_tx_diag_stage(SD_DIAG_TX, "wait_connection");
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
        }
    }
}
 
static int tcp_queue_copy(TCP_data_queue **head, const void *data,
                          size_t size_of_data, bool high_priority, const uint32_t *session)
{
    if (head == NULL || *head == NULL || data == NULL || size_of_data == 0) {
        return 0;
    }
    TCP_data_queue *queue = *head;
    size_t offset;
    if (!tcp_data_queue_acquire(queue, size_of_data, &offset, 0)) return 0;
    if (tcp_data_queue_write(queue, offset, 0, data, size_of_data) &&
        tcp_data_queue_commit_internal(queue, offset, size_of_data, high_priority, false, session)) {
        tcp_module_notify_tx();
        return 1;
    }
    tcp_data_queue_release(queue, offset);
    return 0;
}

bool tcp_queue_session_frame(const void *data, size_t length, uint32_t epoch)
{
    return tcp_queue_copy(&tcp_outgoing_queue, data, length, false, &epoch);
}

int add_to_tcp_queue(TCP_data_queue **head, const void *data, int size_of_data)
{
    return size_of_data > 0
               ? tcp_queue_copy(head, data, (size_t)size_of_data, false, NULL)
               : 0;
}

void add_high_priority_to_tcp_queue(TCP_data_queue **head, const void *data,
                                    int size_of_data)
{
    if (size_of_data > 0) {
        (void)tcp_queue_copy(head, data, (size_t)size_of_data, true, NULL);
    }
}

//wifista模式初始化
void wifi_init_sta()
{
    nvs_param_t persistent = net_persistent_snapshot();
    esp_dss_config_t config = net_config_snapshot();
    s_wifi_event_group = xEventGroupCreate();
    //ESP_ERROR_CHECK(esp_netif_init());
    //ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_t instance_got_ip;

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                        ESP_EVENT_ANY_ID,
                                                        &net_event_handler,
                                                        NULL,
                                                        &instance_any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                        IP_EVENT_STA_GOT_IP,
                                                        &net_event_handler,
                                                        NULL,
                                                        &instance_got_ip));

    wifi_config_t wifi_config = { 0 };
    
    switch(persistent.flag3){
        case 1:
        printf("connect to wifi1\n");
        strncpy((char *)wifi_config.sta.ssid, wifi_ssid_1, sizeof(wifi_config.sta.ssid) - 1);
        wifi_config.sta.ssid[sizeof(wifi_config.sta.ssid) - 1] = '\0';
        break;

        case 2:
        printf("connect to wifi2\n");
        strncpy((char *)wifi_config.sta.ssid, wifi_ssid_2, sizeof(wifi_config.sta.ssid) - 1);
        wifi_config.sta.ssid[sizeof(wifi_config.sta.ssid) - 1] = '\0';
        break;

        case 3:
        printf("connect to wifi3\n");
        strncpy((char *)wifi_config.sta.ssid, wifi_ssid_3, sizeof(wifi_config.sta.ssid) - 1);
        wifi_config.sta.ssid[sizeof(wifi_config.sta.ssid) - 1] = '\0';
        break;

        case 4:
        printf("connect to wifi4\n");
        strncpy((char *)wifi_config.sta.ssid, wifi_ssid_4, sizeof(wifi_config.sta.ssid) - 1);
        wifi_config.sta.ssid[sizeof(wifi_config.sta.ssid) - 1] = '\0';
        break;

        case 5:
        printf("connect to wifi5\n");
        strncpy((char *)wifi_config.sta.ssid, wifi_ssid_5, sizeof(wifi_config.sta.ssid) - 1);
        wifi_config.sta.ssid[sizeof(wifi_config.sta.ssid) - 1] = '\0';
        break;

        case 6:
        printf("connect to wifi6\n");
        strncpy((char *)wifi_config.sta.ssid, wifi_ssid_6, sizeof(wifi_config.sta.ssid) - 1);
        wifi_config.sta.ssid[sizeof(wifi_config.sta.ssid) - 1] = '\0';
        break;

        case 7:
        printf("connect to wifi7\n");
        strncpy((char *)wifi_config.sta.ssid, wifi_ssid_7, sizeof(wifi_config.sta.ssid) - 1);
        wifi_config.sta.ssid[sizeof(wifi_config.sta.ssid) - 1] = '\0';
        break;

        case 8:
        printf("connect to wifi8\n");
        strncpy((char *)wifi_config.sta.ssid, wifi_ssid_8, sizeof(wifi_config.sta.ssid) - 1);
        wifi_config.sta.ssid[sizeof(wifi_config.sta.ssid) - 1] = '\0';
        break;

        case 9:
        printf("connect to wifi9\n");
        strncpy((char *)wifi_config.sta.ssid, wifi_ssid_9, sizeof(wifi_config.sta.ssid) - 1);
        wifi_config.sta.ssid[sizeof(wifi_config.sta.ssid) - 1] = '\0';
        break;

        case 10:
        printf("connect to wifi10\n");
        strncpy((char *)wifi_config.sta.ssid, wifi_ssid_0, sizeof(wifi_config.sta.ssid) - 1);
        wifi_config.sta.ssid[sizeof(wifi_config.sta.ssid) - 1] = '\0';
        break;

        default:
        break;
        

    }


    strncpy((char *)wifi_config.sta.password, config.config_wifi_password, sizeof(wifi_config.sta.password) - 1);
    wifi_config.sta.password[sizeof(wifi_config.sta.password) - 1] = '\0';

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA) );
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config) );
    //ESP_ERROR_CHECK(esp_wifi_start() );

    ESP_LOGI(TAG, "wifi_init_sta finished.");

    /* Waiting until either the connection is established (WIFI_CONNECTED_BIT) or connection failed for the maximum
     * number of re-tries (WIFI_FAIL_BIT). The bits are set by event_handler() (see above) */
    /*
    EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group,
            WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
            pdFALSE,
            pdFALSE,
            portMAX_DELAY);

    if (bits & WIFI_CONNECTED_BIT) {
        ESP_LOGI(TAG, "connected to ap SSID:%s password:%s",
                 "snapshot-ssid", "snapshot-password");
    } else if (bits & WIFI_FAIL_BIT) {
        ESP_LOGI(TAG, "Failed to connect to SSID:%s, password:%s",
            "snapshot-ssid", "snapshot-password");
            esp_wifi_stop();//重连5s后停止wifi
            s_wifi_enabled = false;
    } else {
        ESP_LOGE(TAG, "UNEXPECTED EVENT");
    }
    */
}

void wifi_init_sta_ap(){
    esp_dss_config_t config = net_config_snapshot();
    esp_netif_create_default_wifi_ap();   // 创建默认AP接口
    esp_netif_create_default_wifi_sta();  // 创建默认STA接口

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    // 注册事件回调
    //ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                        //ESP_EVENT_ANY_ID,
                                                        //&wifi_event_handler,
                                                        //NULL,
                                                        //NULL));
    //ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                        //IP_EVENT_STA_GOT_IP,
                                                        //&wifi_event_handler,
                                                       // NULL,
                                                       // NULL));

    // 配置 AP 模式
    wifi_config_t ap_config = {
        .ap = {
            .ssid = "DSS0721",
            .ssid_len = strlen("DSS0721"),
            .channel = 1,
            .password = "12345678",
            .max_connection = 3,
            .authmode = WIFI_AUTH_WPA_WPA2_PSK
        },
    };
    if (strlen("12345678") == 0) {
        ap_config.ap.authmode = WIFI_AUTH_OPEN; // 如果密码为空则可以直接连接，无密码，现在测试密码是写死的
    }

    // 配置 STA 模式
    wifi_config_t sta_config = { 0 };

    strncpy((char *)sta_config.sta.ssid, config.config_wifi_ssid, sizeof(sta_config.sta.ssid) - 1);
    sta_config.sta.ssid[sizeof(sta_config.sta.ssid) - 1] = '\0';

    strncpy((char *)sta_config.sta.password, config.config_wifi_password, sizeof(sta_config.sta.password) - 1);
    sta_config.sta.password[sizeof(sta_config.sta.password) - 1] = '\0';
    // 设置为 AP+STA 模式
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_config));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_config));

    //ESP_ERROR_CHECK(esp_wifi_start());

    vTaskDelay(pdMS_TO_TICKS(15000));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    //ESP_LOGI(TAG, "wifi_init_sta_ap finished. AP SSID:%s  password:%s",
             //EXAMPLE_ESP_WIFI_SSID, EXAMPLE_ESP_WIFI_PASS);
}


//wifi以当前设置重连ap
void wifi_reconnect(){
    nvs_param_t persistent = net_persistent_snapshot();
    esp_dss_config_t config = net_config_snapshot();

    printf("wifi reconnect and set the flag in NVS!\n");
    if(s_tcp_requested){
        tcp_module_stop();
    } 
    esp_wifi_disconnect();
    esp_wifi_stop(); 
    
    wifi_config_t sta_cfg = {0};
    switch(persistent.flag3){

        case 1:
        printf("connect to wifi1\n");
        strncpy((char *)sta_cfg.sta.ssid, wifi_ssid_1, sizeof(sta_cfg.sta.ssid) - 1);
        sta_cfg.sta.ssid[sizeof(sta_cfg.sta.ssid) - 1] = '\0';
        break;

        case 2:
        printf("connect to wifi2\n");
        strncpy((char *)sta_cfg.sta.ssid, wifi_ssid_2, sizeof(sta_cfg.sta.ssid) - 1);
        sta_cfg.sta.ssid[sizeof(sta_cfg.sta.ssid) - 1] = '\0';
        break;

        case 3:
        printf("connect to wifi3\n");
        strncpy((char *)sta_cfg.sta.ssid, wifi_ssid_3, sizeof(sta_cfg.sta.ssid) - 1);
        sta_cfg.sta.ssid[sizeof(sta_cfg.sta.ssid) - 1] = '\0';
        break;
        case 4:
        printf("connect to wifi4\n");
        strncpy((char *)sta_cfg.sta.ssid, wifi_ssid_4, sizeof(sta_cfg.sta.ssid) - 1);
        sta_cfg.sta.ssid[sizeof(sta_cfg.sta.ssid) - 1] = '\0';
        break;

        case 5:
        printf("connect to wifi5\n");
        strncpy((char *)sta_cfg.sta.ssid, wifi_ssid_5, sizeof(sta_cfg.sta.ssid) - 1);
        sta_cfg.sta.ssid[sizeof(sta_cfg.sta.ssid) - 1] = '\0';
        break;

        case 6:
        printf("connect to wifi6\n");
        strncpy((char *)sta_cfg.sta.ssid, wifi_ssid_6, sizeof(sta_cfg.sta.ssid) - 1);
        sta_cfg.sta.ssid[sizeof(sta_cfg.sta.ssid) - 1] = '\0';
        break;

        case 7:
        printf("connect to wifi7\n");
        strncpy((char *)sta_cfg.sta.ssid, wifi_ssid_7, sizeof(sta_cfg.sta.ssid) - 1);
        sta_cfg.sta.ssid[sizeof(sta_cfg.sta.ssid) - 1] = '\0';
        break;

        case 8:
        printf("connect to wifi8\n");
        strncpy((char *)sta_cfg.sta.ssid, wifi_ssid_8, sizeof(sta_cfg.sta.ssid) - 1);
        sta_cfg.sta.ssid[sizeof(sta_cfg.sta.ssid) - 1] = '\0';
        break;

        case 9:
        printf("connect to wifi9\n");
        strncpy((char *)sta_cfg.sta.ssid, wifi_ssid_9, sizeof(sta_cfg.sta.ssid) - 1);
        sta_cfg.sta.ssid[sizeof(sta_cfg.sta.ssid) - 1] = '\0';
        break;

        case 10:
        printf("connect to wifi10\n");
        strncpy((char *)sta_cfg.sta.ssid, wifi_ssid_0, sizeof(sta_cfg.sta.ssid) - 1);
        sta_cfg.sta.ssid[sizeof(sta_cfg.sta.ssid) - 1] = '\0';
        break;

        default:
        break;

    }
    

    strncpy((char *)sta_cfg.sta.password,config.config_wifi_password,sizeof(sta_cfg.sta.password) - 1);
    sta_cfg.sta.password[sizeof(sta_cfg.sta.password) - 1] = '\0';

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg));

    esp_wifi_start();
    esp_wifi_connect();
    //esp_wifi_connect();

}


//wifi关闭（是否要保证tcp关闭的冗余）
void wifi_off(){  
    printf("wifi off by 000\n"); 
    if(s_tcp_requested){
        tcp_module_stop();
    }  
        esp_wifi_disconnect();
        esp_wifi_stop();//这里只是停止，没有解初始化
        s_wifi_enabled = false;

}

//打开WiFi，加打开tcp,这里没有初始化bro
void wifi_on(){
    printf("wifi on by 000\n");
    s_wifi_enabled = true;
    s_retry_num = 0;
    esp_wifi_start();
    esp_wifi_connect();
  
}

//tcp


void net_module_init(){
    
    /* The receive path parses directly from its socket buffer; retain only a
     * small compatibility queue instead of another main-sized payload pool. */
    (void)init_TCP_data_queue_sized(&tcp_incoming_queue, 4096U, 16U);
    //init_TCP_data_queue(&tcp_outgoing_queue);

    TCP_semaphore = xSemaphoreCreateMutex();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    wifi_init_sta();
    esp_event_handler_instance_register(TCP_connection, TCP_EVENT_CONNECTED, net_event_handler, NULL, NULL);
    esp_event_handler_instance_register(TCP_connection, TCP_EVENT_DISCONNECTED, net_event_handler, NULL, NULL);

    espnow_init();

    //xSemaphoreGive(TCP_semaphore); // Give the semaphore to allow the first task to run
    if(s_wifi_enabled){
        printf("wifi is on\n"); 
        //wifi_init_sta(); //稍微改写使其能接收sd卡config
        //wifi_init_sta();
        ESP_ERROR_CHECK(esp_wifi_start() );
        //esp_event_handler_instance_register(TCP_connection, TCP_EVENT_CONNECTED, net_event_handler, NULL, NULL);
        //esp_event_handler_instance_register(TCP_connection, TCP_EVENT_DISCONNECTED, net_event_handler, NULL, NULL);
        //vTaskDelay(pdMS_TO_TICKS(10));
    }
    //on_espnow_request_ntp();//请求NTP
     //tcp相关任务
     /*
    if(s_tcp_requested){
        xTaskCreatePinnedToCore(tcp_reciever_task, "tcp_client", 13312, NULL, 2, &tcp_reciever_handle, 0);
        vTaskDelay(pdMS_TO_TICKS(10));
        xTaskCreatePinnedToCore(TCP_send_response_task, "tcp_send_response_task", 8182, NULL, 3, &TCP_send_response_handle, 0);
        vTaskDelay(pdMS_TO_TICKS(10));
    }
        */
}


//新指令规定下的一些函数
//发送对应指令
//总长度：4 * 3 + 3
//其它函数可以调用这个
void esp_send_to_edge(esp_key_t key,esp_cmd_t cmd, uint64_t para, esp_end_t end){

    //uint8_t buffer[15];
    printf("param :%d|%d|%d\n", key, cmd, end);
    //printf(">>> END_EFI=%d, END_EOF=%d, END_EST=%d, END_EAT=%d, END_EBD=%d\n",
       //END_EFI, END_EOF, END_EST, END_EAT, END_EBD);

    switch (key) {
        case KEY_DATA: memcpy(&e2e_buffer[0], DATA_header, 4); break;
        case KEY_FILE: memcpy(&e2e_buffer[0], FILE_header, 4); break;
        case KEY_STA:  memcpy(&e2e_buffer[0], STA_header, 4);  break;
        case KEY_UUID: memcpy(&e2e_buffer[0], command_UUID, 4);break;
        case KEY_ERR:  memcpy(&e2e_buffer[0], command_err, 4);break;
        default: break;
    }

    // 写 cmd
    switch (cmd) {
        case CMD_UUID: memcpy(&e2e_buffer[4], command_UUID, 4); break;
        case CMD_GPS:  memcpy(&e2e_buffer[4], command_GPS, 4);  break;
        case CMD_LON:  memcpy(&e2e_buffer[4], command_LON, 4);  break;
        case CMD_LAT:  memcpy(&e2e_buffer[4], command_LAT, 4);  break;
        case CMD_BAT:  memcpy(&e2e_buffer[4], command_BAT, 4);  break;
        case CMD_TF:   memcpy(&e2e_buffer[4], command_TF, 4);   break;
        case CMD_FILE: memcpy(&e2e_buffer[4], command_FILE, 4); break;
        case CMD_TIME: memcpy(&e2e_buffer[4], command_TIME, 4); break;
        case CMD_PPS:  memcpy(&e2e_buffer[4], command_PPS, 4);  break;
        case CMD_SR:   memcpy(&e2e_buffer[4], command_SR, 4);   break;
        case CMD_GAIN: memcpy(&e2e_buffer[4], command_GAIN, 4); break;
        case CMD_REQ:  memcpy(&e2e_buffer[4],command_REQ, 4);   break;
        case CMD_OTA:  memcpy(&e2e_buffer[4],command_OTA, 4);   break;
        case CMD_UWB:  memcpy(&e2e_buffer[4],command_UWB, 4);   break;
        case CMD_BROD: memcpy(&e2e_buffer[4],command_BROD, 4);  break;
        case CMD_TEST: memcpy(&e2e_buffer[4],command_TEST, 4);  break;
        case CMD_SLPC: memcpy(&e2e_buffer[4],command_SLPC, 4);  break;
        case CMD_IRWK: memcpy(&e2e_buffer[4],command_IRWK, 4);  break;
        case CMD_TSRC: memcpy(&e2e_buffer[4],command_TSRC, 4);  break;
        case CMD_DATA: memcpy(&e2e_buffer[4], command_DATA, 4); break;
        case CMD_REC:  memcpy(&e2e_buffer[4], command_REC, 4);  break;
        case CMD_RM:   memcpy(&e2e_buffer[4], command_RM, 4);   break;
        case CMD_ADS:  memcpy(&e2e_buffer[4], command_ADS, 4);  break;
        case CMD_OFS:  memcpy(&e2e_buffer[4], command_offset, 4); break;
        default: break;
    }
    

    // 写 para (8字节)
    memcpy(&e2e_buffer[8], &para, 8);

    // 写 end

    switch (end) {
        //printf("switch end\n");
        case END_EFI: memcpy(&e2e_buffer[16], EFI_ender, 3); break;
        case END_EOF: memcpy(&e2e_buffer[16], EOF_ender, 3); break;
        case END_EOE: memcpy(&e2e_buffer[16], EOE_ender, 3); break;
        case END_EST: memcpy(&e2e_buffer[16], EST_ender, 3);
        //printf("copy EST\n");
        break;
        default: printf("switch end\n");break;
    }


    add_to_tcp_queue(&tcp_outgoing_queue, e2e_buffer, 19);

}

void esp_send_at_to_edge(const uint8_t cmd[4], uint64_t para)
{
    uint8_t at_buffer[19] = {0};

    memcpy(&at_buffer[0], AT_header, 4);
    memcpy(&at_buffer[4], cmd, 4);
    memcpy(&at_buffer[8], &para, 8);
    memcpy(&at_buffer[16], EAT_ender, 3);

    add_to_tcp_queue(&tcp_outgoing_queue, at_buffer, sizeof(at_buffer));
}





//读取dss结构体中的设置并返回一个wifi_config
wifi_config_t get_sta_config_from_state(void) {
    esp_dss_config_t config = net_config_snapshot();

    wifi_config_t sta_config = {0};

    // 复制 SSID
    strncpy((char *)sta_config.sta.ssid,
            config.config_wifi_ssid,
            sizeof(sta_config.sta.ssid) - 1);
    sta_config.sta.ssid[sizeof(sta_config.sta.ssid) - 1] = '\0';

    // 复制密码
    strncpy((char *)sta_config.sta.password,
            config.config_wifi_password,
            sizeof(sta_config.sta.password) - 1);
    sta_config.sta.password[sizeof(sta_config.sta.password) - 1] = '\0';

    return sta_config;
}



void restart_tcp_connection() {
    /* Compatibility wrapper: lifecycle is centralized in tcp_transport.c. */
    tcp_module_restart();
    return;
#if 0
    ESP_LOGI(TAG, "Restarting TCP connection...");
    //xSemaphoreTake(TCP_semaphore, portMAX_DELAY );
    s_tcp_requested = false;
    system_state_post(&(system_event_t){ .id = SYS_EVT_TCP_DISCONNECTED }, 0);

    // 1. 关闭现有的 TCP 连接
    if (sock >= 0) {
        xSemaphoreTake(TCP_semaphore, portMAX_DELAY );
        shutdown(sock, SHUT_RDWR);
        close(sock);
        sock = -1;
        xSemaphoreGive(TCP_semaphore);
        ESP_LOGI(TAG, "Closed existing TCP socket.");
    }

    // 2. 等待任务句柄被置为NULL，而不是固定等待时间
    ESP_LOGI(TAG, "Waiting for TCP tasks to exit gracefully...");
    int wait_count = 0;
    const int max_wait_iterations = 400; // 最多等待10秒 (200 * 50ms)
    
    while ((tcp_reciever_handle != NULL || TCP_send_response_handle != NULL) && wait_count < max_wait_iterations) {
        vTaskDelay(pdMS_TO_TICKS(50));  // 每次等待50ms
        wait_count++;
        
        // 每秒打印一次等待状态
        if (wait_count % 20 == 0) {
            ESP_LOGI(TAG, "Still waiting for tasks to exit... (%d/200) - tcp_recv:%s, tcp_send:%s", 
                     wait_count,
                     tcp_reciever_handle ? "active" : "NULL",
                     TCP_send_response_handle ? "active" : "NULL");
        }
    }
    
    // 检查任务是否成功退出
    if (tcp_reciever_handle == NULL && TCP_send_response_handle == NULL) {
        ESP_LOGI(TAG, "All TCP tasks exited gracefully in %d ms", wait_count * 50);
    } else {
        ESP_LOGW(TAG, "TCP tasks did not exit within timeout (%d ms). tcp_recv:%s, tcp_send:%s", 
                 max_wait_iterations * 50,
                 tcp_reciever_handle ? "still active" : "NULL",
                 TCP_send_response_handle ? "still active" : "NULL");
        
        // 强制清空句柄（任务可能已经结束但句柄未清空）
        tcp_reciever_handle = NULL;
        TCP_send_response_handle = NULL;
    }

    // 3. 重新设置TCP状态并创建新任务
    tcp_retry_count = 0;
    s_tcp_requested = true;

    // 短暂延迟确保系统状态稳定
    vTaskDelay(pdMS_TO_TICKS(100));
    
    // 4. 重新创建 TCP 接收任务
    BaseType_t ret1 = xTaskCreatePinnedToCore(tcp_reciever_task, "tcp_client", 13312, NULL, 7, &tcp_reciever_handle, 0);
    if (ret1 == pdPASS) {
        ESP_LOGI(TAG, "Recreated TCP receiver task.");
    } else {
        ESP_LOGE(TAG, "Failed to recreate TCP receiver task");
        s_tcp_requested = false;
        return;
    }

    vTaskDelay(pdMS_TO_TICKS(100));  // 短暂延迟

    // 5. 重新创建 TCP 发送任务
    BaseType_t ret2 = xTaskCreatePinnedToCore(TCP_send_response_task, "tcp_send_response_task", 8182, NULL, 3, &TCP_send_response_handle, 0);
    if (ret2 == pdPASS) {
        ESP_LOGI(TAG, "Recreated TCP send response task.");
    } else {
        ESP_LOGE(TAG, "Failed to recreate TCP send response task");
        // 如果第二个任务创建失败，关闭TCP功能
        s_tcp_requested = false;
        return;
    }
    
    ESP_LOGI(TAG, "TCP connection restart completed successfully");
    //xSemaphoreGive(TCP_semaphore);
#endif
}

void close_tcp_connection() {
    /* Compatibility wrapper retained for legacy callers. */
    tcp_module_stop();
    tcp_module_wait_for_udp();
    return;
#if 0
    ESP_LOGI(TAG, "Closeng TCP connection...");
    //xSemaphoreTake(TCP_semaphore, portMAX_DELAY );
    s_tcp_requested = false;
    system_state_post(&(system_event_t){ .id = SYS_EVT_TCP_DISCONNECTED }, 0);

    // 1. 关闭现有的 TCP 连接
    printf("sock\n");
    if (sock >= 0) {
        printf("take semaphore\n");
        xSemaphoreTake(TCP_semaphore, portMAX_DELAY );
        printf("A\n");
        shutdown(sock, SHUT_RDWR);
        printf("B\n");
        close(sock);
        sock = -1;
        xSemaphoreGive(TCP_semaphore);
        printf("give semaphore\n");
        ESP_LOGI(TAG, "Closed existing TCP socket.");
    }

      
    
#endif
}

#define UDP_CLIENT_PORT 12345  // UDP 客户端本地监听的端口

/* While TCP is paused or explicitly closed, receive the host's TCPCONNECT
 * broadcast on UDP port 12345 and start a fresh connection round. */
void udp_receiver_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "udp_receiver_task started, listen port=%d", UDP_CLIENT_PORT);

    
    char rx_buf[512];
    struct sockaddr_in from_addr;
    socklen_t from_len = sizeof(from_addr);

    // 1. 创建 UDP socket
    int udp_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (udp_sock < 0) {
        ESP_LOGE(TAG, "UDP recv: socket create failed, errno=%d", errno);
        UDP_receive_task_t = NULL;
        vTaskDelete(NULL);
        return;
    }

    struct timeval timeout = {.tv_sec = 1, .tv_usec = 0};
    if (setsockopt(udp_sock, SOL_SOCKET, SO_RCVTIMEO,
                   &timeout, sizeof(timeout)) != 0) {
        ESP_LOGE(TAG, "UDP recv: receive timeout setup failed, errno=%d", errno);
        close(udp_sock);
        UDP_receive_task_t = NULL;
        vTaskDelete(NULL);
        return;
    }

    // 2. 绑定到本地端口，监听任意本地 IP
    struct sockaddr_in listen_addr = {0};
    listen_addr.sin_family      = AF_INET;
    listen_addr.sin_port        = htons(UDP_CLIENT_PORT);
    listen_addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(udp_sock, (struct sockaddr *)&listen_addr, sizeof(listen_addr)) < 0) {
        ESP_LOGE(TAG, "UDP recv: bind failed, errno=%d", errno);
        close(udp_sock);
        UDP_receive_task_t = NULL;
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "UDP recv: listening on port %d", UDP_CLIENT_PORT);

    // Check the TCP standby state after each one-second receive timeout.


    while (tcp_module_is_waiting_for_udp()) {
        from_len = sizeof(from_addr);
        int len = recvfrom(udp_sock, rx_buf, sizeof(rx_buf) - 1, 0,
                           (struct sockaddr *)&from_addr, &from_len);
        if (len < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
            ESP_LOGE(TAG, "UDP recv: recvfrom failed, errno=%d", errno);
            // 简单处理：短暂延时后继续监听
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        } else if (len > 0) {
            char from_ip[16];
            inet_ntop(AF_INET, &from_addr.sin_addr, from_ip, sizeof(from_ip));

            ESP_LOGI(TAG, "UDP recv: %d bytes from %s:%u", len, from_ip, ntohs(from_addr.sin_port));
            if (len == 10 && memcmp(rx_buf, "TCPCONNECT", 10) == 0) {
                ESP_LOGI(TAG, "UDP recv: got TCPCONNECT command");

                tcp_module_resume_from_udp();
                break;
            }
        }

    }

    close(udp_sock);
    UDP_receive_task_t = NULL;
    vTaskDelete(NULL);
}
