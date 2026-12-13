#include "sd_tx_diagnostics.h"
#include "net_utils_ls.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "lwip/tcpip.h"
/* The application's event-bit macro shares a name with lwIP's callback macro.
 * Neither event macro is used by this observer. Keep lwIP's private header local. */
#ifdef TCP_EVENT_CONNECTED
#undef TCP_EVENT_CONNECTED
#endif
#include "lwip/priv/tcp_priv.h"
#include <inttypes.h>

/* Writers only copy scalar state under this short lock. The observer never
 * waits for the socket, SD, queue, or lwIP locks used by the upload itself. */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static TaskHandle_t s_monitor;
extern TCP_data_queue *tcp_outgoing_queue;
static struct {
    bool active, connected;
    int64_t tail_until;
    const char *stage[4];
    int64_t stage_us[4];
    uint32_t transfer, packet, total, generation;
    int socket, send_socket, last_ret, last_errno, flags, rx_ret, rx_errno;
    uint32_t calls, returns, again, rx_calls;
    uint64_t sent_bytes, rx_bytes;
    size_t frame_len, frame_sent, requested;
    int64_t progress_us, send_call_us, last_call_us, max_call_us, rx_us;
    uint32_t local_ip, remote_ip;
    uint16_t local_port, remote_port;
} s;

typedef struct {
    uint32_t generation, local_ip, remote_ip;
    uint16_t local_port, remote_port;
} pcb_key;
static pcb_key s_request;
static bool s_pending;
static int64_t s_posted_us;
static int s_post_error;
static struct {
    int64_t sampled_us;
    uint32_t generation, snd_buf, snd_wnd, cwnd, lastack, snd_nxt, snd_lbb;
    unsigned queuelen, unsent, unacked, nrtx, dupacks, persist, flags;
    int state, rtime, rto;
    bool found;
} s_pcb;

static int64_t age_ms(int64_t now, int64_t then)
{
    return then ? (now - then) / 1000 : -1;
}

void sd_tx_diag_stage(sd_diag_domain domain, const char *stage)
{
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_lock);
    if (s.stage[domain] != stage) {
        s.stage[domain] = stage;
        s.stage_us[domain] = now;
    }
    portEXIT_CRITICAL(&s_lock);
}

void sd_tx_diag_packet(uint32_t transfer, uint32_t packet, uint32_t total)
{
    portENTER_CRITICAL(&s_lock);
    s.transfer = transfer; s.packet = packet; s.total = total;
    portEXIT_CRITICAL(&s_lock);
}

void sd_tx_diag_frame(size_t length)
{
    portENTER_CRITICAL(&s_lock);
    s.frame_len = length; s.frame_sent = 0;
    portEXIT_CRITICAL(&s_lock);
}

void sd_tx_diag_send_enter(int socket, size_t requested, int flags)
{
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_lock);
    s.send_socket = socket; s.requested = requested; s.flags = flags;
    s.send_call_us = now; ++s.calls;
    s.stage[SD_DIAG_TX] = "send"; s.stage_us[SD_DIAG_TX] = now;
    portEXIT_CRITICAL(&s_lock);
}

void sd_tx_diag_send_return(int result, int error)
{
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_lock);
    ++s.returns; s.last_ret = result; s.last_errno = error;
    s.last_call_us = now - s.send_call_us;
    if (s.last_call_us > s.max_call_us) s.max_call_us = s.last_call_us;
    if (result > 0) {
        s.sent_bytes += result; s.frame_sent += result; s.progress_us = now;
    }
    if (result < 0 && (error == EAGAIN || error == EWOULDBLOCK)) ++s.again;
    s.stage[SD_DIAG_TX] = "send_return"; s.stage_us[SD_DIAG_TX] = now;
    portEXIT_CRITICAL(&s_lock);
}

void sd_tx_diag_recv_return(int result, int error)
{
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_lock);
    ++s.rx_calls; s.rx_ret = result; s.rx_errno = error;
    if (result > 0) { s.rx_bytes += result; s.rx_us = now; }
    portEXIT_CRITICAL(&s_lock);
}

void sd_tx_diag_connection(int socket)
{
    struct sockaddr_in local = {0}, remote = {0};
    socklen_t size = sizeof(local);
    int a = getsockname(socket, (struct sockaddr *)&local, &size);
    size = sizeof(remote);
    int b = getpeername(socket, (struct sockaddr *)&remote, &size);
    portENTER_CRITICAL(&s_lock);
    s.socket = socket; s.connected = true; ++s.generation;
    s.local_ip = a == 0 ? local.sin_addr.s_addr : 0;
    s.remote_ip = b == 0 ? remote.sin_addr.s_addr : 0;
    s.local_port = a == 0 ? ntohs(local.sin_port) : 0;
    s.remote_port = b == 0 ? ntohs(remote.sin_port) : 0;
    portEXIT_CRITICAL(&s_lock);
    char local_text[16], remote_text[16];
    inet_ntop(AF_INET, &local.sin_addr, local_text, sizeof(local_text));
    inet_ntop(AF_INET, &remote.sin_addr, remote_text, sizeof(remote_text));
    ESP_LOGI("SDDBG", "CONNECTION sock=%d local=%s:%u remote=%s:%u tuple_ok=%d",
             socket, local_text, ntohs(local.sin_port), remote_text,
             ntohs(remote.sin_port), a == 0 && b == 0);
}

