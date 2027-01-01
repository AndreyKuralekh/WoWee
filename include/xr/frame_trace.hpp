#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>

namespace wowee::xr {

// All CPU times are milliseconds on the same monotonic clock as the host
// timestamp returned by VK_EXT_calibrated_timestamps on Windows.
enum class BeginPart : unsigned {
    Resources, Slot, Cleanup, Readback, Acquire, Commands, Uploads,
    Events, Wait, XrBegin, Locate, Hands, Images, Panel, Views,
    ShadowMatrix, Uniforms, ModelCull, Grass, Clutter, GraphBuild, GraphExecute, Eyes, Window, Count
};

inline constexpr std::string_view beginNames[] = {
    "resources", "slot", "cleanup", "readback", "acquire", "commands", "uploads",
    "events", "wait", "xrbegin", "locate", "hands", "images", "panel", "views",
    "shadow_matrix", "uniforms", "model_cull", "grass", "clutter", "graph_build", "graph_execute", "eyes", "window"
};
static_assert(std::size(beginNames) == static_cast<unsigned>(BeginPart::Count));

// The renderer enters beginFrame before the Vulkan slot is known. Keep
// the segments separate from FrameTrace until the slot has been acquired.
struct BeginTimeline {
    std::array<double, std::size(beginNames)> ms{};
    double last = 0, peak = 0;
    uint64_t lastCycles = 0, peakCycles = 0;

    void start(double now, uint64_t cycles) {
        *this = {};
        last = now;
        lastCycles = cycles;
    }
    void mark(BeginPart part, double now, uint64_t cycles) {
        const double duration = now - last;
        ms[static_cast<unsigned>(part)] = duration;
        if (duration > peak) {
            peak = duration;
            peakCycles = lastCycles && cycles >= lastCycles ? cycles - lastCycles : 0;
        }
        last = now;
        lastCycles = cycles;
    }
};

struct FrameTrace {
    BeginTimeline beginParts;
    uint64_t endCycles = 0;
    unsigned layers = 0;
    uint64_t id = 0, previous = 0;
    double slotReady = 0, acquireMs = 0, imagesMs = 0;
    unsigned terrainChunks = 0, wmoDraws = 0, m2Draws = 0;
    double slotMs = 0, uploadMs = 0, waitMs = 0, beginMs = 0, releaseMs = 0;
    double priorWaitMs = 0;
    uint64_t uploadSubmitted = 0, uploadRetired = 0;
    uint32_t uploadPending = 0, uploadBuffers = 0;
    bool uploadWait = false;
    double submit = 0, submitted = 0, end = 0, returned = 0, presentMs = 0;
    double predicted = 0, periodMs = 0;
    double eyeMs = 0, recordMs = 0, workerWaitMs = 0;
    double terrainMs = 0, wmoMs = 0, m2Ms = 0, charMs = 0, postMs = 0;
    double particleWorkerMs = 0, modelMs = 0, particleMs = 0;
    unsigned considered = 0, rejected = 0, written = 0, runs = 0;
    bool split = false;
    unsigned gpuMode = 0, surfaceLights = 0;
    bool m2Split = false, m2Mask = false, m2Leaf = false;
    bool solidWalls = false, vertexTint = false;
    uint32_t fragmentMask = 0;
    std::array<uint64_t, 8> fragments{}; // WMO, M2, cutouts, foliage per eye
    unsigned leafDraws = 0, specializedDraws = 0;
    uint32_t building = 0;
    unsigned roomCount = 0, roomTests = 0, roomShown = 0, floorTests = 0;
    double enclosureMs = 0, m2CullMs = 0, verifyMs = 0;
    bool volumeFog = false, lightMask = false, fogMask = false, earlyWmo = false;
    std::array<float, 3> position{}, forward{};
    bool world = false, tail = false;
};
inline thread_local FrameTrace trace;

template<std::size_t Slots>
struct FrameHistory {
    std::array<FrameTrace, Slots> pending{};
    uint64_t next = 0;

