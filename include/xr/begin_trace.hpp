#pragma once

#include "xr/frame_trace.hpp"
#include "xr/frame_waits.hpp"

namespace wowee::xr {

#if defined(WOWEE_VR) && defined(_WIN32)
inline thread_local BeginTimeline currentBegin;
inline void startBeginTrace() {
    if (trackFrameWaits) currentBegin.start(traceNowMs(), traceThreadCycles());
}
inline void markBegin(BeginPart part) {
    if (trackFrameWaits) currentBegin.mark(part, traceNowMs(), traceThreadCycles());
}
inline void saveBeginTrace() {
    if (trace.id) trace.beginParts = currentBegin;
}
#else
inline void startBeginTrace() {}
inline void markBegin(BeginPart) {}
inline void saveBeginTrace() {}
#endif

} // namespace wowee::xr