void sd_tx_diag_disconnected(void)
{
    portENTER_CRITICAL(&s_lock);
    s.connected = false;
    portEXIT_CRITICAL(&s_lock);
}

/* This callback is the ONLY place reading TCP PCBs. It runs on tcpip_thread;
 * no PCB pointer survives the callback and no protocol fields are changed. */
static void sample_pcb(void *unused)
{
    (void)unused;
    pcb_key key;
    portENTER_CRITICAL(&s_lock);
    key = s_request;
    portEXIT_CRITICAL(&s_lock);
    typeof(s_pcb) sample = {0};
    sample.generation = key.generation;
    sample.sampled_us = esp_timer_get_time();
    for (struct tcp_pcb *p = tcp_active_pcbs; p; p = p->next) {
        if (!key.local_port || !IP_IS_V4(&p->local_ip) || !IP_IS_V4(&p->remote_ip) ||
            p->local_port != key.local_port || p->remote_port != key.remote_port ||
            ip4_addr_get_u32(ip_2_ip4(&p->local_ip)) != key.local_ip ||
            ip4_addr_get_u32(ip_2_ip4(&p->remote_ip)) != key.remote_ip) continue;
        sample.found = true; sample.state = p->state;
        sample.snd_buf = p->snd_buf; sample.queuelen = p->snd_queuelen;
        sample.snd_wnd = p->snd_wnd; sample.cwnd = p->cwnd;
        sample.lastack = p->lastack; sample.snd_nxt = p->snd_nxt; sample.snd_lbb = p->snd_lbb;
        sample.nrtx = p->nrtx; sample.dupacks = p->dupacks;
        sample.rtime = p->rtime; sample.rto = p->rto;
        sample.persist = p->persist_backoff; sample.flags = p->flags;
        for (struct tcp_seg *seg = p->unsent; seg && sample.unsent < 512; seg = seg->next) ++sample.unsent;
        for (struct tcp_seg *seg = p->unacked; seg && sample.unacked < 512; seg = seg->next) ++sample.unacked;
        break;
    }
    portENTER_CRITICAL(&s_lock);
    s_pcb = sample; s_pending = false;
    portEXIT_CRITICAL(&s_lock);
}

