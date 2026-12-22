// Included by uwb_dw1000.c. Only the DW event loop owns the radio and resident state.
#include "../../common/uwb_v2.h"

typedef struct { v2_request req; uint32_t epoch; int64_t received; } resident_cmd_t;
static esp_timer_handle_t resident_timer;
static v2_health resident_health;
static struct {
    uint32_t epoch, scope, poll_rx;
    uint8_t role, channel, expected, attempt, count, misses;
    v2_request job;
    int64_t deadline, next;
    float samples[7];
} resident;

static void resident_reply(uint32_t epoch, uint32_t id, unsigned code, float m)
{
    if (epoch == tcp_protocol_connection_epoch())
        esp_send_at_to_edge((const uint8_t *)"V2RS", v2_payload(id, code, m));
}

void uwb_v2_submit(const uint8_t *frame, uint32_t epoch)
{
    resident_cmd_t cmd = {.epoch=epoch, .received=esp_timer_get_time()};
    if (!v2_decode(frame,19,&cmd.req)) return;
    if (!dw1000_loop_handle || esp_event_post_to(dw1000_loop_handle,DW1000_EVENT_BASE,
            UWB_V2_COMMAND,&cmd,sizeof cmd,0) != ESP_OK)
        resident_reply(epoch,cmd.req.id,V2_BUSY,0);
}

static void resident_tick(void *arg)
{
    (void)arg;
    esp_event_post_to(dw1000_loop_handle,DW1000_EVENT_BASE,UWB_V2_TICK,NULL,0,0);
}

static void resident_clear(bool reset)
{
    port_DisableEXT_IRQ();
    dwt_forcetrxoff();
    dwt_write32bitreg(SYS_STATUS_ID,SYS_STATUS_ALL_RX_GOOD|SYS_STATUS_ALL_RX_TO|
                      SYS_STATUS_ALL_RX_ERR|SYS_STATUS_TXFRS);
    if (reset) dwt_rxreset();
    dwt_setrxtimeout(0);
    dwt_setrxaftertxdelay(0);
    resident.expected=0;
}

static bool resident_listen(void)
{
    resident.expected=V2_POLL;
    resident.next=0;
    if (dwt_rxenable(DWT_START_RX_IMMEDIATE)==DWT_ERROR) return false;
    port_EnableEXT_IRQ();
    return true;
}

static bool resident_exit(void)
{
    uwb_dw1000_stop_activity();
    clear_twr_result_queue();
    // Restore the boot time-sync channel and role, not idle on a calibration channel.
    reset_and_reinit_dw1000();
    return s_uwb_radio_enabled;
}

static bool resident_prepare(bool hard)
{
    if (hard) {
        prepare_uwb_init_channel(resident.role==V2_MASTER ? UWB_STATUS_RANGING_MASTER : UWB_STATUS_RANGING_SLAVE,resident.channel);
        uwb_dw1000_init();
    }
    if (!s_uwb_radio_enabled || !v2_addr(uuid_addr)) return false;
    // CHAN_CTRL low byte: TX channel [3:0], RX channel [7:4].
    if ((dwt_read32bitreg(CHAN_CTRL_ID)&0xffu)!=resident.channel*0x11u) return false;
    s_active_ranging_channel=resident.channel;
    resident_clear(true);
    // No legacy ranging task or permanent heartbeat inhibit during standby.
    s_applied_uwb_status=UWB_STATUS_IDLE;
    system_state_post(&(system_event_t){.id=SYS_EVT_UWB_MODE_APPLIED,.arg0=UWB_STATUS_IDLE},0);
    return resident.role==V2_MASTER || resident_listen();
}

static void resident_finish(unsigned status)
{
    const uint32_t id=resident.job.id, epoch=resident.epoch;
    const bool master=resident.role==V2_MASTER;
    float m=status==V2_RESULT ? v2_aggregate(resident.samples,resident.count) : 0;
    unsigned recovery=v2_recovery(&resident_health,resident.job.peer,status==V2_RESULT,
                                   status==V2_RADIO_ERROR,esp_timer_get_time());
    resident.job.id=0;
    resident_clear(recovery!=V2_KEEP);
    if (recovery==V2_HARD) {
        if (!resident_prepare(true)) { resident_exit(); status=V2_NOT_READY; }
    } else if (!master && !resident_listen()) resident_exit();
    if (master && id) resident_reply(epoch,id,status,m);
}

