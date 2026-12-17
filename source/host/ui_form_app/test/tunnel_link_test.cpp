#include "../src/TunnelLinkQuality.h"
#include <limits>
#include <cstdio>
int main()
{
    using namespace tunnel_link;
    const auto nan=std::numeric_limits<double>::quiet_NaN();
    if (validDistance(nan,0) || validDistance(0,0) || validDistance(1,-1) ||
        !validDistance(2,-1) || validDistance(1,nan)) return 1;
    const QVector<QPointF> points{{0,0},{0,2}};
    const QVector<QPointF> alternatives{{nan,1},{0,2},{0,3},{2,2}};
    if (!needsSupplement(points) || chooseBackup(points,alternatives)!=3 ||
        chooseBackup(points,alternatives.mid(0,3))!=-1 ||
        needsSupplement({{0,0},{0,2},{2,2}})) return 2;
    const QVector<int> ids{711,712,708,709,710,706};
    const auto next=nextOrder(ids,ids.mid(0,4),{711,712});
    if (next!=QVector<int>{711,712,710,706,708,709} || supplementsPerRound!=2) return 3;
    std::puts("Backup links: failed, duplicate, height and collinear cases passed.");
}