    FrameTrace take(std::size_t slot) { return std::exchange(pending.at(slot), FrameTrace{}); }
    void save(std::size_t slot, const FrameTrace& sample) { pending.at(slot) = sample; }
};

// The timestamp counter may wrap before 64 bits. Use the closest signed
// difference to a recent calibration, without subtracting two large doubles.
inline std::optional<double> gpuOffsetMs(uint64_t stamp, uint64_t reference,
                                         unsigned bits, double periodNs) {
    if (!bits || bits > 64 || !(periodNs > 0)) return {};
    const uint64_t mask = std::numeric_limits<uint64_t>::max() >> (64 - bits);
    const uint64_t delta = (stamp - reference) & mask;
    const uint64_t half = (mask >> 1) + 1;
    if (delta == half) return {};
    const double ticks = delta < half ? static_cast<double>(delta)
                                     : -static_cast<double>((0 - delta) & mask);
    return ticks * periodNs / 1e6;
}

// Detailed recording is opt-in. Bracket the lighting test with equal
// periods of detailed recording and restore normal rendering afterwards.
enum class GpuMode : unsigned { Normal, Detail, NoSurfaceLights, FullLightLoop };
constexpr GpuMode gpuProbeMode(double seconds) {
    if (seconds < 15 || seconds >= 36) return GpuMode::Normal;
    if (seconds >= 22 && seconds < 29) return GpuMode::NoSurfaceLights;
    return GpuMode::Detail;
}

// Compare both switches without changing the surface lights or fog quality.
// Change one factor at a time and bracket each control with a repeat.
struct AtmosphereMode {
    bool mask = true, walls = true, detail = false;
};
constexpr AtmosphereMode atmosphereProbe(double seconds) {
    if (seconds < 11 || seconds >= 39) return {};
    const int block = static_cast<int>((seconds - 11) / 4);
    return {block < 2 || block > 4, block == 0 || block == 3 || block == 6, true};
}

// Interleave the reference and both optimizations during a stationary view.
// The second half of each 8 s period reverses the order to balance drift.
constexpr bool surfaceVariant(double seconds) {
    const auto interval = static_cast<unsigned>(seconds / 2.0) % 4;
    return interval == 1 || interval == 2;
}

struct M2Probe {
    bool detail = false, split = false, enabled = false;
};
// Normal-order A/B brackets a split-order B/A/B for material attribution.
// Only the diagnostic split changes the order of depth-writing batches.
constexpr M2Probe m2Probe(double seconds) {
    // Allow time to reach the trees before taking the first sample.
    if (seconds < 31 || seconds >= 59) return {};
    const int block = static_cast<int>((seconds - 31) / 4);
    return {true, block >= 2 && block <= 4, block == 1 || block == 2 || block == 4 || block == 5};
}

// The labels travel with their query slot. Omitted passes have no sample,
// distinct from a real zero duration (two timestamps on the same tick).
inline constexpr std::string_view gpuEyeStages[] = {
    "setup", "inject", "fog", "terrain", "sky", "wmo", "selection", "characters",
    "m2", "blend", "world", "history", "water", "particles", "shafts", "glow", "wmo_blend", "cutout", "foliage", "to headset"
};
using EyeDurations = std::array<std::array<std::optional<double>, std::size(gpuEyeStages)>, 2>;

inline EyeDurations eyeDurations(const uint64_t* stamps, const char* const* labels, unsigned n,
                                 unsigned bits, double periodNs) {
    EyeDurations out{};
    if (!stamps || !labels) return out;
    for (unsigned i = 1; i < n; ++i) {
        if (!labels[i]) continue;
        const std::string_view name(labels[i]);
        if (name.size() < 7 || name.substr(0, 4) != "eye " || name[5] != ' ' ||
            (name[4] != '0' && name[4] != '1')) continue;
        for (size_t k = 0; k < std::size(gpuEyeStages); ++k) {
            if (name.substr(6) != gpuEyeStages[k]) continue;
            const auto ms = gpuOffsetMs(stamps[i], stamps[i-1], bits, periodNs);
            if (!ms || *ms < 0 || *ms >= 1000) return {};
            out[name[4] - '0'][k] = ms;
            break;
        }
    }
    return out;
}

#ifdef _WIN32
double traceNowMs();
uint64_t traceThreadCycles();
double counterMs(int64_t ticks);
double predictedDisplayMs(int64_t displayTime);
#endif

} // namespace wowee::xr
