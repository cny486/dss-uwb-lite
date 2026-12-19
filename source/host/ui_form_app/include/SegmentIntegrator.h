#pragma once

#include <QPointF>
#include <QQuaternion>
#include <QString>
#include <QVector3D>
#include <QVector>
#include <QtMath>
#include <algorithm>
#include <cmath>
#include <deque>

// Raw body-frame evidence independent of the attitude and velocity estimates.
// Evaluate non-overlapping 100 ms blocks; require a stable direction across blocks.
class RestEvidence {
    QVector3D aMean,wMean,anchor,stableMean;
    double time=0, scatterA=0, scatterW=0, rotation=0;
    int frames=0;
public:
    double stable=0;
    size_t tail=0;
    bool placed=false;
    QVector3D direction() const { return stableMean; }
    QVector3D firstDirection() const { return anchor; }
    bool blockReady() const { return frames==0; }
    void push(QVector3D a,QVector3D w,double dt,double noiseA,double noiseW) {
        if(w.length()>.08) rotation+=dt*w.length();
        ++frames;
        time+=dt;
        const auto da=a-aMean, dw=w-wMean;
        aMean+=da*float(dt/time); wMean+=dw*float(dt/time);
        scatterA+=dt*QVector3D::dotProduct(da,a-aMean);
        scatterW+=dt*QVector3D::dotProduct(dw,w-wMean);
        if(time<.099) return;
        if(!stable) anchor=aMean;
        // A short block has higher scatter uncertainty than the entire tail.
        // Keep the stricter full-window RMS check in solve().
        const bool steady=frames>=2 && std::abs(aMean.length()-9.80665)<.35 &&
            (aMean-anchor).length()<.095 && wMean.length()<.015 &&
            std::sqrt(scatterA/time)<std::clamp(2.2*noiseA,.12,.18) &&
            std::sqrt(scatterW/time)<std::clamp(2.5*noiseW,.012,.016);
        if(steady) stableMean+=float(time/(stable+time))*(aMean-stableMean);
        stable=steady?stable+time:0;
        tail=steady?tail+frames:0;
        placed=stable>=.85 && rotation>.12;
        time=scatterA=scatterW=0; frames=0; aMean={}; wMean={};
    }
};

// Device-time, SI units. The caller explicitly confirms the initial rest pose.
// No position or UWB state: delta is the last committed world XY increment.
class SegmentIntegrator {
public:
    QPointF delta;
    struct PathPoint { double seconds; QPointF xy; };
    QVector<PathPoint> path;
    double duration=0; // includes quiet tail; zero time is the first buffered sample
    int count = 0;
    double elapsed = 0;
    bool pending = false, failed = false;
    QString status;
    QQuaternion attitude;
    // One-shot quality flags. Segmented tracking keeps a finite stop estimate.
    bool discarded=false, lowConfidence=false;
    double residualSpeed=0, correctionMeters=0, vibrationRms=0;
    double integrationSeconds=0;
    bool trimImpact=false, segmented=false;
    QPointF candidate;

    RestEvidence rest;
    bool recovered=false;
    double noiseA=0, noiseW=0;
    void reset(QQuaternion q, QVector3D ba, QVector3D bg, double rmsA=0, double rmsW=0) {
        *this = SegmentIntegrator{};
        if (!std::isfinite(q.length()) || q.length() < .5f ||
            !std::isfinite(ba.length()) || !std::isfinite(bg.length())) {
            reject(QStringLiteral("初始标定无效"));
            return;
        }
        noiseA=rmsA; noiseW=rmsW;
        attitude = q.normalized();
        accelBias = ba;
        gyroBias = bg;
        status = QStringLiteral("已静止，位置锁定");
    }

