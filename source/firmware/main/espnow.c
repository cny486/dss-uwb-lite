/*
*
*   -提供espnow获取ntp时间的途径
*
*/

#include "espnow.h"
#include "system_state.h"
#include <string.h>

static const char *TAG = "espnow";

//-----------------//
//-----外部变量-----//
//-----------------//
extern int64_t time_offset;

//接收回调，比较配置快照并按版本提交更新。
//暂时只处理config
void on_espnow_recv(const esp_now_recv_info_t *esp_now_info, const uint8_t *data, int data_len){

    //广播设置
    if (data_len == sizeof(esp_dss_config_t)) {
        esp_dss_config_t *cfg = (esp_dss_config_t *)data;
        printf("Time: %s\n", cfg->config_tim);
        printf("SSID: %s\n", cfg->config_wifi_ssid);
        printf("Password: %s\n", cfg->config_wifi_password);
        esp_dss_config_t current;
        if (system_state_get_config(&current) != ESP_OK) return;
        //判断cfg时间，若大于则将完整接收快照提交给状态机
        if (strcmp(cfg->config_tim, current.config_tim) > 0){
            printf("update config from %s to %s\n", current.config_tim, cfg->config_tim);
            esp_dss_config_t updated = *cfg;
            updated.config_tim[sizeof(updated.config_tim) - 1] = '\0';
            updated.config_wifi_ssid[sizeof(updated.config_wifi_ssid) - 1] = '\0';
            updated.config_wifi_password[sizeof(updated.config_wifi_password) - 1] = '\0';
            updated.config_host_ip[sizeof(updated.config_host_ip) - 1] = '\0';
            system_state_submit_config(&updated);
        }
    //请求NTP时间 4 + 8
    } else if(data_len == 12){
        // 4字节标签 + 8字节负载
        char tag[5] = {0};
        memcpy(tag, data, 4);
        const uint8_t *payload = data + 4;

        if (memcmp(tag, "NTP\0", 4) == 0) {
            // 逻辑1：处理 NTP（前四位为 'N','T','P','\0'）
            ESP_LOGI("ESP-NOW", "Recv NTP message (len=%d) from %02X:%02X:%02X:%02X:%02X:%02X",
                     data_len,
                     esp_now_info->src_addr[0], esp_now_info->src_addr[1], esp_now_info->src_addr[2],
                     esp_now_info->src_addr[3], esp_now_info->src_addr[4], esp_now_info->src_addr[5]);
            if (system_state_is_time_valid()) {
                on_espnow_recv_ntp(esp_now_info, payload, 8); // 逻辑3
            }
        } else if (memcmp(tag, "TIME", 4) == 0) {
            // 逻辑2：处理 TIME（前四位为 'T','I','M','E'）
            ESP_LOGI("ESP-NOW", "Recv TIME message (len=%d) from %02X:%02X:%02X:%02X:%02X:%02X",
                     data_len,
                     esp_now_info->src_addr[0], esp_now_info->src_addr[1], esp_now_info->src_addr[2],
                     esp_now_info->src_addr[3], esp_now_info->src_addr[4], esp_now_info->src_addr[5]);
            if (!system_state_is_time_valid()) {
                // 从 payload 按小端序解析 64 位 time_now（单位：us）
                int64_t time_now_le = 0;
                for (int i = 0; i < 8; ++i) {
                    time_now_le |= ((int64_t)payload[i]) << (8 * i);
                }
                int64_t local_now = esp_timer_get_time();
                /* The legacy network fallback reports NTP validity, so it
                 * follows the same network-time acceptance switch. */
                if (!system_state_apply_time(TIME_SOURCE_NTP, time_now_le - local_now, time_now_le))
                    return;
                ESP_LOGI("ESP-NOW", "TIME sync: time_now=%lld, local=%lld, offset=%lld",
                         (long long)time_now_le, (long long)local_now, (long long)time_offset);
                system_state_post(&(system_event_t){ .id = SYS_EVT_NTP_VALID }, 0);
            } else {
                ESP_LOGD("ESP-NOW", "TIME ignored because time is already valid");
            }
        } else {
            ESP_LOGW("ESP-NOW", "Unknown 12-byte message tag: %02X %02X %02X %02X",
                     data[0], data[1], data[2], data[3]);
        }
    } else {
        ESP_LOGW("ESP-NOW", "Received unknown or malformed data.");
    }
}

//espnow启用
//注册回调函数
//初始化信道，更碎wifi
void espnow_init(){

    esp_err_t ret = esp_now_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "ESP-NOW Init failed: %s", esp_err_to_name(ret));
        return;
}

    esp_now_register_recv_cb(on_espnow_recv);

    uint8_t broadcast_mac[] = {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};//广播地址
    //char message[] = "Hello via ESP-NOW";
    esp_now_peer_info_t peerInfo = {0};
    memcpy(peerInfo.peer_addr, broadcast_mac, 6);
    peerInfo.channel = 0;
    peerInfo.ifidx = WIFI_IF_STA;
    peerInfo.encrypt = false;
    esp_now_add_peer(&peerInfo);

}

//被请求ntp时发送该信息
void on_espnow_recv_ntp(const esp_now_recv_info_t *esp_now_info, const uint8_t *data, int data_len){
    (void)esp_now_info; // 当前未使用
    (void)data;         // 当前未使用
    (void)data_len;     // 期望为8字节负载

    // 计算当前时间（us）
    int64_t time_now = esp_timer_get_time() + time_offset;

    // 构造 12 字节消息："TIME" + 8 字节 time_now（小端序）
    uint8_t msg[12];
    msg[0] = 'T'; msg[1] = 'I'; msg[2] = 'M'; msg[3] = 'E';
    for (int i = 0; i < 8; ++i) {
        msg[4 + i] = (uint8_t)((time_now >> (8 * i)) & 0xFF);
    }

    // 广播3次
    const uint8_t broadcast_mac[6] = {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};
    for (int i = 0; i < 3; ++i) {
        esp_err_t ret = esp_now_send(broadcast_mac, msg, sizeof(msg));
        if (ret != ESP_OK) {
            ESP_LOGW("ESPNOW", "TIME send #%d failed: %s", i+1, esp_err_to_name(ret));
        } else {
            ESP_LOGI("ESPNOW", "TIME send #%d ok", i+1);
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

//发送ntp请求
//在每个信道上请求一次
void on_espnow_request_ntp(){


    uint8_t msg[12];
    msg[0] = 'N'; msg[1] = 'T'; msg[2] = 'P'; msg[3] = '\0';

    // 在每个信道广播1次
    for (int i = 1; i <= 13; ++i) {
        uint8_t broadcast_mac[] = {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};//广播地址

        esp_err_t ret = esp_wifi_set_channel(i, WIFI_SECOND_CHAN_NONE);
        if (ret != ESP_OK) {
            ESP_LOGW("ESPNOW", "set channel %d failed: %s", i, esp_err_to_name(ret));
            continue;
        }

        ret = esp_now_send(broadcast_mac, msg, sizeof(msg));
        if (ret != ESP_OK) {
            ESP_LOGW("ESPNOW", "request on peer%d failed: %s", i, esp_err_to_name(ret));
        } else {
            ESP_LOGI("ESPNOW", "request on peer%d ok", i);
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}
