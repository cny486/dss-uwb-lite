//控制SD卡的操作，将转换数据存入内存中
//和ads转换任务通过队列配合实现转换数据的存储
#include "sdcard.h"
#include "system_state.h"
#include "seismic_data_util.h"
#include <ctype.h>
#include <stdlib.h>
#include <sys/stat.h>
#include "esp_heap_caps.h"
#include "esp_wifi.h"
#include <stdatomic.h>
#include <fcntl.h>
#include "sd_tx_diagnostics.h"

static const char *TAG = "sdcard";

#define SD_UPLOAD_CHUNK_SIZE SD_UPLOAD_PACKET_SIZE
#define SD_UPLOAD_RING_POLL_MS 1000U
/* Zero disables elapsed-time failure while waiting for TCP backpressure. */
#define SD_UPLOAD_RING_STALL_MS 0U
#define SD_UPLOAD_PACKET_SEND_TIMEOUT_MS 0U
#define SD_UPLOAD_SEND_WAIT_TICKS (SD_UPLOAD_PACKET_SEND_TIMEOUT_MS == 0U \
    ? portMAX_DELAY : pdMS_TO_TICKS(SD_UPLOAD_PACKET_SEND_TIMEOUT_MS))

/* Keep one staging buffer permanently in internal DMA-capable RAM.  A
 * per-file allocation is unreliable while lwIP owns its enlarged TCP send
 * buffers, especially when the next file is opened before the previous
 * file's packets have left the stack.  Access is serialized by sdcard_mutex. */
DMA_ATTR static uint8_t sd_upload_dma_buffer[SD_UPLOAD_CHUNK_SIZE];

//---------------------//
//------全局变量-------//
//--------------------//
SemaphoreHandle_t sdcard_mutex;             //操作sd卡读写时需获取锁
QueueHandle_t sdcard_write_queue = NULL;    //sd卡写队列
TaskHandle_t sdcard_write_task_t;
char data_write_path[64] = "/sdcard/data/1220.bin";  // 全局变量
char ota_write_path[64] = "/sdcard/v1.bin";//1

bool change_file = 0;
sd_info_t sd_info;
FILE *data_write =NULL;
volatile bool sdcard_is_writing = false;
static atomic_uint s_sd_pending_writes;

typedef struct {
    char path[256];
    uint64_t size;
} sd_upload_file_entry_t;

static sd_upload_manifest_t s_upload_manifest;
/* Device-to-host sequence number. It is reset for each manifest and shared by
 * every frame emitted during that upload session. */
static uint32_t s_upload_sequence;
static sd_upload_file_entry_t s_upload_files[SD_UPLOAD_MAX_FILES];
static uint32_t s_upload_file_count;
typedef struct {
    int fd;
    uint32_t file_index;
    uint64_t position;
} sd_upload_reader_t;
static sd_upload_reader_t s_upload_reader = {
    .fd = -1,
    .file_index = UINT32_MAX,
};
static volatile sd_upload_state_t s_upload_state = SD_UPLOAD_IDLE;
static EventGroupHandle_t s_upload_events;
#define SD_UPLOAD_EVT_READY   BIT0
#define SD_UPLOAD_EVT_CANCEL  BIT1
#define SD_UPLOAD_EVT_MISSING BIT2
#define SD_UPLOAD_EVT_COMPLETE BIT3
static uint32_t *s_missing_packets;
static size_t s_missing_count;
static SemaphoreHandle_t s_upload_lock;
extern TCP_data_queue *tcp_outgoing_queue;

bool sdcard_start_upload(void)
{
    if (!system_state_try_begin_sd_file_transfer()) return false;
    ads1220_stop_sample();
    if (xTaskCreatePinnedToCore(update_sdcard_task, "sd_upload_task", 12288,
                                NULL, 3, NULL, 1) != pdPASS) {
        system_state_end_sd_file_transfer();
        return false;
    }
    return true;
}

static uint32_t upload_crc32(const uint8_t *data, size_t len)
{
    return seismic_crc32(data, len);
}
static uint16_t upload_crc16(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFFU;
    while (len--) {
        crc ^= (uint16_t)(*data++) << 8;
        for (unsigned i = 0; i < 8; ++i)
            crc = (uint16_t)((crc << 1) ^ ((crc & 0x8000U) ? 0x1021U : 0));
    }
    return crc;
}

static void put_be16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put_be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static void put_be64(uint8_t *p, uint64_t v) { for (int i = 7; i >= 0; --i) { p[i] = (uint8_t)v; v >>= 8; } }
static uint16_t get_be16(const uint8_t *p) { return ((uint16_t)p[0] << 8) | p[1]; }
static uint32_t get_be32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

static uint32_t upload_next_transfer_id(void)
{
    uint32_t id = (uint32_t)esp_random();
    return id ? id : 1U;
}

static uint32_t sd_upload_next_sequence(void)
{
    return ++s_upload_sequence;
}

static int upload_file_compare(const void *a, const void *b)
{
    const sd_upload_file_entry_t *fa = (const sd_upload_file_entry_t *)a;
    const sd_upload_file_entry_t *fb = (const sd_upload_file_entry_t *)b;
    return strcmp(fa->path, fb->path);
}

static void sd_upload_reader_close(void)
{
    if (s_upload_reader.fd >= 0) {
        close(s_upload_reader.fd);
    }
    s_upload_reader.fd = -1;
    s_upload_reader.file_index = UINT32_MAX;
    s_upload_reader.position = 0;
}

static esp_err_t sd_upload_build_manifest(void)
{
    sd_upload_reader_close();
    DIR *dir = opendir("/sdcard/data");
    if (!dir) return ESP_FAIL;
    s_upload_file_count = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_type != DT_REG || s_upload_file_count >= SD_UPLOAD_MAX_FILES) continue;
        sd_upload_file_entry_t *f = &s_upload_files[s_upload_file_count];
        if (strlen(entry->d_name) >= sizeof(f->path) - sizeof("/sdcard/data/")) continue;
        snprintf(f->path, sizeof(f->path), "/sdcard/data/%s", entry->d_name);
        struct stat st;
        if (stat(f->path, &st) != 0 || st.st_size < 0) continue;
        f->size = (uint64_t)st.st_size;
        s_upload_file_count++;
    }
    closedir(dir);
    qsort(s_upload_files, s_upload_file_count, sizeof(s_upload_files[0]), upload_file_compare);
    memset(&s_upload_manifest, 0, sizeof(s_upload_manifest));
    s_upload_sequence = 0;
    s_upload_manifest.transfer_id = upload_next_transfer_id();
    s_upload_manifest.packet_size = SD_UPLOAD_PACKET_SIZE;
    for (uint32_t i = 0; i < s_upload_file_count; ++i) s_upload_manifest.total_bytes += s_upload_files[i].size;
    s_upload_manifest.packet_count = s_upload_manifest.total_bytes == 0 ? 0 :
        (uint32_t)((s_upload_manifest.total_bytes + s_upload_manifest.packet_size - 1) / s_upload_manifest.packet_size);
    uint8_t raw[20];
    put_be32(raw, s_upload_manifest.transfer_id);
    put_be32(raw + 4, s_upload_manifest.packet_size);
    put_be32(raw + 8, s_upload_manifest.packet_count);
    put_be64(raw + 12, s_upload_manifest.total_bytes);
    s_upload_manifest.manifest_crc32 = upload_crc32(raw, sizeof(raw));
    return ESP_OK;
}

/* A one-second full queue is backpressure, not an upload failure. Progress
 * here means reserving ring space; each successful acquisition ends this wait.
 * Never reset the shared queue while the TCP worker owns an in-flight reservation. */
