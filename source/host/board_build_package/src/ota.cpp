#include "backend.h"
#include "logger.h"
#include <sstream>
#include <iomanip>
#include <algorithm>
#include <chrono>

// Minimal OTA implementation adapted for backend-mediated sessions

static std::string bytes_to_hex(const std::vector<uint8_t>& data, size_t limit=64){
  std::ostringstream oss; oss<<std::uppercase<<std::hex<<std::setfill('0');
  size_t n = std::min(limit, data.size());
  for (size_t i=0;i<n;++i){ oss<<std::setw(2)<<(int)data[i]; if (i+1<n) oss<<' '; }
  if (data.size()>limit) oss<<" ..."; return oss.str();
}

bool SplitBackendServer::ota_send_step1(const std::string& ip, const OtaSession& s){
  // 19B: 'AT' '+' 0x00 + 'OTA' 0x00 + BE64 (high-byte=code) + 'E''A''T'
  std::vector<uint8_t> pkt(19, 0);
  pkt[0]='A'; pkt[1]='T'; pkt[2]='+'; pkt[3]=0x00;
  pkt[4]='O'; pkt[5]='T'; pkt[6]='A'; pkt[7]=0x00;
  // code = base + (slot-1)
  uint8_t code = (uint8_t)(s.step1_code_base + (uint8_t)(s.sd_slot > 0? (s.sd_slot-1) : 0));
  pkt[8]=code; pkt[9]=0; pkt[10]=0; pkt[11]=0; pkt[12]=0; pkt[13]=0; pkt[14]=0; pkt[15]=0;
  pkt[16]='E'; pkt[17]='A'; pkt[18]='T';
  bool ok = false;
  {
    std::lock_guard<std::mutex> lk(map_mtx_);
    auto it = sensors_conns_.find(ip);
    if (it!=sensors_conns_.end() && ota_target_locked(ip, s)) ok = send_all(it->second, pkt.data(), pkt.size());
  }
  auto disp_of = [&](const std::string& pip){ std::string d=pip; std::lock_guard<std::mutex> lk(map_mtx_); auto it=sensors_meta_.find(pip); if (it!=sensors_meta_.end()){ std::string u6 = it->second.uuidSuffix(6); if (!u6.empty()) d=u6; } return d; };
  std::string disp = disp_of(ip);
  std::ostringstream oss; oss<<"[OTA] Step1 -> "<<disp<<" len=19 code=0x"<<std::uppercase<<std::hex<<std::setw(2)<<std::setfill('0')<<(int)code<<(ok ? " send=ok" : " send=failed");
  sb::Logger::info(oss.str());
  simple_json::Value ev = simple_json::object(); ev["kind"]="event"; ev["event"]="status_line"; ev["data"] = simple_json::object(); ev["data"]["text"]=oss.str(); push_event(ev);
  if (!ok) sb::Logger::warn(std::string("[OTA] Step1 send failed: ") + disp + " ip=" + ip);
  simple_json::Value state = simple_json::object(); state["kind"]="event"; state["event"]="ota_state"; state["data"] = simple_json::object();
  state["data"]["ip"] = ip; state["data"]["state"] = ok ? "step1_sent_waiting_reply" : "send_failed";
  state["data"]["message"] = ok ? "OTA请求已发送，等待设备回包" : "OTA请求发送失败"; push_event(state);
  if (ok) {
    std::lock_guard<std::mutex> lk(ota_mtx_);
    auto it = ota_sessions_.find(ip);
    if (it != ota_sessions_.end()) it->second.lastSendAt = std::chrono::steady_clock::now();
  }
  return ok;
}

