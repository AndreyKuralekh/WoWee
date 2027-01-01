// Standalone C++20 geometry test. Only GLM and the client headers are needed.
#include "xr/xr_action_rows.hpp"
#include "xr/xr_wrist_anchor.hpp"
#include <cassert>
#include <iostream>

int main(int argc, char** argv) {
    using namespace wowee::xr;
    assert(useTwoRows("", combat::useSingleTarget("", "")));
    assert(useTwoRows("2", combat::useSingleTarget("single", "C")));
    assert(!useTwoRows("1", true));
    assert(!useTwoRows("0", true));
    assert(!useTwoRows("invalid", true));
    assert(!useTwoRows("", combat::useSingleTarget("0", "C")));
    for (const auto* hud : {"A", "B", "0"}) {
        assert(!useTwoRows("", combat::useSingleTarget("", hud)));
        assert(!useTwoRows("2", combat::useSingleTarget("single", hud)));
    }
    const glm::vec3 x(1,0,0), y(0,1,0), z(0,0,1);
    for (bool right : {false, true}) {
        const auto old = actionPanelTilt(false, right);
        const auto turn = actionPanelTilt(true, right);
        assert(glm::distance(turn * x, old * (right ? -y : y)) < 1e-5f);
        assert(glm::distance(turn * z, old * z) < 1e-5f);
    }
    LeftRails rails;
    WatchAnchor anchor{glm::mat4(1), 1, false};
    anchor.joint[3] = glm::vec4(-.16f, -.30f, -.36f, 1);
    assert(!rails.place(anchor,z));
    anchor.synced = true;
    assert(rails.place(anchor,y));
    assert(glm::distance(rails.sheet.back,-z) < 1e-5f);
    assert(!rails.place(anchor,-z));
    if (argc == 2 && std::string_view(argv[1]) == "--left-rails") {
        glm::vec3 axis{};
        while (std::cin >> axis.x >> axis.y >> axis.z) {
            if (!rails.place(anchor,axis)) return 2;
            const auto& s = rails.sheet;
            assert(glm::determinant(glm::mat3(rails.model)) > .999f);
            assert(glm::distance(s.centre, glm::vec3(rails.model*glm::vec4(0,.064f,0,1))) < 1e-6f);
            const auto old = watchPose(anchor.joint, {}, false);
            std::cout << glm::distance(s.centre,old.centre) * 1000.f << '\n';
        }
        return 0;
    }
    assert(!rails.place(anchor,glm::vec3(0)));
    for (float scale : {0.75f, 1.0f, 1.5f, 2.0f}) {
        // Stock 12-button bar, with the page controls to its right.
        const auto bar = glm::vec4(100, 120, 548, 44) * scale;
        std::array<glm::vec4, 12> buttons{};
        for (int i = 0; i < 12; ++i)
            buttons[i] = glm::vec4(104 + i * 42, 124, 36, 36) * scale;
        const auto layout = ActionRows::arrange(bar, buttons, false);
        const auto& a = layout.row[0];
        const auto& b = layout.row[1];
        assert(layout.active && a.offset.y > b.offset.y);
        assert(std::abs(a.size.x + b.size.x - ActionRows::kWidth) < 1e-6f);
        assert(std::abs(a.offset.y - b.offset.y - a.size.y - ActionRows::kGap) < 1e-6f);
        assert(a.source.x + a.source.z == b.source.x);
        assert(b.source.x + b.source.z == bar.x + bar.z);
        for (int col = 0; col < 6; ++col) {
            const float x = (col - 2.5f) * 42 * scale * ActionRows::kWidth / bar.z;
            for (int row = 0; row < 2; ++row) {
                const auto& r = layout.row[row];
                const auto& box = buttons[6 * row + col];
                // Map physical positions on the raised wrist into source pixels.
                const auto uv = (glm::vec2(x, r.offset.y) - r.offset) / r.size + 0.5f;
                const auto pixel = r.point(uv);
                assert(uv.x > 0 && uv.x < 1);
                // Aim at each icon from both eye positions. Start from the
                // GLB axes, recover UV from the displayed row, then hit the widget.
                for (float bend : {-1.f,-.5f,0.f,.5f,1.f}) {
                    const glm::vec3 arm(std::sin(bend),0,std::cos(bend));
                    assert(rails.place(anchor,arm));
                    const auto& face = rails.sheet;
                    const auto across = -face.along;
                    const auto top = glm::cross(face.back,across);
                    const auto centre = face.centre + across*r.offset.x + top*r.offset.y;
                    assert(glm::determinant(glm::mat3(rails.model)) > .999f);
                    const glm::vec3 aim(rails.model * glm::vec4(x,.064f,-r.offset.y,1));
                    for (float eye : {-.032f,.032f}) {
                        const glm::vec3 start(eye,0,0);
                        const auto ray = glm::normalize(aim-start);
                        const auto delta = start-centre;
                        const auto hit = delta - ray*(glm::dot(delta,face.back)/glm::dot(ray,face.back));
                        const auto local = glm::vec2(glm::dot(hit,across),-glm::dot(hit,top));
                        assert(glm::distance(r.point(local/r.size+.5f),pixel)<.002f);
                    }
                }
                anchor.synced = false;
                assert(!rails.place(anchor,z) && !rails.sheet.derived);
                anchor.synced = true;
                assert(glm::distance(pixel, glm::vec2(box) + glm::vec2(box.z, box.w) * 0.5f) < 0.001f);
            }
        }
        assert(a.point({1, 0.5f}).x > buttons[5].x + buttons[5].z);
        assert(b.point({0, 0.5f}).x < buttons[6].x);
        assert(b.point({0.99f, 0.5f}).x > buttons[11].x + buttons[11].z);
        assert(!ActionRows::arrange(bar, buttons, true).active);
        auto malformed = buttons;
        malformed[9].y += scale * 40;
        assert(!ActionRows::arrange(bar, malformed, false).active);
        ActionGrid grid;
        grid.cells = buttons;
        grid.up = glm::vec4(602, 105, 32, 32) * scale;
        grid.down = glm::vec4(602, 125, 32, 32) * scale;
        const auto fixed = grid.bounds(200 * scale);
        const auto baseline = ActionRows::arrange(fixed, grid.cells, false);
        assert(baseline.active);
        // Cold start on an empty page, upper only, lower only, sparse, full and back.
        for (int mask : {0, 63, 4032, 4047, 4095, 0}) {
            ActionRects live{};
            for (int i = 0; i < 12; ++i)
                if (mask & (1 << i)) live[i] = buttons[i];
            const auto rows = ActionRows::arrange(grid.bounds(200 * scale), grid.cells, false);
            assert(rows.active);
            for (int i = 0; i < 12; ++i) {
                const auto& r = rows.row[i / 6];
                assert(r.source == baseline.row[i / 6].source && r.offset == baseline.row[i / 6].offset);
                const float u = 0.5f + ((i % 6 - 2.5f) * rows.pitchMetres - r.offset.x) / r.size.x;
                const auto point = r.point({u, 0.5f});
                assert(actionAt(grid.cells, point) == i);
                assert(actionAt(live, point) == ((mask & (1 << i)) ? i : -1));
                if (!(mask & (1 << i))) assert(std::string_view(grid.miss(point)) == "empty");
            }
            for (const auto arrow : {grid.up, grid.down}) {
                const auto centre = glm::vec2(arrow) + glm::vec2(arrow.z, arrow.w) * 0.5f;
                const auto& lower = rows.row[1].source;
                assert(centre.x > lower.x && centre.x < lower.x + lower.z);
                assert(centre.y > lower.y && centre.y < lower.y + lower.w);
                assert(actionAt(live, centre) < 0 && std::string_view(grid.miss(centre)) == "paging");
            }
            assert(std::string_view(grid.miss(glm::vec2(143,140)*scale)) == "gap");
        }
    }
    std::cout << "Wrist rotation, grip hits, sparse pages and paging controls passed at four scales\n";
}
