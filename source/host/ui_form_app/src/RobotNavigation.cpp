#include "RobotNavigation.h"
#include <QtMath>
#include <algorithm>
#include <cmath>

namespace {
using State = RobotNavigation::State;
constexpr double G = 9.80665;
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
// Scalar observation of one position/velocity component. Inject a left (map-frame)
// attitude error. The nominal vertical position is unobserved and not displayed.
void update(State& s, int index, double innovation, double noise) {
    double col[15], dx[15];
    const double inverse = 1. / (s.P[index][index] + noise);
    for (int i=0; i<15; ++i) {
        col[i] = s.P[i][index];
        dx[i] = col[i]*inverse*innovation;
    }
    for (int i=0; i<15; ++i) for (int j=0; j<15; ++j)
        s.P[i][j] -= col[i]*inverse*col[j];
    s.position += QPointF(dx[0],dx[1]);
    s.velocity += QVector3D(dx[3],dx[4],dx[5]);
    s.attitude = (rotation({float(dx[6]),float(dx[7]),float(dx[8])}) * s.attitude).normalized();
    s.ba += QVector3D(dx[9],dx[10],dx[11]);
    s.bg += QVector3D(dx[12],dx[13],dx[14]);
}
void predict(State& s, const RobotNavigation::Step& u) {
    const double dt = u.dt;
    const auto half = rotation((u.omega-s.bg)*float(dt*.5));
    const auto mid = (s.attitude*half).normalized();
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
    constexpr double noise[] = {0,.04,.0001,.000025,.00000025};
    for(int i=0;i<15;++i) for(int j=0;j<=i;++j) {
        double p = i==j ? noise[i/3]*dt : 0;
        for(int k=0;k<15;++k) p+=tmp[i][k]*F[j][k];
        s.P[i][j]=s.P[j][i]=p;
    }
    if(u.stationary) for(int i=0;i<3;++i) update(s,3+i,-s.velocity[i],.01);
}
}