bool SplitBackendServer::ota_send_packet(const std::string& ip, uint32_t pktIndex, const OtaSession& s){
  const size_t kOverhead = 4 + 4 + 3; // OTA\0 + index + EOO
  const size_t dataCap = s.chunk>kOverhead ? (s.chunk - kOverhead) : 1;
  const size_t offset = (size_t)pktIndex * dataCap;
  const size_t remain = (offset < s.bin.size()) ? (s.bin.size() - offset) : 0;
  const size_t n = std::min(remain, dataCap);
  std::vector<uint8_t> payload; payload.reserve(kOverhead + n);
  payload.insert(payload.end(), {'O','T','A','\0'});
  // LE32 index
  payload.push_back((uint8_t)(pktIndex & 0xFF));
  payload.push_back((uint8_t)((pktIndex >> 8) & 0xFF));
  payload.push_back((uint8_t)((pktIndex >> 16) & 0xFF));
  payload.push_back((uint8_t)((pktIndex >> 24) & 0xFF));
  if (n>0) payload.insert(payload.end(), s.bin.begin()+ (std::ptrdiff_t)offset, s.bin.begin() + (std::ptrdiff_t)(offset+n));
  payload.insert(payload.end(), {'E','O','O'});
  bool ok=false; {
    std::lock_guard<std::mutex> lk(map_mtx_); auto it = sensors_conns_.find(ip); if (it!=sensors_conns_.end() && ota_target_locked(ip, s)) ok=send_all(it->second, payload.data(), payload.size()); }
  auto disp_of = [&](const std::string& pip){ std::string d=pip; std::lock_guard<std::mutex> lk(map_mtx_); auto it=sensors_meta_.find(pip); if (it!=sensors_meta_.end()){ std::string u6 = it->second.uuidSuffix(6); if (!u6.empty()) d=u6; } return d; };
  std::string disp = disp_of(ip);
  if (!ok) {
    sb::Logger::warn(std::string("[OTA] packet send failed: ") + disp + " ip=" + ip + " packet=" + std::to_string(pktIndex));
    simple_json::Value errorEvent = simple_json::object();
    errorEvent["kind"] = "event"; errorEvent["event"] = "ota_error"; errorEvent["data"] = simple_json::object();
    errorEvent["data"]["ip"] = ip; errorEvent["data"]["packet_index"] = (double)pktIndex; errorEvent["data"]["reason"] = "send_failed";
    push_event(errorEvent);
    return false;
  }
  // progress event
  simple_json::Value ev = simple_json::object(); ev["kind"]="event"; ev["event"]="ota_progress"; ev["data"]=simple_json::object();
  ev["data"]["ip"]=ip; ev["data"]["packet_index"]=(double)(pktIndex+1); ev["data"]["total_packets"]=(double)s.totalPackets; push_event(ev);
  {
    std::lock_guard<std::mutex> lk(ota_mtx_);
    auto it = ota_sessions_.find(ip);
    if (it != ota_sessions_.end()) {
      it->second.hasLastPacket = true;
      it->second.lastPacketIndex = pktIndex;
      it->second.lastSendAt = std::chrono::steady_clock::now();
    }
  }
  return true;
}

bool SplitBackendServer::ota_send_finish(const std::string& ip, const OtaSession& s){
  std::vector<uint8_t> payload; payload.insert(payload.end(), {'O','T','A','\0'});
  payload.push_back(0xFF); payload.push_back(0xFF); payload.push_back(0xFF); payload.push_back(0xFF);
  payload.insert(payload.end(), {'E','O','O'});
  bool ok=false; {
    std::lock_guard<std::mutex> lk(map_mtx_); auto it=sensors_conns_.find(ip); if (it!=sensors_conns_.end() && ota_target_locked(ip, s)) ok=send_all(it->second, payload.data(), payload.size()); }
  auto disp_of = [&](const std::string& pip){ std::string d=pip; std::lock_guard<std::mutex> lk(map_mtx_); auto it=sensors_meta_.find(pip); if (it!=sensors_meta_.end()){ std::string u6 = it->second.uuidSuffix(6); if (!u6.empty()) d=u6; } return d; };
  std::string disp = disp_of(ip);
  std::ostringstream oss; oss<<"[OTA] finish -> "<<disp<<(ok ? " send=ok" : " send=failed");
  sb::Logger::info(oss.str());
  simple_json::Value ev = simple_json::object(); ev["kind"]="event"; ev["event"]="status_line"; ev["data"]=simple_json::object(); ev["data"]["text"]=oss.str(); push_event(ev);
  if (!ok) sb::Logger::warn(std::string("[OTA] finish send failed: ") + disp + " ip=" + ip);
  simple_json::Value state = simple_json::object(); state["kind"]="event"; state["event"]="ota_state"; state["data"] = simple_json::object();
  state["data"]["ip"] = ip; state["data"]["state"] = ok ? "finish_sent_waiting_confirmation" : "send_failed";
  state["data"]["message"] = ok ? "固件包已发完，等待设备确认" : "结束包发送失败"; push_event(state);
  // Legacy firmware on the migration port requests the terminator without acknowledging it.
  if (ok && cfg_.sensors_port == 54321) {
    state["data"]["state"] = "legacy_finish_sent";
    state["data"]["message"] = "旧版设备已请求结束包，可执行迁移烧录";
    push_event(state);
  }
  return ok;
}

