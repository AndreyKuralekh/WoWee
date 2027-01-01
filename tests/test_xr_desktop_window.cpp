#include "xr/xr_desktop_window.hpp"

#include <cassert>
#include <iostream>

using wowee::xr::DesktopRect;
using wowee::xr::desktopWindowRect;

int main() {
    constexpr auto tested = desktopWindowRect({0, 0, 1920, 1020}, 11, 45, 11, 11, 9);
    static_assert(tested && tested->w == 1600 && tested->h == 900 &&
                  tested->x == 160 && tested->y == 60);
    static_assert(!desktopWindowRect({0, 0, 0, 1080}, 0, 0, 0, 0, 6));
    static_assert(!desktopWindowRect({0, 0, 800, 80}, 8, 45, 8, 8, 6));
    for (DesktopRect work : {DesktopRect{-1920, -100, 1920, 1020},
                             DesktopRect{40, 80, 1365, 695},
                             DesktopRect{1920, 40, 3840, 2080},
                             DesktopRect{0, 0, 1080, 1850}}) {
        for (int top : {30, 45, 60}) {
            const int pad = top / 5;
            const auto r = desktopWindowRect(work, 12, top, 16, 10, pad);
            assert(r && r->w <= 1600 && r->h <= 900 && r->w * 9 == r->h * 16);
            assert(r->x == work.x + (work.w - r->w) / 2);
            assert(r->y == work.y + (work.h - r->h) / 2);
            assert(r->x - 12 >= work.x + pad && r->y - top >= work.y + pad);
            assert(r->x + r->w + 16 <= work.x + work.w - pad);
            assert(r->y + r->h + 10 <= work.y + work.h - pad);
        }
    }
    std::cout << "Centered client, work area, borders and fallback passed\n";
}
