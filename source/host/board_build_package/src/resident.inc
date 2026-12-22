// All resident state, including the current stream tail, is guarded by map_mtx_.
void SplitBackendServer::resident_reset_locked(){
  // Track even unacknowledged role writes; never release a replacement session.
  for(const auto& item:resident_owned_){
    const auto& e=item.second;
    if(!sensors_conns_.count(e.ip)||std::to_string(current_sensor_session(e.ip))!=e.session)continue;
    v2_request exit{};exit.op=V2_EXIT;
    if(!resident_send_locked(e,exit))sb::Logger::warn("[V2] release not sent: "+e.ip);
  }
  resident_owned_.clear();
  resident_pending_={}; resident_roles_.clear(); resident_scope_=0;
}

bool SplitBackendServer::resident_current_locked(const ResidentEndpoint& e){
  if(!v2_addr(e.address)||e.identity.empty()||!sensors_conns_.count(e.ip)||
     e.session!=std::to_string(current_sensor_session(e.ip))||e.session=="0"||
     (!scope_id_.empty()&&!scope_members_.count(e.identity))) return false;
  unsigned count=0;
  for(const auto& c:sensors_conns_){
    auto i=sensors_meta_.find(c.first);
    if(i==sensors_meta_.end()||!i->second.hasUuid())continue;
    auto suffix=i->second.uuidSuffix(6);
    if(suffix.size()!=6||std::strtoul(suffix.c_str()+2,nullptr,16)!=e.address)continue;
    if(c.first!=e.ip||i->second.uuidFull()!=e.uuid||uuid_display_text_from_full_hex(e.uuid)!=e.identity)return false;
    ++count;
  }
  return count==1;
}

bool SplitBackendServer::resident_next_locked(){
  auto& p=resident_pending_;
  if(p.epoch!=scope_epoch_||uwb_calibration_mode_active_now()!=p.calibration||!resident_current_locked(p.source)||
     !resident_current_locked(p.target)||std::chrono::steady_clock::now()>=p.deadline)return false;
  p.request=p.range;p.target_active=false;p.tail.clear();
  for(bool target:{false,true}){
    auto& e=target?p.target:p.source;
    auto i=resident_roles_.find(e.ip);
    const bool known=i!=resident_roles_.end()&&i->second.uuid==e.uuid&&i->second.session==e.session;
    if(known&&i->second.role==e.role&&i->second.channel==e.channel)continue;
    p.request={};p.target_active=target;
    p.request.op=known?e.role:unsigned(V2_QUERY);
    if(known){
      p.request.scope=resident_scope_;
      p.request.n=e.channel==4?0:e.channel;
      // A missing ACK must not leave the previous role reusable.
      i->second.role=0;
      resident_owned_[e.ip]=e;
    }
    break;
  }
  return resident_send_locked(p.target_active?p.target:p.source,p.request);
}

bool SplitBackendServer::resident_send_locked(const ResidentEndpoint& e,v2_request& request){
  request.id=resident_seq_=resident_seq_%0xffffff+1;
  uint8_t frame[19];
  if(!v2_encode(frame,request))return false;
  // Keep the session pinned by map_mtx_, but never queue behind another
  // writer or wait for a congested peer to drain its transmit buffer.
  const SOCKET socket=sensors_conns_.at(e.ip);
  std::unique_lock<std::mutex> writer(socket_send_mutex(socket),std::try_to_lock);
  if(!writer.owns_lock())return false;
#ifdef _WIN32
  fd_set writable;
  FD_ZERO(&writable); FD_SET(socket,&writable);
  timeval immediate{};
  if(::select(0,nullptr,&writable,nullptr,&immediate)!=1)return false;
  const auto sent=::send(socket,reinterpret_cast<const char*>(frame),sizeof frame,0);
#else
  const auto sent=::send(socket,frame,sizeof frame,MSG_DONTWAIT|MSG_NOSIGNAL);
#endif
  // A truncated frame cannot share a stream with the next command.
  if(sent>0 && sent!=sizeof frame){
#ifdef _WIN32
    ::shutdown(socket,SD_BOTH);
#else
    ::shutdown(socket,SHUT_RDWR);
#endif
  }
  return sent==sizeof frame;
}