bool SplitBackendServer::ota_parse_device_request(const char* buf, int len, uint64_t& pktIndexOut){
  if (len < 12) return false;
  // ASCII path: "STA0" ... "OTA0" ... <8 bytes or decimals> ... "EST"
  std::string s(buf, buf+len);
  auto posSTA = s.find("STA0");
  auto posOTA0 = s.find("OTA0", (posSTA==std::string::npos)? 0 : posSTA);
  auto posEST = s.find("EST", (posOTA0==std::string::npos)? 0 : posOTA0);
  if (posSTA!=std::string::npos && posOTA0!=std::string::npos && posEST!=std::string::npos && posEST>posOTA0){
    const std::string between = s.substr(posOTA0+4, posEST-(posOTA0+4));
    // Parse as decimal only when the entire field is textual digits (ignoring
    // protocol whitespace).  Binary LE64 packet indexes 48..57 start with the
    // bytes '0'..'9'; std::stoull previously accepted that first byte and
    // silently ignored the following NUL bytes, so request 50 became request 2.
    try{
      std::string decimal = between;
      decimal.erase(std::remove_if(decimal.begin(), decimal.end(), [](unsigned char c){ return c==' '||c=='\t'||c=='\r'||c=='\n'; }), decimal.end());
      const bool allDigits = !decimal.empty() &&
        std::all_of(decimal.begin(), decimal.end(), [](unsigned char c){ return c >= '0' && c <= '9'; });
      if (allDigits){
        size_t parsed = 0;
        const uint64_t v = std::stoull(decimal, &parsed, 10);
        if (parsed == decimal.size()) {
          pktIndexOut = v;
          return true;
        }
      }
    }catch(...){ }
  }
  // Binary-like fallback: scan windows resembling pattern STA0 ... OTA0 <8 bytes LE> EST
  for (int i=0; i+4+4+8+3 <= len; ++i){
    if (buf[i]=='S' && buf[i+1]=='T' && buf[i+2]=='A' && (buf[i+3]=='0' || buf[i+3]=='\0')){
      int j=i+4; if (j<len && buf[j]==' ') ++j;
      if (j+4<=len && buf[j]=='O' && buf[j+1]=='T' && buf[j+2]=='A' && (buf[j+3]=='0' || buf[j+3]=='\0')){
        int base=j+4; if (base+8<=len){ int k=base+8; if (k<len && buf[k]==' ') ++k; if (k+3<=len && buf[k]=='E' && buf[k+1]=='S' && buf[k+2]=='T'){
          uint64_t v=0; for (int t=0;t<8;++t) v |= (uint64_t)((unsigned char)buf[base+t]) << (8*t); pktIndexOut=v; return true;
        }}
      }
    }
  }
  return false;
}