    // True exactly once per completed segment. A fault requires reset, since
    // subsequent increments cannot recover the missing absolute displacement.
    bool feed(QVector3D a, QVector3D w, double dt, bool gap, bool allowRest=true) {
        recovered=discarded=lowConfidence=false;
        if (failed) {
            // Keep the live zero-speed detector running after a rejected segment.
            if(!(dt>0 && dt<=.1) || !std::isfinite(a.length()) || !std::isfinite(w.length())) return false;
            attitude=advance(attitude,{a,w,dt},gyroBias);
            if(!allowRest || gap) { rest={}; return false; }
            rest.push(a-accelBias,w-gyroBias,dt,noiseA,noiseW);
            if(rest.stable>=.9) {
                attitude=(QQuaternion::rotationTo(attitude.rotatedVector(rest.direction()).normalized(),{0,0,1})*attitude).normalized();
                recovered=true;
                failed=false;
                filtered={}; gapDebt=0; rest={};
                status=QStringLiteral("已恢复静止，上一段位移无效");
            }
            return false;
        }
        if (!(dt > 0 && dt <= .1) || !std::isfinite(a.length()) ||
            !std::isfinite(w.length())) return reject(QStringLiteral("IMU 缺样、时间或数据异常"));
        // The caller already rejects long intervals and sequence jumps. Bound
        // the duration of uncertain readings even when each gap is short.
        gapDebt = std::max(0.,gapDebt-.05*dt)+(gap?dt:0.);
        if (gapDebt>.035) return reject(QStringLiteral("IMU 短缺口过密"));
        if (samples.size() >= 48000) return reject(QStringLiteral("分段缓存超限"));
        samples.push_back({a,w,dt});
        const QVector3D force = a-accelBias;
        const float spin = (w-gyroBias).length();
        const auto vector = attitude.rotatedVector(force)-gravity();
        const float linear = vector.length();
        const float gain=float(dt/(.055+dt));
        filtered += (vector-filtered)*gain;
        // Instantaneous gate scales with measured noise. A separate mean gate
        // keeps sustained small accelerations visible even on a noisy board.
        const double limit=std::clamp(4.2*noiseA,.12,.38);
        const bool calm = spin < std::clamp(5*noiseW,.02,.05) &&
            std::abs(force.length()-g) < std::max(.15,limit) && linear < limit &&
            filtered.length()<std::clamp(.65*noiseA,.045,.085);
        if (!pending) {
            preTime += dt;
            // Keep the onset hidden by the direction test, without a long
            // stationary prefix in the terminal velocity correction.
            while (preTime-samples.front().dt >= .20) {
                preTime -= samples.front().dt;
                samples.pop_front();
            }
            // Alternating vibration has large peaks but little net impulse.
            // Compare vector means to RMS over the same device-time window.
            const auto rate=w-gyroBias;
            meanRate+=(rate-meanRate)*gain;
            energyA+=(linear*linear-energyA)*gain;
            energyW+=(spin*spin-energyW)*gain;
            const double rmsA=std::sqrt(energyA);
            const bool accelerating=filtered.length()>std::max(.045,.48*rmsA);
            const bool turning=meanRate.length()>std::max(.016,.52*std::sqrt(energyW));
            const bool coherent=accelerating || turning;
            sustained=(segmented ? accelerating : coherent) ? sustained+dt : 0;
            turningTime=turning ? turningTime+dt : 0;
            // Do not delay a clean, sustained ramp twice. Its low-pass mean
            // already excludes a brief impulse and exceeds calibration noise.
            const bool cleanRamp=filtered.length()>std::max({.045,(segmented ? .85 : .70)*rmsA,3.*noiseA});
            // One outlier on a vibrating surface is not a sustained push.
            // Still capture a large impulse in the pre-roll and test its fit.
            const bool strong=linear>(segmented ? 3.2 : std::clamp(40*noiseA,.35,3.2)) ||
                              spin>std::clamp(25*noiseW,.12,.24);
            // Keep the ramp and pre-roll for a slow start. A noisy mean
            // needs more than a half cycle of a low-frequency oscillation.
            const bool confirmed=segmented ? (sustained>=.12-1e-9 || turningTime>=.04-1e-9)
                                           : sustained>=.04-1e-9;
            if (!strong && !cleanRamp && !confirmed) {
                // Learn slow gyro drift only in confirmed rest, never during a coast.
                if(calm && !coherent) gyroBias += rate*float(dt/(3.+dt));
                return false;
            }
            pending = true;
            elapsed = preTime-dt;
            start = attitude;
            preTime = 0;
            for (size_t i=0; i+1<samples.size(); ++i) {
                if(segmented) observeRipple(samples[i]);
                attitude = advance(attitude,samples[i],gyroBias);
            }
        }
        elapsed += dt;
        if (elapsed > 20.) return reject(QStringLiteral("运动超时，未可靠确认静止"));
        attitude = advance(attitude,samples.back(),gyroBias);
        rest.push(force,w-gyroBias,dt,noiseA,noiseW);
        // A vibrating stand can repeatedly break the raw quiet test. Cancel
        // only a small, balanced disturbance, never a leg already in flight.
        if (segmented && allowRest && !gap && rippleOnly) {
            observeRipple(samples.back());
            if (elapsed>=.95 && rippleOnly && rippleEnergySum/elapsed>.12*.12 &&
                rippleVelocity.length()<.05 && rippleTurn.length()<.006 &&
                ripplePosition.length()<.03 &&
                (ripplePosition-rippleVelocity*float(.5*elapsed)).length()<.01) {
                attitude=start;
                clearSegment();
                status=QStringLiteral("已静止，忽略往复微振");
                return false;
            }
        } else rippleOnly=false;
        // A block-averaged tail tolerates occasional noisy samples. Without
        // turn evidence solve() must still rule out constant-speed motion.
        const bool levelTail=(attitude.rotatedVector(rest.firstDirection())-gravity()).length()<.045f &&
                             (attitude.rotatedVector(rest.direction())-gravity()).length()<.045f;
        if (rest.blockReady() && rest.stable>=.85 && (rest.placed || (!checked && levelTail)) &&
            rest.tail<samples.size() && spin<.04f) {
            quietCount=rest.tail;
            quiet=rest.stable;
            checked=true;
            return solve();
        }
        if (!calm) {
            quiet = 0;
            quietCount = 0;
            checked = false;
            excitation += dt;
            impulse += linear*dt;
            moving = moving || excitation >= .05-1e-9 || impulse >= .04;
            status = moving ? QStringLiteral("运动中，记录数据") : QStringLiteral("疑似运动");
            return false;
        }
        quiet += dt;
        ++quietCount;
        if (!moving && quiet >= .15) {
            attitude = start;
            clearSegment();
            status = QStringLiteral("已静止，位置锁定");
            return false;
        }
        if (checked) return false;
        status = QStringLiteral("静止确认中");
        if (quiet < .8-1e-9 || quietCount < 8) return false;
        checked = true;
        return solve();
    }

private:
    struct Sample { QVector3D a,w; double dt; };
    static constexpr float g = 9.80665f;
    static QVector3D gravity() { return {0,0,g}; }
    std::deque<Sample> samples;
    QVector3D accelBias, gyroBias;
    QQuaternion start;
    QVector3D filtered, meanRate;
    QVector3D rippleVelocity,rippleTurn,ripplePosition;
    double rippleEnergySum=0;
    bool rippleOnly=true;
    void observeRipple(const Sample& s) {
        const auto linear=attitude.rotatedVector(s.a-accelBias)-gravity();
        const auto rate=s.w-gyroBias;
        const auto dv=linear*float(s.dt);
        ripplePosition+=(rippleVelocity+dv*.5f)*float(s.dt);
        rippleVelocity+=dv;
        rippleTurn+=rate*float(s.dt);
        rippleEnergySum+=linear.lengthSquared()*s.dt;
        rippleOnly=rippleOnly && linear.length()<3.2 && rate.length()<.16 &&
                   rippleVelocity.length()<.09 && rippleTurn.length()<.012;
    }
    double energyA=0, energyW=0, sustained=0, turningTime=0;
    double gapDebt=0;
    double preTime=0, quiet=0, excitation=0, impulse=0;
    size_t quietCount=0;
    bool moving=false, checked=false;

