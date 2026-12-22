// Standalone test: compile with xr_body_capture.cpp, without the OpenXR loader.
// Pass a fresh directory as the only argument. No headset or live tracking data.
#include "xr/xr_body_capture.hpp"
#include "core/logger.hpp"
#include <nlohmann/json.hpp>
#include <cassert>
#include <cstring>
#include <filesystem>
#include <fstream>

using namespace wowee::xr;
using Json = nlohmann::json;
namespace wowee::core {
Logger& Logger::getInstance() { static Logger logger; return logger; }
bool Logger::shouldLog(LogLevel) const { return false; }
void Logger::log(LogLevel, const std::string&) {}
}

namespace {
int requests, destroyed, calls;
bool unsupported, reject;
const auto handle = reinterpret_cast<XrBodyTrackerFB>(1);
const auto space = reinterpret_cast<XrSpace>(2);
XRAPI_ATTR XrResult XRAPI_CALL create(XrSession, const XrBodyTrackerCreateInfoFB* info, XrBodyTrackerFB* out) {
    assert(info->bodyJointSet == XR_BODY_JOINT_SET_DEFAULT_FB);
    *out = handle;
    return XR_SUCCESS;
}
XRAPI_ATTR XrResult XRAPI_CALL destroy(XrBodyTrackerFB tracker) {
    assert(tracker == handle);
    ++destroyed;
    return XR_SUCCESS;
}
XRAPI_ATTR XrResult XRAPI_CALL request(XrBodyTrackerFB tracker, XrBodyTrackingFidelityMETA mode) {
    assert(tracker == handle && mode == XR_BODY_TRACKING_FIDELITY_HIGH_META);
    ++requests;
    return reject ? XR_ERROR_FEATURE_UNSUPPORTED : XR_SUCCESS;
}
XRAPI_ATTR XrResult XRAPI_CALL locate(XrBodyTrackerFB tracker, const XrBodyJointsLocateInfoFB* info,
                                     XrBodyJointLocationsFB* out) {
    assert(tracker == handle && info->baseSpace == space && info->time == 1000 + calls);
    assert(out->jointCount == XR_BODY_JOINT_COUNT_FB);
    ++calls;
    if (calls == 3) return XR_ERROR_RUNTIME_FAILURE;
    out->isActive = calls != 2;
    out->confidence = 0.75f;
    out->skeletonChangedCount = 2;
    out->time = info->time - 3;
    if (out->next) {
        auto* status = static_cast<XrBodyTrackingFidelityStatusMETA*>(out->next);
        status->fidelity = requests && !reject ? XR_BODY_TRACKING_FIDELITY_HIGH_META
                                               : XR_BODY_TRACKING_FIDELITY_LOW_META;
    }
    auto& elbow = out->jointLocations[XR_BODY_JOINT_LEFT_ARM_LOWER_FB];
    elbow.locationFlags = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_POSITION_TRACKED_BIT;
    elbow.pose.position = {0.125f, 0.25f, 0.5f};
    return XR_SUCCESS;
}
void env(const char* name, const std::string& value) {
#ifdef _WIN32
    _putenv_s(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}
}

XRAPI_ATTR XrResult XRAPI_CALL xrGetSystemProperties(XrInstance, XrSystemId, XrSystemProperties* props) {
    auto* body = static_cast<XrSystemBodyTrackingPropertiesFB*>(props->next);
    body->supportsBodyTracking = !unsupported;
    if (body->next)
        static_cast<XrSystemPropertiesBodyTrackingFidelityMETA*>(body->next)->supportsBodyTrackingFidelity = XR_TRUE;
    return XR_SUCCESS;
}
XRAPI_ATTR XrResult XRAPI_CALL xrGetInstanceProcAddr(XrInstance, const char* name, PFN_xrVoidFunction* p) {
    if (!std::strcmp(name,"xrCreateBodyTrackerFB")) *p = reinterpret_cast<PFN_xrVoidFunction>(create);
    else if (!std::strcmp(name,"xrDestroyBodyTrackerFB")) *p = reinterpret_cast<PFN_xrVoidFunction>(destroy);
    else if (!std::strcmp(name,"xrLocateBodyJointsFB")) *p = reinterpret_cast<PFN_xrVoidFunction>(locate);
    else if (!std::strcmp(name,"xrRequestBodyTrackingFidelityMETA")) *p = reinterpret_cast<PFN_xrVoidFunction>(request);
    else return XR_ERROR_FUNCTION_UNSUPPORTED;
    return XR_SUCCESS;
}

int main(int argc, char** argv) {
    if (argc != 2 || !std::filesystem::create_directory(argv[1])) return 2;
    BodyCapture capture;
    env("WOWEE_VR_WRIST_CAPTURE", "");
    env("WOWEE_VR_BODY_CAPTURE", "disabled");
    assert(!BodyCapture::requested());
    env("WOWEE_VR_WRIST_CAPTURE", "mock");
    for (int i = 0; i < 5; ++i) {
        const auto path = std::filesystem::path(argv[1]) / (std::to_string(i) + ".jsonl");
        env("WOWEE_VR_BODY_CAPTURE", path.string());
        unsupported = i == 1;
        reject = i == 3;
        requests = destroyed = calls = 0;
        capture.open(XR_NULL_HANDLE, 1, XR_NULL_HANDLE, i != 0, i != 4, false);
        assert(capture.recording());
        capture.sample(-1, space, 0, nullptr, {});
        for (int n = 0; n < 5; ++n)
            capture.sample(n * 10'000'000, space, 1000+n, nullptr, {});
        capture.sample(120'000'000, space, 0, nullptr, {});
        assert(!capture.recording());
        capture.close();
        assert(destroyed == (i >= 2) && calls == (i >= 2 ? 5 : 0));
        assert(requests == (i == 2 || i == 3));
        capture.open(XR_NULL_HANDLE, 1, XR_NULL_HANDLE, true, true, false);
        assert(!capture.recording()); // must not overwrite
        std::ifstream stream(path);
        Json header;
        stream >> header;
        assert(header["status"] == (i == 0 ? "extension-unavailable" : i == 1 ? "system-unsupported" : "ready"));
        for (int n = 0; n < 5; ++n) {
            Json frame;
            stream >> frame;
            assert(frame.at("displayTime") == 1000+n);
            if (i < 2 || n == 1 || n == 2) {
                assert(!frame.at("active").get<bool>() && !frame.contains("joints"));
                continue;
            }
            assert(frame.at("active") && frame.at("sampleTime") == 997+n);
            assert(frame.at("joints").size() == 14);
            const auto& elbow = frame.at("joints").at("11");
            assert(elbow.at("p").at(0) == 0.125 && !elbow.contains("q"));
            assert(!frame.at("joints").at("16").contains("p"));
            if (i == 4) assert(!frame.contains("fidelity"));
            else assert(frame.at("fidelity") == (n >= 3 && !reject ? 2 : 1));
            if (n == 3 && i != 4) assert(frame.at("highResult") == (reject ? XR_ERROR_FEATURE_UNSUPPORTED : XR_SUCCESS));
        }
    }
    std::cout << "PASS: opt-in, missing extension, unsupported system, loss, failure, recovery, "
                 "HIGH accepted/rejected, no fidelity, flags, timeout, cleanup, exclusive files\n";
}