double RobotNavigation::State::yaw() const {
    const auto x = attitude.rotatedVector(axis(frontAxis));
    return qRadiansToDegrees(std::atan2(double(x.y()),double(x.x())));
}
double RobotNavigation::State::sigma() const { return std::sqrt(P[0][0]+P[1][1]); }
void RobotNavigation::resetWindow() {
    count=0; seconds=varianceA=varianceW=quiet=0; meanA={}; meanW={};
}
void RobotNavigation::interrupt(const QString& message) {
    if(stage==Idle || stage==Interrupted || stage==Failed) return;
    reason=message;
    if(stage==Running) { stage=Interrupted; history.clear(); }
    else if(stage==Ready) { stage=Failed; reason=message+"，请核对起点并重新标定"; }
    else { stage=Calibrating; resetWindow(); us=0; }
}
void RobotNavigation::sample(const QJsonObject& d, qint64 now) {
    if(stage==Idle || stage==Interrupted || stage==Failed) return;
    const auto t=d["time_us"].toString().toLongLong();
    const auto n=quint32(d["seq"].toInteger());
    // Permit short missed slots at high rates, not a reset, replay or long outage.
    // The five-second calibration still requires at least 80% sample coverage.
    const quint32 advance=n-seq;
    const int gapUs=qMax(10000,3500000/rate);
    const quint32 maxAdvance=quint32(qMax(1,rate/100));
    if(t<=0 || (us && (t<=us || !advance || advance>maxAdvance || t-us>gapUs || !sampleFresh(now)))) {
        interrupt("采样不连续"); return;
    }
    const double dt=us ? (t-us)*1e-6 : 0;
    us=t; seq=n; received=now;
    // Count intervals over device time: averaging 1/dt overstates jittery streams.
    if(!dt) { rateStartUs=t; rateIntervals=0; actualHz=0; }
    else if(++rateIntervals && t-rateStartUs>=500000) {
        actualHz=rateIntervals*1e6/(t-rateStartUs);
        rateStartUs=t; rateIntervals=0;
    }
    const QVector3D rawA(d["ax"].toInt(),d["ay"].toInt(),d["az"].toInt());
    const QVector3D rawW(d["gx"].toInt(),d["gy"].toInt(),d["gz"].toInt());
    for(int i=0;i<3;++i) if(std::abs(rawA[i])>=32760 || std::abs(rawW[i])>=32760) {
        interrupt("传感器饱和"); return;
    }
    const auto a=rawA*float(G/4096.);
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
        if(seconds>=5) {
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
    // Conservative body ZUPT; do not treat a foot strike as zero body velocity.
    const bool stable=std::abs((a-state.ba).length()/G-1)<.015 && (w-meanW).length()<.018 && (a-meanA).length()<.16;
    const bool still=(w-meanW).length()<.018 && (a-meanA).length()<.16;
    independentQuiet=still && std::abs((a-inertial.ba).length()/G-1)<.015 ? independentQuiet+dt : 0;
    quiet=stable ? quiet+dt : 0;
    meanA+=.1f*(a-meanA);
    Step input{a,w,dt,quiet>.6,now};
    predict(state,input);
    auto independent=input;
    independent.stationary=independentQuiet>.6;
    predict(inertial,independent);
    history.push_back({input,state});
    while(history.size()>size_t(rate*5+1) || history.front().input.ms<now-5000) history.pop_front();
    if(!std::isfinite(state.sigma()) || !std::isfinite(state.position.x()+state.position.y())) interrupt("解算异常");
}
void RobotNavigation::start(QPointF origin, double yaw, qint64 now) {
    if(stage!=Ready || !sampleFresh(now)) return;
    state.frontAxis=reference;
    state.position=reliable=origin;
    state.bg=meanW;
    state.ba=meanA-meanA.normalized()*float(G);
    state.attitude=QQuaternion::rotationTo(meanA.normalized(),{0,0,1});
    const auto front=state.attitude.rotatedVector(axis(reference));
    state.attitude=QQuaternion::fromAxisAndAngle(0,0,1,yaw-qRadiansToDegrees(std::atan2(double(front.y()),double(front.x()))))*state.attitude;
    constexpr double prior[]={.09,.0025,.0004,.01,.000025};
    for(int i=0;i<15;++i) state.P[i][i]=prior[i/3];
    state.P[8][8]=.03;
    inertial=state;
    started=lastGood=now; stage=Running;
    track<<origin; comparison<<origin;
}
void RobotNavigation::observe(QPointF xy, double residual, qint64 ms, qint64 now) {
    if(!active() || ms<=lastObs || ms<started || ms>now || now-ms>5000 || !std::isfinite(xy.x()+xy.y()+residual)) return;
    lastObs=ms;
    if(stage==Interrupted) {
        // Only display a fresh standalone UWB solution, never resume across an IMU gap.
        reliable=xy; lastGood=corrected=ms; return;
    }
    if(history.empty() || ms<history.front().input.ms) return;
    auto it=history.end()-1;
    while(it!=history.begin() && it->input.ms>ms) --it;
    auto& s=it->after;
    const double r=.0625+residual*residual;
    const QPointF delta=xy-s.position;
    const double distance=std::hypot(delta.x(),delta.y());
    const double gate=std::clamp(3*std::sqrt(2*r+s.sigma()*s.sigma()),1.25,corrected ? 4. : 2.);
    if(distance>gate) { reason="UWB 偏差过大，保留推算；请核对或重新标定"; pendingMs=0; return; }
    if(corrected && ms-corrected>3000 && (!pendingMs || ms-pendingMs>5000 || std::hypot(delta.x()-pending.x(),delta.y()-pending.y())>1.5)) {
        pending=delta; pendingMs=ms; reason="等待第二个一致观测"; return;
    }
    pendingMs=0; reason.clear();
    update(s,0,delta.x(),r); update(s,1,xy.y()-s.position.y(),r);
    for(++it;it!=history.end();++it) { it->after=(it-1)->after; predict(it->after,it->input); }
    state=history.back().after;
    corrected=ms;
}
bool RobotNavigation::trusted(qint64 now) const {
    if(stage==Interrupted) return corrected && lastGood==corrected && now-corrected<=3000;
    return stage==Running && sampleFresh(now) && state.sigma()<3 && now-(corrected?corrected:started)<=10000;
}
void RobotNavigation::tick(qint64 now) {
    if(stage==Calibrating && calibrationStart && now-calibrationStart>=30000) {
        stage=Failed; reason="标定超时，请重试："+(reason.isEmpty()?QString("未取得连续静止数据"):reason); return;
    }
    if(received && !sampleFresh(now)) interrupt("IMU 中断");
    if(stage!=Running) return;
    if(trusted(now)) { reliable=state.position; lastGood=received; }
    if(now-lastTrack>=100) {
        lastTrack=now;
        if(trusted(now)) track<<reliable;
        comparison<<inertial.position;
        if(track.size()>600) track.removeFirst();
        if(comparison.size()>600) comparison.removeFirst();
    }
}
QString RobotNavigation::status(qint64 now) const {
    if(!active()) return reason;
    if(debug) return fresh(now)?"DEBUG · 纯 IMU · 忽略可信度":"DEBUG · IMU 中断，保留末次惯性位置";
    const QString mode=!trusted(now)?"位置不可信 · 保留末次位置":stage==Interrupted?"仅 UWB · 需重新标定":
        !corrected?"等待首次校正":now-corrected>3000?"UWB 暂失 · 惯性续航":"正常融合";
    return mode+(corrected?QString(" · 距 UWB %1 s").arg((now-corrected)/1000.,0,'f',1):QString())+
        (stage==Running?QString(" · σXY %1 m").arg(state.sigma(),0,'f',2):QString())+
        (reason.isEmpty()?QString():" · "+reason);
}
