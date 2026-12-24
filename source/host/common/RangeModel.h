#pragma once
#include "DistanceProfile.h"
#include <sstream>
#include <iomanip>
#include <locale>
#include <limits>

namespace distance_profile {
using Knots=std::map<double,double>; // raw metres -> correction in metres
struct Model {
    int mode=0; // interpolation, linear distance, logarithmic correction
    bool extend=false, varyA=false, varyB=false;
    double a=1,b=0,a0=1,b0=0,loA=1,hiA=1,loB=0,hiB=0;
    double basis(double x)const {return mode==2 ? std::log(x) : x;}
    double correction(const Knots& k,double x)const {
        if(k.empty() || !(x>0)) return std::numeric_limits<double>::quiet_NaN();
        if(!extend) x=std::clamp(x,k.begin()->first,k.rbegin()->first);
        if(mode) return (a-(mode==1))*basis(x)+b;
        if(k.size()==1) return k.begin()->second;
        auto right=k.lower_bound(x);
        if(right==k.end()) --right;
        else if(right==k.begin()) ++right;
        auto left=std::prev(right);
        return left->second+(x-left->first)*(right->second-left->second)/(right->first-left->first);
    }
    bool valid()const {
        for(double v:{a,b,a0,b0,loA,hiA,loB,hiB}) if(!std::isfinite(v)) return false;
        return mode>=0 && mode<=2 && (mode!=1 || loA>0) &&
            loA<=a && a<=hiA && loA<=a0 && a0<=hiA &&
            loB<=b && b<=hiB && loB<=b0 && b0<=hiB;
    }
    std::string encode()const {
        std::ostringstream s; s.imbue(std::locale::classic());
        s<<std::setprecision(17)<<mode<<' '<<extend<<' '<<varyA<<' '<<varyB
         <<' '<<a<<' '<<b<<' '<<a0<<' '<<b0<<' '<<loA<<' '<<hiA<<' '<<loB<<' '<<hiB;
        return s.str();
    }
    static Model decode(const std::string& str){
        Model m;
        if(str.empty()) return m;
        std::istringstream s(str); s.imbue(std::locale::classic());
        if(!(s>>m.mode>>m.extend>>m.varyA>>m.varyB>>m.a>>m.b>>m.a0>>m.b0>>m.loA>>m.hiA>>m.loB>>m.hiB)
           || !s.eof() || !m.valid()) throw std::invalid_argument("invalid range model");
        return m;
    }
    bool fit(const Knots& k) {
        if(!mode) return !k.empty() && (!extend || k.size()>1);
        if(k.size()<2 || !(k.begin()->first>0)) return false;
        // IRLS with a robust scale in metres. Give each distance one vote.
        std::map<double,double> weights;
        for(auto p:k) weights[p.first]=1;
        for(int step=0;step<24;++step){
            double sw=0,sx=0,sy=0;
            for(auto [x,y]:k){
                double w=weights[x]; sw+=w; sx+=w*basis(x); sy+=w*y;
            }
            double xx=0,xy=0;
            for(auto [x,y]:k){
                double t=basis(x)-sx/sw;
                xx+=weights[x]*t*t; xy+=weights[x]*t*(y-sy/sw);
            }
            if(xx<1e-12) return false;
            double slope=xy/xx,intercept=(sy-slope*sx)/sw;
            a=slope+(mode==1); b=intercept;
            std::vector<double> errors;
            for(auto [x,y]:k) errors.push_back(std::abs(y-correction(k,x)));
            double threshold=std::max(0.001,1.345*1.4826*median(errors));
            int i=0;
            for(auto [x,y]:k) weights[x]=threshold/std::max(threshold,errors[i++]);
        }
        a0=a; b0=b;
        const double da=mode==1 ? 0.002 : 0.02;
        loA=mode==1?std::max(a/2,a-da):a-da; hiA=a+da;
        loB=b-0.05; hiB=b+0.05;
        return valid();
    }
};
}