static bool sd_upload_acquire_ring(size_t length, size_t *offset)
{
    TCP_data_queue *queue = tcp_outgoing_queue;
    if (!queue || !queue->mutex || !queue->ready_queue ||
        !queue->buffer_pool || !s_upload_events) {
        ESP_LOGE(TAG, "TCP ring reserve failed: upload queue unavailable");
        return false;
    }

    const int64_t start_us = esp_timer_get_time();
    const int64_t limit_us = (int64_t)SD_UPLOAD_RING_STALL_MS * 1000;
    while (true) {
        bool cancelled = (xEventGroupGetBits(s_upload_events) & SD_UPLOAD_EVT_CANCEL) != 0;
        bool connected = system_state_is_tcp_connected();
        if (cancelled || !connected) {
            ESP_LOGW(TAG, "TCP ring reserve stopped: cancelled=%d connected=%d",
                     (int)cancelled, (int)connected);
            return false;
        }

        int64_t elapsed_us = esp_timer_get_time() - start_us;
        if (limit_us > 0 && elapsed_us >= limit_us) {
            ESP_LOGE(TAG, "TCP ring reserve stalled: no space for %u ms",
                     (unsigned)SD_UPLOAD_RING_STALL_MS);
            return false;
        }
        uint32_t wait_ms = limit_us > 0
            ? (uint32_t)((limit_us - elapsed_us + 999) / 1000)
            : SD_UPLOAD_RING_POLL_MS;
        if (wait_ms > SD_UPLOAD_RING_POLL_MS) wait_ms = SD_UPLOAD_RING_POLL_MS;
        bool acquired = tcp_data_queue_acquire(queue, length, offset, pdMS_TO_TICKS(wait_ms));

        /* Cancellation/disconnection may have arrived during the queue wait.
         * Return only our newly acquired reservation, never the sender's data. */
        cancelled = (xEventGroupGetBits(s_upload_events) & SD_UPLOAD_EVT_CANCEL) != 0;
        connected = system_state_is_tcp_connected();
        if (cancelled || !connected) {
            if (acquired) tcp_data_queue_release(queue, *offset);
            ESP_LOGW(TAG, "TCP ring reserve stopped: cancelled=%d connected=%d",
                     (int)cancelled, (int)connected);
            return false;
        }
        if (acquired) return true;

        ESP_LOGW(TAG, "TCP ring reserve waiting: wait_ms=%lld free_bytes=%u ready=%u connected=%d",
                 (long long)((esp_timer_get_time() - start_us) / 1000),
                 (unsigned)tcp_data_queue_free_bytes(queue),
                 (unsigned)uxQueueMessagesWaiting(queue->ready_queue), (int)connected);
    }
}

static bool sd_upload_queue_frame(uint8_t type, const uint8_t *payload, size_t payload_len)
{
    const size_t header_len = 24;
    if (!tcp_outgoing_queue || payload_len > TCP_UPLOAD_MAX_FRAME - header_len) return false;
    size_t offset; uint8_t header[24];
    if (!sd_upload_acquire_ring(header_len + payload_len, &offset)) return false;
    memset(header, 0, header_len);
    put_be16(header, SD_UPLOAD_FRAME_MAGIC); header[2] = 1; header[3] = type;
    put_be16(header + 4, (uint16_t)header_len); put_be32(header + 6, (uint32_t)payload_len);
    put_be32(header + 10, s_upload_manifest.transfer_id);
    put_be32(header + 14, sd_upload_next_sequence());
    put_be16(header + 18, 0); put_be16(header + 20, upload_crc16(header, 20));
    if (!tcp_data_queue_write(tcp_outgoing_queue, offset, 0, header, header_len) ||
        !tcp_data_queue_write(tcp_outgoing_queue, offset, header_len, payload, payload_len) ||
        !tcp_data_queue_commit(tcp_outgoing_queue, offset, header_len + payload_len, false)) {
        tcp_data_queue_release(tcp_outgoing_queue, offset); return false;
    }
    return true;
}

static bool sd_upload_send_manifest(void)
{
    sd_tx_diag_packet(s_upload_manifest.transfer_id, UINT32_MAX, s_upload_manifest.packet_count);
    sd_tx_diag_stage(SD_DIAG_SD, "manifest_queue");
    uint8_t payload[20];
    put_be32(payload, s_upload_manifest.packet_size);
    put_be32(payload + 4, s_upload_manifest.packet_count);
    put_be64(payload + 8, s_upload_manifest.total_bytes);
    put_be32(payload + 16, s_upload_manifest.manifest_crc32);
    bool queued = sd_upload_queue_frame(0x02, payload, sizeof(payload));
    ESP_LOGI(TAG, "MANIFEST_INFO %s: transfer=%08" PRIx32
                  " packet_size=%" PRIu32 " packet_count=%" PRIu32
                  " total_bytes=%" PRIu64 " crc32=%08" PRIx32,
             queued ? "queued" : "failed", s_upload_manifest.transfer_id,
             s_upload_manifest.packet_size, s_upload_manifest.packet_count,
             s_upload_manifest.total_bytes, s_upload_manifest.manifest_crc32);
    return queued;
}

static bool sd_upload_send_status(uint8_t state, uint32_t sent_count)
{
    uint8_t payload[12] = {0};
    payload[0] = state;
    put_be32(payload + 4, s_upload_manifest.packet_count);
    put_be32(payload + 8, sent_count);
    return sd_upload_queue_frame(0x0A, payload, sizeof(payload));
}

static bool sd_upload_read_stream(uint64_t offset, uint8_t *dst, size_t length)
{
    size_t done = 0;
    uint64_t base = 0;
    for (uint32_t i = 0; i < s_upload_file_count && done < length; ++i) {
        uint64_t end = base + s_upload_files[i].size;
        if (offset >= end) { base = end; continue; }
        uint64_t local = offset > base ? offset - base : 0;
        size_t take = (size_t)((s_upload_files[i].size - local) < (uint64_t)(length - done)
                               ? (s_upload_files[i].size - local) : (uint64_t)(length - done));
        if (s_upload_reader.fd < 0 || s_upload_reader.file_index != i) {
            sd_upload_reader_close();
            s_upload_reader.fd = open(s_upload_files[i].path, O_RDONLY);
            if (s_upload_reader.fd < 0) {
                ESP_LOGE(TAG, "Failed to open upload file: %s errno=%d",
                         s_upload_files[i].path, errno);
                return false;
            }
            s_upload_reader.file_index = i;
            s_upload_reader.position = 0;
        }
        if (s_upload_reader.position != local) {
            off_t seeked = lseek(s_upload_reader.fd, (off_t)local, SEEK_SET);
            if (seeked < 0 || (uint64_t)seeked != local) {
                ESP_LOGE(TAG, "Failed to seek upload file: %s offset=%" PRIu64
                              " errno=%d",
                         s_upload_files[i].path, local, errno);
                sd_upload_reader_close();
                return false;
            }
            s_upload_reader.position = local;
        }

        size_t file_done = 0;
        while (file_done < take) {
            ssize_t n = read(s_upload_reader.fd, dst + done + file_done,
                             take - file_done);
            if (n <= 0) {
                ESP_LOGE(TAG, "Failed to read upload file: %s offset=%" PRIu64
                              " errno=%d",
                         s_upload_files[i].path,
                         local + (uint64_t)file_done, n < 0 ? errno : 0);
                sd_upload_reader_close();
                return false;
            }
            file_done += (size_t)n;
            s_upload_reader.position += (uint64_t)n;
        }
        if (file_done != take) {
            sd_upload_reader_close();
            return false;
        }
        done += take;
        offset += take;
        base = end;
    }
    return done == length;
}