    static QQuaternion advance(QQuaternion q, const Sample& s, QVector3D bias) {
        const QVector3D r = (s.w-bias)*float(s.dt);
        const float angle = r.length();
        if (angle < 1e-9f) return q;
        return (q*QQuaternion::fromAxisAndAngle(r/angle,qRadiansToDegrees(angle))).normalized();
    }
    void clearSegment() {
        samples.clear();
        rest={};
        pending = moving = checked = false;
        preTime = elapsed = quiet = excitation = impulse = 0;
        filtered=meanRate=QVector3D();
        energyA=energyW=sustained=turningTime=0;
        rippleVelocity=rippleTurn=ripplePosition=QVector3D();
        rippleEnergySum=0;
        rippleOnly=true;
        quietCount = 0;
    }
    bool reject(const QString& why) {
        failed = true;
        clearSegment();
        status = why + QStringLiteral("，未更新位置，请重新启动定位");
        return false;
    }

    // For a short lift followed by a hard landing, the impact can account
    // for most of the apparent terminal velocity. Keep attitude integration
    // through contact, but only fit velocity on a resolved accelerate/brake
    // pair. Do not cut a sustained vibration train or an intermediate step.
    bool beforeImpact(const QVector<QVector3D>& a, size_t& first, size_t& last) const {
        const size_t n=last;
        size_t hit=n, after=0;
        double time=0, onset=0, end=0;
        for(size_t i=0;i<n;++i) {
            if(a[i].length()>8.) {
                if(hit==n) {hit=i; onset=time;}
                after=i+1;
                end=time+samples[i].dt;
            }
            time+=samples[i].dt;
        }
        if(hit==n || onset<.6 || onset>5. || end-onset>.45) return false;
        QVector3D tail;
        // Allow 100 ms for impact ringing, then rule out another push.
        double delay=0;
        while(after<n && delay<.1) delay+=samples[after++].dt;
        QVector3D travel;
        for(size_t i=after;i<n;++i) {
            tail+=a[i]*float(samples[i].dt);
            travel+=tail*float(samples[i].dt);
            if(tail.length()>.10f || travel.length()>.05f) return false;
        }
        // Leave a short guard for the leading edge of the filtered shock.
        double guard=0;
        while(hit && guard<.025) guard+=samples[--hit].dt;
        auto braked=[&](size_t begin) {
            QVector3D speed;
            double peak=0, energy=0, t=0, peakAt=0;
            for(size_t i=begin;i<hit;++i) {
                const double dt=samples[i].dt;
                speed+=a[i]*float(dt);
                energy+=a[i].lengthSquared()*dt;
                t+=dt;
                const double horizontal=std::hypot(speed.x(),speed.y());
                if(horizontal>peak) {peak=horizontal; peakAt=t;}
            }
            return t>.55 && t-peakAt>.15 && peak>.10 && energy<4.*t &&
                   speed.length()<std::min(.16,.5*peak);
        };
        size_t begin=0;
        if(!braked(begin)) {
            // A separate pickup jolt may precede the smooth transfer.
            double t=0;
            for(size_t i=0;i<hit && t<.5;++i) {
                if(a[i].length()>3.) begin=i+1;
                t+=samples[i].dt;
            }
            if(!begin) return false;
            double settle=0;
            while(begin<hit && settle<.025) settle+=samples[begin++].dt;
            if(!braked(begin)) return false;
        }
        first=begin;
        last=hit;
        return true;
    }

