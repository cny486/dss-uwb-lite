#include "RobotNavigation.h"
#include <cmath>
#include <iostream>
#include <limits>

using Nav=RobotNavigation;
namespace {
int checks=0, failed=0;
#define CHECK(expr) do { ++checks; if(!(expr)){ ++failed; std::cerr << __LINE__ << " failed " #expr << '\n'; } } while(false)

struct Bench {
    Nav n;
    int dt;
    qint64 now=10000, us=10000000;
    quint32 seq;
    explicit Bench(int hz, bool start=true, bool calibrate=true):dt(1000/hz),seq(0xffffffffu-5*hz-10) {
        n.stage=Nav::Calibrating;
        n.calibrationStart=now;
        n.rate=hz; n.forward=3;
        n.setDeviceContext("dog",true,false);
        if(!calibrate) return;
        for(int i=0;i<5*hz+10;++i) step();
        CHECK(n.stage==Nav::Ready && n.up==1 && n.reference==3);
        if(start) {
            n.start({},0,now);
            CHECK(n.stage==Nav::Running && std::abs(n.heading())<.01);
        }
    }
    void send(quint32 id,qint64 stamp,int az=0,int gx=0) {
        n.sample({{"seq",qint64(id)}, {"time_us",QString::number(stamp)},
            {"ax",4096},{"ay",0},{"az",az},{"gx",gx},{"gy",0},{"gz",0}},now);
    }
    void step(int az=0,int host=-1,int periods=1) {
        now+=host<0 ? periods*dt : host;
        us+=periods*dt*1000;
        seq+=periods;
        send(seq,us,az);
        if(now%100==0) n.tick(now);
    }
    void until(int elapsed) {
        while(now-n.started<elapsed) step();
    }
    void fix(int elapsed, double x=0, int delay=100) {
        until(elapsed+delay);
        n.observe({x,0},.1,n.started+elapsed,now);
    }
};

void estimatedStops(int hz) {
    for(bool uwb : {false,true}) for(bool segmented : {true,false}) {
        if(!segmented && !Nav::autoFallback) continue;
        Bench b(hz,false);
        auto& n=b.n;
        n.segmented=segmented;
        n.useUwb=uwb;
        const QPointF origin(1,2);
        n.start(origin,0,b.now);
        b.until(1200);
        auto leg=[&](bool shock) {
            for(int i=0;i<hz;++i) {
                const double a=(i<hz/2 ? .8 : -.8) +
                    (shock ? .3+6.5*std::sin(i*2*3.141592653589793*25/hz) : 0);
                b.step(int(std::lround(a*4096/9.80665)));
            }
            for(int i=0;i<2*hz;++i) b.step();
        };
        leg(true);
        if(Nav::autoFallback) {
            CHECK(n.stage==Nav::Running && n.fallback() && n.wantsUwb());
            CHECK(!n.fresh(b.now) && !n.headingValid(b.now));
            const auto ba=n.state.ba, bg=n.state.bg;
            const auto start=n.started;
            const QPointF fix(5,6);
            n.observe(fix,.1,b.now-100,b.now,true,start);
            CHECK(!n.fresh(b.now));
            n.observe(fix,.1,b.now,b.now,true,b.now-50);
            CHECK(n.source==Nav::Uwb && n.fresh(b.now) && n.displayed()==fix && !n.headingValid(b.now));
            CHECK(n.fallback() && n.pendingMs==b.now);
            const auto firstFix=b.now;
            for(int i=0;i<hz/2;++i) b.step();
            n.observe(fix,.1,b.now,b.now,true,firstFix);
            CHECK(n.fallback());
            for(int i=0;i<hz/2;++i) b.step();
            n.observe(fix,.35,b.now,b.now,true,b.now-150);
            CHECK(n.fallback());
            for(int i=0;i<hz/2;++i) b.step();
            n.observe({6,6},.1,b.now,b.now,true,b.now-150);
            CHECK(n.fallback() && n.displayed()==QPointF(6,6));
            for(int i=0;i<hz/2;++i) b.step();
            n.observe(fix,.1,b.now,b.now,true,b.now-150);
            CHECK(n.fallback() && n.displayed()==fix);
            for(int i=0;i<hz/2;++i) b.step();
            n.observe(fix,.1,b.now,b.now,true,b.now-150);
            CHECK(!n.fallback() && n.wantsUwb()==uwb && n.headingValid(b.now));
            CHECK(n.displayed()==fix && n.started==start && n.state.ba==ba && n.state.bg==bg);
            CHECK(n.corrected==b.now && !n.state.lostPosition && n.state.velocity.isNull());
            leg(false);
            CHECK(!n.fallback() && n.fresh(b.now) && std::abs(n.displayed().x()-5.2)<.02);
            b.step(32765);
            CHECK(n.stage==Nav::Running && !n.fallback());
            b.step(32765);
            CHECK(n.stage==Nav::Running && n.fallback() && n.showHeldHeading(b.now));
            b.step(32765);
            CHECK(n.stage==Nav::Interrupted && n.wantsUwb() && !n.fresh(b.now));
            b.step();
            n.observe({7,8},.1,b.now,b.now,true);
            CHECK(n.displayed()==QPointF(7,8) && n.fresh(b.now) && !n.headingValid(b.now));
            n.tick(b.now+3001);
            CHECK(!n.fresh(b.now+3001) && n.source==Nav::Frozen && !n.showHeldHeading(b.now+3001));
            n.observe({9,9},.1,b.now+1,b.now+3002,true);
            CHECK(n.displayed()==QPointF(7,8) && !n.fresh(b.now+3002));
            n.observe({9,9},.1,b.now+3100,b.now+3200,true);
            CHECK(n.fresh(b.now+3200) && n.displayed()==QPointF(9,9) && n.fallback());
            continue;
        }
        const auto first=n.displayed();
        CHECK(n.fresh(b.now) && n.showingEstimate() && !n.inertial.lostPosition);
        CHECK(n.segment.count==1 && n.track.size()==2 && n.track.last()==first);
        CHECK(first==origin+n.segment.candidate && std::abs(first.x()-1.2)<.06);
        CHECK(n.status(b.now).contains("低可信") && !n.status(b.now).contains("拒绝"));
        // A large discrepancy can only replace this stop with a fresh pair.
        if(uwb) {
            Bench probe=b;
            auto& p=probe.n;
            const QPointF far(4,3);
            p.observe(far,.1,probe.now,probe.now,true,probe.now-2500);
            for(int i=0;i<hz/2;++i) probe.step();
            p.observe(far,.1,probe.now,probe.now,true);
            CHECK(p.displayed()==first && !p.endpointCorrected);
            for(int i=0;i<hz/2;++i) probe.step();
            p.observe(far,.1,probe.now,probe.now,true,probe.now-600);
            CHECK(p.displayed()==first && !p.endpointCorrected);
            for(int i=0;i<hz/2;++i) probe.step();
            p.observe(far,.1,probe.now,probe.now,true,probe.now-150);
            CHECK(p.displayed()==far && p.endpointCorrected && !p.showingEstimate());
            CHECK(p.track.size()==2 && p.track.last()==far && p.segmentImu==first);
            for(int i=0;i<hz;++i) probe.step(i<hz/2?335:-335);
            for(int i=0;i<2*hz;++i) probe.step();
            CHECK(p.displayed()==far+p.segment.delta && p.segment.count==2);
        }
        leg(true);
        const auto second=n.displayed();
        CHECK(n.segment.count==2 && second==first+n.segment.delta && n.track.size()==3);
        CHECK(n.showingEstimate() && n.state.velocity.isNull() && n.inertial.velocity.isNull());
        // The first range predates the stop. A later poor fix is also unusable.
        const QPointF target=second+QPointF(.2,0);
        n.observe(target,.1,b.now-200,b.now,true,b.now-2500);
        CHECK(n.displayed()==second && !n.endpointCorrected);
        n.observe(target,.3,b.now-100,b.now,true);
        CHECK(n.displayed()==second && !n.endpointCorrected);
        n.observe(target,.1,b.now,b.now,true);
        const auto corrected=second+QPointF(uwb?.1:0,0);
        CHECK(n.endpointCorrected==uwb && n.showingEstimate()==!uwb);
        CHECK(n.track.size()==3 && n.track.last()==corrected && n.displayed()==corrected);
        n.debug=true;
        CHECK(n.displayed()==second && n.showingEstimate());
        n.debug=false;
        for(int i=0;i<hz/2;++i) b.step();
        n.observe(target,.1,b.now,b.now,true);
        CHECK(n.displayed()==corrected);
        leg(false);
        CHECK(n.segment.count==3 && n.track.size()==4 && n.comparison.size()==4);
        CHECK(n.displayed()==corrected+n.segment.delta && n.segmentImu==second+n.segment.delta);
        CHECK(std::abs(n.segment.delta.x()-.2)<.005 && n.showingEstimate()==!uwb);
        b.step(32765);
        CHECK(n.stage==Nav::Interrupted && !n.fresh(b.now));
    }
}

void imu(int hz) {
    for(bool ready : {false,true}) {
        Bench b(hz,false,ready);
        if(!ready) for(int i=0;i<2*hz;++i) b.step();
        const auto before=b.n.count;
        b.n.tick(b.now+501);
        b.step(0,600);
        const auto expected=ready ? Nav::Ready : Nav::Calibrating;
        CHECK(b.n.stage==expected && b.n.count>=before);
        b.n.start({},0,b.now);
        CHECK(b.n.stage==expected); // Host received a packet, but the device timeline is still behind.
        for(int i=b.dt;i<600;i+=b.dt) b.step(0,0);
        CHECK(b.n.stage==expected);
        if(!ready) for(int i=0;i<5*hz+10-before-600/b.dt;++i) b.step();
        CHECK(b.n.stage==Nav::Ready);
        b.n.start({},0,b.now);
        CHECK(b.n.stage==Nav::Running);
    }
    {
        Bench b(hz,false);
        b.n.tick(b.now+(Nav::autoFallback?10001:2001));
        CHECK(b.n.stage==Nav::Failed);
    }
    {
        Bench b(hz,false,false);
        for(int i=0;i<hz;++i) b.step();
        b.step(0,-1,2);
        CHECK(b.n.stage==Nav::Calibrating && b.n.count==0);
    }
    {
        Bench b(hz);
        b.step(); // uint32 wrap
        CHECK(b.n.stage==Nav::Running && b.n.firstFault.isEmpty());
        const auto good=b.n.received;
        b.now+=b.dt;
        b.send(b.seq,b.us);
        b.send(b.seq-1,b.us-b.dt*1000);
        CHECK(b.n.stage==Nav::Running && b.n.received==good);
        b.step(0,-1,2);
        CHECK(b.n.stage==Nav::Running && b.n.firstFault.contains("dog") && !b.n.recoveryLog.isEmpty());
        CHECK(b.n.takeDiagnostics().size()==2 && b.n.takeDiagnostics().isEmpty());
        b.send(b.seq+1,b.us+3500000/hz+1);
        CHECK(b.n.takeDiagnostics().size()==(Nav::autoFallback?2:1) && b.n.takeDiagnostics().isEmpty());
        CHECK(b.n.stage==Nav::Interrupted && !b.n.trusted(b.now));
        b.n.observe({2,0},.1,b.now-1,b.now);
        CHECK(!b.n.fresh(b.now));
        b.n.observe({3,0},.1,b.now+100,b.now+200);
        CHECK(b.n.fresh(b.now+200) && !b.n.headingValid(b.now+200));
        CHECK(b.n.displayed().x()==3 && b.n.corrected==0 && b.n.lastGood==b.now+100);
        b.n.tick(b.now+2100);
        CHECK(b.n.fresh(b.now+2100));
        CHECK(!b.n.fresh(b.now+3101));
        b.n.observe({4,0},.1,b.now+3500,b.now+4000);
        b.n.setDeviceContext("dog",false,false);
        b.n.interrupt("offline",b.now+4100);
        CHECK(!b.n.fresh(b.now+4100));
        b.n.setDeviceContext("dog",true,false);
        b.n.observe({5,0},.1,b.now+4050,b.now+4200);
        CHECK(!b.n.fresh(b.now+4200));
    }
    {
        Bench b(hz);
        b.send(b.seq+1,b.us+b.dt*1000,0,-32760);
        CHECK(b.n.stage==Nav::Interrupted && b.n.firstFault.contains("饱和"));
    }
    {
        Bench b(hz);
        b.until(1000); b.send(1,100);
        CHECK(b.n.stage==Nav::Interrupted);
    }
    {
        Bench b(hz,false); b.step(0,-1,2);
        CHECK(b.n.stage==Nav::Failed);
    }
    {
        Bench b(hz);
        b.step(0,-1,2); b.step(0,-1,2);
        CHECK(b.n.stage==Nav::Interrupted);
    }
    {
        Bench b(hz);
        b.until(1000);
        b.send(b.seq+1,b.us);
        CHECK(b.n.stage==Nav::Interrupted);
    }
    {
        Bench b(hz);
        b.until(1000);
        b.n.state.position.setX(std::numeric_limits<double>::quiet_NaN());
        b.step();
        CHECK(b.n.stage==Nav::Interrupted);
    }
    {
        Bench b(hz);
        b.n.tick(b.now+501);
        CHECK(!b.n.trusted(b.now+501));
        b.step(0,600);
        CHECK(!b.n.trusted(b.now));
        for(int i=b.dt;i<600;i+=b.dt) b.step(0,0);
        CHECK(b.n.trusted(b.now) && !b.n.recoveryLog.isEmpty());
        CHECK(b.n.history.back().input.ms-(b.n.history.end()-2)->input.ms==b.dt);
        if(Nav::autoFallback) {
            b.n.tick(b.now+2001);
            CHECK(b.n.stage==Nav::Running && b.n.waitingForImu());
            b.step(0,4000);
            for(int i=b.dt;i<4000;i+=b.dt) b.step(0,0);
            CHECK(b.n.stage==Nav::Running && b.n.trusted(b.now) && !b.n.waitingForImu());
            b.n.tick(b.now+10000);
            CHECK(b.n.stage==Nav::Running && b.n.waitingForImu());
        }
        b.n.tick(b.now+(Nav::autoFallback?10001:2001));
        CHECK(b.n.stage==Nav::Interrupted);
    }
}
void schedules(int hz) {
    // A failed first round cannot cancel a still-valid stationary prediction.
    {
        Bench b(hz);
        b.until(1000); b.n.markMissedRound(); b.step();
        CHECK(b.n.trusted(b.now) && b.n.headingValid(b.now));
        b.until(8000);
        CHECK(b.n.source==Nav::Estimate && b.n.trusted(b.now) && b.n.headingValid(b.now));
        b.until(10000);
        CHECK(b.n.trusted(b.now));
        b.step();
        CHECK(!b.n.trusted(b.now) && !b.n.headingValid(b.now));
        b.fix(4000); // Too old for the 5 s replay buffer.
        CHECK(!b.n.corrected && !b.n.pendingMs && !b.n.trusted(b.now));
    }
    // Slow scans, including a changed strategy and explicit missed rounds.
    for(bool failedRounds : {false,true}) {
        Bench b(hz);
        for(int t : {1000,7000,15000,21000,29000}) {
            if(failedRounds && t>1000) b.n.markMissedRound();
            b.until(t+100);
            b.n.observe({},.1,b.n.started+t,b.now,true);
            CHECK(b.n.corrected==b.n.started+t && b.n.headingValid(b.now));
        }
        b.n.setExpectedPeriodMs(1000,1);
        b.until(35100);
        b.n.observe({},.1,b.n.started+35000,b.now,true);
        CHECK(b.n.corrected==b.n.started+35000 && b.n.headingValid(b.now));
    }

    for(auto times : {QVector<int>{1000,7000,13000,19000},QVector<int>{1000,6800,13200,19200},
                      QVector<int>{1000,9000,17000,25000}}) {
        Bench b(hz); b.n.setExpectedPeriodMs(6000);
        for(int t:times) {
            b.fix(t);
            CHECK(b.n.corrected==b.n.started+t && b.n.headingValid(b.now));
        }
    }
    {
        Bench b(hz); b.n.setExpectedPeriodMs(6000);
        b.fix(1000); b.fix(13000);
        CHECK(b.n.corrected==b.n.started+1000 && b.n.source==Nav::Uwb);
        b.fix(13000,10); b.fix(12000,9);
        CHECK(b.n.pendingMs==b.n.started+13000 && b.n.displayed().x()==0);
        b.fix(19000);
        CHECK(b.n.corrected==b.n.started+19000 && !b.n.pendingMs);
        b.fix(25000);
        CHECK(b.n.corrected==b.n.started+25000);
    }
    {
        Bench b(hz); b.n.setExpectedPeriodMs(6000);
        b.fix(1000); b.fix(4000,10);
        CHECK(b.n.corrected==b.n.started+1000 && std::abs(b.n.displayed().x())<.01);
        b.fix(7000);
        CHECK(b.n.corrected==b.n.started+7000);
        b.fix(13000);
        CHECK(b.n.corrected==b.n.started+13000);
        b.fix(19000,10); b.fix(25000,10);
        CHECK(b.n.corrected==b.n.started+25000 && std::abs(b.n.displayed().x()-10)<.01);
    }
    {
        Bench b(hz); b.n.setExpectedPeriodMs(6000);
        b.fix(1000); b.fix(9100,.8); b.fix(15100,3.8);
        CHECK(b.n.corrected==b.n.started+1000 && b.n.pendingMs==b.n.started+15100);
        b.fix(21100,3.8);
        CHECK(b.n.corrected==b.n.started+21100);
    }
    {
        Bench b(hz); b.fix(1000); b.n.markMissedRound(); b.step();
        CHECK(b.n.corrected==b.n.started+1000 && b.n.trusted(b.now) && b.n.headingValid(b.now));
        b.fix(2000,.399);
        CHECK(b.n.corrected==b.n.started+2000 && !b.n.pendingMs);
    }
    {
        Bench b(hz); b.fix(1000); b.n.markMissedRound(); b.fix(2000,.401);
        CHECK(b.n.corrected==b.n.started+1000 && b.n.pendingMs==b.n.started+2000);
        b.fix(3000,.401);
        CHECK(b.n.corrected==b.n.started+3000 && !b.n.pendingMs);
    }
    {
        Bench b(hz); b.fix(1000);
        b.fix(13000); b.fix(25000);
        CHECK(b.n.status(b.now).contains("间隔过长") && b.n.source==Nav::Uwb);
    }
    {
        Bench b(hz); b.n.setExpectedPeriodMs(6000);
        b.n.setPredictionLimitMs(3000);
        b.fix(1000); b.until(4100);
        // Expiry freezes the last trusted display. The raw measurement keeps
        // its own, earlier timestamp and cannot renew the prediction.
        CHECK(!b.n.trusted(b.now) && b.n.measuredMs==b.n.started+1000);
        CHECK(b.n.lastGood==b.n.started+4000 && b.n.source==Nav::Frozen);
        b.n.observe({},-.1,b.now,b.now);
        b.n.observe({},std::numeric_limits<double>::quiet_NaN(),b.now,b.now);
        CHECK(b.n.corrected==b.n.started+1000);
        b.n.observe({},.1,b.now+1,b.now+1);
        CHECK(b.n.corrected==b.n.started+1000);
        const auto queued=b.now+1;
        b.step();
        CHECK(b.n.pendingMs==queued && b.n.corrected==b.n.started+1000);
        b.fix(5100);
        CHECK(b.n.corrected==b.n.started+5100 && !b.n.pendingMs);
        b.n.setPredictionLimitMs(0); b.step();
        CHECK(b.n.source==Nav::Uwb && !b.n.headingValid(b.now));
        b.n.interrupt("offline",b.now);
        CHECK(!b.n.fresh(b.now));
    }
}
void delayedNavigation(int hz) {
    // A 940 ms UI stall matches the longest gap in the captured 100 Hz stream.
    // Device samples are intact. Keep the last displayed time until the burst catches up.
    {
        Bench b(hz);
        b.n.setExpectedPeriodMs(2000); // A 1690 ms interval is within the scheduled round.
        b.fix(1000); b.until(1800);
        const auto shown=b.n.lastGood;
        b.n.tick(b.now+500);
        CHECK(!b.n.waitingForImu() && b.n.headingValid(b.now+500));
        b.n.tick(b.now+501);
        CHECK(b.n.waitingForImu() && !b.n.headingValid(b.now+501) && b.n.lastGood==shown);
        b.step(0,940);
        CHECK(b.n.waitingForImu() && b.n.lastGood==shown && b.n.source==Nav::Frozen);
        b.n.debug=true;
        CHECK(!b.n.fresh(b.now));
        // An observation remains queued for more than 500 ms while the device timeline is behind.
        const auto obs=b.now-50;
        b.n.observe({},.1,obs,b.now,true);
        CHECK(b.n.corrected==b.n.started+1000);
        b.step(0,600);
        for(int elapsed=3*b.dt;elapsed<1540-200;elapsed+=b.dt) b.step(0,0);
        CHECK(b.n.waitingForImu() && !b.n.headingValid(b.now));
        b.step(0,0);
        CHECK(!b.n.waitingForImu() && b.n.headingValid(b.now));
        for(int elapsed=1540-200;elapsed<1540;elapsed+=b.dt) b.step(0,0);
        b.n.debug=false;
        CHECK(b.n.stage==Nav::Running && b.n.corrected==obs && b.n.lastGood==b.now);
        CHECK(b.n.headingValid(b.now) && b.n.trusted(b.now));
    }
    // A host pause and a device gap of the same length are distinct failures.
    for(const bool lostOnDevice : {false,true}) {
        Bench b(hz);
        b.fix(1000);
        const auto good=b.n.corrected;
        b.n.observe({},.1,b.now+1,b.now+1,true);
        if(lostOnDevice) {
            b.now+=940;
            b.send(b.seq+1,b.us+940000);
        } else {
            b.step(0,Nav::autoFallback?10001:2001);
        }
        CHECK(b.n.stage==Nav::Interrupted && !b.n.headingValid(b.now));
        b.step();
        b.n.observe({2,0},.1,b.now-100,b.now,true);
        CHECK(!b.n.fresh(b.now) && b.n.corrected==good && b.n.history.empty());
        b.n.observe({2,0},.1,b.now,b.now,true);
        CHECK(b.n.fresh(b.now) && b.n.source==Nav::Uwb && !b.n.headingValid(b.now));
        b.n.debug=true;
        CHECK(!b.n.fresh(b.now));
    }
    // Only scheduled measurements get extended replay. A rejected sample must not
    // consume the timestamp, reset the candidate or renew the prediction.
    {
        Bench b(hz);
        b.until(11000);
        const auto obs=b.n.started+1000;
        b.n.observe({},.1,obs-1,b.now,true);
        b.n.observe({},.1,obs,b.now,false);
        b.n.observe({},.1,b.now+1,b.now,true);
        CHECK(!b.n.corrected && !b.n.measuredMs && !b.n.pendingMs && !b.n.trusted(b.now));
        b.n.observe({},.1,obs,b.now,true);
        CHECK(b.n.corrected==obs && b.n.measuredMs==obs);
        b.step();
        CHECK(!b.n.trusted(b.now) && !b.n.headingValid(b.now));
        b.n.observe({9,0},.1,obs,b.now,true);
        CHECK(b.n.corrected==obs && !b.n.pendingMs && !b.n.trusted(b.now));
    }
    // A slow serial survey does not require a second fix if the observation
    // agrees closely with the prediction. The next isolated jump must stay out.
    {
        Bench b(hz);
        b.fix(1000);
        b.until(19500);
        const auto slow=b.n.started+13000;
        b.n.observe({.02,0},.1,slow,b.now,true);
        CHECK(b.n.corrected==slow && b.n.trusted(b.now) && b.n.headingValid(b.now));
        b.until(31000);
        const auto jump=b.n.started+25000;
        b.n.observe({0,8},.1,jump,b.now,true);
        CHECK(b.n.corrected==slow && b.n.pendingMs==jump && b.n.measuredMs==slow);
        CHECK(std::abs(b.n.displayed().y())<.1);
        b.n.observe({0,8},.1,jump,b.now,true);
        b.n.observe({0,8},.1,jump-1,b.now,true);
        CHECK(b.n.pendingMs==jump && b.n.corrected==slow);
        b.until(39500);
        b.n.observe({.02,0},.1,b.n.started+37000,b.now,true);
        CHECK(b.n.corrected==slow && b.n.pendingMs==b.n.started+37000);
        b.until(51500);
        b.n.observe({.02,0},.1,b.n.started+49000,b.now,true);
        CHECK(b.n.corrected==b.n.started+49000 && !b.n.pendingMs);
        CHECK(b.n.headingValid(b.now) && std::abs(b.n.displayed().y())<.1);
    }
    // An isolated skipped sample at rest must not disable stationary constraints forever.
    {
        Bench b(hz); b.n.debug=true;
        b.until(1000); b.step(5,-1,2);
        for(int i=0;i<8*hz;++i) b.step(5);
        CHECK(b.n.fresh(b.now) && std::abs(b.n.displayed().x())<.05);
    }
}
void motionAndExpiry(int hz) {
    // A sustained 0.08 m/s² start becomes a 0.16 m/s walk. Successive
    // UWB fixes are less than 25 cm apart, despite net travel of 1.92 m.
    {
        Bench b(hz);
        for(int t=b.dt;t<=14000;t+=b.dt) {
            b.step(t>1000 && t<=3000 ? 33 : 0);
            if(t%1000==0) {
                const double x=t<=1000 ? 0. : t==2000 ? .04 : .16*(t*.001-2);
                b.n.observe({x,0},.03,b.now,b.now,true);
                CHECK(b.n.corrected==b.now);
            }
        }
        CHECK(b.n.headingValid(b.now) && std::abs(b.n.displayed().x()-1.92)<.08);
        CHECK(std::abs(b.n.state.velocity.x()-.16)<.03);
        CHECK(std::abs(b.n.inertial.position.x()-1.92)<.1);
    }
    // A single outlier at rest must not remove the startup constraint forever.
    {
        Bench b(hz);
        b.until(1000); b.step(209); b.until(8500);
        CHECK(b.n.headingValid(b.now) && std::abs(b.n.displayed().x())<.02);
        CHECK(std::abs(b.n.inertial.position.x())<.02);
    }
    // The same UWB location is crossed in opposite directions. Force
    // re-acquisition after a large offset. The second fix arrives 3 s late.
    {
        Bench b(hz);
        for(int t=b.dt;t<=10000;t+=b.dt) {
            b.step(t>1000 && t<=2000 ? 418 : t>5000 && t<=6000 ? -835 : 0);
            if(t==4000) {
                b.n.observe({10.5,0},.1,b.now,b.now,true);
                CHECK(!b.n.corrected && b.n.pendingMs==b.now);
            }
        }
        b.n.observe({10.5,0},.1,b.n.started+7000,b.now,true);
        CHECK(b.n.corrected==b.n.started+7000 && !b.n.pendingMs);
        CHECK(std::abs(b.n.state.velocity.x()+1)<.06);
        CHECK(std::abs(b.n.state.position.x()-7.5)<.1);
        CHECK(std::abs(b.n.inertial.position.x()+.5)<.1);
    }
    // A trusted estimate later than the last fix must not rewind on expiry.
    {
        Bench b(hz); b.n.setPredictionLimitMs(3000);
        for(int t=b.dt;t<=7000;t+=b.dt) {
            b.step(t>1000 && t<=2000 ? 209 : 0);
            if(t==2000 || t==4000) b.n.observe({.5*(t*.001-1.5),0},.1,b.now,b.now,true);
        }
        CHECK(b.n.headingValid(b.now) && std::abs(b.n.displayed().x()-2.75)<.1);
        const auto before=b.n.displayed();
        const auto stamp=b.n.lastGood;
        b.until(9000);
        CHECK(!b.n.trusted(b.now) && !b.n.headingValid(b.now));
        CHECK(b.n.source==Nav::Frozen && b.n.displayed()==before && b.n.lastGood==stamp);
        CHECK(b.n.measuredMs==b.n.started+4000 && b.n.status(b.now).contains("推算时限"));
    }
}
void saturation(int hz) {
    if(!Nav::autoFallback) return;
    for(bool segmented:{false,true}) {
        Bench b(hz); b.n.segmented=segmented;
        b.step(100); b.step(32767); b.step(300);
        CHECK(b.n.stage==Nav::Running && !b.n.fallback() && b.n.recentRepair(b.now));
        auto repaired=(b.n.history.end()-2)->input;
        CHECK(repaired.gap && std::abs(repaired.force.z()-200*9.80665/4096)<.001);
        b.step(-32768); b.step(); b.step(32760);
        CHECK(b.n.stage==Nav::Interrupted && b.n.showHeldHeading(b.now));
        Bench c(hz); c.n.segmented=segmented; c.n.useUwb=false;
        c.step(); c.step(-32768); c.step(32767);
        CHECK(c.n.stage==Nav::Running && c.n.fallback() && c.n.wantsUwb());
        CHECK(!c.n.fresh(c.now) && c.n.showHeldHeading(c.now));
        c.until(2500);
        c.n.observe({1,1},.05,c.now-20,c.now,true,c.now-100);
        CHECK(c.n.fresh(c.now) && !c.n.showHeldHeading(c.now));
        c.until(3000);
        c.n.observe({1,1},.05,c.now-20,c.now,true,c.now-100);
        CHECK(!c.n.fallback() && c.n.stage==Nav::Running);
        Bench d(hz); d.n.segmented=segmented;
        d.step(); const auto yaw=d.n.heading();
        d.step(32760); d.step(32761); d.step(32762);
        CHECK(d.n.stage==Nav::Interrupted && d.n.showHeldHeading(d.now));
        CHECK(d.n.heldHeading()==yaw && !d.n.headingValid(d.now));
        CHECK(d.n.status(d.now).contains("频繁饱和"));
        d.n.observe({3,4},.1,d.now+10,d.now+20,true,d.now-1);
        CHECK(!d.n.fresh(d.now+20));
        d.n.observe({3,4},.1,d.now+100,d.now+120,true,d.now+1);
        CHECK(d.n.fresh(d.now+120) && !d.n.showHeldHeading(d.now+120));
        Bench e(hz); e.step(32767); e.step(0,-1,2);
        CHECK(e.n.stage==Nav::Interrupted && e.n.showHeldHeading(e.now));
        Bench f(hz); f.step(-32768); f.n.tick(f.now+501);
        CHECK(f.n.stage==Nav::Interrupted && f.n.showHeldHeading(f.now+501));
    }
    Bench wide(hz,false,false);
    for(int i=0;i<hz*5+12;++i) {
        wide.now+=wide.dt; wide.us+=wide.dt*1000;
        wide.n.sample({{"seq",qint64(++wide.seq)},{"time_us",QString::number(wide.us)},
            {"accel_range_g",16},{"ax",2048},{"ay",0},{"az",0},{"gx",0},{"gy",0},{"gz",0}},wide.now);
    }
    CHECK(wide.n.stage==Nav::Ready && std::abs(wide.n.gNorm-1)<.0001);
    wide.n.start({},90,wide.now);
    CHECK(wide.n.stage==Nav::Running);
    wide.step();
    CHECK(wide.n.stage==Nav::Interrupted && wide.n.reason.contains("量程"));
}
void straight(int hz) {
    {
        Bench b(hz); b.n.debug=true;
        for(int i=0;i<8*hz;++i) b.step(5);
        CHECK(b.n.headingValid(b.now) && b.n.fresh(b.now));
        CHECK(std::abs(b.n.displayed().x())<.05 && b.n.inertial.velocity.length()<.01);
    }
    Bench b(hz);
    for(int t=b.dt;t<=12100;t+=b.dt) {
        b.step(t<=1000?0:t<=1500?835:t<=6500?0:t<=7000?-835:0);
        if(t>=1100 && t%1000==100) {
            int s=t/1000;
            b.fix(s*1000,s==1?0:s>=7?5.5:s-1.25);
            CHECK(b.n.corrected==b.n.started+s*1000);
        }
        if(t==5000) {
            CHECK(std::abs(b.n.state.velocity.x()-1)<.1);
            CHECK(std::abs(b.n.inertial.velocity.x()-1)<.1);
        }
    }
    CHECK(std::abs(b.n.displayed().x()-5.5)<.1);
    b.n.debug=true;
    CHECK(std::abs(b.n.displayed().x()-5.5)<.1);
    std::cout << hz << " Hz straight final " << b.n.displayed().x() << " m\n";
}
}
int main() {
    for(int hz:{100,200}) { saturation(hz); estimatedStops(hz); }
    for(int hz:{100,200}) { imu(hz); schedules(hz); straight(hz); }
    for(int hz:{100,200}) { delayedNavigation(hz); motionAndExpiry(hz); }
    std::cout << checks << " checks, " << failed << " failures\n";
    return failed!=0;
}
