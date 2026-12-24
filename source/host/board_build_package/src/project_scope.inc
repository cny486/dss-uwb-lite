// The same mutex protects the connection map and the accepted scope generation.
// Callers of *_locked hold map_mtx_. No filesystem paths are accepted from UI.
bool SplitBackendServer::scope_member_locked(const std::string& ip, unsigned address){
  if(scope_id_.empty())return true;
  int count=0;bool allowed=false;
  for(const auto& conn:sensors_conns_){
    auto meta=sensors_meta_.find(conn.first);
    if(meta==sensors_meta_.end() || !meta->second.hasUuid())continue;
    auto display=uuid_display_text_from_full_hex(meta->second.uuidFull());
    auto suffix=meta->second.uuidSuffix(6);
    if(suffix.size()!=6)continue;
    auto addr=std::strtoul(suffix.c_str(),nullptr,16);
    if((addr&65535)!=(address&65535))continue;
    ++count;
    if((ip.empty()||ip==conn.first) && scope_members_.count(display) && (address<=65535 || address==addr))allowed=true;
  }
  return count==1 && allowed;
}
bool SplitBackendServer::scope_packet_locked(const std::string& ip,const std::vector<uint8_t>& data){
  // V2 must be authorized as a typed request, never via raw or broadcast.
  for(size_t i=0;i+7<=data.size();++i){
    if(data[i]!='A'||std::memcmp(data.data()+i,"AT+\0",4))continue;
    if(!std::memcmp(data.data()+i+4,"V2C",3))return false;
    if(!std::memcmp(data.data()+i+4,"UWB",3) && (i || data.size()!=19 || (data[10]>3 && data[10]!=6) || data[11]))return false;
  }
  if(scope_id_.empty() && (data.size()!=19 || data[4]!='U'||data[5]!='W'||data[6]!='B'))return true;
  if(data.size()!=19 || data[0]!='A'||data[1]!='T'||data[2]!='+'||data[3]!=0||data[16]!='E'||data[17]!='A'||data[18]!='T')return false;
  std::string cmd(data.begin()+4,data.begin()+8);
  if(cmd=="UUID" && std::all_of(data.begin()+8,data.begin()+16,[](uint8_t b){return !b;}))return true;
  if(scope_id_.empty()){
    if(data[10]!=6){
      resident_roles_.erase(ip);
      if(resident_pending_.source.ip==ip||resident_pending_.target.ip==ip)resident_pending_={};
    }
    return true;
  }
  const auto it=sensors_meta_.find(ip);
  if(it==sensors_meta_.end() || !it->second.hasUuid())return false;
  auto suffix=it->second.uuidSuffix(6);
  if(suffix.size()!=6 || !scope_member_locked(ip,std::strtoul(suffix.c_str(),nullptr,16)))return false;
  if(cmd=="BROD" || cmd=="UUID")return false;
  if(cmd.substr(0,3)!="UWB")return true;
  const unsigned dest=data[8]+256u*data[9];
  if(dest&&!scope_member_locked({},dest))return false;
  if(data[10]==6)return true;
  resident_roles_.erase(ip);
  if(resident_pending_.source.ip==ip||resident_pending_.target.ip==ip)resident_pending_={};
  return true;
}
simple_json::Value SplitBackendServer::scope_snapshot_locked(){
  auto snapshot=simple_json::object();snapshot["entries"]=simple_json::array();
  for(const auto& item:uwb_calibration_by_key_){
    const auto& e=item.second;auto v=simple_json::object();
    v["channel"]=e.channel;v["coord_meters"]=e.coord_meters;v["actual_meters"]=e.actual_meters;
    if(!e.range_model.empty()) v["range_model"]=e.range_model;
    if(e.query_meters>0) v["query_meters"]=e.query_meters;
    v["offset_meters"]=e.offset_meters;v["uuid6"]=e.uuid6;v["updated_at"]=e.updated_at;
    snapshot["entries"].as_array().push_back(v);
  }
  return snapshot;
}
void SplitBackendServer::set_project_scope(SOCKET s,const std::string& id,const simple_json::Value& p){
  auto resp=simple_json::object();resp["kind"]="response";resp["id"]=id;resp["status"]="error";
  try {
    auto epoch=p["epoch"].as_string(),project=p["project"].as_string();
    if(epoch.empty() || !p["members"].is_array())throw std::invalid_argument("scope");
    std::map<std::string,bool> members;
    for(const auto& item:p["members"].as_array()){
      auto key=item.as_string();if(key.size()<=6 || key.substr(0,4)!="DSS-")throw std::invalid_argument("identity");
      members[key]=true;
    }
    std::map<std::string,UwbCalibrationEntry> profile;
    if(p.contains("snapshot")){
      if(!p["snapshot"]["entries"].is_array())throw std::invalid_argument("snapshot");
      for(const auto& v:p["snapshot"]["entries"].as_array()){
        UwbCalibrationEntry e{};
        double ch=v["channel"].as_number();if(!(ch>=0 && ch<=255 && int(ch)==ch))throw std::invalid_argument("channel");
        e.channel=int(ch);e.coord_meters=v["coord_meters"].as_number();e.actual_meters=v["actual_meters"].as_number();e.offset_meters=v["offset_meters"].as_number();
        if(!(e.coord_meters>=0 && e.coord_meters<=1000 && e.actual_meters>=0 && e.actual_meters<=1000 && std::isfinite(e.offset_meters)))throw std::invalid_argument("distance");
        if(v.contains("range_model")){
          e.range_model=v["range_model"].as_string();
          distance_profile::Model::decode(e.range_model);
        }
        if(v.contains("query_meters")){
          e.query_meters=v["query_meters"].as_number();
          if(!(e.query_meters>0 && e.query_meters<=1000)) throw std::invalid_argument("query distance");
        }
        e.uuid6=v["uuid6"].as_string();e.updated_at=v["updated_at"].as_string();profile[make_uwb_calibration_key(e.channel,e.coord_meters)]=e;
      }
    }
    std::scoped_lock lk(map_mtx_,uwb_calibration_mtx_);
    if(scope_id_.empty())scope_default_=uwb_calibration_by_key_;
    uwb_calibration_by_key_=!project.empty() && p.contains("snapshot")?profile:scope_default_;
    scope_members_=std::move(members);scope_epoch_=epoch;scope_id_=project;scope_pending_.clear();
    resident_reset_locked();
    uwb_calibration_mode_active_.store(false);recent_uwb_measure_channels_.clear();
    resp["result"]=simple_json::object();resp["result"]["epoch"]=epoch;resp["result"]["snapshot"]=scope_snapshot_locked();resp["status"]="ok";
  } catch(...) {resp["error"]=simple_json::object();resp["error"]["message"]="invalid project scope or calibration";}
  std::lock_guard<std::mutex> lk(ctrl_mtx_);send_json(s,resp);
}
