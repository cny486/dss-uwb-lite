#include "tcp_protocol.h"
#include "uwb_dw1000.h"
#include "imu.h"
#include "sd_tx_diagnostics.h"
#include "net_utils_ls.h"
#include "control.h"
#include "system_state.h"
#include "constchar.h"
#include "nvs.h"
#include "ads1220.h"
#include "sdcard.h"
#include "OTA.h"
#include "esp_log.h"
#include <string.h>
#include <stdlib.h>

static const char *TAG = "TCP_PROTO";
#define TCP_PROTOCOL_MAX_FRAME (32U * 1024U)
#define OTA_COMPAT_PACKET_SIZE 5120U
#define TCP_PROTOCOL_POLL_MS 20U
static volatile uint32_t s_reset_epoch;

extern TCP_data_queue *tcp_outgoing_queue;
extern uint8_t UUID[32];
extern int64_t ntp_t1;
extern int64_t time_offset;
extern dss_ctr_t parse_tcp_cmd(const char *input);

static uint16_t get_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static bool starts_with(const uint8_t *data, size_t length,
                        const void *prefix, size_t prefix_length)
{
    return length >= prefix_length && memcmp(data, prefix, prefix_length) == 0;
}

static tcp_parse_result_t peek_ota_frame(const uint8_t *data, size_t length,
                                         bool receive_idle,
                                         size_t *frame_len)
{
    const size_t min_len = 11U;
    if (length < min_len) return TCP_PARSE_NEED_MORE_DATA;

    /* Normal OTA packets are fixed-size.  Their binary payload may naturally
     * contain the EOO byte sequence, so never scan inside a full packet. */
    if (length >= OTA_COMPAT_PACKET_SIZE) {
        *frame_len = OTA_COMPAT_PACKET_SIZE;
        return TCP_PARSE_FRAME_READY;
    }

    /* Only the final short packet is delimiter-sized.  Wait for a receive-idle
     * poll and then accept EOO strictly at the end of the buffered packet. */
    if (!receive_idle) return TCP_PARSE_NEED_MORE_DATA;
    if (data[length - 3U] == (uint8_t)EOO_ender[0] &&
        data[length - 2U] == (uint8_t)EOO_ender[1] &&
        data[length - 1U] == (uint8_t)EOO_ender[2]) {
        *frame_len = length;
        return TCP_PARSE_FRAME_READY;
    }
    return TCP_PARSE_NEED_MORE_DATA;
}

