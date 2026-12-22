#include "xr/xr_body_capture.hpp"

#include "core/logger.hpp"
#include <nlohmann/json.hpp>
#include <chrono>
#include <cstdlib>

namespace wowee::xr {
namespace {
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
constexpr int64_t kHighAfterUs = 25'000'000;

template<class Fn>
Fn function(XrInstance instance, const char* name) {
    PFN_xrVoidFunction p = nullptr;
    if (XR_FAILED(xrGetInstanceProcAddr(instance, name, &p))) return nullptr;
    return reinterpret_cast<Fn>(p);
}

Json joint(const XrPosef& pose, XrSpaceLocationFlags flags) {
    Json row = {{"flags", flags}};
    if (flags & XR_SPACE_LOCATION_POSITION_VALID_BIT) {
        const auto& p = pose.position;
        row["p"] = {p.x, p.y, p.z};
    }
    if (flags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) {
        const auto& q = pose.orientation;
        row["q"] = {q.x, q.y, q.z, q.w};
    }
    return row;
}

// The runtime writes the full default set. Persist only torso and arm landmarks.
constexpr XrBodyJointFB kLandmarks[] = {
    XR_BODY_JOINT_CHEST_FB, XR_BODY_JOINT_HEAD_FB,
    XR_BODY_JOINT_LEFT_SHOULDER_FB, XR_BODY_JOINT_LEFT_SCAPULA_FB,
    XR_BODY_JOINT_LEFT_ARM_UPPER_FB, XR_BODY_JOINT_LEFT_ARM_LOWER_FB,
    XR_BODY_JOINT_LEFT_HAND_WRIST_TWIST_FB, XR_BODY_JOINT_LEFT_HAND_WRIST_FB,
    XR_BODY_JOINT_RIGHT_SHOULDER_FB, XR_BODY_JOINT_RIGHT_SCAPULA_FB,
    XR_BODY_JOINT_RIGHT_ARM_UPPER_FB, XR_BODY_JOINT_RIGHT_ARM_LOWER_FB,
    XR_BODY_JOINT_RIGHT_HAND_WRIST_TWIST_FB, XR_BODY_JOINT_RIGHT_HAND_WRIST_FB
};
} // namespace

bool BodyCapture::requested() {
    const char* path = std::getenv("WOWEE_VR_BODY_CAPTURE");
    const char* wrist = std::getenv("WOWEE_VR_WRIST_CAPTURE");
    return path && *path && wrist && *wrist;
}

void BodyCapture::open(XrInstance instance, XrSystemId system, XrSession session,
                       bool extension, bool fidelity, bool fake) {
    if (!requested()) return;
    LOG_INFO("VR body capture: requested, extension=", extension, ", fidelity extension=", fidelity,
             ", fake=", fake);
    file_ = std::fopen(std::getenv("WOWEE_VR_BODY_CAPTURE"), "wbx");
    if (!file_) {
        LOG_WARNING("VR body capture: cannot create a new file");
        return;
    }
    Json header = {{"version",1}, {"event","start"}, {"space","LOCAL"}, {"fake",fake},
                   {"extension",extension}, {"fidelityExtension",fidelity}, {"highAfterUs",kHighAfterUs}};
    auto start = [&]() -> const char* {
        if (fake) return "fake";
        if (!extension) return "extension-unavailable";
        XrSystemPropertiesBodyTrackingFidelityMETA quality{};
        quality.type = XR_TYPE_SYSTEM_PROPERTIES_BODY_TRACKING_FIDELITY_META;
        XrSystemBodyTrackingPropertiesFB body{};
        body.type = XR_TYPE_SYSTEM_BODY_TRACKING_PROPERTIES_FB;
        body.next = fidelity ? &quality : nullptr;
        XrSystemProperties properties{};
        properties.type = XR_TYPE_SYSTEM_PROPERTIES;
        properties.next = &body;
        XrResult result = xrGetSystemProperties(instance, system, &properties);
        if (XR_FAILED(result) && fidelity) {
            body.next = nullptr;
            result = xrGetSystemProperties(instance, system, &properties);
        }
        header["propertiesResult"] = static_cast<int>(result);
        if (XR_FAILED(result)) return "properties-error";
        header["supported"] = body.supportsBodyTracking == XR_TRUE;
        if (!body.supportsBodyTracking) return "system-unsupported";
        fidelity_ = body.next && quality.supportsBodyTrackingFidelity == XR_TRUE;
        header["fidelitySupported"] = fidelity_;
        const auto create = function<PFN_xrCreateBodyTrackerFB>(instance, "xrCreateBodyTrackerFB");
        destroy_ = function<PFN_xrDestroyBodyTrackerFB>(instance, "xrDestroyBodyTrackerFB");
        locate_ = function<PFN_xrLocateBodyJointsFB>(instance, "xrLocateBodyJointsFB");
        if (!create || !destroy_ || !locate_) return "functions-unavailable";
        if (fidelity_) request_ = function<PFN_xrRequestBodyTrackingFidelityMETA>(
            instance, "xrRequestBodyTrackingFidelityMETA");
        XrBodyTrackerCreateInfoFB info{};
        info.type = XR_TYPE_BODY_TRACKER_CREATE_INFO_FB;
        info.bodyJointSet = XR_BODY_JOINT_SET_DEFAULT_FB;
        XrBodyTrackerFB tracker = XR_NULL_HANDLE;
        result = create(session, &info, &tracker);
        header["createResult"] = static_cast<int>(result);
        if (XR_FAILED(result) || tracker == XR_NULL_HANDLE) return "create-failed";
        tracker_ = tracker;
        return "ready";
    };
    const char* status = start();
    header["status"] = status;
    header["canRequestHigh"] = request_ != nullptr && tracker_ != XR_NULL_HANDLE;
    LOG_INFO("VR body capture: ", status, ", fidelity control=", request_ != nullptr);
    write(header.dump(), true);
}

void BodyCapture::sample(int64_t elapsedUs, XrSpace space, XrTime displayTime, const XrPosef* head,
                         const std::array<BodyWrist, 2>& wrists) {
    if (!file_ || elapsedUs < 0) return; // no poses before the first in-world wrist sample
    if (elapsedUs >= 120'000'000 || frames_ >= 18000) return close();
    Json row = {{"event","frame"}, {"us",elapsedUs}, {"displayTime",displayTime}, {"active",false}};
    if (tracker_ && request_ && !highAttempted_ && elapsedUs >= kHighAfterUs) {
        highAttempted_ = true;
        const auto result = request_(tracker_, XR_BODY_TRACKING_FIDELITY_HIGH_META);
        row["highResult"] = static_cast<int>(result);
        LOG_INFO("VR body capture: HIGH request result=", static_cast<int>(result));
    }
    row["highRequested"] = highAttempted_;
    if (head) row["view"] = joint(*head, XR_SPACE_LOCATION_POSITION_VALID_BIT |
                                        XR_SPACE_LOCATION_ORIENTATION_VALID_BIT);
    for (int i = 0; i < 2; ++i) {
        const auto& wrist = wrists[i];
        Json value = wrist.joint ? joint(wrist.joint->pose, wrist.joint->locationFlags) : Json::object();
        value["source"] = wrist.source;
        row[i ? "right" : "left"] = std::move(value);
    }
    bool active = false;
    if (tracker_) {
        std::array<XrBodyJointLocationFB, XR_BODY_JOINT_COUNT_FB> joints{};
        XrBodyJointsLocateInfoFB info{};
        info.type = XR_TYPE_BODY_JOINTS_LOCATE_INFO_FB;
        info.baseSpace = space;
        info.time = displayTime;
        XrBodyTrackingFidelityStatusMETA status{};
        status.type = XR_TYPE_BODY_TRACKING_FIDELITY_STATUS_META;
        XrBodyJointLocationsFB out{};
        out.type = XR_TYPE_BODY_JOINT_LOCATIONS_FB;
        out.next = fidelity_ ? &status : nullptr;
        out.jointCount = XR_BODY_JOINT_COUNT_FB;
        out.jointLocations = joints.data();
        const auto before = Clock::now();
        const XrResult result = locate_(tracker_, &info, &out);
        row["locateUs"] = std::chrono::duration<double, std::micro>(Clock::now()-before).count();
        row["result"] = static_cast<int>(result);
        if (XR_SUCCEEDED(result)) {
            if (fidelity_) row["fidelity"] = static_cast<int>(status.fidelity);
            active = out.isActive == XR_TRUE && out.jointCount == joints.size();
            if (active) {
                row["active"] = true;
                row["confidence"] = out.confidence;
                row["sampleTime"] = out.time;
                row["skeletonChanges"] = out.skeletonChangedCount;
                auto& values = row["joints"];
                for (auto id : kLandmarks) {
                    const auto& at = joints[id];
                    values[std::to_string(static_cast<int>(id))] = joint(at.pose, at.locationFlags);
                }
                ++activeFrames_;
            }
        } else if (fidelity_ && result == XR_ERROR_VALIDATION_FAILURE) {
            // A runtime can expose fidelity yet reject its optional output chain.
            fidelity_ = false;
            request_ = nullptr;
            LOG_WARNING("VR body capture: retrying without fidelity status next frame");
        }
    }
    const bool changed = active != active_;
    if (changed || frames_ == 0) {
        active_ = active;
        LOG_INFO("VR body capture: active=", active, ", us=", elapsedUs);
    }
    ++frames_;
    write(row.dump(), changed || frames_ == 1 || frames_ % 30 == 0 || row.contains("highResult"));
}

void BodyCapture::write(const std::string& line, bool flush) {
    if (std::fwrite(line.data(), 1, line.size(), file_) != line.size() ||
        std::fputc('\n', file_) == EOF || (flush && std::fflush(file_) != 0)) {
        LOG_WARNING("VR body capture: write failed");
        close();
    }
}

void BodyCapture::close() {
    if (tracker_) destroy_(tracker_);
    if (file_) {
        std::fclose(file_);
        LOG_INFO("VR body capture: stopped, active frames ", activeFrames_, "/", frames_);
    }
    *this = BodyCapture{};
}
} // namespace wowee::xr
