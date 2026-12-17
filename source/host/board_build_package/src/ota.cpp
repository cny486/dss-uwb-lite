#include "backend.h"
#include "logger.h"
#include <sstream>
#include <iomanip>
#include <algorithm>
#include <chrono>

// Revalidate the TCP generation, project, transfer and outstanding request
// before each write. Socket registration uses the same map -> OTA lock order.
bool SplitBackendServer::ota_write(const std::string& ip, const OtaSession& s,
                                   const std::vector<uint8_t>& data, bool start,
                                   bool finish, int64_t packetIndex) {
  std::lock_guard<std::mutex> guard(map_mtx_);
  const auto conn = sensors_conns_.find(ip);
  if (conn == sensors_conns_.end() || !s.connectionId || !ota_target_locked(ip, s)) return false;
  std::lock_guard<std::mutex> lock(ota_mtx_);
  auto it = ota_sessions_.find(ip);
  if (start) {
    // SD burn is a one-shot command. Never create a zero-packet upload.
    if (s.step1_code_base == 0x06) {
      if (it != ota_sessions_.end()) return false;
      return send_all(conn->second, data.data(), data.size());
    }
    if (!s.totalPackets || !s.bin || s.bin->empty()) return false;
    static uint64_t sequence = 0;
    it = ota_sessions_.insert_or_assign(ip, s).first;
    it->second.transferId = ++sequence;
  } else if (it == ota_sessions_.end() || it->second.connectionId != s.connectionId ||
             it->second.transferId != s.transferId || it->second.finalSent ||
             it->second.lastDeviceRequestAt != s.lastDeviceRequestAt ||
             it->second.watchdogRetries != s.watchdogRetries) {
    return false;
  }
  if (!send_all(conn->second, data.data(), data.size())) {
    if (start) ota_sessions_.erase(it);
    return false;
  }
  auto& upload = it->second;
  upload.lastSendAt = std::chrono::steady_clock::now();
  if (packetIndex >= 0) {
    upload.hasLastPacket = true;
    upload.lastPacketIndex = static_cast<uint32_t>(packetIndex);
  }
  if (finish) {
    upload.finalSent = true;
    if (cfg_.sensors_port == 54321) ota_sessions_.erase(it);
  }
  return true;
}

simple_json::Value SplitBackendServer::ota_broadcast(const std::vector<std::string>& ips,
                                                    OtaSession& command, int retries, int delayMs) {
  auto results = simple_json::array();
  std::map<std::string, uint64_t> targets;
  {
    std::lock_guard<std::mutex> guard(map_mtx_);
    for (const auto& ip : ips) {
      if (sensors_conns_.count(ip)) targets.emplace(ip, current_sensor_session(ip));
    }
  }
  for (const auto& ip : ips) {
    auto result = simple_json::object();
    result["ip"] = ip;
    result["success"] = false;
    if (command.totalPackets) result["packets"] = static_cast<double>(command.totalPackets);
    results.as_array().push_back(result);
  }
  for (int attempt = 0; ; ++attempt) {
    bool retry = false;
    for (auto& result : results.as_array()) {
      if (result["success"].as_bool()) continue;
      const auto ip = result["ip"].as_string();
      const auto target = targets.find(ip);
      if (target == targets.end() || current_sensor_session(ip) != target->second) continue;
      command.connectionId = target->second;
      const bool sent = ota_send_step1(ip, command, true);
      result["success"] = sent;
      retry = retry || !sent;
    }
    if (!retry || attempt >= retries) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
  }
  return results;
}

bool SplitBackendServer::ota_send_step1(const std::string& ip, const OtaSession& s, bool start){
  // 19B: 'AT' '+' 0x00 + 'OTA' 0x00 + BE64 (high-byte=code) + 'E''A''T'
  std::vector<uint8_t> pkt(19, 0);
  pkt[0]='A'; pkt[1]='T'; pkt[2]='+'; pkt[3]=0x00;
  pkt[4]='O'; pkt[5]='T'; pkt[6]='A'; pkt[7]=0x00;
  // code = base + (slot-1)
  uint8_t code = (uint8_t)(s.step1_code_base + (uint8_t)(s.sd_slot > 0? (s.sd_slot-1) : 0));
  pkt[8]=code; pkt[9]=0; pkt[10]=0; pkt[11]=0; pkt[12]=0; pkt[13]=0; pkt[14]=0; pkt[15]=0;
  pkt[16]='E'; pkt[17]='A'; pkt[18]='T';
  const bool ok = ota_write(ip, s, pkt, start, false);
  auto disp_of = [&](const std::string& pip){ std::string d=pip; std::lock_guard<std::mutex> lk(map_mtx_); auto it=sensors_meta_.find(pip); if (it!=sensors_meta_.end()){ std::string u6 = it->second.uuidSuffix(6); if (!u6.empty()) d=u6; } return d; };
  std::string disp = disp_of(ip);
  std::ostringstream oss; oss<<"[OTA] Step1 -> "<<disp<<" len=19 code=0x"<<std::uppercase<<std::hex<<std::setw(2)<<std::setfill('0')<<(int)code<<(ok ? " send=ok" : " send=failed");
  sb::Logger::info(oss.str());
  simple_json::Value ev = simple_json::object(); ev["kind"]="event"; ev["event"]="status_line"; ev["data"] = simple_json::object(); ev["data"]["text"]=oss.str(); ev["data"]["ip"]=ip; tag_sensor_session(ev["data"], s.connectionId); push_event(ev);
  if (!ok) sb::Logger::warn(std::string("[OTA] Step1 send failed: ") + disp + " ip=" + ip);
  simple_json::Value state = simple_json::object(); state["kind"]="event"; state["event"]="ota_state"; state["data"] = simple_json::object();
  const bool flash = s.step1_code_base == 0x06;
  state["data"]["ip"] = ip;
  state["data"]["state"] = !ok ? "send_failed" : flash ? "flash_sent" : "step1_sent_waiting_reply";
  state["data"]["message"] = !ok ? "OTA请求发送失败" : flash ? "烧录指令已发送，等待设备重连验证" : "OTA请求已发送，等待设备回包";
  tag_sensor_session(state["data"], s.connectionId);
  push_event(state);
  return ok;
}

