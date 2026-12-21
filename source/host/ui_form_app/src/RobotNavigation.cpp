#include "RobotNavigation.h"
#include <QtMath>
#include <algorithm>
#include <cmath>

namespace {
using State = RobotNavigation::State;
constexpr double G = 9.80665;
// Allow for slow serial surveys. History is for delayed measurements only,
// never a reason to show an old fix as current.
constexpr qint64 replayMs = 10000;
constexpr qint64 backlogMs = 2000;
// The IMU receive timeout is independent of the UWB playback queue and device gaps.
constexpr qint64 imuTimeoutMs = RobotNavigation::autoFallback ? 10000 : backlogMs;
constexpr qint64 resumeLagMs = 200;
constexpr qint64 slowPairMs = 18000;
QVector3D axis(int code) {
    QVector3D v;
    v[std::abs(code)-1] = code < 0 ? -1 : 1;
    return v;
}
QQuaternion rotation(QVector3D radians) {
    const auto a = radians.length();
    if (a < 1e-9) return {};
    return QQuaternion::fromAxisAndAngle(radians/a, qRadiansToDegrees(a));
}
// Scalar update with col=P*H' and variance=H*P*H'+R. The attitude
// increment is a left (map-frame) error.
void inject(State& s, const double* col, double innovation, double variance) {
    double dx[15];
    const double inverse = 1. / variance;
    for (int i=0; i<15; ++i) dx[i] = col[i]*inverse*innovation;
    for (int i=0; i<15; ++i) for (int j=0; j<15; ++j)
        s.P[i][j] -= col[i]*inverse*col[j];
    s.position += QPointF(dx[0],dx[1]);
    s.velocity += QVector3D(dx[3],dx[4],dx[5]);
    s.attitude = (rotation({float(dx[6]),float(dx[7]),float(dx[8])}) * s.attitude).normalized();
    s.ba += QVector3D(dx[9],dx[10],dx[11]);
    s.bg += QVector3D(dx[12],dx[13],dx[14]);
}
void update(State& s, int index, double innovation, double noise) {
    double col[15];
    for(int i=0;i<15;++i) col[i]=s.P[i][index];
    inject(s,col,innovation,s.P[index][index]+noise);
}
// When there is no resolved horizontal acceleration, R*(force-ba)
// should be vertical. Tilt and accelerometer bias affect the same
// residual. Do not treat the accelerometer as an absolute tilt sensor.
void constrainGravity(State& s, QVector3D force, double dt) {
    // Gravity is not a position observation. Use a zero position gain
    // (Schmidt update); retain the position covariance and update cross terms.
    const auto position=s.position;
    const double pxx=s.P[0][0], pxy=s.P[0][1], pyy=s.P[1][1];
    for(int k=0;k<2;++k) {
        const auto f=s.attitude.rotatedVector(force-s.ba);
        const auto R=s.attitude.toRotationMatrix();
        double h[6], col[15]{};
        for(int j=0;j<3;++j) {
            h[j]=QVector3D::crossProduct(axis(j+1),f)[k];
            h[j+3]=-R(k,j);
        }
        for(int i=0;i<15;++i)
            for(int j=0;j<6;++j) col[i]+=s.P[i][6+j]*h[j];
        double variance=.0009/dt;
        for(int j=0;j<6;++j) variance+=h[j]*col[6+j];
        inject(s,col,-f[k],variance);
    }
    s.position=position;
    s.P[0][0]=pxx; s.P[0][1]=s.P[1][0]=pxy; s.P[1][1]=pyy;
}
double norm(const QPointF& xy) { return std::hypot(xy.x(),xy.y()); }
double referenceAngle(const QQuaternion& attitude, int reference) {
    const auto x=attitude.rotatedVector(axis(reference));
    return qRadiansToDegrees(std::atan2(double(x.y()),double(x.x())));
}
QPointF rotateXY(const QPointF& v,double radians) {
    const double c=std::cos(radians), s=std::sin(radians);
    return {c*v.x()-s*v.y(),s*v.x()+c*v.y()};
}
bool finiteState(const State& s) {
    return std::isfinite(s.sigma()) && std::isfinite(norm(s.position)) &&
           std::isfinite(s.velocity.length()) && std::isfinite(s.attitude.length());
}
void predict(State& s, const RobotNavigation::Step& u, bool restConfirmed) {
    const double dt = u.dt;
    if(u.departing) {
        s.legOrigin=s.position;
        s.departureUs=u.departureUs;
        // A previous UWB update may have changed the live attitude. Keep its
        // heading when using a vector integrated in the independent IMU frame.
        s.legRotation=qDegreesToRadians(s.yaw()-u.segmentStartYaw);
        s.aidedLeg=false;
    }
    if(u.parked || u.invalidLeg) {
        if(u.settled || u.cancelLeg || u.invalidLeg) {
            // A displacement computed from the same IMU is not an independent
            // observation. Replace only an unaided leg. With a fix in this leg,
            // constrain terminal velocity in the filter, keeping the UWB anchor.
            if(u.invalidLeg) {
                if(!s.lostPosition && s.departureUs)
                    s.position=s.aidedLeg ? s.legFix : s.legOrigin;
                s.lostPosition=true;
            } else if(!s.lostPosition && !s.aidedLeg) {
                s.position=s.legOrigin+rotateXY(u.legDelta,s.legRotation);
            } else if(!s.lostPosition && u.settled) {
                for(int i=0;i<3;++i) update(s,3+i,-s.velocity[i],.0025);
            }
            // Next departure starts at rest, without velocity correlations
            // from the previous walk (including when this stop is replayed).
            for(int i=3;i<6;++i) {
                for(int j=0;j<15;++j) s.P[i][j]=s.P[j][i]=0;
                s.P[i][i]=.0025;
            }
        }
        if(!u.restUp.isNull()) {
            const auto vertical=s.attitude.rotatedVector(u.restUp);
            s.attitude=(QQuaternion::rotationTo(vertical,{0,0,1})*s.attitude).normalized();
        }
        s.velocity={};
        return;
    }
    const auto half = rotation((u.omega-s.bg)*float(dt*.5));
    const auto mid = (s.attitude*half).normalized();
    if(s.lostPosition) {
        // Keep orientation for diagnostics, but do not propagate a missing
        // displacement into the next segment or into the DEBUG comparison.
        s.attitude=(mid*half).normalized();
        return;
    }
    const auto f = mid.rotatedVector(u.force-s.ba);
    const auto a = f-QVector3D(0,0,G);
    const auto v = s.velocity + a*float(dt*.5);
    s.position += QPointF(v.x()*dt,v.y()*dt);
    s.velocity += a*float(dt);
    s.attitude = (mid*half).normalized();
    // Error state: delta p,v,theta,b_a,b_g. First-order transition, P <- F P F' + Q.
    double F[15][15]{}, tmp[15][15]{};
    const auto R = mid.toRotationMatrix();
    for (int i=0; i<15; ++i) F[i][i]=1;
    for (int i=0; i<3; ++i) {
        F[i][3+i] = dt;
        const auto df = QVector3D::crossProduct(axis(i+1),f);
        for(int j=0; j<3; ++j) {
            F[3+j][6+i] = df[j]*dt;
            F[3+j][9+i] = F[6+j][12+i] = -R(j,i)*dt;
        }
    }
    for(int i=0;i<15;++i) for(int k=0;k<15;++k) if(F[i][k])
        for(int j=0;j<15;++j) tmp[i][j]+=F[i][k]*s.P[k][j];
    // Squared noise densities in SI units. Smooth acceleration
    // still integrates as motion. Keep the larger uncertainty under vibration,
    // rotation and after lost samples, even when the nominal speed is small.
    const double noise[] = {0, u.disturbed ? .04 : .0009,
                            u.disturbed ? .0001 : .00000225, .000025, .00000025};
    for(int i=0;i<15;++i) for(int j=0;j<=i;++j) {
        double p = i==j ? noise[i/3]*dt : 0;
        for(int k=0;k<15;++k) p+=tmp[i][k]*F[j][k];
        s.P[i][j]=s.P[j][i]=p;
    }
    if(u.gap) {
        // Hold this reading for a bounded interval, with extra velocity and attitude uncertainty.
        for(int i=0;i<3;++i) { s.P[3+i][3+i]+=.01; s.P[6+i][6+i]+=.0001; }
    }
    if(u.quiet && restConfirmed && s.velocity.length()<.1f && a.length()<.065f)
        for(int i=0;i<3;++i) update(s,3+i,-s.velocity[i],.01);
    // When the body is quiet, gravity constrains tilt, not yaw or speed.
    // A sustained acceleration outside the small gravity cone is not a tilt fix.
    if(u.quiet && a.length()<.065f) constrainGravity(s,u.force,dt);
}
}

