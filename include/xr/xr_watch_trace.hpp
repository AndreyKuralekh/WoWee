#pragma once

#include "xr/xr_wrist_map.hpp"
#include "core/logger.hpp"
#include <openxr/openxr.h>
#include <chrono>
#include <cstdio>

namespace wowee::xr {

// Separate buffered per-frame diagnostics, without changing the IK capture
// rate or writing joint data to the ordinary client log.
struct WatchTrace {
    using Clock = std::chrono::steady_clock;
    FILE* file = nullptr;
    bool attempted = false;
    unsigned frames = 0;
    Clock::time_point start{};
    XrPosef aim{};
    bool aimed = false;

    ~WatchTrace() { if (file) std::fclose(file); }

    void begin(bool active, XrSpace hand, XrSpace local, XrTime time) {
        if (!attempted && active) {
            attempted = true;
            const char* path = std::getenv("WOWEE_VR_WRIST_MOTION");
            if (path && *path && std::getenv("WOWEE_VR_WRIST_CAPTURE")) {
                file = std::fopen(path, "wbx");
                if (!file) { LOG_WARNING("VR wrist motion: cannot create new trace"); return; }
                start = Clock::now();
                std::fputs("frame,ms,display_ns,period_ns,end_ms,submitted,mode,active,strip,visible,tracked,derived,"
                           "x,y,w,h,head_x,head_y,head_z,head_qx,head_qy,head_qz,head_qw,"
                           "aim_valid,aim_x,aim_y,aim_z,aim_qx,aim_qy,aim_qz,aim_qw,"
                           "wrist_x,wrist_y,wrist_z,wrist_qx,wrist_qy,wrist_qz,wrist_qw,"
                           "elbow_x,elbow_y,elbow_z,panel_x,panel_y,panel_z,panel_qx,panel_qy,panel_qz,panel_qw,ik_sample_ns,ik_age_ms,filtered,stage,wrist_sample_ns,anchor_ns,synced,late_weight,late_mm,late_deg,aim_side,hover",file);
                if (meridianM1())
                    std::fputs(",m1_deg,hub_l_px,hub_r_px,world_l_px,world_r_px",file);
                std::fputc('\n',file);
                LOG_INFO("VR wrist motion: started ", watchLabel());
            }
        }
        if (!file) return;
        if (Clock::now()-start > std::chrono::seconds(300)) {
            std::fclose(file);
            file = nullptr;
            return;
        }
        XrSpaceLocation location{};
        location.type = XR_TYPE_SPACE_LOCATION;
        constexpr auto valid = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
        aimed = hand && local && time && XR_SUCCEEDED(xrLocateSpace(hand,local,time,&location)) &&
                (location.locationFlags & valid) == valid;
        aim = aimed ? location.pose : XrPosef{};
    }

    void write(XrTime time, XrDuration period, double elapsed, bool submitted, bool active, bool strip,
               bool visible, bool tracked, const glm::vec4& crop, const XrPosef& head, const glm::mat4& wrist,
               const glm::vec3& segment, const WatchPose& face, int side, int64_t sampleNs,
               bool filtered, const char* stage, int64_t wristNs, const WatchAnchor& anchor, const LateWrist& late, WristLayout::Hit hover, const WristState& state) {
        if (!file) return;
        const auto w = glm::quat_cast(glm::mat3(wrist));
        const auto x = side ? face.along : -face.along;
        const auto q = tracked ? glm::quat_cast(glm::mat3(x,glm::cross(face.back,x),face.back)) : glm::quat(1,0,0,0);
        const double ms = std::chrono::duration<double,std::milli>(Clock::now()-start).count();
        std::fprintf(file,"%u,%.3f,%lld,%lld,%.3f,%d,%s,%d,%d,%d,%d,%d,"
                     "%.3f,%.3f,%.3f,%.3f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,"
                     "%d,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,"
                     "%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,"
                     "%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%lld,%.3f,%d,%s,%lld,%lld,%d,%.5f,%.4f,%.4f,%d,%d",
                     ++frames,ms,static_cast<long long>(time),static_cast<long long>(period),elapsed,submitted,
                     watchLabel(),active,strip,visible,tracked,face.derived,
                     crop.x,crop.y,crop.z,crop.w,head.position.x,head.position.y,head.position.z,
                     head.orientation.x,head.orientation.y,head.orientation.z,head.orientation.w,
                     aimed,aim.position.x,aim.position.y,aim.position.z,
                     aim.orientation.x,aim.orientation.y,aim.orientation.z,aim.orientation.w,
                     wrist[3].x,wrist[3].y,wrist[3].z,w.x,w.y,w.z,w.w,
                     segment.x,segment.y,segment.z,face.centre.x,face.centre.y,face.centre.z,q.x,q.y,q.z,q.w,
                     static_cast<long long>(sampleNs), sampleNs > 0 && time >= sampleNs ?
                         double(time - sampleNs) / 1e6 : -1.0, filtered, stage,
                     static_cast<long long>(wristNs), static_cast<long long>(anchor.ns), anchor.synced,
                     late.weight,late.mm,late.degrees,
                     aimed ? (watchMode() == WatchMode::B4 ? 1-side : side) : -1,
                     static_cast<int>(hover));
        if (meridianM1()) {
            const auto& eyes = state.projections;
            const float degrees = glm::degrees(2.f*std::asin(.5f*state.stability.correction));
            std::fprintf(file,",%.5f,%.5f,%.5f,%.5f,%.5f",degrees,eyes[0].delta,eyes[1].delta,
                         eyes[0].worldDelta,eyes[1].worldDelta);
        }
        std::fputc('\n',file);
        if (frames==1 || frames%60==0) std::fflush(file);
    }
};

} // namespace wowee::xr