bool SplitBackendServer::ota_send_packet(const std::string& ip, uint32_t pktIndex, const OtaSession& s){
  const size_t kOverhead = 4 + 4 + 3; // OTA\0 + index + EOO
  const size_t dataCap = s.chunk>kOverhead ? (s.chunk - kOverhead) : 1;
  const size_t offset = (size_t)pktIndex * dataCap;
  const size_t remain = (offset < s.bin->size()) ? (s.bin->size() - offset) : 0;
  const size_t n = std::min(remain, dataCap);
  std::vector<uint8_t> payload; payload.reserve(kOverhead + n);
  payload.insert(payload.end(), {'O','T','A','\0'});
  // LE32 index
  payload.push_back((uint8_t)(pktIndex & 0xFF));
  payload.push_back((uint8_t)((pktIndex >> 8) & 0xFF));
  payload.push_back((uint8_t)((pktIndex >> 16) & 0xFF));
  payload.push_back((uint8_t)((pktIndex >> 24) & 0xFF));
  if (n>0) payload.insert(payload.end(), s.bin->begin()+ (std::ptrdiff_t)offset, s.bin->begin() + (std::ptrdiff_t)(offset+n));
  payload.insert(payload.end(), {'E','O','O'});
  const bool ok = ota_write(ip, s, payload, false, false, pktIndex);
  auto disp_of = [&](const std::string& pip){ std::string d=pip; std::lock_guard<std::mutex> lk(map_mtx_); auto it=sensors_meta_.find(pip); if (it!=sensors_meta_.end()){ std::string u6 = it->second.uuidSuffix(6); if (!u6.empty()) d=u6; } return d; };
  std::string disp = disp_of(ip);
  if (!ok) {
    sb::Logger::warn(std::string("[OTA] packet send failed: ") + disp + " ip=" + ip + " packet=" + std::to_string(pktIndex));
    simple_json::Value errorEvent = simple_json::object();
    errorEvent["kind"] = "event"; errorEvent["event"] = "ota_error"; errorEvent["data"] = simple_json::object();
    errorEvent["data"]["ip"] = ip; errorEvent["data"]["packet_index"] = (double)pktIndex; errorEvent["data"]["reason"] = "send_failed";
    tag_sensor_session(errorEvent["data"], s.connectionId);
    push_event(errorEvent);
    return false;
  }
  // progress event
  simple_json::Value ev = simple_json::object(); ev["kind"]="event"; ev["event"]="ota_progress"; ev["data"]=simple_json::object();
  ev["data"]["ip"]=ip; ev["data"]["packet_index"]=(double)(pktIndex+1); ev["data"]["total_packets"]=(double)s.totalPackets;
  tag_sensor_session(ev["data"], s.connectionId);
  push_event(ev);
  return true;
}