double RobotNavigation::heading() const {
    const double angle=segmented ? referenceAngle(segment.attitude,reference) : (debug ? inertial : state).yaw();
    return std::remainder(angle+mountingDeg,360.);
}
double RobotNavigation::State::yaw() const {
    return referenceAngle(attitude,frontAxis);
}
double RobotNavigation::State::sigma() const { return std::sqrt(P[0][0]+P[1][1]); }
void RobotNavigation::resetWindow() {
    count=0; seconds=varianceA=varianceW=quiet=0; meanA={}; meanW={};
}
void RobotNavigation::setDeviceContext(const QString& key, bool connected, bool busy) {
    identity=key; online=connected; otaBusy=busy;
}
QString RobotNavigation::diagnostic(const QString& message, quint32 next, qint64 deviceUs, qint64 now) const {
    const char* names[]={"Idle","Calibrating","Ready","Running","Interrupted","Failed"};
    return QString("%1 | key=%2 stage=%3 Hz=%4 seq=%5->%6 dt_us=%7 host_ms=%8 online=%9 ota=%10")
        .arg(message,identity,QString::fromLatin1(names[stage])).arg(rate).arg(seq).arg(next)
        .arg(us && deviceUs>0 ? deviceUs-us : 0).arg(now-received).arg(online).arg(otaBusy);
}
void RobotNavigation::beginFallback(qint64 now, QString cause) {
    fallbackSince=now;
    source=Frozen;
    waiting.clear();
    pendingMs=0;
    cause.remove("，请重新标定").remove("，请重新启动定位");
    lostReason=cause;
    motionLog<<QString("自动切换 UWB 定位 key=%1 原因=%2").arg(identity,cause);
}
void RobotNavigation::interrupt(const QString& message, qint64 now) {
    if(stage==Idle || stage==Failed) return;
    if(!now) now=received;
    catchingUp=false;
    if(stage==Interrupted) {
        source=Frozen;
        interruptedMs=std::max(interruptedMs,now);
        return;
    }
    if(firstFault.isEmpty()) firstFault=diagnostic(message,seq,us,now);
    if(stage==Running || stage==Ready) terminalFault=diagnostic(message,seq,us,now);
    reason=message;
    if(stage==Running) {
        stage=Interrupted;
        source=Frozen;
        interruptedMs=now;
        history.clear(); waiting.clear(); pendingMs=0;
        if(autoFallback) beginFallback(now,message);
    } else if(stage==Ready) {
        stage=Failed; reason=message+"，请核对起点并重新标定";
    } else {
        resetWindow(); us=received=0;
    }
}
void RobotNavigation::rememberHeading(qint64 now) {
    if(headingValid(now) && std::isfinite(heading())) {
        lastHeading=heading();
        haveHeading=true;
    }
}

