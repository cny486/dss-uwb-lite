#pragma once
#include <QJsonObject>
#include <QQuaternion>
#include <QPointF>
#include <QVector3D>
#include <QVector>
#include <deque>

// One session per robot. Host milliseconds align observations; only device microseconds drive integration.
class RobotNavigation {
public:
    enum Stage { Idle, Calibrating, Ready, Running, Interrupted, Failed } stage = Idle;
    struct State {
        int frontAxis=1;
        QPointF position;
        QVector3D velocity, ba, bg;
        QQuaternion attitude;
        double P[15][15]{};
        double yaw() const;
        double sigma() const;
    } state, inertial;
    struct Step { QVector3D force, omega; double dt; bool stationary; qint64 ms; };
    struct Snapshot { Step input; State after; };
    std::deque<Snapshot> history;
    QVector<QPointF> track, comparison;
    int forward = 0, up = 0, rate = 100, count = 0;
    double seconds = 0, actualHz = 0, gNorm = 0, gyroNorm = 0;
    qint64 received = 0, started = 0, corrected = 0, lastGood = 0;
    QPointF reliable, pending;
    qint64 pendingMs = 0;
    QString reason;
    bool ownsTracking = false, debug = false;
    qint64 calibrationStart = 0;
    int reference = 0;
    QPointF displayed() const { return debug ? inertial.position : reliable; }
    // Allow one slow sample period plus delivery jitter, even at 1 Hz.
    bool sampleFresh(qint64 now) const { return received && now-received<=qMax(500,1500/rate); }
    bool fresh(qint64 now) const { return debug ? stage==Running && sampleFresh(now) : trusted(now); }
    double heading() const { return (debug ? inertial : state).yaw(); }
    bool active() const { return stage == Running || stage == Interrupted; }
    void sample(const QJsonObject&, qint64 now);
    void interrupt(const QString& message);
    void start(QPointF origin, double yaw, qint64 now);
    void observe(QPointF xy, double residual, qint64 ms, qint64 now);
    QString status(qint64 now) const;
    bool trusted(qint64 now) const;
    void tick(qint64 now);
private:
    qint64 rateStartUs = 0;
    int rateIntervals = 0;
    quint32 seq = 0;
    qint64 us = 0, lastObs = 0, lastTrack = 0;
    QVector3D meanA, meanW;
    double independentQuiet = 0, quiet = 0, varianceA = 0, varianceW = 0;
    void resetWindow();
};
