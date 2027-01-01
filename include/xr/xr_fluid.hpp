#pragma once
#include <glm/glm.hpp>
#include <algorithm>
#include <array>
#include <vector>

namespace wowee::xr::fluid {
using Face = std::array<glm::vec3,3>;

// A convex vessel with consistently outward-facing triangles. Clip in object
// space. Taking the volume origin on the cut means the lid contributes zero.
template<class Wall, class Edge>
float clip(const std::vector<Face>& hull, glm::vec3 up, float level, Wall wall, Edge edge) {
    const glm::vec3 origin = up * level;
    float sum = 0;
    for (const Face& f : hull) {
        glm::vec3 poly[4], enter{}, exit{};
        int count = 0, cuts = 0;
        auto a = f[2];
        float da = glm::dot(up,a)-level;
        for (auto b : f) {
            const float db = glm::dot(up,b)-level;
            if ((da<0)!=(db<0)) {
                const auto hit = a+(b-a)*(da/(da-db));
                (da<0 ? exit : enter) = hit;
                poly[count++] = hit;
                ++cuts;
            }
            if (db<0) poly[count++] = b;
            a=b;
            da=db;
        }
        if (cuts==2) edge(enter,exit);
        for (int j=2;j<count;++j) {
            const auto normal = glm::cross(poly[j-1]-poly[0],poly[j]-poly[0]);
            sum += glm::dot(poly[0]-origin,normal);
            wall(poly[0],poly[j-1],poly[j],normal);
        }
    }
    return sum/6.f;
}

inline float volume(const std::vector<Face>& hull, glm::vec3 up, float level) {
    return clip(hull,up,level,[](auto...){},[](auto...){});
}

template<class Emit>
float surface(const std::vector<Face>& hull, glm::vec3 up, float fraction, Emit emit) {
    if (fraction<=0 || hull.empty()) return 0;
    float lo=1.f, hi=-1.f;
    for (const auto& f : hull) for (auto p : f) {
        float h=glm::dot(up,p);
        lo=std::min(lo,h);
        hi=std::max(hi,h);
    }
    const float target=volume(hull,up,hi+.001f)*fraction;
    for (int i=0;i<14;++i) {
        const float mid=(lo+hi)*.5f;
        if (volume(hull,up,mid)<target) lo=mid;
        else hi=mid;
    }
    const float level=(lo+hi)*.5f;
    // Fan from the first intersection. Convexity keeps the cap inside.
    glm::vec3 anchor{};
    bool first=true;
    clip(hull,up,level,[&](auto a,auto b,auto c,auto n){
        if (glm::dot(n,n)>1e-20f) emit(a,b,c,glm::normalize(n),false);
    },[&](auto a,auto b){
        if (first) { anchor=a; first=false; }
        if (glm::dot(glm::cross(a-anchor,b-anchor),up)>1e-11f)
            emit(anchor,a,b,up,true);
    });
    return level;
}
} // namespace wowee::xr::fluid