static void monitor_task(void *unused)
{
    (void)unused;
    uint64_t previous_sent = 0;
    uint32_t tick = 0;
    int64_t previous_us = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        int64_t now = esp_timer_get_time();
        portENTER_CRITICAL(&s_lock);
        typeof(s) snapshot = s;
        typeof(s_pcb) pcb = s_pcb;
        bool pending = s_pending;
        int64_t posted_us = s_posted_us;
        int post_error = s_post_error;
        portEXIT_CRITICAL(&s_lock);
        if (!snapshot.active && now > snapshot.tail_until) continue;

        int ring_busy = -1, used = -1, records = -1, ready = -1;
        TCP_data_queue *queue = tcp_outgoing_queue;
        if (queue && queue->mutex) {
            ring_busy = xSemaphoreTake(queue->mutex, 0) != pdTRUE;
            if (!ring_busy) {
                used = queue->ring.used_bytes; records = queue->ring.count;
                xSemaphoreGive(queue->mutex);
            }
            if (queue->ready_queue) ready = uxQueueMessagesWaiting(queue->ready_queue);
        }
        ESP_LOGI("SDDBG", "t_ms=%lld active=%d transfer=%08" PRIx32
                 " packet0=%" PRIu32 "/%" PRIu32 " sd=%s sd_ms=%lld"
                 " ring_used=%d records=%d ready=%d ring_lock_busy=%d heap_internal=%u",
                 (long long)(now / 1000), snapshot.active, snapshot.transfer,
                 snapshot.packet, snapshot.total,
                 snapshot.stage[0] ? snapshot.stage[0] : "none",
                 (long long)age_ms(now, snapshot.stage_us[0]), used, records, ready, ring_busy,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        ESP_LOGI("TXDBG", "t_ms=%lld conn=%d gen=%" PRIu32 " sock=%d send_sock=%d tx=%s tx_ms=%lld"
                 " frame=%u/%u request=%u flags=%d calls=%" PRIu32 "/%" PRIu32
                 " ret=%d errno=%d again=%" PRIu32 " sent=%" PRIu64 " delta=%" PRIu64
                 " window_ms=%lld no_progress_ms=%lld call_ms=%lld max_call_ms=%lld",
                 (long long)(now / 1000), snapshot.connected, snapshot.generation, snapshot.socket,
                 snapshot.send_socket, snapshot.stage[1] ? snapshot.stage[1] : "none",
                 (long long)age_ms(now, snapshot.stage_us[1]),
                 (unsigned)snapshot.frame_sent, (unsigned)snapshot.frame_len, (unsigned)snapshot.requested,
                 snapshot.flags, snapshot.calls, snapshot.returns, snapshot.last_ret, snapshot.last_errno,
                 snapshot.again, snapshot.sent_bytes, snapshot.sent_bytes - previous_sent,
                 (long long)age_ms(now, previous_us), (long long)age_ms(now, snapshot.progress_us),
                 (long long)(snapshot.last_call_us / 1000), (long long)(snapshot.max_call_us / 1000));
        previous_sent = snapshot.sent_bytes; previous_us = now;
        if ((tick++ % 2) == 0) {
            ESP_LOGI("RXDBG", "t_ms=%lld rx=%s rx_stage_ms=%lld returns=%" PRIu32
                     " ret=%d errno=%d bytes=%" PRIu64 " data_age_ms=%lld parser=%s parser_ms=%lld",
                     (long long)(now / 1000), snapshot.stage[2] ? snapshot.stage[2] : "none",
                     (long long)age_ms(now, snapshot.stage_us[2]), snapshot.rx_calls,
                     snapshot.rx_ret, snapshot.rx_errno, snapshot.rx_bytes, (long long)age_ms(now, snapshot.rx_us),
                     snapshot.stage[3] ? snapshot.stage[3] : "none", (long long)age_ms(now, snapshot.stage_us[3]));
            ESP_LOGI("LWIPDBG", "t_ms=%lld gen=%" PRIu32 " age_ms=%lld found=%d state=%d"
                     " sndbuf=%" PRIu32 " qlen=%u wnd=%" PRIu32 " cwnd=%" PRIu32
                     " lastack=%" PRIu32 " snd_nxt=%" PRIu32 " snd_lbb=%" PRIu32
                     " unacked=%u unsent=%u nrtx=%u dupacks=%u rtime=%d rto=%d persist=%u flags=0x%x"
                     " pending_ms=%lld post_err=%d",
                     (long long)(now / 1000), pcb.generation, (long long)age_ms(now, pcb.sampled_us),
                     pcb.found, pcb.state, pcb.snd_buf, pcb.queuelen, pcb.snd_wnd, pcb.cwnd,
                     pcb.lastack, pcb.snd_nxt, pcb.snd_lbb, pcb.unacked, pcb.unsent,
                     pcb.nrtx, pcb.dupacks, pcb.rtime, pcb.rto, pcb.persist, pcb.flags,
                     pending ? (long long)age_ms(now, posted_us) : 0LL, post_error);
            if (!pending) {
                portENTER_CRITICAL(&s_lock);
                s_request = (pcb_key){snapshot.generation, snapshot.local_ip, snapshot.remote_ip,
                                      snapshot.local_port, snapshot.remote_port};
                s_pending = true; s_posted_us = now;
                portEXIT_CRITICAL(&s_lock);
                err_t err = tcpip_try_callback(sample_pcb, NULL);
                portENTER_CRITICAL(&s_lock);
                s_post_error = err;
                if (err != ERR_OK) s_pending = false;
                portEXIT_CRITICAL(&s_lock);
            }
        }
    }
}

void sd_tx_diag_begin(void)
{
    portENTER_CRITICAL(&s_lock);
    s.active = true; s.tail_until = 0;
    s.transfer = 0; s.packet = UINT32_MAX; s.total = 0;
    portEXIT_CRITICAL(&s_lock);
    if (!s_monitor && xTaskCreatePinnedToCore(monitor_task, "sd_tx_diag", 4096,
                                             NULL, 3, &s_monitor, 1) != pdPASS) {
        ESP_LOGE("SDDBG", "MONITOR_CREATE_FAILED");
    }
    const esp_app_desc_t *app = esp_app_get_description();
    ESP_LOGI("SDDBG", "BEGIN diag=1 diag_build=%s_%s app_sha=%02x%02x%02x%02x interval_ms=1000"
             " tcpip_interval_ms=2000 packet0=zero_based counters=boot_lifetime",
             __DATE__, __TIME__, app->app_elf_sha256[0], app->app_elf_sha256[1],
             app->app_elf_sha256[2], app->app_elf_sha256[3]);
    ESP_LOGI("SDDBG", "LIMITS sndbuf=%u snd_queuelen=%u mss=%u tcp_slow_interval_ms=%u"
             " lwip_max_retries=%u app_queue_bytes=%u",
             (unsigned)TCP_SND_BUF, (unsigned)TCP_SND_QUEUELEN, (unsigned)TCP_MSS,
             (unsigned)TCP_SLOW_INTERVAL, (unsigned)TCP_MAXRTX, (unsigned)TCP_MAIN_TX_CAPACITY);
}

void sd_tx_diag_end(int result)
{
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_lock);
    s.active = false; s.tail_until = now + 30000000;
    uint32_t transfer = s.transfer;
    portEXIT_CRITICAL(&s_lock);
    sd_tx_diag_stage(SD_DIAG_SD, "ended");
    ESP_LOGI("SDDBG", "END transfer=%08" PRIx32 " result=%d tail_ms=30000", transfer, result);
}