static tcp_parse_result_t tcp_protocol_peek(const uint8_t *data, size_t length,
                                            bool receive_idle,
                                            size_t *frame_length)
{
    static const uint8_t sd_magic[2] = {0x53, 0x44};

    *frame_length = 0;
    if (length == 0) return TCP_PARSE_NEED_MORE_DATA;
    if (length == 1U && (data[0] == 0x53U || data[0] == (uint8_t)'A')) {
        return TCP_PARSE_NEED_MORE_DATA;
    }
    if (length == 2U && data[0] == (uint8_t)'A' &&
        (data[1] == (uint8_t)'C' || data[1] == (uint8_t)'T')) {
        return TCP_PARSE_NEED_MORE_DATA;
    }

    if (starts_with(data, length, heartbeat_chk, sizeof(heartbeat_chk))) {
        *frame_length = sizeof(heartbeat_chk);
        return TCP_PARSE_FRAME_READY;
    }
    if (starts_with(data, length, sd_magic, sizeof(sd_magic))) {
        if (length < 24U) return TCP_PARSE_NEED_MORE_DATA;
        uint32_t payload_len = get_be32(data + 6);
        size_t total = 24U + (size_t)payload_len;
        if (total > TCP_PROTOCOL_MAX_FRAME || total < 24U) {
            return TCP_PARSE_INVALID_BYTE;
        }
        if (length < total) return TCP_PARSE_NEED_MORE_DATA;
        *frame_length = total;
        return TCP_PARSE_FRAME_READY;
    }
    if (starts_with(data, length, AT_header, 4)) {
        if (length < 19U) return TCP_PARSE_NEED_MORE_DATA;
        if (memcmp(data + 16, EAT_ender, 3) != 0) return TCP_PARSE_INVALID_BYTE;
        *frame_length = 19U;
        return TCP_PARSE_FRAME_READY;
    }
    if (starts_with(data, length, heartbeat_chk, 1) && length < 3U) {
        return TCP_PARSE_NEED_MORE_DATA;
    }
    if (length >= 3U && data[0] == ACK_header[0] &&
        data[1] == ACK_header[1] && data[2] == ACK_header[2]) {
        *frame_length = 3U;
        return TCP_PARSE_FRAME_READY;
    }
    /* A recognised header split across recv() calls is not an invalid byte. */
    const char *prefixes[] = { command_TIME, CFG_header, command_UUID,
                               command_OTA };
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); ++i) {
        if (length < 4U && memcmp(data, prefixes[i], length) == 0) {
            return TCP_PARSE_NEED_MORE_DATA;
        }
    }
    if (length < 4U && memcmp(data, AT_header, length) == 0) {
        return TCP_PARSE_NEED_MORE_DATA;
    }
    if (length < 4U) return TCP_PARSE_INVALID_BYTE;
    if (memcmp(data, command_TIME, 4) == 0) {
        if (length < 31U) return TCP_PARSE_NEED_MORE_DATA;
        *frame_length = 31U;
        return TCP_PARSE_FRAME_READY;
    }
    if (memcmp(data, CFG_header, 4) == 0) {
        if (length < 112U) return TCP_PARSE_NEED_MORE_DATA;
        if (length >= 112U && data[109] == 'E' && data[110] == 'O' && data[111] == 'C') {
            *frame_length = 112U;
            return TCP_PARSE_FRAME_READY;
        }
        if (length < 116U) return TCP_PARSE_NEED_MORE_DATA;
        if (data[113] == 'E' && data[114] == 'O' && data[115] == 'C') {
            *frame_length = 116U;
            return TCP_PARSE_FRAME_READY;
        }
        return TCP_PARSE_INVALID_BYTE;
    }
    if (memcmp(data, command_UUID, 4) == 0) {
        if (length < 39U) return TCP_PARSE_NEED_MORE_DATA;
        *frame_length = 39U;
        return TCP_PARSE_FRAME_READY;
    }
    if (memcmp(data, command_OTA, 4) == 0) {
        return peek_ota_frame(data, length, receive_idle, frame_length);
    }

    /* Legacy ACK frames have one sequence byte followed by ACK. */
    if (length >= 2U && data[1] == (uint8_t)ACK_header[0]) {
        if (length < 4U) return TCP_PARSE_NEED_MORE_DATA;
        if (data[2] == (uint8_t)ACK_header[1] &&
            data[3] == (uint8_t)ACK_header[2]) {
            *frame_length = 4U;
            return TCP_PARSE_FRAME_READY;
        }
    }
    return TCP_PARSE_INVALID_BYTE;
}

static bool dispatch_ota(const uint8_t *frame, size_t length)
{
    if (length < 11U) return false;
    uint32_t packet_seq = (uint32_t)frame[4] |
                          ((uint32_t)frame[5] << 8) |
                          ((uint32_t)frame[6] << 16) |
                          ((uint32_t)frame[7] << 24);
    int payload_len = (int)length - 11;
    if (payload_len < 0) return false;

    if (payload_len > 6144) return false;
    if (ota_tcp_t == NULL) {
        /* OTA packets are only meaningful while the OTA worker owns a queue;
         * consume otherwise so an inactive session cannot wedge the parser. */
        return true;
    }
    return ota_tcp_enqueue_packet(packet_seq, frame + 8, (size_t)payload_len);
}

