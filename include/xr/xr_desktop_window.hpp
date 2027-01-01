#pragma once

#include <algorithm>
#include <optional>

namespace wowee::core { class Window; }

namespace wowee::xr {

struct DesktopRect {
    int x, y, w, h;
};

// SDL positions the client area, not the outer frame. Keep the decorations
// inside this monitor's work area even for asymmetric borders and negative
// desktop coordinates. All inputs are SDL screen coordinates.
constexpr std::optional<DesktopRect> desktopWindowRect(
    DesktopRect work, int left, int top, int right, int bottom, int padding) {
    if (work.w <= 0 || work.h <= 0 || padding < 0) return std::nullopt;
    const int mx = std::max(work.w / 24, std::max(left, right) + padding);
    const int my = std::max(work.h / 24, std::max(top, bottom) + padding);
    const int units = std::min({100, (work.w - 2 * mx) / 16, (work.h - 2 * my) / 9});
    if (units < 1) return std::nullopt;
    const int w = 16 * units, h = 9 * units;
    return DesktopRect{work.x + (work.w - w) / 2, work.y + (work.h - h) / 2, w, h};
}

// True only for a live XR session or simulator using the temporary display mode.
bool applyDesktopWindow(core::Window& window);

} // namespace wowee::xr