static bool wait_tcp_upload_queue_empty(TickType_t timeout)
{
    if (timeout == portMAX_DELAY) {
        /* Unlimited backpressure wait must still observe cancel/disconnect. */
        while (!tcp_data_queue_is_idle(tcp_outgoing_queue)) {
            if (!system_state_is_tcp_connected() ||
                (xEventGroupGetBits(s_upload_events) & SD_UPLOAD_EVT_CANCEL)) {
                return false;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        return true;
    }
    return tcp_data_queue_wait_until_idle(tcp_outgoing_queue, timeout) ==
           ESP_OK;
}

static bool sd_upload_send_packet(uint32_t packet_index)
{
    if (packet_index >= s_upload_manifest.packet_count) return false;
    sd_tx_diag_packet(s_upload_manifest.transfer_id, packet_index, s_upload_manifest.packet_count);
    sd_tx_diag_stage(SD_DIAG_SD, "read_sd");
    uint64_t offset = (uint64_t)packet_index * s_upload_manifest.packet_size;
    uint32_t length = (uint32_t)((offset + s_upload_manifest.packet_size <= s_upload_manifest.total_bytes)
                                 ? s_upload_manifest.packet_size
                                 : (s_upload_manifest.total_bytes - offset));
    if (!sd_upload_read_stream(offset, sd_upload_dma_buffer, length)) return false;
    const size_t header_len = 24;
    size_t ring_offset; uint8_t header[36];
    sd_tx_diag_stage(SD_DIAG_SD, "reserve_ring");
    if (!sd_upload_acquire_ring(36U + length, &ring_offset)) {
        ESP_LOGE(TAG, "TCP ring reserve failed: packet=%" PRIu32, packet_index);
        return false;
    }
    sd_tx_diag_stage(SD_DIAG_SD, "build_frame");
    memset(header, 0, header_len);
    put_be16(header, SD_UPLOAD_FRAME_MAGIC); header[2] = 1; header[3] = 0x04;
    put_be16(header + 4, header_len); put_be32(header + 6, 12U + length);
    put_be32(header + 10, s_upload_manifest.transfer_id);
    put_be32(header + 14, sd_upload_next_sequence());
    put_be16(header + 20, upload_crc16(header, 20));
    put_be32(header + 24, packet_index);
    put_be32(header + 28, length);
    put_be32(header + 32, upload_crc32(sd_upload_dma_buffer, length));
    sd_tx_diag_stage(SD_DIAG_SD, "commit_frame");
    if (!tcp_data_queue_write(tcp_outgoing_queue, ring_offset, 0, header, sizeof(header)) ||
        !tcp_data_queue_write(tcp_outgoing_queue, ring_offset, 36, sd_upload_dma_buffer, length) ||
        !tcp_data_queue_commit(tcp_outgoing_queue, ring_offset, 36U + length, false)) {
        tcp_data_queue_release(tcp_outgoing_queue, ring_offset);
        return false;
    }

    /* SD upload has a one-frame producer window: do not read or enqueue the
     * next 15 KiB payload until the sender has finished and released this
     * frame. Other TCP producers keep their existing queueing behavior. */
    sd_tx_diag_stage(SD_DIAG_SD, "wait_tx_idle");
    if (!wait_tcp_upload_queue_empty(SD_UPLOAD_SEND_WAIT_TICKS)) {
        ESP_LOGE(TAG, "TCP send completion wait stopped: packet=%" PRIu32
                      " timeout_ms=%u",
                 packet_index, (unsigned)SD_UPLOAD_PACKET_SEND_TIMEOUT_MS);
        return false;
    }
    if (!system_state_is_tcp_connected()) {
        ESP_LOGW(TAG, "TCP disconnected after packet=%" PRIu32,
                 packet_index);
        return false;
    }
    return true;
}

sd_upload_state_t sdcard_upload_get_state(void)
{
    return s_upload_state;
}

bool sdcard_upload_handle_frame(const uint8_t *frame, size_t length)
{
    if (!frame || length < 24 || get_be16(frame) != SD_UPLOAD_FRAME_MAGIC || frame[2] != 1) return false;
    uint16_t header_len = get_be16(frame + 4);
    uint32_t payload_len = get_be32(frame + 6);
    if (header_len != 24 || payload_len > length - header_len) return false;
    uint16_t saved_crc = get_be16(frame + 20);
    if (upload_crc16(frame, 20) != saved_crc) return false;
    uint32_t transfer_id = get_be32(frame + 10);
    const uint8_t *p = frame + header_len;
    switch (frame[3]) {
    case 0x01: /* UPLOAD_REQUEST */
        if (payload_len < 8) return true;
        if (get_be32(p) != 0 && get_be32(p) != SD_UPLOAD_PACKET_SIZE) return true;
        (void)sdcard_start_upload();
        return true;
    case 0x03: /* UPLOAD_READY */
        if (payload_len < 20 || transfer_id != s_upload_manifest.transfer_id ||
            get_be32(p + 0) != s_upload_manifest.packet_size ||
            get_be32(p + 4) != s_upload_manifest.packet_count ||
            ((uint64_t)get_be32(p + 8) << 32 | get_be32(p + 12)) != s_upload_manifest.total_bytes ||
            get_be32(p + 16) != s_upload_manifest.manifest_crc32) return true;
        xEventGroupSetBits(s_upload_events, SD_UPLOAD_EVT_READY);
        ESP_LOGI(TAG, "UPLOAD_READY accepted: transfer=%08" PRIx32, transfer_id);
        return true;
    case 0x05: { /* MISSING_REQUEST: LIST encoding is mandatory for v1 */
        if (payload_len < 16 || transfer_id != s_upload_manifest.transfer_id) return true;
        uint32_t count = get_be32(p + 8);
        if (p[4] != 0 || count > s_upload_manifest.packet_count ||
            payload_len < 12U + (size_t)count * 4U + 4U) return true;
        uint32_t crc = get_be32(p + 12U + (size_t)count * 4U);
        if (upload_crc32(p, 12U + (size_t)count * 4U) != crc) return true;
        uint32_t *list = malloc((size_t)count * sizeof(*list));
        if (count && !list) return true;
        for (uint32_t i = 0; i < count; ++i) {
            list[i] = get_be32(p + 12U + (size_t)i * 4U);
            if (list[i] >= s_upload_manifest.packet_count) { free(list); return true; }
        }
        if (s_upload_lock) xSemaphoreTake(s_upload_lock, portMAX_DELAY);
        free(s_missing_packets); s_missing_packets = list; s_missing_count = count;
        if (s_upload_lock) xSemaphoreGive(s_upload_lock);
        xEventGroupSetBits(s_upload_events, SD_UPLOAD_EVT_MISSING);
        ESP_LOGI(TAG, "MISSING_REQUEST accepted: transfer=%08" PRIx32
                      " packets=%" PRIu32, transfer_id, count);
        return true;
    }
    case 0x07: /* COMPLETE */
        if (payload_len >= 12 && transfer_id == s_upload_manifest.transfer_id &&
            get_be32(p) == s_upload_manifest.manifest_crc32 && get_be32(p + 8) == 0)
            xEventGroupSetBits(s_upload_events, SD_UPLOAD_EVT_COMPLETE);
        ESP_LOGI(TAG, "COMPLETE received: transfer=%08" PRIx32, transfer_id);
        return true;
    case 0x09: /* CANCEL */
        if (transfer_id == s_upload_manifest.transfer_id) xEventGroupSetBits(s_upload_events, SD_UPLOAD_EVT_CANCEL);
        return true;
    default: return false;
    }
}

uint32_t adc_dts = 0; //用于存储data total size，用于sd卡写入（为什么不共用data total size ，要多此一举？）

EventGroupHandle_t sd_event_group_t;   //任务组，为了启用位

bool sdcard_enqueue_sample_buffer(uint8_t *buffer)
{
    if (buffer == NULL || sdcard_write_queue == NULL) {
        return false;
    }

    /* Increment before publishing the pointer so an idle waiter cannot miss
     * the dequeue-to-write hand-off window. */
    atomic_fetch_add_explicit(&s_sd_pending_writes, 1,
                              memory_order_acq_rel);
    if (xQueueSend(sdcard_write_queue, &buffer, 0) != pdTRUE) {
        atomic_fetch_sub_explicit(&s_sd_pending_writes, 1,
                                  memory_order_acq_rel);
        return false;
    }
    return true;
}

bool sdcard_is_idle(void)
{
    return atomic_load_explicit(&s_sd_pending_writes,
                                memory_order_acquire) == 0 &&
           !sdcard_is_writing;
}

esp_err_t sdcard_wait_until_idle(TickType_t timeout)
{
    TickType_t start = xTaskGetTickCount();
    while (!sdcard_is_idle()) {
        if (timeout != portMAX_DELAY &&
            (xTaskGetTickCount() - start) >= timeout) {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return ESP_OK;
}

//--------------------//
//------外部变量------//
//-------------------//
extern uint16_t data_total_size;            //一次写入的数据长度
extern TCP_data_queue *tcp_outgoing_queue;
extern uint32_t dts_1220;

static void sdcard_report_full_to_edge(void)
{
    /* Reuse the existing FILE error envelope.  In an active SD-full state,
     * KEY_ERR/CMD_FILE/1 specifically means capacity exhausted. */
    esp_send_to_edge(KEY_ERR, CMD_FILE, 1, END_EST);
}

esp_err_t sdcard_get_capacity(uint64_t *total_bytes, uint64_t *used_bytes,
                              TickType_t timeout)
{
    if (total_bytes == NULL || used_bytes == NULL) return ESP_ERR_INVALID_ARG;
    if (sdcard_mutex == NULL) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(sdcard_mutex, timeout) != pdTRUE) return ESP_ERR_TIMEOUT;
    uint64_t total = 0, free_bytes = 0;
    esp_err_t result = esp_vfs_fat_info(MOUNT_POINT, &total, &free_bytes);
    xSemaphoreGive(sdcard_mutex);
    if (result != ESP_OK) return result;
    if (total == 0 || free_bytes > total) return ESP_ERR_INVALID_SIZE;
    *total_bytes = total;
    *used_bytes = total - free_bytes;
    return ESP_OK;
}

bool sdcard_check_capacity_and_update_full_state(void)
{
    uint64_t total_bytes = 0;
    uint64_t free_bytes = 0;
    esp_err_t ret = esp_vfs_fat_info("/sdcard", &total_bytes, &free_bytes);

    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to get FATFS capacity (%s)", esp_err_to_name(ret));
        return false;
    }

    sd_info.total_bytes = total_bytes;
    sd_info.free_bytes = free_bytes;
    if (free_bytes > SD_RESERVE_BYTES && system_state_is_sd_full()) {
        ESP_LOGI(TAG, "SD capacity recovered: %llu bytes free", (unsigned long long)free_bytes);
        system_state_set_sd_full(false);
    }
    return !system_state_is_sd_full();
}

bool sdcard_prepare_write_command(void)
{
    (void)sdcard_check_capacity_and_update_full_state();
    if (system_state_is_sd_full()) {
        ESP_LOGW(TAG, "Reject SD write command: card is full");
        sdcard_report_full_to_edge();
        return false;
    }
    return true;
}

void sdcard_report_write_failure(int write_errno)
{
    uint64_t total_bytes = 0;
    uint64_t free_bytes = 0;
    bool capacity_known = esp_vfs_fat_info("/sdcard", &total_bytes, &free_bytes) == ESP_OK;

    if (capacity_known) {
        sd_info.total_bytes = total_bytes;
        sd_info.free_bytes = free_bytes;
    }

    if (write_errno == ENOSPC || (capacity_known && free_bytes <= SD_RESERVE_BYTES)) {
        system_state_set_sd_full(true);
        ESP_LOGE(TAG, "SD full: errno=%d, free=%llu", write_errno,
                 (unsigned long long)(capacity_known ? free_bytes : 0));
        sdcard_report_full_to_edge();
    } else {
        esp_send_to_edge(KEY_ERR, CMD_FILE, 1, END_EST);
    }
}

//--------------------//
//------主要函数------//
//-------------------//
//添加是否启用触发功能，触发阈值，触发窗口大小
//读取SD卡中的config.txt文件，并将设置同步给系统全局结构体
static esp_err_t sdcard_read_config(esp_dss_config_t *config){

    char buffer[64];    
    char config_time[32];               //设置时间
    char config_wifi_ssid[32];          //wifi名称
    char config_wifi_password[64];      //wifi密码
    char config_host_ip[64];            //服务器地址
    uint16_t config_host_port = 0;      //服务器端口
    int config_tri_mode = 0;            //是否启用触发模式
    uint64_t config_tri_num = 0;        //触发阈值
    int config_record_num = 0;          //采样窗口
    int config_sample_rate = 0;         //采样率
    int data_mode = config->data_mode; // 数据包模式

    FILE *p = fopen("/sdcard/config.txt", "r");

    if (p == NULL) {
        printf("can not open config file\n");
        return ESP_FAIL;
    }

    int line = 0;
    while (fgets(buffer, sizeof(buffer), p) != NULL) {
        // 移除末尾换行符
        buffer[strcspn(buffer, "\r\n")] = 0;
        // 查找冒号，提取冒号后内容
        char *value = strchr(buffer, ':');
        if (value != NULL) {
            value++; // 跳过冒号本身
//根据处在第几行判断其内容类别
            switch (line) {
                case 0:
                    strncpy(config_time, value, sizeof(config_time) - 1);
                    config_time[sizeof(config_time) - 1] = '\0';
                    break;
                case 1:
                    strncpy(config_wifi_ssid, value, sizeof(config_wifi_ssid) - 1);
                    config_wifi_ssid[sizeof(config_wifi_ssid) - 1] = '\0';
                    break;
                case 2:
                    strncpy(config_wifi_password, value, sizeof(config_wifi_password) - 1);
                    config_wifi_password[sizeof(config_wifi_password) - 1] = '\0';
                    break;
                case 3:
                    strncpy(config_host_ip, value, sizeof(config_host_ip) - 1);
                    config_host_ip[sizeof(config_host_ip) - 1] = '\0';
                    break;
                case 4:
                    config_host_port = (uint16_t)atoi(value); // 提取数字部分
                    break;
                case 5:
                    config_tri_mode = (int)atoi(value);
                    break;
                case 6:
                    config_tri_num = (uint64_t)atoi(value);
                    break;
                case 7:
                    config_record_num = (int)atoi(value);
                    break;
                case 8:
                    config_sample_rate = (int)atoi(value);
                    break;
                case 9:
                    data_mode = (int)atoi(value);
                    break;
            }
        }

        line++;
    }

    fclose(p);
    //写入结构体
    strncpy(config->config_tim, config_time, sizeof(config->config_tim) - 1);
    config->config_tim[sizeof(config->config_tim) - 1] = '\0';

    strncpy(config->config_wifi_ssid, config_wifi_ssid, sizeof(config->config_wifi_ssid) - 1);
    config->config_wifi_ssid[sizeof(config->config_wifi_ssid) - 1] = '\0';

    strncpy(config->config_wifi_password, config_wifi_password, sizeof(config->config_wifi_password) - 1);
    config->config_wifi_password[sizeof(config->config_wifi_password) - 1] = '\0';

    //再加上两个设置

    strncpy(config->config_host_ip, config_host_ip, sizeof(config->config_host_ip) - 1);
    config->config_host_ip[sizeof(config->config_host_ip) - 1] = '\0';
    
    config->config_host_port = config_host_port;

    config->config_tri_mode = config_tri_mode;

    config->config_tri_num = config_tri_num;

    config->config_record_num = config_record_num;

    config->config_sample_rate = config_sample_rate;

    config->data_mode = data_mode;

    // 打印读取到的配置
    printf("\n");
    printf("config get!：\n");
    printf("config time: %s\n", config_time);
    printf("WiFi SSID: %s\n", config_wifi_ssid);
    printf("WiFi password: %s\n", config_wifi_password);
    printf("serve ip: %s\n", config_host_ip);
    printf("serve port: %u\n", config_host_port);
    printf("trrigger mode: %d\n", config_tri_mode);
    printf("trrigger number: %lld\n", config_tri_num);
    printf("trrigger mode: %d\n", config_record_num);
    printf("sample rate mode: %d\n", config_sample_rate);
    printf("data mode: %d\n", data_mode);
    printf("\n");

    return ESP_OK;

}

static void sdcard_read_config_v2(esp_dss_config_t *config) {
    char buffer[128];

    FILE *p = fopen("/sdcard/config.txt", "r");
    if (p == NULL) {
        ESP_LOGE(TAG, "can not open config file");
        return;
    }

    while (fgets(buffer, sizeof(buffer), p) != NULL) {
        buffer[strcspn(buffer, "\r\n")] = 0;  // 去掉换行
        char *value = strchr(buffer, ':');
        if (!value) continue;  // 跳过无效行

        *value = '\0';  // 把冒号替换成 \0，这样 buffer 就是 key
        value++;        // value 指向冒号后的内容

        if (strcmp(buffer, "time") == 0) {
            strncpy(config->config_tim, value, sizeof(config->config_tim) - 1);
            config->config_tim[sizeof(config->config_tim) - 1] = '\0';
        } else if (strcmp(buffer, "ssid") == 0) {
            strncpy(config->config_wifi_ssid, value, sizeof(config->config_wifi_ssid) - 1);
            config->config_wifi_ssid[sizeof(config->config_wifi_ssid) - 1] = '\0';
        } else if (strcmp(buffer, "password") == 0) {
            strncpy(config->config_wifi_password, value, sizeof(config->config_wifi_password) - 1);
            config->config_wifi_password[sizeof(config->config_wifi_password) - 1] = '\0';
        } else if (strcmp(buffer, "hostip") == 0) {
            strncpy(config->config_host_ip, value, sizeof(config->config_host_ip) - 1);
            config->config_host_ip[sizeof(config->config_host_ip) - 1] = '\0';
        } else if (strcmp(buffer, "hostport") == 0) {
            int port = strtol(value, NULL, 10);
            if (port > 0 && port <= 65535) {
                config->config_host_port = (uint16_t)port;
            } else {
                ESP_LOGW(TAG, "Invalid port value: %s", value);
            }
        } else if (strcmp(buffer, "trimode") == 0) {
            config->config_tri_mode = atoi(value);
        } else if (strcmp(buffer, "trinum") == 0) {
            config->config_tri_num = strtoull(value, NULL, 10);
        } else if (strcmp(buffer, "recordnum") == 0) {
            config->config_record_num = atoi(value);
        } else if (strcmp(buffer, "samplerate") == 0) {
            config->config_sample_rate = atoi(value);
        } else if (strcmp(buffer, "datamode") == 0) {
            config->data_mode = atoi(value);
        }
    }

    fclose(p);

    printf("\n");
    printf("config get!：\n");
    printf("config time: %s\n",config->config_tim);
    printf("WiFi SSID: %s\n", config->config_wifi_ssid);
    printf("WiFi password: %s\n", config->config_wifi_password);
    printf("serve ip: %s\n", config->config_host_ip);
    printf("serve port: %u\n", config->config_host_port);
    printf("sample rate mode: %d\n", config->config_sample_rate);
    printf("data mode: %d\n", config->data_mode);
    printf("\n");

}

//将系统结构体中的设置同步给sd卡的设置文件
void sdcard_update_config(){
    esp_dss_config_t config;
    if (system_state_get_config(&config) != ESP_OK) return;
    if (!sdcard_prepare_write_command()) {
        return;
    }
    remove("/sdcard/config.txt");
    FILE *f = fopen("/sdcard/config.txt","w");
    if (f == NULL){
        ESP_LOGE(TAG, "Failed to open file for writing: errno = %d (%s)", errno, strerror(errno));
        sdcard_report_write_failure(errno);
        return;
}
    fprintf(f, "time:%s\n", config.config_tim);
    fprintf(f, "ssid:%s\n", config.config_wifi_ssid);
    fprintf(f, "password:%s\n", config.config_wifi_password);
    fprintf(f, "hostip:%s\n",config.config_host_ip);
    fprintf(f, "hostport:%d\n",config.config_host_port);
    fprintf(f, "trimode:%d\n",config.config_tri_mode);
    fprintf(f, "trinum:%lld\n",(long long)config.config_tri_num);
    fprintf(f, "recordnum:%d\n",config.config_record_num);
    fprintf(f, "samplerate:%d\n",config.config_sample_rate);
    fprintf(f, "datamode:%d\n",config.data_mode);

    if (fclose(f) != 0) {
        sdcard_report_write_failure(errno);
        return;
    }
    ESP_LOGI(TAG, "config.txt written to SD card successfully");

}

extern esp_dss_config_t default_cfg;
void sdcard_reset_config(){

    system_state_submit_config(&default_cfg);
    ESP_LOGI(TAG, "Configuration reset to default values");
    sdcard_update_config();
}


//写入二进制数据，好像没什么用
esp_err_t sdcard_write_file(const char *path, void *data, int len)
{
    if (!sdcard_prepare_write_command()) {
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGI(TAG, "Opening file %s", path);
    FILE *f = fopen(path,"ab");
    if (f == NULL) {
        ESP_LOGE(TAG, "Failed to open file for writing");
        sdcard_report_write_failure(errno);
        //ESP_LOGE(TAG, "Failed to open file for writing: errno = %d (%s)", errno, strerror(errno));
        return ESP_FAIL;
    }
    sdcard_is_writing = true;
    errno = 0;
    size_t written = fwrite(data,1,len,f);
    int write_errno = errno;
    sdcard_is_writing = false;
    if (written != (size_t)len || fclose(f) != 0) {
        sdcard_report_write_failure(write_errno != 0 ? write_errno : errno);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "File written");

    return ESP_OK;
}


//sd初始化
bool sdcard_init(void)
{

    esp_err_t ret;

    esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = 5,                         //Max number of open files
        .allocation_unit_size = 16 * 1024
    };
    sdmmc_card_t *card;
    const char mount_point[] = MOUNT_POINT;     //头路径
    ESP_LOGI(TAG, "Initializing SD card");
    ESP_LOGI(TAG, "Using SDMMC peripheral");

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    /* Keep the existing 1-bit wiring, but allow SD high-speed negotiation.
     * Cards without high-speed support will remain at the default frequency. */
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;
    /* Reserve the driver's 512-byte DMA-aligned bounce buffer while internal
     * RAM is still plentiful. Without this flag, an unaligned FATFS read makes
     * sdmmc_read_sectors() allocate a temporary DMA buffer at runtime. After a
     * completed upload the fragmented DMA heap may not contain even one sector,
     * which made the next upload fail in allocate_dma_buf(). */
    host.flags |= SDMMC_HOST_FLAG_ALLOC_ALIGNED_BUF;
    sdmmc_slot_config_t slot_config = SDMMC_SLOT_CONFIG_DEFAULT();
    slot_config.width = 1;
    slot_config.clk = PIN_NUM_CLK;
    slot_config.cmd = PIN_NUM_CMD;
    slot_config.d0 = PIN_NUM_D0;
    
    gpio_set_pull_mode(PIN_NUM_CLK, GPIO_PULLUP_ONLY);

    ret = esp_vfs_fat_sdmmc_mount(mount_point, &host, &slot_config, &mount_config, &card);  //挂载操作

    if (ret != ESP_OK) {
        if (ret == ESP_FAIL) {
            /* Never format recorded data automatically. A mount failure can
             * also be caused by signal integrity or an unsupported clock. */
            ESP_LOGE(TAG, "Failed to mount filesystem; card was not formatted");
        } else {
            ESP_LOGE(TAG, "Failed to initialize the card (%s). "
                     "Make sure SD card lines have pull-up resistors in place.", esp_err_to_name(ret));
        }
        return 0;
    }

    ESP_LOGI(TAG, "Filesystem mounted");
    sdmmc_card_print_info(stdout, card);    //打印sd卡信息
    return 1;

    //sd_event_group_t = xEventGroupCreate();

    }



void sd_write_data_task(void *arg){

    uint8_t *buffer_ptr;
    //打开全局地址
    //ESP_LOGI(TAG, "Opening file %s", data_write_path);
    data_write = fopen(data_write_path,"ab");
    if (data_write == NULL) {
        ESP_LOGE(TAG, "Failed to open file for writing");
        esp_send_to_edge(KEY_ERR,CMD_FILE,1,END_EST);
        ESP_LOGE(TAG, "Failed to open file for writing: errno = %d (%s)", errno, strerror(errno));
        sdcard_report_write_failure(errno);
        vTaskDelete(NULL);
    }

    while(1){

        if (xQueueReceive(sdcard_write_queue, &buffer_ptr,
                          portMAX_DELAY) != pdTRUE) {
            continue;
        }
        sdcard_is_writing = true;
        /* Queued buffers that predate the exception are discarded.  The ADC
         * producer will stop enqueueing after system_state_set_sd_full(). */
        if (system_state_is_sd_full()) {
            sdcard_is_writing = false;
            atomic_fetch_sub_explicit(&s_sd_pending_writes, 1,
                                      memory_order_acq_rel);
            continue;
        }
        if(data_write == NULL){
            data_write = fopen(data_write_path,"ab");
            if (data_write == NULL) {
                ESP_LOGE(TAG, "Failed to open file for writing");
                esp_send_to_edge(KEY_ERR,CMD_FILE,1,END_EST);
                ESP_LOGE(TAG, "Failed to open file for writing: errno = %d (%s)", errno, strerror(errno));
                sdcard_report_write_failure(errno);
                sdcard_is_writing = false;
                atomic_fetch_sub_explicit(&s_sd_pending_writes, 1,
                                          memory_order_acq_rel);
                vTaskDelete(NULL);
            }
        }
         
        if (change_file == 1){

            change_file = 0;
            fclose(data_write);
            data_write = fopen(data_write_path,"ab");
            if (data_write == NULL) {
                ESP_LOGE(TAG, "Failed to open file for writing");
                esp_send_to_edge(KEY_ERR,CMD_FILE,1,END_EST);
                ESP_LOGE(TAG, "Failed to open file for writing: errno = %d (%s)", errno, strerror(errno));
                sdcard_report_write_failure(errno);
                sdcard_is_writing = false;
                atomic_fetch_sub_explicit(&s_sd_pending_writes, 1,
                                          memory_order_acq_rel);
                vTaskDelete(NULL);
            }
        }
            

        if (xSemaphoreTake(sdcard_mutex, portMAX_DELAY)) {
        errno = 0;
        size_t written = fwrite(buffer_ptr, 1, adc_dts, data_write);//这个变量后续换成共有变量
        int write_errno = errno;
        bool write_failed = written != adc_dts;
        if (write_failed) {
            ESP_LOGE(TAG, "Failed to write data to file: %d (%s)", write_errno, strerror(write_errno));
        } else {
            //ESP_LOGI(TAG, "Data written to file successfully, size: %d bytes", written);
            // 当前可用堆内存总量
            //uint32_t free_heap = esp_get_free_heap_size();
    // 最大可分配的连续块
            //uint32_t largest_free_block = heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT);

           // ESP_LOGI("MEM", "Free heap: %lu bytes, largest block: %lu bytes",
             //free_heap, largest_free_block);
        }
            

        if (!write_failed && fflush(data_write) != 0) {
            write_failed = true;
            write_errno = errno;
        }
        if (!write_failed && fsync(fileno(data_write)) != 0) {
            write_failed = true;
            write_errno = errno;
        }
    sdcard_is_writing = false;
        xSemaphoreGive(sdcard_mutex);
        atomic_fetch_sub_explicit(&s_sd_pending_writes, 1,
                                  memory_order_acq_rel);
        if (write_failed) {
            sdcard_report_write_failure(write_errno);
            continue;
        }
     
        
        if (!system_state_is_storage_enabled()){
            //fclose(f);
            //vTaskDelete(NULL);
        }
        
    }
       //vTaskDelay(1000); 
}
}
    


//这种写入直接调用fwrite即可
/*
void sd_write(sd_write_t sd){

    ESP_LOGI(TAG, "Opening file %s", sd.path);
    FILE *f = fopen(sd.path,"ab");
    if (f == NULL) {
        ESP_LOGE(TAG, "Failed to open file for writing");
        ESP_LOGE(TAG, "Failed to open file for writing: errno = %d (%s)", errno, strerror(errno));
        vTaskDelete(NULL);
    }
    if (xSemaphoreTake(sdcard_mutex, portMAX_DELAY)) {

        ESP_LOGI(TAG, "Writing data to file");
        size_t written = fwrite(sd.data_pointer,1,sd.len,f);
        if (written != (size_t)sd.len) {
            ESP_LOGE(TAG, "Failed to write data to file: %d (%s)", errno, strerror(errno));
        } else {
            ESP_LOGI(TAG, "Data written to file successfully, size: %d bytes", written);
        }

        fflush(f);          //保证写入
        fsync(fileno(f));
        xSemaphoreGive(sdcard_mutex);

}
}
*/

void sd_write_task(void *arg){

    //uint8_t *buffer_ptr;
    sd_write_t sd_write;

    //打开文件
    //const char *path = "/sdcard/data78.bin";  //
    ESP_LOGI(TAG, "Opening file %s", sd_write.path);
    FILE *f = fopen(sd_write.path,"ab");
    if (f == NULL) {
        ESP_LOGE(TAG, "Failed to open file for writing");
        ESP_LOGE(TAG, "Failed to open file for writing: errno = %d (%s)", errno, strerror(errno));
        vTaskDelete(NULL);
    }

    while(1){
        xQueueReceive(sdcard_write_queue, &sd_write, portMAX_DELAY); // wait for data to be available in the queue
        if (xSemaphoreTake(sdcard_mutex, portMAX_DELAY)) {

        ESP_LOGI(TAG, "Writing data to file");
        sdcard_is_writing = true;
        size_t written = fwrite(sd_write.data_pointer,1,sd_write.len,f);
        if (written != (size_t)sd_write.len) {
            ESP_LOGE(TAG, "Failed to write data to file: %d (%s)", errno, strerror(errno));
        } else {
           // ESP_LOGI(TAG, "Data written to file successfully, size: %d bytes", written);
        }

        fflush(f);          //保证写入
        fsync(fileno(f));
        sdcard_is_writing = false;
        xSemaphoreGive(sdcard_mutex);

    }
}

}
void ota_write_task(void *arg){


    sd_write_t sd_ota_write;

    ESP_LOGI(TAG, "Opening file %s", sd_ota_write.path);
    FILE *f = fopen(sd_ota_write.path,"ab");
    if (f == NULL) {
        ESP_LOGE(TAG, "Failed to open file for writing");
        ESP_LOGE(TAG, "Failed to open file for writing: errno = %d (%s)", errno, strerror(errno));
        vTaskDelete(NULL);
    }

    while(1){
        xQueueReceive(sdcard_write_queue, &sd_ota_write, portMAX_DELAY); // wait for data to be available in the queue
        if (xSemaphoreTake(sdcard_mutex, portMAX_DELAY)) {

        ESP_LOGI(TAG, "Writing data to file");
        sdcard_is_writing = true;
        size_t written = fwrite(sd_ota_write.data_pointer,1,sd_ota_write.len,f);
        if (written != (size_t)sd_ota_write.len) {
            ESP_LOGE(TAG, "Failed to write data to file: %d (%s)", errno, strerror(errno));
        } else {
            ESP_LOGI(TAG, "Data written to file successfully, size: %d bytes", written);
        }

        fflush(f);          //保证写入
        fsync(fileno(f));
        sdcard_is_writing = false;
        xSemaphoreGive(sdcard_mutex);

    }
}
}




//这个函数直接作为上传文件全部内容，所以长度不重要
// 历史 DMA 写盘路径已移除
//取消事件位机制直接发
//然后在包头和包尾加上DAT EOF
//任务，申请
static esp_err_t sdcard_update_file(const char *file_name){

    FILE *f = fopen(file_name, "rb");
    if (!f) {
        ESP_LOGE(TAG, "Failed to open file: %s", file_name);
        return ESP_FAIL;
    }

    int packet_num = 0;
    size_t total_bytes = 0;
    esp_err_t result = ESP_OK;
    int64_t enqueue_start_us = esp_timer_get_time();
    int64_t ring_wait_us = 0;
    int64_t sd_read_us = 0;
    int64_t sd_to_psram_copy_us = 0;
    int64_t queue_commit_us = 0;

    while (1) {
        size_t ring_offset = 0;

        /* ESP32-S3 SDMMC cannot DMA directly to PSRAM. Read into one fixed
         * internal DMA-capable staging buffer, then copy into the TCP pool. */
        int64_t stage_start_us = esp_timer_get_time();
        size_t read_bytes = fread(sd_upload_dma_buffer, 1,
                                  SD_UPLOAD_CHUNK_SIZE, f);
        sd_read_us += esp_timer_get_time() - stage_start_us;
        if (read_bytes == 0) {
            if (feof(f)) {
                // 文件读完
                break;
            } else {
                ESP_LOGE(TAG, "Error reading file: %s", file_name);
                if (ferror(f)) {
                    ESP_LOGE(TAG, "File read error (errno=%d)", errno);
                }
                result = ESP_FAIL;
                break;
            }
        }

        /* The TCP sender reclaiming ring bytes provides natural backpressure. */
        stage_start_us = esp_timer_get_time();
        if (!tcp_data_queue_acquire(tcp_outgoing_queue, read_bytes, &ring_offset,
                                    portMAX_DELAY)) {
            ESP_LOGE(TAG, "Failed to acquire TCP upload buffer");
            result = ESP_FAIL;
            break;
        }
        ring_wait_us += esp_timer_get_time() - stage_start_us;

        stage_start_us = esp_timer_get_time();
        if (!tcp_data_queue_write(tcp_outgoing_queue, ring_offset, 0,
                                  sd_upload_dma_buffer, read_bytes)) {
            tcp_data_queue_release(tcp_outgoing_queue, ring_offset);
            result = ESP_FAIL;
            break;
        }
        sd_to_psram_copy_us += esp_timer_get_time() - stage_start_us;

        stage_start_us = esp_timer_get_time();
        if (!tcp_data_queue_commit(tcp_outgoing_queue, ring_offset,
                                   read_bytes, false)) {
            tcp_data_queue_release(tcp_outgoing_queue, ring_offset);
            ESP_LOGE(TAG, "Failed to queue TCP upload block");
            result = ESP_FAIL;
            break;
        }
        queue_commit_us += esp_timer_get_time() - stage_start_us;

        packet_num++;
        total_bytes += read_bytes;
    }

    fclose(f);

    int64_t enqueue_elapsed_us = esp_timer_get_time() - enqueue_start_us;
    double enqueue_mbps = enqueue_elapsed_us > 0
                              ? ((double)total_bytes * 8.0) / (double)enqueue_elapsed_us
                              : 0.0;
    ESP_LOGI(TAG, "Finished reading & updating file: %s", file_name);
    ESP_LOGI(TAG, "queued %d packets, %u bytes in %.3f s (%.3f Mbit/s)",
             packet_num, (unsigned)total_bytes,
             (double)enqueue_elapsed_us / 1000000.0, enqueue_mbps);
    if (enqueue_elapsed_us > 0) {
        int64_t other_us = enqueue_elapsed_us - ring_wait_us -
                           sd_read_us - sd_to_psram_copy_us - queue_commit_us;
        if (other_us < 0) other_us = 0;
        ESP_LOGI(TAG,
                 "upload timing: tcp_ring_wait=%.3f s (%.1f%%), "
                 "sd_read=%.3f s (%.1f%%), copy=%.3f s (%.1f%%), "
                 "queue_commit=%.3f s, other=%.3f s",
                 (double)ring_wait_us / 1000000.0,
                 100.0 * (double)ring_wait_us / (double)enqueue_elapsed_us,
                 (double)sd_read_us / 1000000.0,
                 100.0 * (double)sd_read_us / (double)enqueue_elapsed_us,
                 (double)sd_to_psram_copy_us / 1000000.0,
                 100.0 * (double)sd_to_psram_copy_us /
                     (double)enqueue_elapsed_us,
                 (double)queue_commit_us / 1000000.0,
                 (double)other_us / 1000000.0);
    }
    return result;
}


//sdcard task
/*
void sdcard_write_zero_task(void *arg)
{
    while(1){
    const char *path = "/sdcard/zero.bin";
    uint8_t zero_data[64] = {0};
    int len = sizeof(zero_data);
    sdcard_write_file(path, zero_data, len);//写入函数
    vTaskDelay(1000 / portTICK_PERIOD_MS);
}
}

*/
//遍历文件名
//list_files("/sdcard/data")即可
static esp_err_t list_and_update_files(const char *base_path) {
    DIR *dir = opendir(base_path);
    if (!dir) {
        ESP_LOGE("LIST", "Failed to open directory: %s", base_path);
        return ESP_FAIL;
    }

    esp_err_t result = ESP_OK;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        // 拼接完整路径
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", base_path, entry->d_name);

        // 只处理普通文件
        if (entry->d_type == DT_REG) {
            ESP_LOGI("LIST", "Found file: %s", path);
            //写个日志测试一下能否读到所有文件
            
            if (sdcard_update_file(path) != ESP_OK) {
                ESP_LOGE(TAG, "Aborting upload after file failure: %s", path);
                result = ESP_FAIL;
                break;
            }

            } else {
                ESP_LOGE("LIST", "Failed to open %s", path);
            }
        }
    

    closedir(dir);
    return result;
}

void list_and_delete_files(const char *base_path) {
    DIR *dir = opendir(base_path);
    if (!dir) {
        ESP_LOGE("LIST", "Failed to open directory: %s", base_path);
        return;
    }

    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        // 拼接完整路径
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", base_path, entry->d_name);

        // 只处理普通文件
        //if (entry->d_type == DT_REG) {
            ESP_LOGI("LIST", "Found file: %s", path);
            //写个日志测试一下能否读到所有文件
            unlink(path);//删除所有data文件
            //sdcard_update_data(path);//上传打开的文件

            //} else {
                //ESP_LOGE("LIST", "Failed to open %s", path);
            //}
        }
    

    closedir(dir);
}