static void resident_retry(void)
{
    resident_clear(true);
    if (resident.role==V2_SLAVE) {
        if (!resident_listen()) resident_finish(V2_RADIO_ERROR);
    } else if (++resident.misses>=resident.job.f || resident.attempt>=resident.job.n*resident.job.f) {
        resident_finish(V2_TIMEOUT);
    } else resident.next=esp_timer_get_time()+500;
}

static void resident_send(uint8_t stage,float m)
{
    uint8_t frame[34]={0};
    unsigned len=v2_size(stage);
    v2_header(frame,uuid_addr,resident.job.peer,resident.scope,resident.job.id,resident.attempt,stage);
    uint8_t flags=DWT_START_TX_IMMEDIATE|DWT_RESPONSE_EXPECTED;
    if (stage==V2_FINAL) {
        uint64_t rx=get_rx_timestamp_u64();
        uint32_t high=(uint32_t)((rx+RESP_DELAY_DTU)>>8)&~1u;
        v2_put(frame+20,(uint32_t)get_tx_timestamp_u64(),4);
        v2_put(frame+24,(uint32_t)rx,4);
        v2_put(frame+28,(high<<8)+TX_ANT_DLY,4);
        dwt_setdelayedtrxtime(high);
        flags=DWT_START_TX_DELAYED|DWT_RESPONSE_EXPECTED;
    } else if (stage==V2_DONE) {
        uint32_t bits; memcpy(&bits,&m,4); v2_put(frame+20,bits,4);
    }
    dwt_forcetrxoff();
    dwt_writetxdata(len,frame,0);
    dwt_writetxfctrl(len,0,1);
    if (dwt_starttx(flags)==DWT_ERROR) { resident_retry(); return; }
    resident.expected=stage==V2_DONE ? V2_POLL : stage+1;
    // RESPONSE_EXPECTED rearms RX after DONE. Never force it off on TXFRS.
    if (stage==V2_DONE) resident.next=0;
    port_EnableEXT_IRQ();
}

static void resident_poll(void)
{
    resident_clear(false);
    resident.attempt++;
    resident.next=esp_timer_get_time()+10000;
    resident_send(V2_POLL,0);
}

static void resident_frame(unsigned len,int64_t now)
{
    const uint8_t *p=rx_buffer;
    const bool poll=resident.expected==V2_POLL && len==v2_size(V2_POLL);
    const uint16_t peer=poll?(uint16_t)v2_get(p+7,2):resident.job.peer;
    const uint32_t id=poll?v2_get(p+17,3):resident.job.id;
    const uint8_t attempt=poll?p[2]:resident.attempt;
    if (!v2_match(p,len,uuid_addr,peer,resident.scope,id,attempt,resident.expected)) {
        // Foreign traffic is not a failed attempt. Keep the original deadline.
        if (dwt_rxenable(DWT_START_RX_IMMEDIATE)==DWT_ERROR) resident_retry();
        else port_EnableEXT_IRQ();
        return;
    }
    switch (resident.expected) {
    case V2_POLL:
        resident.job.peer=peer;
        resident.job.id=id;
        resident.attempt=attempt;
        resident.poll_rx=(uint32_t)get_rx_timestamp_u64();
        resident.next=now+10000;
        resident_send(V2_RESP,0);
        break;
    case V2_RESP: resident_send(V2_FINAL,0); break;
    case V2_FINAL: {
        float m=v2_meters(p,resident.poll_rx,(uint32_t)get_tx_timestamp_u64(),(uint32_t)get_rx_timestamp_u64());
        if (v2_distance(m)) resident_send(V2_DONE,m);
        else resident_retry();
        break;
    }
    case V2_DONE: {
        uint32_t bits=v2_get(p+20,4);float m;memcpy(&m,&bits,4);
        if (!v2_distance(m)) { resident_retry(); return; }
        resident.samples[resident.count++]=m;
        resident.misses=0;
        if (resident.count==resident.job.n) resident_finish(V2_RESULT);
        else resident_poll();
        break;
    }
    }
}

