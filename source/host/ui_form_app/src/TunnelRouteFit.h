#pragma once
#include "TunnelRoute.h"

namespace tunnel_route {
using Sides=QMap<QString,int>;
// Live fits have no historical observations or advancing coordinates.
tunnel_network::NetworkPreview solveLive(tunnel_network::Measurement field,const Config& config,
    const Sides& sides);
void refine(tunnel_network::NetworkPreview& preview,const tunnel_network::Stations& stations,
    const QVector<tunnel_network::Range>& ranges,double limit,const tunnel_geometry::Section& base,
    const Config& config,const Sides& sides);
} // namespace tunnel_route