bool SplitBackendServer::try_handle_ota(const std::string& ip, const uint8_t* data, size_t len){
  uint64_t req = 0; if (!ota_parse_device_request((const char*)data, (int)len, req)) return false;
  OtaSession sess; bool found=false; {
    std::lock_guard<std::mutex> lk(ota_mtx_);
    auto it=ota_sessions_.find(ip);
    if (it!=ota_sessions_.end()){
      it->second.lastDeviceRequestAt = std::chrono::steady_clock::now();
      it->second.watchdogRetries = 0;
      sess=it->second;
      found=true;
    }
  }
  if (!found){ return true; } // 消耗但无会话，忽略
  if (req == 0xFFFFFFFFull){
    // UWB firmware acknowledges after successfully closing the SD image.
    {
      std::lock_guard<std::mutex> lk(ota_mtx_);
      ota_sessions_.erase(ip);
    }
    simple_json::Value state = simple_json::object(); state["kind"]="event"; state["event"]="ota_state"; state["data"] = simple_json::object();
    state["data"]["ip"] = ip; state["data"]["state"] = "device_finished"; state["data"]["message"] = "设备已返回完成标记"; push_event(state); return true;
  }
  if (sess.totalPackets==0){ return true; }
  if (req < sess.totalPackets){
    (void)ota_send_packet(ip, (uint32_t)req, sess);
  } else if (req == sess.totalPackets){
    if (!sess.finalSent && ota_send_finish(ip, sess)) {
      std::lock_guard<std::mutex> lk(ota_mtx_);
      auto it=ota_sessions_.find(ip); if (it!=ota_sessions_.end()) it->second.finalSent=true;
    }
  } else {
    // out of range; log once
    auto disp_of = [&](const std::string& pip){ std::string d=pip; std::lock_guard<std::mutex> lk(map_mtx_); auto it=sensors_meta_.find(pip); if (it!=sensors_meta_.end()){ std::string u6 = it->second.uuidSuffix(6); if (!u6.empty()) d=u6; } return d; };
    std::string disp = disp_of(ip);
    sb::Logger::warn(std::string("[OTA] ")+disp+std::string(" requested out-of-range pkt ")+std::to_string(req)+" total="+std::to_string(sess.totalPackets));
  }
  return true;
}

void SplitBackendServer::ota_watchdog_tick(){
  using clock = std::chrono::steady_clock;
  constexpr auto kRequestTimeout = std::chrono::seconds(3);
  constexpr int kMaxWatchdogRetries = 8;
  struct RetryAction {
    std::string ip;
    OtaSession session;
    bool resendPacket{false};
  };

  std::vector<RetryAction> actions;
  std::vector<std::string> timedOut;
  const auto now = clock::now();
  {
    std::lock_guard<std::mutex> lk(ota_mtx_);
    for (auto& entry : ota_sessions_) {
      OtaSession& session = entry.second;
      // An SD-card flash command has no firmware packet stream. A completed
      // upload is waiting for device verification and also needs no retry here.
      if (session.totalPackets == 0 || session.finalSent) continue;
      if (session.lastSendAt.time_since_epoch().count() == 0 ||
          now - session.lastSendAt < kRequestTimeout) continue;
      if (session.watchdogRetries >= kMaxWatchdogRetries) {
        timedOut.push_back(entry.first);
        continue;
      }

      ++session.watchdogRetries;
      // Reserve this retry interval while holding the lock. The housekeeper
      // runs every 200 ms, so this prevents duplicate retry scheduling.
      session.lastSendAt = now;
      actions.push_back(RetryAction{entry.first, session, session.hasLastPacket});
    }
    for (const auto& ip : timedOut) ota_sessions_.erase(ip);
  }

  for (const auto& ip : timedOut) {
    simple_json::Value state = simple_json::object();
    state["kind"] = "event";
    state["event"] = "ota_state";
    state["data"] = simple_json::object();
    state["data"]["ip"] = ip;
    state["data"]["state"] = "upload_timeout";
    state["data"]["message"] = "设备未继续请求固件包，上传已超时，可重试";
    push_event(state);
  }

  for (const RetryAction& action : actions) {
    const bool ok = action.resendPacket
      ? ota_send_packet(action.ip, action.session.lastPacketIndex, action.session)
      : ota_send_step1(action.ip, action.session);

    std::ostringstream oss;
    oss << "[OTA] watchdog retry " << action.session.watchdogRetries
        << " -> " << action.ip;
    if (action.resendPacket) oss << " packet=" << action.session.lastPacketIndex;
    else oss << " Step1";
    oss << (ok ? " send=ok" : " send=failed");
    if (ok) sb::Logger::warn(oss.str()); else sb::Logger::error(oss.str());

    simple_json::Value state = simple_json::object();
    state["kind"] = "event";
    state["event"] = "ota_state";
    state["data"] = simple_json::object();
    state["data"]["ip"] = action.ip;
    state["data"]["state"] = ok ? "watchdog_retry" : "watchdog_retry_failed";
    state["data"]["message"] = action.resendPacket
      ? std::string("OTA wait timeout; automatically resent packet ") +
          std::to_string(action.session.lastPacketIndex)
      : std::string("OTA wait timeout; automatically resent Step1");
    push_event(state);
  }
}
