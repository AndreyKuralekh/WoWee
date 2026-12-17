#pragma once

#include <cstdint>

namespace wowee::xr {

// Written by the XR and Vulkan calls on the main thread. Read and reset at
// the application frame boundary, independent of the XR one-second report.
struct FrameWaits {
    double slot = 0, acquire = 0, present = 0, wait = 0, images = 0, release = 0, end = 0;
    unsigned submissions = 0;
    uint64_t lastId = 0;
};
inline thread_local FrameWaits frameWaits;
inline thread_local bool trackFrameWaits = false;

} // namespace wowee::xr