static bool dispatch_frame(const uint8_t *frame, size_t length, uint32_t epoch)
{
    if (length == sizeof(heartbeat_chk) &&
        memcmp(frame, heartbeat_chk, sizeof(heartbeat_chk)) == 0) {
#if 0 /* 暂停心跳应答；仍识别并消费 HRT，避免影响后续帧解包。 */
        if (system_state_is_heartbeat_enabled()) {
            add_high_priority_to_tcp_queue(&tcp_outgoing_queue,
                                           heartbeak_resp,
                                           sizeof(heartbeak_resp));
        }
#endif
        return true;
    }
    if (length == 3U && memcmp(frame, ACK_header, 3) == 0) return true;
    if (length == 4U && frame[1] == (uint8_t)ACK_header[0] &&
        frame[2] == (uint8_t)ACK_header[1] &&
        frame[3] == (uint8_t)ACK_header[2]) return true;

    if (length == 19U && memcmp(frame, AT_header, 4) == 0) {
        if (memcmp(frame + 16, EAT_ender, 3) != 0) return true;
        if (!memcmp(frame + 4, "V2C", 3)) {
            uwb_v2_submit(frame, epoch);
            return true;
        }
        if (memcmp(frame + 4, "IMUC", 4) == 0) {
            uint64_t hz = 0;
            for (unsigned i = 0; i < 8; ++i) hz |= (uint64_t)frame[8 + i] << (8 * i);
            imu_request(hz, tcp_protocol_connection_epoch());
            return true;
        }
        char command[20];
        memcpy(command, frame, 19);
        command[19] = '\0';
        dss_ctr_t parsed = parse_tcp_cmd(command);
        return control_queue_send_command(&parsed, pdMS_TO_TICKS(1000), 1) == pdTRUE;
    }

    if (length == 31U && memcmp(frame, command_TIME, 4) == 0) {
        if (memcmp(frame + 28, EOF_ender, 3) != 0) return true;
        int64_t t1 = 0, t2 = 0, t3 = 0;
        for (int i = 0; i < 8; ++i) {
            t1 = (t1 << 8) | frame[4 + i];
            t2 = (t2 << 8) | frame[12 + i];
            t3 = (t3 << 8) | frame[20 + i];
        }
        if (t1 == ntp_t1) {
            int64_t t4 = esp_timer_get_time() / 1000;
            int64_t offset = ((t2 - t1) + (t3 - t4)) / 2;
            if (system_state_apply_time(TIME_SOURCE_NTP, offset * 1000, (t4 + offset) * 1000))
                system_state_post(&(system_event_t){.id = SYS_EVT_NTP_VALID}, 0);
        }
        return true;
    }

    if (length == 112U || length == 116U) {
        int config_len = length == 112U ? 105 : 109;
        esp_dss_config_t cfg;
        if (system_state_get_config(&cfg) == ESP_OK &&
            deserialize_config((uint8_t *)(frame + 4), config_len, &cfg) == config_len) {
            system_state_submit_config(&cfg);
        }
        return true;
    }

    if (length == 39U && memcmp(frame, command_UUID, 4) == 0) {
        if (memcmp(frame + 36, EOU_ender, 3) == 0) {
            if (memcmp(UUID, frame + 4, 32) != 0) imu_identity_changed();
            memcpy(UUID, frame + 4, 32);
            nvs_write_uuid();
        }
        return true;
    }

    if (length >= 24U && frame[0] == 0x53 && frame[1] == 0x44) {
        (void)sdcard_upload_handle_frame(frame, length);
        return true;
    }

    if (length >= 11U && memcmp(frame, command_OTA, 4) == 0) {
        return dispatch_ota(frame, length);
    }
    return true;
}

void tcp_protocol_reset(void)
{
    ++s_reset_epoch;
}

uint32_t tcp_protocol_connection_epoch(void)
{
    return s_reset_epoch;
}

void tcp_protocol_task(void *arg)
{
    (void)arg;
    uint8_t *buffer = malloc(TCP_RX_PARSE_CAPACITY);
    if (!buffer) {
        ESP_LOGE(TAG, "unable to allocate protocol parse buffer");
        tcp_module_parser_finished();
        vTaskDelete(NULL);
        return;
    }
    size_t used = 0;
    uint32_t reset_epoch = s_reset_epoch;
    StreamBufferHandle_t stream = tcp_module_rx_stream();

    while (tcp_module_is_requested()) {
        if (stream == NULL) break;
        if (reset_epoch != s_reset_epoch) {
            used = 0U;
            reset_epoch = s_reset_epoch;
        }
        if (!tcp_module_is_connected() && used != 0U) {
            /* A TCP session boundary invalidates any partial frame. */
            used = 0U;
        }
        size_t free_space = TCP_RX_PARSE_CAPACITY - used;
        if (free_space == 0) {
            ESP_LOGE(TAG, "protocol RX buffer exhausted; dropping one sync byte");
            memmove(buffer, buffer + 1, used - 1);
            --used;
            free_space = 1;
        }
        sd_tx_diag_stage(SD_DIAG_PARSE, "stream_wait");
        size_t n = xStreamBufferReceive(stream, buffer + used, free_space,
                                         pdMS_TO_TICKS(TCP_PROTOCOL_POLL_MS));
        if (n > 0) used += n;
        bool receive_idle = n == 0U;

        while (used > 0) {
            sd_tx_diag_stage(SD_DIAG_PARSE, "parse");
            size_t frame_length = 0;
            tcp_parse_result_t result = tcp_protocol_peek(buffer, used,
                                                          receive_idle,
                                                          &frame_length);
            if (result == TCP_PARSE_NEED_MORE_DATA || result == TCP_PARSE_BLOCKED) break;
            if (result == TCP_PARSE_INVALID_BYTE) {
                memmove(buffer, buffer + 1, used - 1);
                --used;
                continue;
            }
            sd_tx_diag_stage(SD_DIAG_PARSE, "dispatch");
            if (reset_epoch != s_reset_epoch || !dispatch_frame(buffer, frame_length, reset_epoch)) break;
            memmove(buffer, buffer + frame_length, used - frame_length);
            used -= frame_length;
        }
    }

    free(buffer);
    tcp_module_parser_finished();
    vTaskDelete(NULL);
}