    bool solve() {
        // Exclude stop confirmation latency from both integration and drift fit.
        const size_t n = samples.size()-quietCount;
        const double T = elapsed-quiet;
        if (!n || !(T > 0)) return reject(QStringLiteral("运动时间无效"));
        QVector3D endA, endW;
        double weight = 0, scatterA = 0, scatterW = 0;
        for (size_t i=n; i<samples.size(); ++i) {
            const auto& s = samples[i];
            weight += s.dt;
            const auto da = s.a-endA, dw = s.w-endW;
            endA += da*float(s.dt/weight);
            endW += dw*float(s.dt/weight);
            scatterA += s.dt*QVector3D::dotProduct(da,s.a-endA);
            scatterW += s.dt*QVector3D::dotProduct(dw,s.w-endW);
        }
        if (std::sqrt(scatterA/weight)>std::clamp(1.6*noiseA,.08,.18) ||
            std::sqrt(scatterW/weight)>std::clamp(1.6*noiseW,.01,.018)) {
            rest={};
            quiet = 0;
            quietCount = 0;
            checked = false;
            status = QStringLiteral("静止振动过大，等待稳定");
            return false;
        }
        // A single gravity observation identifies only the radial component
        // of accelerometer bias. Do not treat a new orientation as XYZ bias.
        const auto f = endA-accelBias;
        const auto endBa = accelBias + f.normalized()*(f.length()-g);
        const auto biasChange = endW-gyroBias;
        QQuaternion q = start;
        double t = 0;
        for (size_t i=0; i<n; ++i) {
            const auto& s = samples[i];
            q = advance(q,s,gyroBias+biasChange*float((t+.5*s.dt)/T));
            t += s.dt;
        }
        // Minimal world-frame rotation fixes tilt, not absolute heading.
        const auto tilt = QQuaternion::rotationTo(q.rotatedVector(f).normalized(),{0,0,1});
        const auto endPose = (tilt*q).normalized();
        q = start;
        t = 0;
        QVector<QVector3D> acceleration;
        acceleration.reserve(n);
        for (size_t i=0; i<n; ++i) {
            const auto& s = samples[i];
            const float u = float((t+.5*s.dt)/T);
            const auto next = advance(q,s,gyroBias+biasChange*u);
            const auto mid = QQuaternion::slerp(QQuaternion(),tilt,u)*QQuaternion::slerp(q,next,.5f);
            const auto ba = accelBias+(endBa-accelBias)*u;
            acceleration.push_back(mid.rotatedVector(s.a-ba)-gravity());
            q=next;
            t+=s.dt;
        }
        size_t first=0,last=n;
        trimImpact=segmented && rest.placed && beforeImpact(acceleration,first,last);
        QVector3D v,smooth;
        QPointF p;
        double peak=0,rippleEnergy=0,offset=0;
        for(size_t i=0;i<first;++i) offset+=samples[i].dt;
        t=0;
        path.clear();
        path.push_back({offset,{}});
        for(size_t i=first;i<last;++i) {
            const auto& s=samples[i];
            const auto linear=acceleration[i];
            smooth+=(linear-smooth)*float(s.dt/(.035+s.dt));
            rippleEnergy+=(linear-smooth).lengthSquared()*s.dt;
            const auto dv = linear*float(s.dt);
            const auto vm = v+dv*.5f;
            p += QPointF(vm.x()*s.dt,vm.y()*s.dt);
            v += dv;
            peak = std::max(peak,double(v.length()));
            t += s.dt;
            // A short polyline for the 10 Hz plot, never used as a new measurement.
            if(offset+t-path.last().seconds>=.025 || i+1==last) path.push_back({offset+t,p});
        }
        if (!std::isfinite(v.length()) || !std::isfinite(endPose.length()) ||
            !std::isfinite(p.x()) || !std::isfinite(p.y()) || peak > 12.)
            return reject(QStringLiteral("积分结果异常"));
        residualSpeed=v.length();
        duration=elapsed;
        integrationSeconds=t;
        vibrationRms=std::sqrt(rippleEnergy/t);
        const QPointF correction=QPointF(v.x(),v.y())*(.5*t);
        correctionMeters=std::hypot(correction.x(),correction.y());
        const QPointF displacement=p-correction;
        candidate=displacement;
        const double distance=std::hypot(displacement.x(),displacement.y());
        // A large drift fit on a shock-dominated signal cannot prove
        // travel. Never clip it to an assumed direction or distance.
        const bool strongVibration=vibrationRms>1.5 && correctionMeters>std::max(.08,.35*distance);
        const bool dominantFit=correctionMeters>std::max(.50,.75*distance);
        // A quiet IMU alone cannot discriminate rest from uniform motion.
        // Keep the whole segment open until a later deceleration or timeout.
        if (!rest.placed && !strongVibration && peak > .035 && v.length() > .55*peak) {
            status = QStringLiteral("可能匀速运动，等待减速");
            return false;
        }
        lowConfidence=strongVibration || dominantFit || v.length()>.65f;
        discarded=lowConfidence && !segmented;
        if (discarded) {
            status=strongVibration ? QStringLiteral("振动强且停车修正过大，本段位移不可信") :
                   dominantFit ? QStringLiteral("停车修正量过大，本段位移不可信") :
                                 QStringLiteral("终点残余速度过大，本段位移不可信");
        }
        // Integral of v(t) - (t/T)*v(T); exact for the linear drift model.
        const bool vibration = distance<.005 && peak<.035;
        if (!discarded && !vibration) {
            delta = displacement;
            for(auto& point:path) {
                const double local=point.seconds-offset;
                point.xy -= QPointF(v.x(),v.y())*(.5*local*local/t);
            }
            ++count;
        }
        attitude = endPose;
        gyroBias = endW;
        accelBias = endBa;
        filtered={};
        clearSegment();
        if(discarded) { path.clear(); return false; }
        status = vibration ? QStringLiteral("已静止，忽略微振动") : QStringLiteral("已静止，位移已更新");
        return !vibration;
    }
};
