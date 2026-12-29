// Feed the indexed Elixir primitive of each generated GLB via check_flasks.py.
#include "xr/xr_fluid.hpp"
#include "xr/xr_belt.hpp"
#include <cassert>
#include <cmath>
#include <iostream>

using namespace wowee::xr;
int main() {
    BeltFit fit;
    assert(fit.remaining()==1.f);
    fit.confirmed=true;
    fit.drankAt=1000000000;
    for (int ms : {0,225,450,900}) {
        fit.last=fit.drankAt+ms*1000000LL;
        assert(fit.remaining()==(ms==0 ? 1.f : ms==225 ? .5f : 0.f));
    }
    fit.drop();
    assert(fit.remaining()==1.f);
    std::vector<fluid::Face> hull;
    fluid::Face face;
    while (std::cin >> face[0].x) {
        for (int i=1;i<9;++i) if (!(std::cin >> face[i/3][i%3])) return 2;
        hull.push_back(face);
    }
    if (hull.empty()) return 2;
    const float capacity=fluid::volume(hull,{0,1,0},.12f);
    assert(capacity>0);
    float worst=0;
    int runs=0;
    for (int i=0;i<=90;++i) {
        float a=glm::radians(float(i*2));
        const glm::vec3 up(std::sin(a)*std::cos(2*a),std::cos(a),std::sin(a)*std::sin(2*a));
        for (float fraction : {0.f,.01f,.2f,.37f,.74f,.95f}) {
            float v=0, minY=1,maxY=-1;
            glm::vec3 sum(0);
            int count=0, caps=0;
            const auto level=fluid::surface(hull,up,fraction,[&](auto p,auto q,auto r,auto normal,bool cap){
                auto area=glm::cross(q-p,r-p);
                assert(glm::dot(area,normal)>0);
                ++count;
                sum+=area;
                v+=glm::dot(p,area)/6.f;
                if (cap) {
                    ++caps;
                    for (auto x : {p,q,r}) {
                        minY=std::min(minY,glm::dot(x,up));
                        maxY=std::max(maxY,glm::dot(x,up));
                    }
                }
            });
            assert(count<=int(hull.size()*3));
            if (fraction>0) {
                assert(caps && std::abs(maxY-level)<1e-6f && std::abs(minY-level)<1e-6f);
                assert(glm::length(sum)<1e-7f);
            } else assert(!count);
            worst=std::max(worst,std::abs(v/capacity-fraction));
            ++runs;
        }
    }
    std::cout << runs << " slices, worst error as fraction of capacity " << worst << std::endl;
    return worst<.0003f ? 0 : 1;
}