void check_sd_info(){

    int check_file_num = 0;

    esp_err_t ret = esp_vfs_fat_info("/sdcard", &sd_info.total_bytes, &sd_info.free_bytes);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to get FATFS info (%s)", esp_err_to_name(ret));
        return;
    }
    DIR *dir = opendir("/sdcard/data");
    if (!dir) {
        ESP_LOGE("LIST", "Failed to open directory: %s", "/sdcard/data");
        return;
    }

    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        // 拼接完整路径
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", "/sdcard/data", entry->d_name);

        // 只处理普通文件
        if (entry->d_type == DT_REG) {
            ESP_LOGI("LIST", "Found file: %s", path);

            check_file_num++;

            } else {
                ESP_LOGE("LIST", "Failed to open %s", path);
            }
        }
    

    closedir(dir);

    sd_info.data_file_num = check_file_num;

    ESP_LOGI(TAG, "data nums: %d ", sd_info.data_file_num);

    ESP_LOGI(TAG, "SD card total space: %llu KB", sd_info.total_bytes / 1024);

    ESP_LOGI(TAG, "SD card free space: %llu KB", sd_info.free_bytes / 1024);
}

//检查sd卡信息,更新到全局变量中
void update_sd_info(){
    check_sd_info();
}

//删除所有数据文件
void remove_all_file(){
    if (xSemaphoreTake(sdcard_mutex, portMAX_DELAY)) {
    list_and_delete_files("/sdcard/data");
    xSemaphoreGive(sdcard_mutex);
}

    (void)sdcard_check_capacity_and_update_full_state();

    fclose(data_write);
    data_write = NULL;

    //f_opendir();        

}

