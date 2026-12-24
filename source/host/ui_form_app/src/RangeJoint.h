#pragma once
#include "TunnelRoute.h"
#include "../../common/RangeModel.h"
namespace range_joint {
using namespace distance_profile;
struct Edge {QString a,b; double raw;};
using Points=QMap<QString,QPointF>;
struct Input {
    Points points;
    QMap<QString,double> heights;
    QSet<QString> controls;
    QVector<Edge> edges;
    tunnel_forced::Config forced;
    tunnel_route::Config route;
    tunnel_geometry::Section section;
    QMap<QString,int> sides;
    Knots knots;
    Model model;
    double limit=0.5;
};
struct Fit {
    Points points;
    Model model;
    double rms=0,maximum=0,cal=0,cost=0;
    QVector<double> errors;
    QString issue,note;
    bool ok()const {return issue.isEmpty() && !points.isEmpty();}
};
struct Comparison {Fit fixed,joint;};
Comparison solve(const Input& in);
}
