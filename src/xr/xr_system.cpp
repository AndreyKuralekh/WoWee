#include "xr/xr_system.hpp"
#include "xr/xr_desktop_window.hpp"
#include "core/window.hpp"

#include "core/config_paths.hpp"
#include "core/env_flag.hpp"
#include "core/logger.hpp"
#include "xr/xr_platform.hpp"
#include "xr/frame_trace.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <unknwn.h>
#ifndef XR_USE_PLATFORM_WIN32
#define XR_USE_PLATFORM_WIN32
#endif
#include <openxr/openxr_platform.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

namespace wowee::xr {

bool applyDesktopWindow(core::Window& window) {
    if ((!system().fakeHeadset() && system().session() == XR_NULL_HANDLE) ||
        !core::envFlagEnabled("WOWEE_VR_CENTER_WINDOW", true)) return false;

    SDL_Window* native = window.getSDLWindow();
    if (!native || window.isFullscreen()) return false;
    const SDL_DisplayID display = SDL_GetDisplayForWindow(native);
    SDL_Rect work{};
    if (!display || !SDL_GetDisplayUsableBounds(display, &work)) {
        LOG_WARNING("VR window: no work area, using saved mode: ", SDL_GetError());
        return false;
    }
    // The work area and borders already use window coordinates. Only convert
    // the extra logical padding, never scale the work area a second time.
    const float density = SDL_GetWindowPixelDensity(native);
    const float scale = SDL_GetWindowDisplayScale(native);
    const float units = density > 0 && scale > 0 ? scale / density : 1.0f;
    int top = 0, left = 0, bottom = 0, right = 0;
    if (!SDL_GetWindowBordersSize(native, &top, &left, &bottom, &right))
        top = static_cast<int>(std::ceil(32 * units));
    const auto rect = desktopWindowRect({work.x, work.y, work.w, work.h},
        left, top, right, bottom, static_cast<int>(std::ceil(6 * units)));
    if (!rect) return false;

    window.applyResolution(rect->w, rect->h);
    if (!SDL_SetWindowPosition(native, rect->x, rect->y)) {
        LOG_WARNING("VR window: could not center, restoring saved mode: ", SDL_GetError());
        return false;
    }
    window.setVsync(false);
    LOG_INFO("VR window: centered client=", window.getWidth(), "x", window.getHeight(),
             " at ", rect->x, ",", rect->y, " work=", work.x, ",", work.y,
             " ", work.w, "x", work.h, " scale=", scale, " density=", density);
    return true;
}

#ifdef _WIN32
static PFN_xrConvertTimeToWin32PerformanceCounterKHR convertDisplayTime = nullptr;
static XrInstance clockInstance = XR_NULL_HANDLE;

double counterMs(int64_t ticks) {
    static const double scale = [] {
        LARGE_INTEGER hz{};
        QueryPerformanceFrequency(&hz);
        return 1000.0 / static_cast<double>(hz.QuadPart);
    }();
    return static_cast<double>(ticks) * scale;
}

uint64_t traceThreadCycles() {
    ULONG64 cycles = 0;
    return QueryThreadCycleTime(GetCurrentThread(), &cycles) ? cycles : 0;
}

double traceNowMs() {
    LARGE_INTEGER stamp{};
    QueryPerformanceCounter(&stamp);
    return counterMs(stamp.QuadPart);
}

double predictedDisplayMs(int64_t time) {
    LARGE_INTEGER stamp{};
    if (!convertDisplayTime || XR_FAILED(convertDisplayTime(clockInstance, time, &stamp))) return 0;
    return counterMs(stamp.QuadPart);
}
#endif

namespace {

// The graphics binding. Version 1 of the Vulkan extension hands back lists of
// extension names for the client to add to its own instance and device, which
// is what the client's vk-bootstrap start-up can take as it is; version 2
// wants to create both itself.
constexpr const char* kVulkanExtension = "XR_KHR_vulkan_enable";

std::string versionString(XrVersion v) {
    return std::to_string(XR_VERSION_MAJOR(v)) + "." + std::to_string(XR_VERSION_MINOR(v)) + "." +
           std::to_string(XR_VERSION_PATCH(v));
}

// The Eye resolution setting, read from settings.cfg here: the eye images are
// made before the client loads its settings.
int eyeScaleSetting() {
    constexpr int kDefault = 100;
    std::ifstream in(std::filesystem::path(core::getConfigRoot()) / "settings.cfg");
    const std::string key = "vr_eye_scale=";
    for (std::string line; std::getline(in, line);) {
        if (line.rfind(key, 0) != 0) continue;
        try {
            return std::clamp(std::stoi(line.substr(key.size())), 70, 150);
        } catch (...) {
            return kDefault;
        }
    }
    return kDefault;
}

}  // namespace

void XrSystem::setPanelPlacement(PanelFollow follow, float distanceMetres, float widthMetres) {
    if (!panelFollowFromEnv_) panelFollow_ = follow;
    if (!panelDistanceFromEnv_) panelDistance_ = std::clamp(distanceMetres, 0.3f, 10.0f);
    if (!panelWidthFromEnv_) panelWidth_ = std::clamp(widthMetres, 0.2f, 20.0f);
}

XrSystem& system() {
    static XrSystem instance;
    return instance;
}

bool XrSystem::requested() {
    return core::envFlagEnabled("WOWEE_VR");
}

bool XrSystem::runtimeOffers(const char* extensionName) const {
    return std::find(runtimeExtensions_.begin(), runtimeExtensions_.end(), extensionName) !=
           runtimeExtensions_.end();
}

std::string XrSystem::resultName(XrResult result) const {
    // xrResultToString needs an instance, and the results worth naming most
    // are the ones that arrive before there is one.
    if (instance_ != XR_NULL_HANDLE) {
        char buffer[XR_MAX_RESULT_STRING_SIZE] = {};
        if (XR_SUCCEEDED(xrResultToString(instance_, result, buffer))) return buffer;
    }
    switch (result) {
        case XR_ERROR_RUNTIME_UNAVAILABLE:     return "XR_ERROR_RUNTIME_UNAVAILABLE";
        case XR_ERROR_RUNTIME_FAILURE:         return "XR_ERROR_RUNTIME_FAILURE";
        case XR_ERROR_INSTANCE_LOST:           return "XR_ERROR_INSTANCE_LOST";
        case XR_ERROR_INITIALIZATION_FAILED:   return "XR_ERROR_INITIALIZATION_FAILED";
        case XR_ERROR_API_VERSION_UNSUPPORTED: return "XR_ERROR_API_VERSION_UNSUPPORTED";
        case XR_ERROR_EXTENSION_NOT_PRESENT:   return "XR_ERROR_EXTENSION_NOT_PRESENT";
        case XR_ERROR_FORM_FACTOR_UNAVAILABLE: return "XR_ERROR_FORM_FACTOR_UNAVAILABLE";
        case XR_ERROR_FORM_FACTOR_UNSUPPORTED: return "XR_ERROR_FORM_FACTOR_UNSUPPORTED";
        default:                               return "XrResult " + std::to_string(static_cast<int>(result));
    }
}

bool XrSystem::initialize() {
    // Read whether or not VR was asked for: forcing the lean frame without a
    // headset is how it is measured on a desk.
    if (const char* profile = std::getenv("WOWEE_VR_PROFILE"); profile && *profile) {
        leanForced_ = core::envValueEnables(profile, false);
        leanRefused_ = !leanForced_;
    }
    debug_ = core::envFlagEnabled("WOWEE_VR_DEBUG");
    // Before the fake headset starts: it dumps frames too.
    dumpFrames_ = core::envIntClamped("WOWEE_VR_DUMP_FRAMES", 0, 0, 10000);
    dumpIntervalMs_ = core::envIntClamped("WOWEE_VR_DUMP_INTERVAL_MS", 1000, 0, 60000);
    if (const char* step = std::getenv("WOWEE_VR_FAKE_YAW_STEP"); step && *step) {
        fakeYawStep_ = static_cast<float>(std::atof(step));
    }
    if (core::envFlagEnabled("WOWEE_VR_FAKE")) {
        startFake();
        return false;  // no runtime behind it: nothing for the Vulkan context to ask
    }
    if (!requested()) return false;

    panelDistance_ = static_cast<float>(core::envIntClamped("WOWEE_VR_PANEL_DISTANCE", 150, 30, 1000)) / 100.0f;
    panelWidth_ = static_cast<float>(core::envIntClamped("WOWEE_VR_PANEL_WIDTH", 200, 20, 2000)) / 100.0f;
    panelDistanceFromEnv_ = std::getenv("WOWEE_VR_PANEL_DISTANCE") != nullptr;
    panelWidthFromEnv_ = std::getenv("WOWEE_VR_PANEL_WIDTH") != nullptr;
    if (const char* follow = std::getenv("WOWEE_VR_PANEL_FOLLOW"); follow && *follow) {
        panelFollowFromEnv_ = true;
        const std::string mode = follow;
        if (mode == "head") panelFollow_ = PanelFollow::Head;
        else if (mode == "lazy") panelFollow_ = PanelFollow::Lazy;
        else if (mode != "yaw") LOG_WARNING("VR: WOWEE_VR_PANEL_FOLLOW is lazy, yaw or head, not ", mode);
    }

    if (!platform::initializeLoader() || !createInstance() || !findHeadset()) {
        shutdown();
        LOG_WARNING("VR: not available - continuing as the flat client");
        return false;
    }
    return true;
}

bool XrSystem::createInstance() {
    uint32_t count = 0;
    XrResult result = xrEnumerateInstanceExtensionProperties(nullptr, 0, &count, nullptr);
    if (XR_FAILED(result)) {
        // The usual way to arrive here: no OpenXR runtime is installed or active.
        LOG_WARNING("VR: no OpenXR runtime answered: ", resultName(result));
        return false;
    }
    XrExtensionProperties blankProperties{};
    blankProperties.type = XR_TYPE_EXTENSION_PROPERTIES;
    std::vector<XrExtensionProperties> properties(count, blankProperties);
    result = xrEnumerateInstanceExtensionProperties(nullptr, count, &count, properties.data());
    if (XR_FAILED(result)) {
        LOG_WARNING("VR: could not list the runtime's extensions: ", resultName(result));
        return false;
    }
    runtimeExtensions_.clear();
    for (const XrExtensionProperties& p : properties) runtimeExtensions_.emplace_back(p.extensionName);

    if (debug_) {
        LOG_WARNING("VR: the runtime offers ", runtimeExtensions_.size(), " extensions");
        for (const XrExtensionProperties& p : properties) {
            LOG_WARNING("VR:   ", p.extensionName, " v", p.extensionVersion);
        }
    }

    std::vector<const char*> enabled = platform::requiredInstanceExtensions();
    enabled.push_back(kVulkanExtension);
    for (const char* name : enabled) {
        if (!runtimeOffers(name)) {
            LOG_WARNING("VR: the runtime does not offer ", name);
            return false;
        }
    }
    enableHandTrackingExtensions(enabled);
#ifdef _WIN32
    constexpr auto clockExtension = XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME;
    const bool traceTime = core::envFlagEnabled("WOWEE_FRAME_PROFILE", false) && runtimeOffers(clockExtension);
    if (traceTime) enabled.push_back(clockExtension);
#endif

    const auto baseCount = enabled.size();
    bodyExtension_ = BodyCapture::requested() && runtimeOffers(XR_FB_BODY_TRACKING_EXTENSION_NAME);
    fidelityExtension_ = bodyExtension_ && runtimeOffers(XR_META_BODY_TRACKING_FIDELITY_EXTENSION_NAME);
    if (bodyExtension_) enabled.push_back(XR_FB_BODY_TRACKING_EXTENSION_NAME);
    if (fidelityExtension_) enabled.push_back(XR_META_BODY_TRACKING_FIDELITY_EXTENSION_NAME);

    XrInstanceCreateInfo createInfo{};
    createInfo.type = XR_TYPE_INSTANCE_CREATE_INFO;
    createInfo.next = platform::instanceCreateInfoNext();
    std::strncpy(createInfo.applicationInfo.applicationName, "Wowee", XR_MAX_APPLICATION_NAME_SIZE - 1);
    std::strncpy(createInfo.applicationInfo.engineName, "Wowee", XR_MAX_ENGINE_NAME_SIZE - 1);
    createInfo.applicationInfo.applicationVersion = 1;
    createInfo.applicationInfo.engineVersion = 1;
    // 1.0, not the version of the headers: nothing here needs 1.1, and a
    // runtime that stops at 1.0 refuses an instance that asks for more.
    createInfo.applicationInfo.apiVersion = XR_API_VERSION_1_0;
    createInfo.enabledExtensionCount = static_cast<uint32_t>(enabled.size());
    createInfo.enabledExtensionNames = enabled.data();

    result = xrCreateInstance(&createInfo, &instance_);
    if (XR_FAILED(result) && bodyExtension_) {
        LOG_WARNING("VR body capture: optional extensions rejected, retrying original instance, result=",
                    static_cast<int>(result));
        instance_ = XR_NULL_HANDLE;
        bodyExtension_ = fidelityExtension_ = false;
        createInfo.enabledExtensionCount = static_cast<uint32_t>(baseCount);
        result = xrCreateInstance(&createInfo, &instance_);
    }
    if (XR_FAILED(result)) {
        instance_ = XR_NULL_HANDLE;
        LOG_WARNING("VR: xrCreateInstance failed: ", resultName(result));
        return false;
    }

#ifdef _WIN32
    if (traceTime) {
        PFN_xrVoidFunction proc = nullptr;
        if (XR_SUCCEEDED(xrGetInstanceProcAddr(instance_, "xrConvertTimeToWin32PerformanceCounterKHR", &proc))) {
            convertDisplayTime = reinterpret_cast<PFN_xrConvertTimeToWin32PerformanceCounterKHR>(proc);
            clockInstance = instance_;
        }
    }
#endif
    XrInstanceProperties instanceProperties{};
    instanceProperties.type = XR_TYPE_INSTANCE_PROPERTIES;
    if (XR_SUCCEEDED(xrGetInstanceProperties(instance_, &instanceProperties))) {
        LOG_WARNING("VR: OpenXR runtime ", instanceProperties.runtimeName, " ",
                    versionString(instanceProperties.runtimeVersion));
    }
    return true;
}

bool XrSystem::findHeadset() {
    XrSystemGetInfo systemInfo{};
    systemInfo.type = XR_TYPE_SYSTEM_GET_INFO;
    systemInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XrResult result = xrGetSystem(instance_, &systemInfo, &systemId_);
    if (XR_FAILED(result)) {
        systemId_ = XR_NULL_SYSTEM_ID;
        if (result == XR_ERROR_FORM_FACTOR_UNAVAILABLE) {
            LOG_WARNING("VR: no headset is connected to the runtime");
        } else {
            LOG_WARNING("VR: xrGetSystem failed: ", resultName(result));
        }
        return false;
    }

    XrSystemProperties systemProperties{};
    systemProperties.type = XR_TYPE_SYSTEM_PROPERTIES;
    if (XR_SUCCEEDED(xrGetSystemProperties(instance_, systemId_, &systemProperties))) {
        wristLayerBudget = systemProperties.graphicsProperties.maxLayerCount;
        LOG_WARNING("VR: headset ", systemProperties.systemName, ", up to ",
                    systemProperties.graphicsProperties.maxSwapchainImageWidth, "x",
                    systemProperties.graphicsProperties.maxSwapchainImageHeight, " and ",
                    systemProperties.graphicsProperties.maxLayerCount, " layers");
    }

    uint32_t viewCount = 0;
    result = xrEnumerateViewConfigurationViews(instance_, systemId_, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                               0, &viewCount, nullptr);
    XrViewConfigurationView blankView{};
    blankView.type = XR_TYPE_VIEW_CONFIGURATION_VIEW;
    std::vector<XrViewConfigurationView> views(viewCount, blankView);
    if (XR_SUCCEEDED(result)) {
        result = xrEnumerateViewConfigurationViews(instance_, systemId_,
                                                   XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, viewCount,
                                                   &viewCount, views.data());
    }
    if (XR_FAILED(result) || viewCount != 2) {
        LOG_WARNING("VR: the headset has no stereo view configuration: ", resultName(result), ", ",
                    viewCount, " views");
        return false;
    }

    eyeWidth_ = views[0].recommendedImageRectWidth;
    eyeHeight_ = views[0].recommendedImageRectHeight;
    LOG_WARNING("VR: recommended eye image ", eyeWidth_, "x", eyeHeight_, ", up to ",
                views[0].maxSwapchainSampleCount, " samples");

    // The eye size in percent of the recommended one along each side: the
    // Eye resolution setting, or WOWEE_VR_EYE_SCALE over it. The eye images
    // are most of what the GPU fills in VR, so this is the first thing to
    // turn down when a frame does not fit.
    //
    // The recommended size by default. 130 was the default while the frame
    // waited on the processor, but at 130 the eyes' world took the GPU 15 of
    // a 19 ms frame in Northshire, and at 100 it took 8.
    const int scalePercent =
        core::envIntClamped("WOWEE_VR_EYE_SCALE", eyeScaleSetting(), 25, 200);
    if (scalePercent != 100) {
        eyeWidth_ = std::min(views[0].maxImageRectWidth, eyeWidth_ * static_cast<uint32_t>(scalePercent) / 100u);
        eyeHeight_ = std::min(views[0].maxImageRectHeight, eyeHeight_ * static_cast<uint32_t>(scalePercent) / 100u);
        LOG_WARNING("VR: eye image scaled to ", scalePercent, "%: ", eyeWidth_, "x", eyeHeight_);
    }
    return true;
}

void XrSystem::shutdown() {
    destroySession();
#ifdef _WIN32
    convertDisplayTime = nullptr;
    clockInstance = XR_NULL_HANDLE;
#endif
    if (instance_ != XR_NULL_HANDLE) {
        xrDestroyInstance(instance_);
        instance_ = XR_NULL_HANDLE;
    }
    systemId_ = XR_NULL_SYSTEM_ID;
    eyeWidth_ = 0;
    eyeHeight_ = 0;
    runtimeExtensions_.clear();
}

}  // namespace wowee::xr
