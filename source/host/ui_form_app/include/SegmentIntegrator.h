#pragma once

#include <QPointF>
#include <QQuaternion>
#include <QString>
#include <QVector3D>
#include <QtMath>
#include <algorithm>
#include <cmath>
#include <deque>

// Raw body-frame evidence independent of the attitude and velocity estimates.
// Evaluate non-overlapping 100 ms blocks; require a stable direction across blocks.
class RestEvidence {
    QVector3D aMean,wMean,anchor;
    double time=0, scatterA=0, scatterW=0, rotation=0;
    int frames=0;
public:
    double stable=0;
    size_t tail=0;
    bool placed=false;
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
        const bool steady=frames>=2 && std::abs(aMean.length()-9.80665)<.35 &&
            (aMean-anchor).length()<.095 && wMean.length()<.015 &&
            std::sqrt(scatterA/time)<std::clamp(1.8*noiseA,.10,.16) &&
            std::sqrt(scatterW/time)<std::clamp(2*noiseW,.008,.015);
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
    int count = 0;
    double elapsed = 0;
    bool pending = false, failed = false;
    QString status;
    QQuaternion attitude;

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
    bool feed(QVector3D a, QVector3D w, double dt, bool gap) {
        recovered=false;
        if (failed) {
            // Keep the live zero-speed detector running after a rejected segment.
            rest.push(a-accelBias,w-gyroBias,dt,noiseA,noiseW);
            if(rest.placed) {
                attitude=(QQuaternion::rotationTo(attitude.rotatedVector(a-accelBias).normalized(),{0,0,1})*attitude).normalized();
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
        filtered += (vector-filtered)*float(dt/(.055+dt));
        // Instantaneous gate scales with measured noise. A separate mean gate
        // keeps sustained small accelerations visible even on a noisy board.
        const double limit=std::clamp(4.2*noiseA,.12,.38);
        const bool calm = spin < std::clamp(5*noiseW,.02,.05) &&
            std::abs(force.length()-g) < std::max(.15,limit) && linear < limit &&
            filtered.length()<std::clamp(.65*noiseA,.045,.085);
        if (!pending) {
            preTime += dt;
            while (preTime-samples.front().dt >= .5) {
                preTime -= samples.front().dt;
                samples.pop_front();
            }
            if (calm) {
                // Learn slow gyro drift only in confirmed rest, never during a coast.
                gyroBias += (w-gyroBias)*float(dt/(3.+dt));
                return false;
            }
            pending = true;
            elapsed = preTime-dt;
            start = attitude;
            preTime = 0;
            for (size_t i=0; i+1<samples.size(); ++i)
                attitude = advance(attitude,samples[i],gyroBias);
        }
        elapsed += dt;
        if (elapsed > 20.) return reject(QStringLiteral("运动超时，未可靠确认静止"));
        attitude = advance(attitude,samples.back(),gyroBias);
        rest.push(force,w-gyroBias,dt,noiseA,noiseW);
        if (rest.placed && rest.tail<samples.size() && spin<.04f) {
            quietCount=rest.tail;
            quiet=rest.stable;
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
    QVector3D filtered;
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
        if(!failed) rest={};
        pending = moving = checked = false;
        preTime = elapsed = quiet = excitation = impulse = 0;
        quietCount = 0;
    }
    bool reject(const QString& why) {
        failed = true;
        clearSegment();
        status = why + QStringLiteral("，未更新位置，请重新启动定位");
        return false;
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
        QVector3D v;
        QPointF p;
        double peak = 0;
        for (size_t i=0; i<n; ++i) {
            const auto& s = samples[i];
            const float u = float((t+.5*s.dt)/T);
            const auto next = advance(q,s,gyroBias+biasChange*u);
            const auto mid = QQuaternion::slerp(QQuaternion(),tilt,u)*QQuaternion::slerp(q,next,.5f);
            const auto ba = accelBias+(endBa-accelBias)*u;
            const auto dv = (mid.rotatedVector(s.a-ba)-gravity())*float(s.dt);
            const auto vm = v+dv*.5f;
            p += QPointF(vm.x()*s.dt,vm.y()*s.dt);
            v += dv;
            peak = std::max(peak,double(v.length()));
            q = next;
            t += s.dt;
        }
        if (!std::isfinite(v.length()) || !std::isfinite(endPose.length()) ||
            !std::isfinite(p.x()) || !std::isfinite(p.y()) || peak > 12.)
            return reject(QStringLiteral("积分结果异常"));
        // A quiet IMU alone cannot discriminate rest from uniform motion.
        // Keep the whole segment open until a later deceleration or timeout.
        if (!rest.placed && peak > .035 && v.length() > .55*peak) {
            status = QStringLiteral("可能匀速运动，等待减速");
            return false;
        }
        if (v.length() > .65f) return reject(QStringLiteral("终点残余速度过大"));
        // Integral of v(t) - (t/T)*v(T); exact for the linear drift model.
        const QPointF displacement = p-QPointF(v.x(),v.y())*(.5*T);
        const bool vibration = std::hypot(displacement.x(),displacement.y())<.005 && peak<.035;
        if (!vibration) {
            delta = displacement;
            ++count;
        }
        attitude = endPose;
        gyroBias = endW;
        accelBias = endBa;
        filtered={};
        clearSegment();
        status = vibration ? QStringLiteral("已静止，忽略微振动") : QStringLiteral("已静止，位移已更新");
        return !vibration;
    }
};