bool SplitBackendServer::ota_send_finish(const std::string& ip, const OtaSession& s){
  std::vector<uint8_t> payload; payload.insert(payload.end(), {'O','T','A','\0'});
  payload.push_back(0xFF); payload.push_back(0xFF); payload.push_back(0xFF); payload.push_back(0xFF);
  payload.insert(payload.end(), {'E','O','O'});
  const bool ok = ota_write(ip, s, payload, false, true);
  auto disp_of = [&](const std::string& pip){ std::string d=pip; std::lock_guard<std::mutex> lk(map_mtx_); auto it=sensors_meta_.find(pip); if (it!=sensors_meta_.end()){ std::string u6 = it->second.uuidSuffix(6); if (!u6.empty()) d=u6; } return d; };
  std::string disp = disp_of(ip);
  std::ostringstream oss; oss<<"[OTA] finish -> "<<disp<<(ok ? " send=ok" : " send=failed");
  sb::Logger::info(oss.str());
  simple_json::Value ev = simple_json::object(); ev["kind"]="event"; ev["event"]="status_line"; ev["data"]=simple_json::object(); ev["data"]["text"]=oss.str(); ev["data"]["ip"]=ip; tag_sensor_session(ev["data"], s.connectionId); push_event(ev);
  if (!ok) sb::Logger::warn(std::string("[OTA] finish send failed: ") + disp + " ip=" + ip);
  simple_json::Value state = simple_json::object(); state["kind"]="event"; state["event"]="ota_state"; state["data"] = simple_json::object();
  state["data"]["ip"] = ip; state["data"]["state"] = ok ? "finish_sent_waiting_confirmation" : "send_failed";
  state["data"]["message"] = ok ? "固件包已发完，等待设备确认" : "结束包发送失败";
  tag_sensor_session(state["data"], s.connectionId);
  push_event(state);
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

bool SplitBackendServer::try_handle_ota(const std::string& ip, uint64_t session_id,
                                        const uint8_t* data, size_t len) {
  uint64_t req = 0;
  if (!ota_parse_device_request(reinterpret_cast<const char*>(data), static_cast<int>(len), req)) return false;
  OtaSession sess;
  constexpr uint64_t done = 0xFFFFFFFFull;
  {
    std::lock_guard<std::mutex> guard(map_mtx_);
    std::lock_guard<std::mutex> lock(ota_mtx_);
    auto it = ota_sessions_.find(ip);
    if (it == ota_sessions_.end() || it->second.connectionId != session_id ||
        !sensors_conns_.count(ip) || !ota_target_locked(ip, it->second)) return true;
    auto& upload = it->second;
    if (req == done) {
      if (!upload.finalSent) return true;
      ota_sessions_.erase(it);
    } else {
      if (upload.finalSent || req > upload.totalPackets) return true;
      upload.lastDeviceRequestAt = std::chrono::steady_clock::now();
      upload.watchdogRetries = 0;
      sess = upload;
    }
  }
  if (req == done) {
    auto state = simple_json::object();
    state["kind"] = "event"; state["event"] = "ota_state"; state["data"] = simple_json::object();
    state["data"]["ip"] = ip; state["data"]["state"] = "device_finished";
    state["data"]["message"] = "设备已返回完成标记";
    tag_sensor_session(state["data"], session_id);
    push_event(state);
  } else if (req == sess.totalPackets) {
    (void)ota_send_finish(ip, sess);
  } else {
    (void)ota_send_packet(ip, static_cast<uint32_t>(req), sess);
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
  struct Timeout { std::string ip; uint64_t connectionId; bool finalSent; };
  std::vector<Timeout> timedOut;
  const auto now = clock::now();
  {
    std::lock_guard<std::mutex> lk(ota_mtx_);
    for (auto& entry : ota_sessions_) {
      OtaSession& session = entry.second;
      if (session.finalSent) {
        if (now - session.lastSendAt >= std::chrono::seconds(15))
          timedOut.push_back({entry.first, session.connectionId, true});
        continue;
      }
      if (session.lastSendAt.time_since_epoch().count() == 0 ||
          now - session.lastSendAt < kRequestTimeout) continue;
      if (session.watchdogRetries >= kMaxWatchdogRetries) {
        timedOut.push_back({entry.first, session.connectionId, false});
        continue;
      }

      ++session.watchdogRetries;
      // Reserve this retry interval while holding the lock. The housekeeper
      // runs every 200 ms, so this prevents duplicate retry scheduling.
      session.lastSendAt = now;
      actions.push_back(RetryAction{entry.first, session, session.hasLastPacket});
    }
    for (const auto& timeout : timedOut) ota_sessions_.erase(timeout.ip);
  }

  for (const auto& timeout : timedOut) {
    const auto& ip = timeout.ip;
    simple_json::Value state = simple_json::object();
    state["kind"] = "event";
    state["event"] = "ota_state";
    state["data"] = simple_json::object();
    state["data"]["ip"] = ip;
    state["data"]["state"] = "upload_timeout";
    tag_sensor_session(state["data"], timeout.connectionId);
    state["data"]["message"] = timeout.finalSent ? "设备未确认固件写入，上传已超时，可重试" : "设备未继续请求固件包，上传已超时，可重试";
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
    tag_sensor_session(state["data"], action.session.connectionId);
    state["data"]["state"] = ok ? "watchdog_retry" : "watchdog_retry_failed";
    state["data"]["message"] = action.resendPacket
      ? std::string("OTA wait timeout; automatically resent packet ") +
          std::to_string(action.session.lastPacketIndex)
      : std::string("OTA wait timeout; automatically resent Step1");
    push_event(state);
  }
}
