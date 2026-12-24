void SplitBackendServer::apply_distance_profile(SOCKET socket, const std::string& id,
                                                 const simple_json::Value& request) {
  auto reply = simple_json::object();
  reply["kind"]="response";
  reply["id"]=id;
  try {
    const auto& params=request["params"];
    const double channel=params["channel"].as_number();
    if (!(channel>=0 && channel<=255 && channel==int(channel))) throw std::invalid_argument("invalid channel");
    const bool replace=params["replace"].as_bool();
    distance_profile::Groups groups;
    std::set<std::string> participants, pairs;
    for (const auto& row : params["pairs"].as_array()) {
      auto a=row["a"].as_string(), b=row["b"].as_string();
      if (a>b) std::swap(a,b);
      if (a==b || a.size()!=6 || b.size()!=6 || normalize_uuid_hex(a)!=a || normalize_uuid_hex(b)!=b)
        throw std::invalid_argument("invalid pair");
      participants.insert(a);
      participants.insert(b);
      const int mm=int(std::llround(calibration_meters(row["distance"].as_number())*1000));
      if (!pairs.insert(a+b+":"+std::to_string(mm)).second) throw std::invalid_argument("duplicate pair");
      std::vector<double> samples;
      for (const auto& value : row["samples"].as_array()) samples.push_back(value.as_number());
      // Older clients did not report the plan and required 3–30 valid samples.
      if (row.contains("rounds") ? !distance_profile::validBatch(row["rounds"].as_number(),samples.size())
                                 : samples.size()<3 || samples.size()>distance_profile::legacyMaxRounds)
        throw std::invalid_argument("invalid calibration round count");
      groups[mm].push_back(distance_profile::trimmedMean(samples));
    }
    const auto encoded=params.contains("range_model")?params["range_model"].as_string():std::string{};
    const auto model=distance_profile::Model::decode(encoded);
    if (groups.empty() && (replace || encoded.empty())) throw std::invalid_argument("empty calibration");
    std::scoped_lock lock(map_mtx_,uwb_calibration_mtx_);
    if (scope_epoch_.empty() || request["scope_epoch"].as_string()!=scope_epoch_)
      throw std::invalid_argument("stale project");
    for (const auto& key : participants)
      if (!scope_member_locked({},std::strtoul(key.c_str(),nullptr,16))) throw std::invalid_argument("station unavailable");
    auto next=uwb_calibration_by_key_;
    if (replace) {
      for (auto it=next.begin();it!=next.end();) {
        if (it->second.channel==channel) it=next.erase(it);
        else ++it;
      }
    }
    const auto time=iso_time(clock_sys::now());
    for (const auto& group : groups) {
      const auto point=distance_profile::combine(group.second);
      UwbCalibrationEntry e;
      e.channel=int(channel);
      e.actual_meters=e.coord_meters=group.first/1000.0;
      e.average_meters=e.query_meters=point.measured;
      e.offset_meters=e.actual_meters-point.measured;
      e.sample_count=point.used;
      e.received_sample_count=point.total;
      e.updated_at=time;
      next[make_uwb_calibration_key(e.channel,e.coord_meters)]=e;
    }
    std::set<double> knots;
    distance_profile::Knots values;
    for(auto& item:next){
      auto& e=item.second;
      if(e.channel!=channel) continue;
      if(model.mode && e.query_meters<=0) throw std::invalid_argument("legacy profile requires new calibration");
      e.range_model=encoded;
      values[e.query_meters>0?e.query_meters:e.actual_meters]=e.offset_meters;
    }
    if(values.empty() || ((model.mode || model.extend) && values.size()<2)) throw std::invalid_argument("insufficient points");
    if(model.mode){
      auto base=model;
      if(!base.fit(values) || std::abs(base.a0-model.a0)>1e-5 || std::abs(base.b0-model.b0)>1e-4)
        throw std::invalid_argument("stale calibration");
    }
    for (const auto& item : next) {
      const auto& e=item.second;
      if (e.channel==channel && !knots.insert(e.query_meters>0 ? e.query_meters : e.actual_meters).second)
        throw std::invalid_argument("duplicate measured distance");
    }
    if (scope_id_.empty()) save_uwb_calibration_cache(nullptr,&next);
    uwb_calibration_by_key_.swap(next);
    auto result=simple_json::object();
    result["scope_epoch"]=scope_epoch_;
    result["snapshot"]=scope_snapshot_locked();
    result["count"]=int(groups.size());
    reply["result"]=result;
    reply["status"]="ok";
  } catch(const std::exception& ex) {
    reply["status"]="error";
    reply["error"]=simple_json::object();
    reply["error"]["message"]=ex.what();
  }
  std::lock_guard<std::mutex> lock(ctrl_mtx_);
  send_json(socket,reply);
}
