// Standalone C++20 geometry and precision test. No Vulkan device required.
#include "xr/xr_avatar.hpp"
#include <cassert>
#include <iostream>
#include <iomanip>

using namespace wowee::xr;

int main() {
    const glm::vec3 zero(0), up(0,0,1);
    const glm::mat4 identity(1);
    const glm::vec3 offset(.1f,.2f,.3f);
    const auto rotation = glm::rotate(identity,1.1f,up);
    auto item = avatarAttachment(glm::mat3(rotation),glm::translate(identity,offset),offset,identity,0);
    assert(glm::distance(glm::vec3(item[3]),glm::mat3(rotation)*(offset*2.f)) < 1e-6f);
    auto sheathed = avatarAttachment(glm::mat3(rotation),glm::translate(identity,offset),offset,identity,.08f);
    assert(std::abs(glm::length(glm::vec3(sheathed[3]-item[3]))-.08f) < 1e-6f);
    assert(sheathed[3].z == item[3].z);

    // Reuse the same recorded bone matrices in two synthetic eyes. Change yaw
    // across the sequence, but use exactly the same camera for both paths.
    auto projection = glm::perspectiveRH_ZO(glm::radians(96.f),1344.f/1440.f,.1f,400.f);
    projection[1][1] *= -1;
    const glm::vec2 extent(1344,1440);
    std::cout << std::setprecision(9);
    int ms,side;
    glm::vec3 pos,hand,socket;
    auto read = [](glm::vec3& v) { std::cin >> v.x >> v.y >> v.z; };
    while (std::cin >> ms >> side) {
        read(pos);
        read(hand);
        read(socket);
        glm::mat4 bone(1);
        for (int r=0;r<3;++r) for (int c=0;c<4;++c) std::cin >> bone[c][r];
        if (!std::cin) return 2;
        const auto turn = glm::mat3(glm::rotate(identity,float(ms)*.0003f,up));
        const auto root = glm::mat4(turn);
        const auto world = glm::translate(identity,pos)*root;
        const auto dir = turn*glm::normalize(glm::vec3(.7,0,-.7));
        const auto model = avatarAttachment(turn,bone,socket,identity,0);
        const auto worldItem = world*bone*glm::translate(identity,socket);
        for (int eye=0;eye<2;++eye) {
            const glm::vec3 rel = turn*glm::vec3(.06f,(eye ? -1 : 1)*.032f/.9144f,1.67f);
            auto view = glm::lookAtRH(zero,dir,up)*glm::translate(identity,-(pos+rel));
            auto test = [&](const char* tag, glm::mat4 m, glm::vec3 base, glm::vec3 point) {
                const auto e = avatarError(projection,view,m,base,rel,point,extent);
                if (e.local < 0) return;
                assert(e.local < .01 && std::isfinite(e.world));
                std::cout<<tag<<' '<<eye<<' '<<e.world<<' '<<e.local<<'\n';
            };
            test(side ? "right" : "left",world,zero,hand);
            if (side) test("socket",worldItem,glm::vec3(model[3]),zero);
        }
    }
}