void SplitBackendServer::resident_request(const std::string& id,const simple_json::Value& req){
  using namespace std::chrono;
  bool sent=false;
  try {
    const auto& params=req["params"];
    auto number=[&](const char* key){
      double n=params[key].as_number();
      if(!(n>=0&&n<=255&&int(n)==n))throw std::invalid_argument(key);
      return uint8_t(n);
    };
    std::lock_guard<std::mutex> lock(map_mtx_);
    if(scope_epoch_.empty()||req["scope_epoch"].as_string()!=scope_epoch_||id.empty())throw std::invalid_argument("epoch");
    if(params.contains("cancel")){
      if(params["cancel"].as_string()==resident_pending_.token)resident_reset_locked();
      return;
    }
    auto now=steady_clock::now();
    if(!resident_pending_.token.empty()&&now>=resident_pending_.deadline)resident_pending_={};
    const bool calibration=params["calibration"].as_bool();
    if(!resident_pending_.token.empty()||uwb_calibration_mode_active_now()!=calibration)throw std::invalid_argument("busy");
    const auto channel=number("channel");
    if(channel<1||channel>7||channel==6)throw std::invalid_argument("channel");
    auto endpoint=[&](const char* key,unsigned role){
      const auto& v=params[key];ResidentEndpoint e;
      e.channel=channel;
      e.ip=v["ip"].as_string();e.session=v["session"].as_string();e.identity=v["identity"].as_string();e.role=role;
      auto& meta=sensors_meta_.at(e.ip);e.uuid=meta.uuidFull();
      auto suffix=meta.uuidSuffix(6);
      if(suffix.size()!=6||suffix!=v["uuid6"].as_string())throw std::invalid_argument("address");
      e.address=uint16_t(std::strtoul(suffix.c_str()+2,nullptr,16));
      if(!resident_current_locked(e))throw std::invalid_argument("identity");
      return e;
    };
    ResidentPending p;
    p.calibration=calibration;
    p.source=endpoint("source",V2_MASTER);p.target=endpoint("target",V2_SLAVE);
    p.token=id;p.epoch=scope_epoch_;
    p.range={1,0,p.target.address,V2_RANGE,number("n"),number("f"),number("t")};
    if(p.source.address==p.target.address||p.source.identity==p.target.identity||!v2_valid(p.range))throw std::invalid_argument("range");
    if(!resident_scope_)resident_scope_=std::random_device{}()|1u;
    p.deadline=now+milliseconds(1400+p.range.t*10);
    resident_pending_=std::move(p);
    sent=resident_next_locked();
    if(!sent)resident_pending_={};
  }catch(const std::exception&){ }
  if(sent)return;
  auto ev=simple_json::object();ev["kind"]="event";ev["event"]="uwb_v2";ev["data"]=simple_json::object();
  auto& d=ev["data"];d["token"]=id;d["status"]=int(V2_INVALID);d["epoch"]=req["scope_epoch"];push_event(ev);
}

void SplitBackendServer::parse_resident(const std::string& ip,uint64_t session,const uint8_t* data,size_t len){
  std::unique_lock<std::mutex> lock(map_mtx_);
  auto& p=resident_pending_;
  if(p.token.empty())return;
  if(std::chrono::steady_clock::now()>=p.deadline){p={};return;}
  auto& e=p.target_active?p.target:p.source;
  if(ip!=e.ip||std::to_string(session)!=e.session)return;
  if(p.epoch!=scope_epoch_||uwb_calibration_mode_active_now()!=p.calibration||!resident_current_locked(p.source)||
     !resident_current_locked(p.target)){resident_reset_locked();return;}
  p.tail.append(reinterpret_cast<const char*>(data),len);
  size_t pos=0;v2_reply reply{};
  while(pos+19<=p.tail.size()&&!v2_response(reinterpret_cast<const uint8_t*>(p.tail.data()+pos),19,p.request,&reply))++pos;
  if(pos+19>p.tail.size()){p.tail.erase(0,pos);return;}
  if(reply.status<=V2_SLAVE_READY){
    resident_roles_[ip]=e;resident_roles_[ip].role=reply.status;
    if(resident_next_locked())return;
    reply.status=V2_NOT_READY;
  }
  if(reply.status==V2_TIMEOUT && p.request.op==V2_RANGE){
    // A slave may have lost RX without losing TCP. Re-arm only that endpoint
    // on the next job, without reinitialising a healthy master.
    auto it=resident_roles_.find(p.target.ip);
    if(it!=resident_roles_.end() && ++it->second.timeouts>=3)resident_roles_.erase(it);
  }else if(reply.status==V2_RESULT){
    auto it=resident_roles_.find(p.target.ip);
    if(it!=resident_roles_.end())it->second.timeouts=0;
  }else if(reply.status>=V2_BUSY){resident_roles_.erase(p.source.ip);resident_roles_.erase(p.target.ip);}
  auto ev=simple_json::object();ev["kind"]="event";ev["event"]="uwb_v2";ev["data"]=simple_json::object();
  auto& d=ev["data"];d["token"]=p.token;d["epoch"]=p.epoch;d["attempt"]=int(reply.id);
  d["channel"]=int(e.channel);d["calibration_mode"]=p.calibration;
  d["scope_epoch"]=p.epoch;d["backend_event_ms"]=double(epoch_ms_now());
  d["self_addr"]=int(std::strtoul(sensors_meta_.at(p.source.ip).uuidSuffix(6).c_str(),nullptr,16));
  d["target_addr"]=int(std::strtoul(sensors_meta_.at(p.target.ip).uuidSuffix(6).c_str(),nullptr,16));
  d["ip"]=p.source.ip;d["session_id"]=p.source.session;d["target_ip"]=p.target.ip;d["target_session"]=p.target.session;
  if(reply.status==V2_RESULT){
    double distance=reply.meters,offset=0;std::string source;
    d["calibrated"]=!p.calibration&&apply_uwb_calibration(e.channel,reply.meters,&distance,&offset,&source);
    if(!v2_distance(distance))reply.status=V2_INVALID;
    else {d["distance"]=distance;d["raw_distance"]=double(reply.meters);d["calibration_offset"]=offset;}
  }
  d["status"]=int(reply.status);p={};lock.unlock();push_event(ev);
}
