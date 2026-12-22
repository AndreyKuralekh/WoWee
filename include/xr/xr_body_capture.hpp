#pragma once

#include <openxr/openxr.h>
#include <array>
#include <cstdint>
#include <cstdio>
#include <string>

namespace wowee::xr {

// Read-only snapshot of the hand inputs already located for this frame.
struct BodyWrist {
    const XrHandJointLocationEXT* joint = nullptr;
    const char* source = "missing";
};

// Optional sidecar for a wrist recording. Nothing here feeds the avatar.
class BodyCapture {
public:
    static bool requested();
    void open(XrInstance instance, XrSystemId system, XrSession session,
              bool extension, bool fidelity, bool fake);
    bool recording() const { return file_ != nullptr; }
    void sample(int64_t elapsedUs, XrSpace space, XrTime displayTime, const XrPosef* head,
                const std::array<BodyWrist, 2>& wrists);
    void close();

private:
    void write(const std::string& line, bool flush);
    std::FILE* file_ = nullptr;
    XrBodyTrackerFB tracker_ = XR_NULL_HANDLE;
    PFN_xrDestroyBodyTrackerFB destroy_ = nullptr;
    PFN_xrLocateBodyJointsFB locate_ = nullptr;
    PFN_xrRequestBodyTrackingFidelityMETA request_ = nullptr;
    bool fidelity_ = false;
    bool highAttempted_ = false;
    bool active_ = false;
    int frames_ = 0;
    int activeFrames_ = 0;
};

} // namespace wowee::xr