void RobotNavigation::sample(const QJsonObject& d, qint64 now) {
    if(stage==Idle || stage==Interrupted || stage==Failed) return;
    const int range=d["accel_range_g"].toInt(8);
    if((range!=8 && range!=16) || (rangeG && range!=rangeG)) {
        interrupt("IMU 量程异常或已变化，请重新标定",now);
        return;
    }
    rangeG=range;
    const auto t=d["time_us"].toString().toLongLong();
    const quint32 n=quint32(d["seq"].toInteger());
    const QVector3D a(d["ax"].toInt(),d["ay"].toInt(),d["az"].toInt());
    const auto clipped=[](int v) { return v>=32760 || v<=-32760; };
    const bool accel=clipped(a.x()) || clipped(a.y()) || clipped(a.z());
    const bool gyro=clipped(d["gx"].toInt()) || clipped(d["gy"].toInt()) || clipped(d["gz"].toInt());
    const bool pendingClip=!clip.frame.isEmpty();
    if(stage==Running && autoFallback && (accel || gyro || pendingClip)) {
        const auto prevT=pendingClip ? clip.frame["time_us"].toString().toLongLong() : us;
        const auto prevN=pendingClip ? quint32(clip.frame["seq"].toInteger()) : seq;
        if(n==prevN || ((n-prevN)>=0x80000000u && t<=prevT && prevT-t<500000)) return;
        const auto fail=[&](const QString& cause) {
            clip={};
            const auto detail=diagnostic(cause,n,t,now);
            if(firstFault.isEmpty()) firstFault=detail;
            interrupt(cause,now);
            terminalFault=detail;
        };
        if(gyro) { fail("陀螺仪饱和"); return; }
        // Never bridge a missing sample, slow stream or long host pause.
        if(rate<100 || rate>2000 || n-prevN!=1 || t<=prevT ||
           t-prevT>1500000/rate || now-received>freshMs() || catchingUp) {
            fail("加速度饱和，缺少连续样本");
            return;
        }
        if(accel) {
            while(!clipTimes.empty() && t-clipTimes.front()>500000) clipTimes.pop_front();
            clipTimes.push_back(t);
            if(clipTimes.size()>=3) { fail("加速度频繁饱和"); return; }
            if(!previousValid) { fail("加速度饱和，缺少有效前帧"); return; }
            if(!pendingClip) { clip={d,now}; return; }
        }
        auto held=std::move(clip);
        clip={};
        const auto between=held.frame["time_us"].toString().toLongLong();
        if(accel) {
            // No clean right endpoint. Advance attitude only, invalidate this
            // leg and use the existing two-survey recovery at rest.
            previousValid=false;
            for(auto pair : {held,ClippedSample{d,now}}) {
                const auto resting=inertial.attitude.conjugated().rotatedVector({0,0,float(G)})+inertial.ba;
                int i=0;
                for(auto key:{"ax","ay","az"}) pair.frame[key]=qRound(resting[i++]*countsPerG(d)/G);
                integrateSample(pair.frame,pair.arrival,true,true);
                if(stage!=Running) return;
            }
            return;
        }
        // Only interpolate saturated axes. Keep the original gyro and timing.
        const double fraction=double(between-us)/(t-us);
        int i=0;
        for(auto key:{"ax","ay","az"}) {
            if(clipped(held.frame[key].toInt()))
                held.frame[key]=qRound(previousAccel[i]+fraction*(a[i]-previousAccel[i]));
            ++i;
        }
        motionLog<<diagnostic("加速度单帧饱和，已插值并降低可信度",n-1,between,held.arrival);
        repairUntil=now+1500;
        integrateSample(held.frame,held.arrival,true);
        if(stage!=Running) return;
    }
    integrateSample(d,now);
    if(us==t && n==seq && !accel && !gyro) {
        previousAccel=a;
        previousValid=true;
    }
    if(stage==Running) rememberHeading(now);
}

