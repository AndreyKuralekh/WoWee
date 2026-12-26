// Standalone C++20 geometry test. Only GLM and the client headers are needed.
#include "xr/xr_action_rows.hpp"
#include <cassert>
#include <iostream>

int main() {
    using wowee::xr::ActionRows;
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
        buttons[4] = buttons[5] = {};
        const auto sparse = ActionRows::arrange(bar, buttons, false);
        assert(sparse.active && sparse.row[1].source == b.source);
        buttons[6] = {};
        assert(ActionRows::arrange(bar, buttons, false).row[1].offset == b.offset);
        for (int i = 7; i < 12; ++i) buttons[i] = {};
        assert(!ActionRows::arrange(bar, buttons, false).active);
    }
    std::cout << "Two-row centres, gap, paging area and fallback passed at four scales\n";
}
