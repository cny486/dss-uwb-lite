#pragma once
#include <QJsonObject>
#include <QQuaternion>
#include <QPointF>
#include <QVector3D>
#include <QVector>
#include <QStringList>
#include <deque>
#include "SegmentIntegrator.h"

// One session per robot. Host milliseconds align observations; only device microseconds drive integration.
class RobotNavigation {
public:
#ifdef UWB_IMU_FAILOVER
    static constexpr bool autoFallback = true;
#else
    static constexpr bool autoFallback = false;
#endif
    enum Stage { Idle, Calibrating, Ready, Running, Interrupted, Failed } stage = Idle;
    struct State {
        int frontAxis=1;
        QPointF position;
        QPointF legOrigin;
        QPointF legFix; // last accepted UWB position in this leg, before any extrapolation
        double legRotation=0;
        qint64 departureUs=0;
        bool aidedLeg=false; // set by accepted UWB, including during replay
        bool lostPosition=false; // missing displacement until a new UWB anchor
        QVector3D velocity, ba, bg;
        QQuaternion attitude;
        double P[15][15]{};
        double yaw() const;
        double sigma() const;
    } state, inertial;
    struct Step {
        QVector3D force, omega;
        double dt;
        bool quiet; // IMU evidence only. Re-evaluate velocity and UWB evidence on replay.
        qint64 ms;
        bool gap = false;
        bool initialRest = false;
        qint64 lastMotion = 0;
        bool disturbed = false;
        QVector3D restUp; // body-frame vertical at a confirmed stop, zero otherwise
        bool parked = false; // device-time decision, also applied on delayed UWB replay
        bool departing = false, settled = false;
        bool cancelLeg = false, invalidLeg = false;
        double segmentStartYaw=0;
        qint64 departureUs=0;
        QPointF legDelta;
    };
    struct Snapshot { Step input; State after; };
    std::deque<Snapshot> history;
    QVector<QPointF> track, comparison;
    int forward = 0, up = 0, rate = 100, count = 0;
    double seconds = 0, actualHz = 0, gNorm = 0, gyroNorm = 0;
    qint64 received = 0, started = 0, corrected = 0, lastGood = 0;
    enum Source { Frozen, Estimate, Uwb } source = Frozen;
    QPointF reliable, measured, pending;
    qint64 measuredMs = 0, pendingMs = 0;
    QString reason, firstFault, recoveryLog;
    bool ownsTracking = false, debug = false;
    qint64 calibrationStart = 0;
    int reference = 0;
    double mountingDeg = 0; // CCW from the horizontal reference to the dog's nose
    bool segmented=false, useUwb=true, endpointCorrected=false;
    qint64 endpointFixMs=0;
    SegmentIntegrator segment;
    QPointF segmentImu;
    // A later clean leg still starts at the previous estimated position.
    bool estimatedEndpoint=false, estimatedImu=false;
    bool fallback() const { return autoFallback && (stage==Interrupted || (stage==Running && lostSince)); }
    bool wantsUwb() const { return useUwb || fallback(); }
    bool showingEstimate() const { return segmented && (debug ? estimatedImu : !fallback() && estimatedEndpoint); }
    QPointF displayed() const { return debug ? (segmented ? segmentImu : inertial.position) : reliable; }
    bool fresh(qint64 now) const { return debug ? imuCurrent(now) && !inertial.lostPosition : trusted(now); }
    bool headingValid(qint64 now) const { return imuCurrent(now) && fresh(now) && (debug || source==Estimate); }
    double heading() const;
    bool showHeldHeading(qint64 now) const {
        // Do not move an old heading onto a later UWB-only fix.
        return fallback() && !fresh(now) && haveHeading && measuredMs<=fallbackSince;
    }
    bool recentRepair(qint64 now) const { return stage==Running && !fallback() && now<repairUntil; }
    double heldHeading() const { return lastHeading; }
    static double countsPerG(const QJsonObject& d) {
        return d["accel_range_g"].toInt(8)==16 ? 2048. : 4096.;
    }
    bool active() const { return stage == Running || stage == Interrupted; }
    int freshMs(int minimum=500) const { return qMax(minimum,1500/qMax(1,rate)); }
    bool canStart(qint64 now) const {
        return stage==Ready && online && !otaBusy && !catchingUp && received>0 &&
               now>=received && now-received<freshMs(300) && now-alignedUs/1000<freshMs(300);
    }
    bool waitingForImu() const { return catchingUp; }
    void sample(const QJsonObject&, qint64 now);
    void interrupt(const QString& message, qint64 now = 0);
    void setExpectedPeriodMs(qint64 period, int strategy = 0);
    void setPredictionLimitMs(qint64 limit);
    void markMissedRound();
    void setDeviceContext(const QString& key, bool online, bool otaBusy);
    void start(QPointF origin, double yaw, qint64 now);
    void observe(QPointF xy, double residual, qint64 ms, qint64 now, bool scheduled = false,
                 qint64 firstRangeMs = 0);
    QString status(qint64 now) const;
    bool trusted(qint64 now) const;
    void tick(qint64 now);
    QStringList takeDiagnostics();
private:
    qint64 rateStartUs = 0;
    int rateIntervals = 0;
    quint32 seq = 0;
    qint64 us = 0, lastObs = 0, lastTrack = 0;
    qint64 alignedUs = 0, interruptedMs = 0, lastGapUs = 0;
    qint64 periodMs = 1000, predictionMs = 10000;
    qint64 stationaryUntil = 0, lastScheduled = 0;
    int scheduleMode = 0;
    std::deque<qint64> roundIntervals;
    qint64 observationWindow(qint64 ms, bool scheduled);
    QPointF pendingDelta, accepted, restAnchor;
    QVector3D motionMean;
    qint64 lastMotion = 0;
    double pendingResidual = 0;
    bool pendingReanchor=false;
    bool catchingUp = false, needPair = false, initialRest = true, movingFix = false;
    struct Observation { QPointF xy; double residual; qint64 ms, arrival; bool scheduled; qint64 firstRangeMs; };
    qint64 endpointSince = 0, acceptedFirstRange = 0, acceptedArrival = 0;
    double acceptedResidual = 0;
    qint64 lostSince=0; // while invalid, advances to the last break in the current stop
    qint64 fallbackSince=0; // fixed boundary for UWB-only display, also while moving
    void beginFallback(qint64 now, QString cause);
    QString lostReason;
    void correctEndpoint(qint64 now);
    QStringList motionLog;
    QVector<qint64> trackUs, comparisonUs;
    void refineTrail(QVector<QPointF>& points, const QVector<qint64>& stamps, const State& live);
    std::deque<Observation> waiting;
    QString identity, lastFaultLog, lastRecoveryLog, terminalFault;
    bool online = true, otaBusy = false;
    QVector3D meanA, meanW;
    double quiet = 0, varianceA = 0, varianceW = 0;
    QString diagnostic(const QString&, quint32 next, qint64 deviceUs, qint64 now) const;
    bool imuCurrent(qint64 now) const;
    bool canPredict(qint64 now) const;
    void refreshPosition(qint64 now);
    void drain(qint64 now);
    void apply(const Observation&);
    void resetWindow();
    void integrateSample(const QJsonObject&,qint64 now,bool repaired=false, bool suspend=false);
    void rememberHeading(qint64 now);
    bool haveHeading=false, previousValid=false;
    double lastHeading=0;
    struct ClippedSample { QJsonObject frame; qint64 arrival; };
    ClippedSample clip{};
    std::deque<qint64> clipTimes;
    QVector3D previousAccel;
    int rangeG=0;
    qint64 repairUntil=0;
};