esp_err_t sdcard_load_config(esp_dss_config_t *config)
{
    if (config == NULL) return ESP_ERR_INVALID_ARG;
    return sdcard_read_config(config);
}

//上传所有数据文件
esp_err_t update_all_file(){
    esp_err_t result = ESP_FAIL;
    if (xSemaphoreTake(sdcard_mutex, portMAX_DELAY)) {

        result = list_and_update_files("/sdcard/data");
        xSemaphoreGive(sdcard_mutex);
    }

    if (data_write != NULL) {
        fclose(data_write);//关闭写入数据的文件句柄
        data_write = NULL;
    }

    return result;
}

void sdcard_module_init(){
    
    sdcard_mutex = xSemaphoreCreateMutex();//互斥锁
    if(sdcard_mutex == NULL){
        printf("fail!");

    }else{
        printf("sus!");
    }
    sdcard_write_queue = xQueueCreate(10, sizeof(uint8_t *));//队列
    atomic_store_explicit(&s_sd_pending_writes, 0, memory_order_release);
    sd_event_group_t = xEventGroupCreate();
    s_upload_events = xEventGroupCreate();
    s_upload_lock = xSemaphoreCreateMutex();
    if(sdcard_init() == 0){
        printf("there is no sdcard\n");
        esp_send_to_edge(KEY_ERR,CMD_FILE,0,END_EST);
        system_state_post(&(system_event_t){ .id = SYS_EVT_SD_ERROR }, 0);

    }else{//挂载
        printf("sdcard init sucess!");
        //不读sdcard的cfg文件，直接用默认设置
        system_state_post(&(system_event_t){ .id = SYS_EVT_SD_READY }, 0);
    }
    /* The card remains mounted for OTA slots and explicit configuration saves. */
    
}