void RobotNavigation::integrateSample(const QJsonObject& d, qint64 now, bool repaired, bool suspend) {
    if(stage==Idle || stage==Interrupted || stage==Failed) return;
    const auto t=d["time_us"].toString().toLongLong();
    const auto n=quint32(d["seq"].toInteger());
    const auto advance=n-seq; // modulo 2^32
    auto record=[&](const QString& why) {
        if(firstFault.isEmpty()) firstFault=diagnostic(why,n,t,now);
    };
    auto stop=[&](const QString& why) {
        record(why);
        const auto detail=diagnostic(why,n,t,now);
        interrupt(why,now);
        if(stage==Interrupted || stage==Failed) terminalFault=detail;
    };
    if(t<=0 || (rate<1 || rate>2000)) { stop("无效的设备时间或频率"); return; }
    if(us && (advance==0 || advance>=0x80000000u)) {
        if((n<10 && t<us-500000) || (advance && t>us)) stop("IMU 序号重置");
        return; // Late or duplicate frame must not refresh received.
    }
    const qint64 delta=us ? t-us : 0;
    const qint64 period=1000000/rate;
    if(us && delta<=0) { stop("IMU 时间线重置"); return; }
    if(us && (delta>qMax(10000,3500000/rate) || advance>quint32(qMax(2,rate/100)))) { stop("IMU 长缺口，请重新标定"); return; }
    const bool gap=us && (advance>=2 || delta>period*3/2);
    // At high rates allow bounded missed slots; calibration still requires 80% coverage.
    if(gap && rate<=200 && stage!=Running) { stop("静止窗口内缺样"); return; }
    if(us && now-received>freshMs()) {
        if(now-received>imuTimeoutMs) { stop("IMU 接收超时"); return; }
        record("主机收样延迟，等待积压补齐");
        catchingUp=true;
    }
    const QVector3D rawA(d["ax"].toInt(),d["ay"].toInt(),d["az"].toInt());
    const QVector3D rawW(d["gx"].toInt(),d["gy"].toInt(),d["gz"].toInt());
    for(int i=0;i<3;++i) if(std::abs(rawA[i])>=32760 || std::abs(rawW[i])>=32760) {
        stop("传感器饱和"); return;
    }
    if(gap) {
        if(rate<=200 && lastGapUs && t-lastGapUs<5*period) { stop("IMU 连续缺样，请重新标定"); return; }
        lastGapUs=t;
        record("IMU 短缺口，增加预测不确定度");
    }
    // The device clock spaces frames within a host read burst. Never date a frame in the future.
    alignedUs=us ? std::min(now*1000,alignedUs+delta) : now*1000;
    // Limit host/device oscillator skew without letting a late batch advance to arrival time.
    if(!catchingUp && now*1000-alignedUs>period && now*1000-alignedUs<50000)
        alignedUs+=qMax<qint64>(1,period/2000);
    const qint64 lag=now-alignedUs/1000;
    if(lag>imuTimeoutMs) { stop("积压过长，请重新标定"); return; }
    if(lag>500) { record("IMU 数据积压"); catchingUp=true; }
    if(catchingUp && lag<=resumeLagMs) {
        catchingUp=false;
        recoveryLog=diagnostic("IMU 积压已补齐",n,t,now);
    } else if(gap && !catchingUp) recoveryLog=diagnostic("已保留标定，短缺口受限积分",n,t,now);
    const double dt=delta*1e-6;
    us=t; seq=n; received=now;
    // Device-time intervals avoid overweighting short, jittery samples.
    if(!dt) { rateStartUs=t; rateIntervals=0; actualHz=0; }
    else if(++rateIntervals && t-rateStartUs>=500000) {
        actualHz=rateIntervals*1e6/(t-rateStartUs);
        rateStartUs=t; rateIntervals=0;
    }
    const auto a=rawA*float(G/countsPerG(d));
    const auto w=rawW*float(qDegreesToRadians(1./32.8));
    gNorm=a.length()/G; gyroNorm=qRadiansToDegrees(w.length());
    if(stage!=Running) {
        if(std::abs(gNorm-1)>.15 || gyroNorm>30 || (count && ((a-meanA).length()>.45 || (w-meanW).length()>.035))) {
            interrupt("检测到运动，请重新保持静止"); return;
        }
        if(stage==Ready) return;
        if(!count && !calibrationStart) calibrationStart=now;
        ++count;
        const auto da=a-meanA, dw=w-meanW;
        meanA+=da/count; meanW+=dw/count;
        varianceA+=QVector3D::dotProduct(da,a-meanA);
        varianceW+=QVector3D::dotProduct(dw,w-meanW);
        seconds+=dt;
        if(seconds+1e-8>=5) {
            if(count<rate*4) interrupt("采样频率不足");
            else if(varianceA/count>.025 || varianceW/count>.0001) interrupt("振动过大");
            else {
                const auto z=meanA.normalized();
                int dominant=0;
                for(int i=1;i<3;++i) if(std::abs(z[i])>std::abs(z[dominant])) dominant=i;
                up=(dominant+1)*(z[dominant]<0?-1:1);
                reference=forward ? forward : (dominant==0 ? 2 : 1);
                if(std::abs(QVector3D::dotProduct(axis(reference),z))>.98) {
                    stage=Failed; reason="前向参考接近竖直，请更换前向轴或选自动";
                } else {stage=Ready; reason.clear();}
            }
        }
        return;
    }
    // Constant speed also looks quiet to the IMU. Require independent evidence of rest.
    const bool still=(w-meanW).length()<.018 && (a-meanA).length()<.16 &&
                     std::abs((a-inertial.ba).length()/G-1)<.015;
    // Detect sustained acceleration independently of zero-velocity updates.
    // A single short impulse interrupts quiet time without cancelling the
    // initial stationary constraint for the rest of the session.
    const auto linear=inertial.attitude.rotatedVector(a-inertial.ba)-QVector3D(0,0,G);
    motionMean+=float(dt/(.12+dt))*(linear-motionMean);
    const bool accelerating=std::hypot(motionMean.x(),motionMean.y())>.055;
    if(accelerating || (w-meanW).length()>.05) {
        lastMotion=alignedUs/1000;
        initialRest=false;
    }
    quiet=still && !repaired && !gap && !accelerating && linear.length()<.10f ? quiet+dt : 0;
    meanA+=.1f*(a-meanA);
    Step input{a,w,dt,quiet>.6,alignedUs/1000,gap || repaired,initialRest,lastMotion,gap || repaired || !still};
    const bool wasPending=segment.pending;
    const bool wasFailed=segment.failed;
    const auto beforeFeed=segment.attitude;
    // The IMU segment has a bounded buffer. Reaching its limit during a
    // continuous UWB-assisted walk must not zero the live filter's velocity.
    const bool liveAid=!segmented && useUwb && state.aidedLeg && corrected &&
                       canPredict(now) && now-corrected<=3000;
    segment.segmented=segmented;
    const bool settled=segment.feed(a,w,dt,gap || repaired,!suspend && (!liveAid || state.velocity.length()<.10f));
    input.parked=rate>=20 && !segment.failed && !segment.pending;
    input.departing=rate>=20 && !wasPending && segment.pending;
    input.settled=input.parked && settled;
    const bool imuFailure=rate>=20 && !wasFailed && segment.failed;
    input.invalidLeg=suspend || (rate>=20 && (segment.discarded || (imuFailure && (!liveAid || autoFallback))));
    if(suspend) {
        input.settled=false;
        segment.status="加速度连续两帧饱和";
    }
    input.cancelLeg=wasPending && input.parked && !settled && !input.invalidLeg;
    if(input.departing) {
        input.segmentStartYaw=referenceAngle(beforeFeed,reference);
        input.departureUs=us;
    }
    // A transient bump can return to rest without producing a new segment.
    // Require a complete new ranging round after it, without losing this stop.
    if(wasPending && input.parked && !settled && endpointSince) endpointSince=input.ms;
    if(input.settled) input.legDelta=segment.delta;
    if(input.parked && (wasPending || segment.recovered)) {
        inertial.attitude=segment.attitude;
        input.restUp=segment.attitude.conjugated().rotatedVector({0,0,1});
        motionMean={};
    }
    if(lastMotion==input.ms) stationaryUntil=0;
    predict(state,input,input.ms<=stationaryUntil || (initialRest && !movingFix));
    if(imuFailure && !input.invalidLeg) {
        auto independent=input;
        independent.invalidLeg=true;
        predict(inertial,independent,initialRest);
        while(comparison.size()>1 && inertial.departureUs && comparisonUs.last()>=inertial.departureUs) {
            comparison.removeLast(); comparisonUs.removeLast();
        }
        motionLog<<QString("纯 IMU 分段失效 key=%1，实时 UWB 继续校正，原因=%2").arg(identity,segment.status);
    } else predict(inertial,input,initialRest);
    history.push_back({input,state});
    while(history.size()>size_t(12*rate+2) || history.front().input.ms<input.ms-replayMs-backlogMs)
        history.pop_front();
    if(!finiteState(state) || !finiteState(inertial)) { interrupt("解算异常",now); return; }
    if(input.invalidLeg) {
        const bool firstLoss=!lostSince;
        lostSince=input.ms;
        if(autoFallback) {
            if(firstLoss) beginFallback(now,segment.status);
        } else lostReason=segment.status;
        endpointSince=endpointFixMs=pendingMs=0;
        endpointCorrected=false;
        needPair=true;
        // Roll back the unconfirmed part of both polylines. A previously
        // frozen map must not be advanced to a newer untrusted prediction.
        if(!segmented && firstLoss) {
            auto trim=[](auto& points,auto& stamps,qint64 from) {
                while(points.size()>1 && from && stamps.last()>=from) {
                    points.removeLast(); stamps.removeLast();
                }
            };
            trim(track,trackUs,state.departureUs);
            trim(comparison,comparisonUs,inertial.departureUs);
            if(state.aidedLeg) {
                reliable=state.legFix;
                lastGood=corrected;
                track<<reliable;
                trackUs<<us;
            } else if(source==Estimate || !useUwb) {
                reliable=state.position;
                if(!trackUs.isEmpty()) lastGood=input.ms-(us-trackUs.last())/1000;
            }
        }
        source=Frozen;
        motionLog<<QString("位移未采用 key=%1 原因=%2 seq=%3").arg(identity,segment.status).arg(n);
    }
    if(lostSince && (!input.parked || wasPending || gap || lastMotion==input.ms)) {
        // A pair must belong to this uninterrupted stop, including the full
        // survey interval. Do not require every raw frame to be noise-free.
        lostSince=input.ms;
        pendingMs=0;
    }
    if(segmented && (gap || input.departing || lastMotion==input.ms)) {
        // A large offset must be confirmed by two surveys in the same stop.
        pendingMs=0;
        if(gap && endpointSince) endpointSince=input.ms;
    }
    if(settled || segment.discarded) {
        motionLog<<QString("停车检查 key=%1 时长=%2s 振动RMS=%3m/s² 末速=%4m/s 修正量=%5m 采用=%6 积分=%7s 排除落地冲击=%8 候选=(%9,%10)m 低可信=%11")
            .arg(identity).arg(segment.duration,0,'f',3).arg(segment.vibrationRms,0,'f',3)
            .arg(segment.residualSpeed,0,'f',3).arg(segment.correctionMeters,0,'f',3).arg(settled && !lostSince)
            .arg(segment.integrationSeconds,0,'f',3).arg(segment.trimImpact)
            .arg(segment.candidate.x(),0,'f',3).arg(segment.candidate.y(),0,'f',3).arg(segment.lowConfidence);
    }
    drain(now);
    if(stage!=Running) return;
    // Run on the same device intervals, never on UWB replay or GUI ticks.
    if(settled) {
        if(!inertial.lostPosition) segmentImu+=segment.delta;
        if(segmented && !lostSince) {
            reliable+=segment.delta;
            if(segment.lowConfidence) estimatedEndpoint=estimatedImu=true;
            endpointCorrected=false;
            endpointSince=input.ms-500; // inside the confirmed quiet tail
            lastGood=input.ms;
            track<<reliable;
            if(!inertial.lostPosition) comparison<<segmentImu;
            if(track.size()>600) track.removeFirst();
            if(comparison.size()>600) comparison.removeFirst();
            if(autoFallback && segment.lowConfidence) {
                lostSince=input.ms;
                beginFallback(now,"停车位移低可信");
            }
        } else if(!segmented && input.settled && !lostSince) {
            refineTrail(track,trackUs,(useUwb || autoFallback) ? state : inertial);
            if(!inertial.lostPosition) refineTrail(comparison,comparisonUs,inertial);
        }
        motionLog<<QString("停车 key=%1 段=%2 航向=%3° IMU增量=(%4,%5) 实时=(%6,%7) 段内UWB=%8")
            .arg(identity).arg(segment.count).arg(heading(),0,'f',1)
            .arg(segment.delta.x(),0,'f',3).arg(segment.delta.y(),0,'f',3)
            .arg(state.position.x(),0,'f',3).arg(state.position.y(),0,'f',3).arg(state.aidedLeg);
        if(segmented) motionLog<<QString("停车累计 key=%1 段=%2 坐标=(%3,%4)m 低可信=%5")
            .arg(identity).arg(segment.count).arg(reliable.x(),0,'f',3).arg(reliable.y(),0,'f',3)
            .arg(estimatedEndpoint);
    }
    if(segmented && segment.failed && (!autoFallback || !lostSince)) { interrupt(segment.status,now); return; }
    refreshPosition(now);
}
void RobotNavigation::refineTrail(QVector<QPointF>& points, const QVector<qint64>& stamps, const State& live) {
    // Reconstruct only the displayed samples from this unaided leg. Use the
    // two-endpoint integration, including turns, rather than a straight chord.
    if(live.aidedLeg || !live.departureUs || segment.path.size()<2 || points.size()!=stamps.size()) return;
    auto next=segment.path.cbegin()+1;
    for(auto i=std::lower_bound(stamps.cbegin(),stamps.cend(),live.departureUs);i!=stamps.cend();++i) {
        const double t=segment.duration-(us-*i)*1.e-6;
        while(next!=segment.path.cend() && next->seconds<t) ++next;
        QPointF delta=segment.delta;
        if(next!=segment.path.cend()) {
            const auto& prev=*(next-1);
            const double fraction=std::clamp((t-prev.seconds)/(next->seconds-prev.seconds),0.,1.);
            delta=prev.xy+(next->xy-prev.xy)*fraction;
        }
        points[i-stamps.cbegin()]=live.legOrigin+rotateXY(delta,live.legRotation);
    }
}
void RobotNavigation::correctEndpoint(qint64 now) {
    // Accept at most one independent fix in the same uninterrupted stop.
    // The motion detector can lead segment.pending during onset confirmation.
    // A delayed fix must not update the previous stop in that interval.
    if(!segmented || !useUwb || !endpointSince || endpointCorrected || !imuCurrent(now) ||
       segment.pending || segment.failed || !corrected || acceptedFirstRange<endpointSince ||
       acceptedFirstRange<lastMotion || lastMotion==alignedUs/1000 ||
       acceptedArrival>alignedUs/1000 || now-corrected>replayMs || acceptedResidual>.25 ||
       norm(accepted-reliable)>.75) return;
    reliable+=(accepted-reliable)*.5;
    estimatedEndpoint=false;
    track.last()=reliable;
    endpointCorrected=true;
    endpointFixMs=corrected;
    lastGood=std::max(lastGood,corrected);
    motionLog<<QString("停车纠偏 key=%1 段=%2 UWB=(%3,%4) 终点=(%5,%6) 观测年龄=%7 ms")
        .arg(identity).arg(segment.count).arg(accepted.x(),0,'f',3).arg(accepted.y(),0,'f',3)
        .arg(reliable.x(),0,'f',3).arg(reliable.y(),0,'f',3).arg(now-corrected);
}
void RobotNavigation::start(QPointF origin, double yaw, qint64 now) {
    if(!canStart(now) || !std::isfinite(norm(origin)) || !std::isfinite(yaw) ||
       !std::isfinite(mountingDeg) || std::abs(mountingDeg)>180) return;
    state.frontAxis=reference;
    state.position=reliable=accepted=restAnchor=origin;
    state.bg=meanW;
    state.ba=meanA-meanA.normalized()*float(G);
    state.attitude=QQuaternion::rotationTo(meanA.normalized(),{0,0,1});
    const double referenceYaw=yaw-mountingDeg;
    state.attitude=(QQuaternion::fromAxisAndAngle(0,0,1,referenceYaw-state.yaw())*state.attitude).normalized();
    constexpr double prior[]={.09,.0025,.0004,.01,.000025};
    for(int i=0;i<15;++i) state.P[i][i]=prior[i/3];
    state.P[8][8]=.03;
    inertial=state;
    segmentImu=origin;
    segment.reset(state.attitude,state.ba,state.bg,
                  std::sqrt(varianceA/count),std::sqrt(varianceW/count));
    started=lastGood=now; stage=Running; source=Estimate;
    alignedUs=now*1000;
    stationaryUntil=now+1000; // The starting pose was explicitly confirmed at rest.
    history.push_back({Step{{},{},0,false,now},state});
    rememberHeading(now);
    track<<origin; comparison<<origin;
    trackUs<<us; comparisonUs<<us;
}
void RobotNavigation::setExpectedPeriodMs(qint64 period, int strategy) {
    period=std::clamp<qint64>(period,250,86400000);
    if(period==periodMs && scheduleMode==strategy) return;
    scheduleMode=strategy;
    roundIntervals.clear();
    lastScheduled=0;
    periodMs=period;
    pendingMs=0; waiting.clear();
    stationaryUntil=0;
    if(stage==Running) reason.clear();
}
void RobotNavigation::setPredictionLimitMs(qint64 limit) {
    predictionMs=std::clamp<qint64>(limit,0,10000);
}
void RobotNavigation::markMissedRound() {
    if(stage!=Running) return;
    lastScheduled=0;
    needPair=true;
    reason="测距漏轮，等待有效 UWB 校正";
}
// Learn only from consecutive successful scheduled rounds. A slow scan
// can outlast the configured timer. Rejected fusions are not a timing source.
qint64 RobotNavigation::observationWindow(qint64 ms, bool scheduled) {
    if(scheduled && lastScheduled && ms>lastScheduled) {
        roundIntervals.push_back(ms-lastScheduled);
        if(roundIntervals.size()>5) roundIntervals.pop_front();
    }
    lastScheduled=scheduled ? ms : 0;
    qint64 expected=periodMs;
    if(roundIntervals.size()>=3) {
        auto samples=roundIntervals;
        std::sort(samples.begin(),samples.end());
        const auto median=samples[(samples.size()-1)/2];
        const auto tolerance=std::clamp<qint64>(median/3,100,2000);
        const auto consistent=std::count_if(samples.begin(),samples.end(),
            [=](qint64 value) {return std::abs(value-median)<=tolerance;});
        if(consistent>=3 && median<=86400000) expected=std::max(expected,median);
    }
    return expected+std::clamp<qint64>(expected/3,100,2000);
}
void RobotNavigation::observe(QPointF xy, double residual, qint64 ms, qint64 now, bool scheduled,
                              qint64 firstRangeMs) {
    if(!wantsUwb() || !active() || !online || otaBusy || ms<=lastObs || ms<started || ms>now || now-ms>(scheduled ? replayMs : 5000) ||
       !std::isfinite(norm(xy)) || residual<0 || !std::isfinite(residual*residual)) return;
    if(fallback()) {
        // The solver already applied its quality limit. A single new fix may
        // drive the map, but only a stationary pair can restart integration.
        const auto boundary=std::max(interruptedMs,fallbackSince);
        if(ms<=boundary || (firstRangeMs && firstRangeMs<=boundary) || ms<=measuredMs || now-ms>3000) return;
        measured=xy;
        measuredMs=ms;
        if(stage==Interrupted) lastObs=ms;
        refreshPosition(now);
        if(stage==Interrupted) return;
    }
    if(stage==Interrupted) {
        if(ms<=interruptedMs || now-ms>3000) return;
        measured=xy; measuredMs=lastObs=ms;
    } else {
        if(!waiting.empty() && ms<=waiting.back().ms) return;
        waiting.push_back({xy,residual,ms,now,scheduled,firstRangeMs ? std::min(firstRangeMs,ms) : ms});
        drain(now);
    }
    refreshPosition(now);
}
void RobotNavigation::drain(qint64 now) {
    while(!waiting.empty()) {
        const auto obs=waiting.front();
        // A delayed recovery must not overwrite a newer UWB-only point or
        // leave queued corrections in a session that returned to IMU only.
        if(autoFallback && (!wantsUwb() || (fallback() && obs.ms<measuredMs))) {
            waiting.pop_front();
            continue;
        }
        if(history.empty() || obs.ms<history.front().input.ms ||
           now-obs.ms>(obs.scheduled ? replayMs : 5000) || now-obs.arrival>backlogMs) {
            lastScheduled=0;
            reason="UWB 超出可回放时间";
        } else if(obs.ms>history.back().input.ms ||
                  ((lostSince || (segmented && estimatedEndpoint)) && obs.arrival>history.back().input.ms)) {
            return;
        } else if(lostSince && autoFallback && !imuCurrent(now)) {
            return;
        } else if(lostSince && now-obs.ms>3000) {
            reason="恢复位置的 UWB 观测已过期";
        } else if(segmented && estimatedEndpoint && norm(obs.xy-reliable)>.75 &&
                  (now-obs.ms>3000 || !imuCurrent(now))) {
            pendingMs=0;
            reason="等待停稳后的新观测";
        } else {
            apply(obs);
            if(!finiteState(state)) { interrupt("UWB 校正异常",now); return; }
        }
        waiting.pop_front();
    }
}
void RobotNavigation::apply(const Observation& obs) {
    const auto ms=obs.ms;
    const auto xy=obs.xy;
    const qint64 window=observationWindow(ms,obs.scheduled);
    const auto age=ms-(corrected ? corrected : started);
    const bool expired=predictionMs>0 && age>predictionMs;
    if((lastObs && ms-lastObs>window) || expired) needPair=true;
    lastObs=ms; // Quality-passed observation time, independent of the last fused fix.
    auto it=history.end()-1;
    while(it!=history.begin() && it->input.ms>ms) --it;
    auto& s=it->after;
    // Keep walking on the estimate, but retain the previous independent-pair
    // recovery for offsets too large for a single half-step correction.
    const bool reanchor=!lostSince && segmented && estimatedEndpoint && !endpointCorrected && endpointSince &&
                        norm(xy-reliable)>.75;
    const bool recovering=lostSince!=0 || reanchor;
    const auto boundary=reanchor ? std::max(endpointSince,lastMotion) : lostSince;
    if(pendingReanchor!=reanchor) pendingMs=0;
    if(recovering && (obs.firstRangeMs<=boundary || obs.residual>.25 ||
                      !it->input.parked || segment.pending || segment.failed)) return;
    const double r=.0625+obs.residual*obs.residual;
    const QPointF delta=xy-s.position;
    const double gate=std::clamp(3*std::sqrt(2*r+s.sigma()*s.sigma()),1.25,corrected ? 4. : 2.);
    const bool jump=norm(delta)>gate;
    // An expired prediction alone cannot renew itself. A quality-passed,
    // scheduled observation can confirm it within a bounded slow round.
    const bool slowRound=obs.scheduled && age<=slowPairMs && obs.residual<=.25;
    const bool closeReturn=predictionMs>0 && age>=0 && norm(delta)<=.40 &&
                           ((!expired && s.sigma()<3) || (slowRound && predictionMs>=10000));
    const bool rebuild=recovering || (needPair && !closeReturn) || jump;
    if(rebuild) {
        const auto interval=ms-pendingMs;
        // After inertial divergence, two independent high quality stationary
        // fixes can agree even when their innovations have nothing in common.
        const qint64 pairWindow=obs.scheduled ? std::max(window,slowPairMs) : window;
        const bool nearRest=norm(xy-pending)<=.25 && (recovering || it->input.quiet) &&
                            it->input.lastMotion<=pendingMs &&
                            obs.residual<=.25 && pendingResidual<=.25;
        const bool lost=expired || s.sigma()>=3;
        const bool consistent=(norm(delta-pendingDelta)<=1.5 || (lost && nearRest)) &&
                              norm(xy-pending)<=.5+4.*interval/1000.;
        const bool paired=pendingMs && interval<=pairWindow && interval>=100 &&
            (recovering ? nearRest && pendingMs>boundary && obs.firstRangeMs>pendingMs : consistent);
        if(!paired) {
            const bool tooSlow=pendingMs && interval>pairWindow;
            pending=xy; pendingDelta=delta; pendingMs=ms; pendingResidual=obs.residual;
            pendingReanchor=reanchor;
            if(recovering) return;
            if(jump) {
                reason="UWB 偏差过大，等待独立观测确认";
            } else {
                measured=xy; measuredMs=ms;
                reason=tooSlow?"仅 UWB，更新间隔过长":"等待第二个一致观测";
            }
            return;
        }
        // A confirmed shift is a new planar reference. Keep attitude and sensor biases.
        // A secant over a long round can have the opposite sign from the
        // current velocity after a turn. Correct only the velocity error.
        const QPointF predictedV(s.velocity.x(),s.velocity.y());
        const double seconds=interval*.001;
        const auto v=nearRest ? QPointF{} : predictedV+(delta-pendingDelta)/seconds;
        const double vVariance=(r+.0625+pendingResidual*pendingResidual)/(seconds*seconds)
                                +.01*seconds;
        s.position=xy;
        s.velocity=QVector3D(float(v.x()),float(v.y()),0);
        for(int i : {0,1,3,4,5}) {
            for(int j=0;j<15;++j) s.P[i][j]=s.P[j][i]=0;
            s.P[i][i]=i<3 ? r : (nearRest ? .0025 : std::max(.01,vVariance));
        }
        if(recovering) {
            s.lostPosition=false;
            lostSince=0;
            lostReason.clear();
            if(autoFallback && fallbackSince) {
                fallbackSince=0;
                reliable=xy;
                lastGood=ms;
                motionLog<<QString("UWB 两轮确认，保留标定恢复 IMU key=%1 位置=(%2,%3)m")
                    .arg(identity).arg(xy.x(),0,'f',3).arg(xy.y(),0,'f',3);
            }
            if(reanchor || (autoFallback && segmented)) {
                reliable=xy;
                track.last()=xy;
                estimatedEndpoint=false;
                endpointCorrected=true;
                lastGood=endpointFixMs=ms;
                motionLog<<QString("停车纠偏 key=%1 段=%2 两轮确认终点=(%3,%4)m")
                    .arg(identity).arg(segment.count).arg(xy.x(),0,'f',3).arg(xy.y(),0,'f',3);
            }
            recoveryLog=diagnostic("停稳后两次 UWB 确认，已恢复位置",seq,us,obs.arrival);
        } else recoveryLog=diagnostic("连续 UWB 已重建位置和速度",seq,us,obs.arrival);
    } else {
        update(s,0,delta.x(),r);
        update(s,1,xy.y()-s.position.y(),r);
    }
    s.aidedLeg=true;
    s.legFix=xy;
    if(it->input.parked) s.velocity={};
    // The second observation can veto zero-velocity updates in the replayed tail.
    const auto previousMs=rebuild ? pendingMs : (corrected ? corrected : started);
    const auto previous=rebuild ? pending : accepted;
    const double displacement=norm(xy-previous);
    const bool moved=displacement>=.25 || norm(xy-restAnchor)>=.25 ||
                     it->input.lastMotion>previousMs;
    if(moved) {movingFix=true; restAnchor=xy;}
    const bool resting=ms-previousMs>=250 && !moved && it->input.quiet;
    stationaryUntil=resting ? ms+std::min(window,slowPairMs) : 0;
    for(++it;it!=history.end();++it) {
        it->after=(it-1)->after;
        if(it->input.lastMotion>ms) stationaryUntil=0;
        predict(it->after,it->input,it->input.ms<=stationaryUntil ||
                (it->input.initialRest && !movingFix));
    }
    state=history.back().after;
    accepted=measured=xy;
    acceptedFirstRange=obs.firstRangeMs;
    acceptedArrival=obs.arrival;
    acceptedResidual=obs.residual;
    corrected=measuredMs=ms;
    pendingMs=0; needPair=false; reason.clear();
}
bool RobotNavigation::imuCurrent(qint64 now) const {
    return stage==Running && online && !otaBusy && !catchingUp &&
           now>=received && now-received<=freshMs() && now-alignedUs/1000<=freshMs();
}
bool RobotNavigation::canPredict(qint64 now) const {
    const qint64 age=now-(corrected ? corrected : started);
    return !lostSince && imuCurrent(now) && state.sigma()<3 && age>=0 && age<=predictionMs && predictionMs>0;
}
bool RobotNavigation::trusted(qint64 now) const {
    if(fallback()) return source==Uwb && online && !otaBusy && now>=measuredMs && now-measuredMs<=3000;
    if(lostSince && stage==Running) return false;
    if(segmented || !useUwb) return imuCurrent(now) && source==Estimate;
    if(source==Uwb) return active() && online && !otaBusy && now>=measuredMs && now-measuredMs<=3000;
    return source==Estimate && canPredict(now);
}
void RobotNavigation::refreshPosition(qint64 now) {
    if(fallback()) {
        source=Frozen;
        if(online && !otaBusy && measuredMs>std::max(fallbackSince,interruptedMs) &&
           now>=measuredMs && now-measuredMs<=3000) {
            source=Uwb;
            reliable=measured;
            if(lastGood!=measuredMs) {
                if(segmented) {
                    if(lastGood<=fallbackSince && !estimatedEndpoint) track<<reliable;
                    else track.last()=reliable;
                    if(track.size()>600) track.removeFirst();
                } else {
                    track<<reliable; trackUs<<us;
                    if(track.size()>600) { track.removeFirst(); trackUs.removeFirst(); }
                }
                lastGood=measuredMs;
            }
        }
        return;
    }
    if(lostSince && stage==Running) { source=Frozen; return; }
    if(segmented || !useUwb) {
        if(segmented) correctEndpoint(now);
        if(!segmented && imuCurrent(now)) { reliable=autoFallback ? state.position : inertial.position; lastGood=alignedUs/1000; }
        source=imuCurrent(now)?Estimate:Frozen;
        return;
    }
    if(canPredict(now)) {
        reliable=state.position; lastGood=alignedUs/1000; source=Estimate;
    } else if(measuredMs && now>=measuredMs && now-measuredMs<=3000 &&
              (measuredMs>=lastGood || !predictionMs) &&
              (stage!=Interrupted || measuredMs>interruptedMs)) {
        reliable=measured; lastGood=measuredMs; source=Uwb;
    } else source=Frozen;
}
void RobotNavigation::tick(qint64 now) {
    if(stage==Running && !clip.frame.isEmpty() && now-received>freshMs()) {
        clip={};
        interrupt("加速度饱和，后续样本中断",now);
    }
    if(stage==Calibrating && calibrationStart && now-calibrationStart>=30000) {
        stage=Failed; reason="标定超时，请重试："+(reason.isEmpty()?QString("未取得连续静止数据"):reason); return;
    }
    if((stage==Calibrating || stage==Ready || stage==Running) && received && now-received>freshMs()) {
        if(now-received<=imuTimeoutMs) {
            if(firstFault.isEmpty()) firstFault=diagnostic("IMU 暂停，等待积压补齐",seq,us,now);
            catchingUp=true;
        } else interrupt("IMU 中断",now);
    }
    if(stage==Interrupted && autoFallback) refreshPosition(now);
    if(stage!=Running) return;
    drain(now);
    refreshPosition(now);
    if(!segmented && now-lastTrack>=100) {
        lastTrack=now;
        if(!fallback() && trusted(now)) { track<<reliable; trackUs<<us; }
        if(imuCurrent(now) && !inertial.lostPosition) { comparison<<inertial.position; comparisonUs<<us; }
        if(track.size()>600) { track.removeFirst(); trackUs.removeFirst(); }
        if(comparison.size()>600) { comparison.removeFirst(); comparisonUs.removeFirst(); }
    }
}
QString RobotNavigation::status(qint64 now) const {
    if(!active()) return reason;
    if(fallback() && !debug) {
        const auto mode=trusted(now) ? QString("已切换 UWB 定位") : QString("等待有效 UWB · 旧点已失效");
        return mode+" · "+lostReason+(stage==Running ? "\n已保留标定，停稳后等待两轮 UWB 确认" :
            "\n恢复 IMU 需重新标定，UWB 可继续定位");
    }
    if(autoFallback && catchingUp) return "IMU 数据延迟，等待补齐（超时 10 秒）";
    if(stage==Running && lostSince) {
        return lostReason+(useUwb && !debug ? QString(" · 保留旧点，停稳等待两次有效 UWB") :
                                                  QString(" · 保留旧点，请重新确认起点并标定"));
    }
    if(stage==Running && debug && inertial.lostPosition)
        return QString("DEBUG · 纯 IMU 位移缺失，保留旧点，请重新标定");
    if(segmented) {
        const QString mode=debug?"DEBUG 分段 IMU":!useUwb && autoFallback && endpointCorrected?"分段 · 已用 UWB 恢复位置":
            !useUwb?"分段 IMU":endpointCorrected?"分段 · 已融合 UWB":"分段 · 本点未校正";
        const QString phase=stage==Interrupted?reason+" · 需重新标定":
            !imuCurrent(now)?QString("等待 IMU 补齐"):segment.status;
        QString text=mode+" · "+phase;
        if(segment.pending) text+=QString(" · %1 s").arg(segment.elapsed,0,'f',2);
        if(showingEstimate()) text+="\nIMU 估算（低可信，已累计）";
        if(segment.count) text+=QString("\n第 %1 段 IMU  ΔX %2  ΔY %3 m · %4 m")
            .arg(segment.count).arg(segment.delta.x(),0,'f',3).arg(segment.delta.y(),0,'f',3)
            .arg(norm(segment.delta),0,'f',3);
        return text;
    }
    if(!useUwb && !debug) {
        if(autoFallback && corrected) return fresh(now)?"实时 IMU · 已用 UWB 恢复起点":"实时 IMU · 数据中断或积压";
        return fresh(now)?"实时纯 IMU · 无 UWB 纠偏":"实时纯 IMU · 数据中断或积压";
    }
    if(debug) return fresh(now)?"DEBUG · 纯 IMU · 忽略可信度":"DEBUG · IMU 中断，保留末次惯性位置";
    const QString mode=!trusted(now)?"位置过期 · 保留末次位置":source==Uwb?"仅 UWB 实测":
                       !corrected?"起点推算 · 等待首次校正":"融合推算";
    QString limit;
    if(stage==Running && !trusted(now) && !catchingUp) {
        if(!imuCurrent(now)) limit=" · 等待最新 IMU";
        else if(!predictionMs) limit=" · 已关闭推算";
        else if(now-(corrected ? corrected : started)>predictionMs) limit=" · 已到推算时限";
        else if(state.sigma()>=3) limit=" · 位置不确定度超限";
    }
    return mode+(stage==Interrupted?QString(" · 需重新标定"):catchingUp?QString(" · 等待 IMU 补齐"):QString())+
        limit+
        (lastGood?QString(" · 显示点距今 %1 s").arg((now-lastGood)/1000.,0,'f',1):QString())+
        (corrected?QString(" · 距校正 %1 s").arg((now-corrected)/1000.,0,'f',1):QString())+
        (stage==Running?QString(" · σXY %1 m").arg(state.sigma(),0,'f',2):QString())+
        (reason.isEmpty()?QString():" · "+reason);
}

QStringList RobotNavigation::takeDiagnostics() {
    QStringList lines;
    lines.swap(motionLog);
    if(firstFault!=lastFaultLog) {
        lastFaultLog=firstFault;
        if(!firstFault.isEmpty()) lines<<firstFault;
    }
    if(recoveryLog!=lastRecoveryLog) {
        lastRecoveryLog=recoveryLog;
        if(!recoveryLog.isEmpty()) lines<<recoveryLog;
    }
    if(!terminalFault.isEmpty()) {
        if(terminalFault!=firstFault) lines<<terminalFault;
        terminalFault.clear();
    }
    return lines;
}