static void resident_event(int event)
{
    if (resident.epoch!=tcp_protocol_connection_epoch()) { resident_exit(); return; }
    if (event!=IRQ_TRRIGER && event!=UWB_V2_TICK) return;
    int64_t now=esp_timer_get_time();
    if (resident.role==V2_MASTER) {
        if (!resident.job.id) return;
        if (now>=resident.deadline) { resident_finish(V2_TIMEOUT); return; }
        if (!resident.expected) { if (now>=resident.next) resident_poll(); return; }
    }
    if (resident.next && now>=resident.next) { resident_retry(); return; }
    if (event!=IRQ_TRRIGER) return;
    uint32_t status=dwt_read32bitreg(SYS_STATUS_ID);
    if (status==UINT32_MAX) { resident_finish(V2_RADIO_ERROR); return; }
    dwt_write32bitreg(SYS_STATUS_ID,status&(SYS_STATUS_ALL_RX_TO|SYS_STATUS_ALL_RX_ERR|
                       SYS_STATUS_ALL_RX_GOOD|SYS_STATUS_TXFRS));
    if (status&(SYS_STATUS_ALL_RX_TO|SYS_STATUS_ALL_RX_ERR)) { resident_retry(); return; }
    if (status&SYS_STATUS_RXFCG) {
        unsigned len=dwt_read32bitreg(RX_FINFO_ID)&RX_FINFO_RXFL_MASK_1023;
        if (len<=RX_BUF_LEN) dwt_readrxdata(rx_buffer,len,0);
        resident_frame(len,now);
    } else port_EnableEXT_IRQ();
}

static void resident_command(const resident_cmd_t *cmd)
{
    v2_request r=cmd->req;
    if (cmd->epoch!=tcp_protocol_connection_epoch()) return;
    if (resident.role && resident.epoch!=cmd->epoch) resident_exit();
    unsigned status=r.op;
    if (r.op==V2_QUERY) status=V2_CAPABLE;
    else if (r.op==V2_EXIT) { if (resident.role && !resident_exit()) status=V2_RADIO_ERROR; }
    else if (fast.id || (!resident.role && (s_applied_uwb_status==UWB_STATUS_RANGING_MASTER ||
             s_applied_uwb_status==UWB_STATUS_RANGING_SLAVE))) status=V2_BUSY;
    else if (r.op==V2_RANGE) {
        if (resident.role!=V2_MASTER || !s_uwb_radio_enabled) status=V2_NOT_READY;
        else if (resident.job.id) status=V2_BUSY;
        else if (r.peer==uuid_addr) status=V2_INVALID;
        else {
            resident.deadline=cmd->received+r.t*10000;
            if (esp_timer_get_time()>=resident.deadline) status=V2_TIMEOUT;
            else {
                resident.job=r;
                resident.attempt=resident.count=resident.misses=0;
                resident_poll(); return;
            }
        }
    } else {
        const uint8_t channel=v2_role_channel(r.n);
        bool hard=!resident.role || !s_uwb_radio_enabled || resident.channel!=channel;
        uwb_dw1000_stop_activity();
        clear_twr_result_queue();
        resident.role=r.op; resident.channel=channel; resident.scope=r.scope; resident.epoch=cmd->epoch;
        const esp_timer_create_args_t args={.callback=resident_tick,.name="uwb_v2"};
        if ((!resident_timer && esp_timer_create(&args,&resident_timer)!=ESP_OK) ||
            !resident_prepare(hard) || esp_timer_start_periodic(resident_timer,1000)!=ESP_OK) {
            resident_exit();status=V2_RADIO_ERROR;
        }
    }
    resident_reply(cmd->epoch,r.id,status,0);
}