//EventGroupHandle_t sd_event_group_t;   //任务组，为了启用位


//如果直接调用呢？
void update_sdcard_task(void *arg){
    sd_tx_diag_begin();
    sd_tx_diag_stage(SD_DIAG_SD, "wifi_ps_setup");
    wifi_ps_type_t previous_wifi_ps = WIFI_PS_NONE;
    bool restore_wifi_ps = false;

    esp_err_t wifi_ps_ret = esp_wifi_get_ps(&previous_wifi_ps);
    ESP_LOGI("SDDBG", "WIFI_PS_BEFORE result=%s mode=%d",
             esp_err_to_name(wifi_ps_ret), (int)previous_wifi_ps);
    if (wifi_ps_ret == ESP_OK && previous_wifi_ps != WIFI_PS_NONE) {
        wifi_ps_ret = esp_wifi_set_ps(WIFI_PS_NONE);
        ESP_LOGI("SDDBG", "WIFI_PS_DISABLE result=%s", esp_err_to_name(wifi_ps_ret));
        if (wifi_ps_ret == ESP_OK) {
            restore_wifi_ps = true;
            ESP_LOGI(TAG, "WiFi modem sleep disabled during SD upload");
        } else {
            ESP_LOGW(TAG, "Failed to disable WiFi modem sleep: %s",
                     esp_err_to_name(wifi_ps_ret));
        }
    }
    do {
        sd_tx_diag_stage(SD_DIAG_SD, "prepare_manifest");
        xEventGroupClearBits(s_upload_events, SD_UPLOAD_EVT_READY | SD_UPLOAD_EVT_CANCEL |
                             SD_UPLOAD_EVT_MISSING | SD_UPLOAD_EVT_COMPLETE);
        esp_err_t upload_result = sdcard_wait_until_idle(pdMS_TO_TICKS(5000));
        if (upload_result == ESP_OK && sd_upload_build_manifest() == ESP_OK && sd_upload_send_manifest()) {
            s_upload_state = SD_UPLOAD_WAIT_READY;
            sd_tx_diag_stage(SD_DIAG_SD, "wait_ready");
            EventBits_t bits = xEventGroupWaitBits(s_upload_events,
                                                   SD_UPLOAD_EVT_READY | SD_UPLOAD_EVT_CANCEL,
                                                   pdTRUE, pdFALSE, pdMS_TO_TICKS(30000));
            if (bits & SD_UPLOAD_EVT_READY) {
                s_upload_state = SD_UPLOAD_SENDING;
                upload_result = ESP_OK;
                for (uint32_t i = 0; i < s_upload_manifest.packet_count; ++i) {
                    if (xEventGroupGetBits(s_upload_events) & SD_UPLOAD_EVT_CANCEL) { upload_result = ESP_FAIL; break; }
                    if (!sd_upload_send_packet(i)) { upload_result = ESP_FAIL; break; }
                }
                if (upload_result == ESP_OK && !wait_tcp_upload_queue_empty(SD_UPLOAD_SEND_WAIT_TICKS)) upload_result = ESP_FAIL;
                s_upload_state = SD_UPLOAD_WAIT_MISSING;
                if (upload_result == ESP_OK) (void)sd_upload_send_status(3 /* WAIT_ROUND_RESULT */, s_upload_manifest.packet_count);
                while (upload_result == ESP_OK) {
                    sd_tx_diag_stage(SD_DIAG_SD, "wait_round_result");
                    bits = xEventGroupWaitBits(s_upload_events,
                                               SD_UPLOAD_EVT_MISSING | SD_UPLOAD_EVT_COMPLETE | SD_UPLOAD_EVT_CANCEL,
                                               pdTRUE, pdFALSE, pdMS_TO_TICKS(60000));
                    if (bits & SD_UPLOAD_EVT_CANCEL) { upload_result = ESP_FAIL; break; }
                    if (bits & SD_UPLOAD_EVT_COMPLETE) break;
                    if (bits & SD_UPLOAD_EVT_MISSING) {
                        s_upload_state = SD_UPLOAD_RETRANSMITTING;
                        if (s_upload_lock) xSemaphoreTake(s_upload_lock, portMAX_DELAY);
                        size_t count = s_missing_count; uint32_t *list = s_missing_packets;
                        s_missing_packets = NULL; s_missing_count = 0;
                        if (s_upload_lock) xSemaphoreGive(s_upload_lock);
                        for (size_t i = 0; i < count && upload_result == ESP_OK; ++i)
                            if (!sd_upload_send_packet(list[i])) upload_result = ESP_FAIL;
                        free(list);
                        if (upload_result == ESP_OK && !wait_tcp_upload_queue_empty(SD_UPLOAD_SEND_WAIT_TICKS)) upload_result = ESP_FAIL;
                        s_upload_state = SD_UPLOAD_WAIT_MISSING;
                        if (upload_result == ESP_OK) (void)sd_upload_send_status(3 /* WAIT_ROUND_RESULT */, 0);
                    } else { upload_result = ESP_ERR_TIMEOUT; }
                }
            } else upload_result = ESP_ERR_TIMEOUT;
        } else upload_result = ESP_FAIL;
        ESP_LOGI("SDDBG", "RESULT transfer=%08" PRIx32 " result=%s state=%d",
                 s_upload_manifest.transfer_id, esp_err_to_name(upload_result), (int)s_upload_state);
        sd_tx_diag_stage(SD_DIAG_SD, "report_result");
        if (upload_result == ESP_OK) {
            uint8_t ack[12]; put_be32(ack, s_upload_manifest.packet_count);
            put_be64(ack + 4, s_upload_manifest.total_bytes);
            (void)sd_upload_queue_frame(0x08, ack, sizeof(ack));
            s_upload_state = SD_UPLOAD_COMPLETE;
        } else {
            ESP_LOGE(TAG, "SD upload aborted (err=%s)", esp_err_to_name(upload_result));
            tcp_report_sd_upload_abort();
            s_upload_state = SD_UPLOAD_ABORTED;
        }
        sd_tx_diag_stage(SD_DIAG_SD, "final_drain_5s");
        bool diagnostic_drain_ok = wait_tcp_upload_queue_empty(pdMS_TO_TICKS(5000));
        ESP_LOGI("SDDBG", "DRAIN_DONE idle=%d", diagnostic_drain_ok);

        if (restore_wifi_ps) {
            sd_tx_diag_stage(SD_DIAG_SD, "restore_wifi_ps");
            ESP_LOGI("SDDBG", "WIFI_PS_RESTORE_BEGIN mode=%d", (int)previous_wifi_ps);
            esp_err_t restore_ret = esp_wifi_set_ps(previous_wifi_ps);
            ESP_LOGI("SDDBG", "WIFI_PS_RESTORE_END result=%s", esp_err_to_name(restore_ret));
            if (restore_ret == ESP_OK) {
                ESP_LOGI(TAG, "WiFi modem sleep restored after SD upload");
            } else {
                ESP_LOGW(TAG, "Failed to restore WiFi modem sleep: %s",
                         esp_err_to_name(restore_ret));
            }
        }
        sd_tx_diag_stage(SD_DIAG_SD, "cleanup");
        sd_upload_reader_close();
        free(s_missing_packets); s_missing_packets = NULL; s_missing_count = 0;
        system_state_end_sd_file_transfer();
        s_upload_state = SD_UPLOAD_IDLE;
        sd_tx_diag_end(upload_result);
        vTaskDelete(NULL);//上传完毕后自我删除
    } while (0);
    

}
/*

// 解析文件名中的 YYYYMMDDHH（取文件名中前10个数字）
static int parse_ymdh_from_name(const char *name, int *Y, int *M, int *D, int *H) {
    char digits[11] = {0};
    int cnt = 0;
    for (const char *p = name; *p && cnt < 10; ++p) {
        if (isdigit((unsigned char)*p)) {
            digits[cnt++] = *p;
        }
    }
    if (cnt < 10) return -1;
    *Y = (digits[0]-'0')*1000 + (digits[1]-'0')*100 + (digits[2]-'0')*10 + (digits[3]-'0');
    *M = (digits[4]-'0')*10 + (digits[5]-'0');
    *D = (digits[6]-'0')*10 + (digits[7]-'0');
    *H = (digits[8]-'0')*10 + (digits[9]-'0');
    // 基本合法性检查
    if (*Y < 1970 || *M < 1 || *M > 12 || *D < 1 || *D > 31 || *H < 0 || *H > 23) return -1;
    return 0;
}

static int cmp_u32(const void *a, const void *b) {
    uint32_t ua = *(const uint32_t *)a;
    uint32_t ub = *(const uint32_t *)b;
    if (ua < ub) return -1;
    if (ua > ub) return 1;
    return 0;
}

// 遍历 /sdcard/data，返回逗号分隔的所有时间段字符串（格式：YYYYMMDDHH,...）。调用者需 free。
char *sd_list_time_segments(void) {
    const char *base_path = "/sdcard/data";
    DIR *dir = opendir(base_path);
    if (!dir) {
        ESP_LOGE("LIST", "Failed to open directory: %s", base_path);
        // 返回空字符串，避免返回 NULL
        char *empty = (char *)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }

    size_t cap = 64, n = 0;
    uint32_t *keys = (uint32_t *)malloc(cap * sizeof(uint32_t));
    if (!keys) {
        closedir(dir);
        char *empty = (char *)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }

    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.') continue; // 跳过隐藏文件/目录

        // 判断是否为普通文件（FATFS 下 d_type 可能未知，必要时用 stat）
        int is_file = 0;
#ifdef DT_REG
        if (entry->d_type == DT_REG) {
            is_file = 1;
        } else if (entry->d_type == DT_UNKNOWN) {
#endif
            char path[512];
            snprintf(path, sizeof(path), "%s/%s", base_path, entry->d_name);
            struct stat st;
            if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) is_file = 1;
#ifdef DT_REG
        }
#endif
        if (!is_file) continue;

        int Y,M,D,H;
        if (parse_ymdh_from_name(entry->d_name, &Y, &M, &D, &H) != 0) continue;
        uint32_t key = (uint32_t)(Y * 1000000u + M * 10000u + D * 100u + H);
        if (n == cap) {
            cap *= 2;
            uint32_t *nk = (uint32_t *)realloc(keys, cap * sizeof(uint32_t));
            if (!nk) { break; }
            keys = nk;
        }
        keys[n++] = key;
    }
    closedir(dir);

    if (n == 0) {
        free(keys);
        char *empty = (char *)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }

    // 排序并去重
    qsort(keys, n, sizeof(uint32_t), cmp_u32);
    size_t m = 0;
    for (size_t i = 0; i < n; ++i) {
        if (i == 0 || keys[i] != keys[i-1]) keys[m++] = keys[i];
    }

    // 估算字符串长度：每段10字符 + 1个逗号，最后无逗号
    size_t out_len = m * (10 + 1);
    char *out = (char *)malloc(out_len + 1);
    if (!out) { free(keys); char *empty = (char *)malloc(1); if (empty) empty[0] = '\0'; return empty; }

    size_t pos = 0;
    for (size_t i = 0; i < m; ++i) {
        uint32_t k = keys[i];
        uint32_t H = k % 100u;
        uint32_t D = (k / 100u) % 100u;
        uint32_t M = (k / 10000u) % 100u;
        uint32_t Y = k / 1000000u;
        pos += snprintf(out + pos, out_len + 1 - pos, "%04u%02u%02u%02u", Y, M, D, H);
        if (i + 1 < m) out[pos++] = ',';
    }
    out[pos] = '\0';

    free(keys);
    return out;
}
*/
