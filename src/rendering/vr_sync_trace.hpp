#pragma once

#include "xr/frame_trace.hpp"
#include "xr/xr_wrist_map.hpp"
#include "xr/trace_writer.hpp"
#include "xr/frame_waits.hpp"
#include "rendering/vk_context.hpp"
#include "core/env_flag.hpp"
#include "core/logger.hpp"
#include <algorithm>
#include <cstdlib>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <locale>
#include <vector>

namespace wowee::rendering {

// Consult the existing timestamp pool only after the normal frame-slot wait.
// No polling thread, additional fences or host waits in the submission path.
class VrSyncTrace {
    xr::FrameHistory<MAX_FRAMES_IN_FLIGHT> history_;
    PFN_vkGetCalibratedTimestampsEXT calibrate_ = nullptr;
    uint64_t gpu_ = 0;
    double cpu_ = 0, deviationMs_ = 0;
    unsigned bits_ = 0;
    std::ofstream csv_;
    struct Sample {
        xr::FrameTrace frame;
        unsigned slot;
        unsigned bits;
        double periodNs;
        uint64_t tail;
        std::optional<double> duration;
        xr::EyeDurations eyes;
    };
    uint64_t dropped_ = 0;
    bool active_ = false;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueryPool fragments_ = VK_NULL_HANDLE;
    static constexpr unsigned kCounters = 8;
    xr::TraceWriter<Sample> writer_;

    void calibrate(VkDevice device) {
        const VkCalibratedTimestampInfoEXT info[] = {
            {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT, nullptr, VK_TIME_DOMAIN_DEVICE_EXT},
            {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT, nullptr, VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_EXT}
        };
        uint64_t pair[2]{}, deviation = 0;
        if (calibrate_(device, 2, info, pair, &deviation) == VK_SUCCESS) {
            gpu_ = pair[0];
            cpu_ = xr::counterMs(static_cast<int64_t>(pair[1]));
            deviationMs_ = deviation / 1e6;
        } else {
            cpu_ = 0;
            calibrate_ = nullptr;
            LOG_WARNING("VR trace: calibration failed, recording relative GPU time only");
        }
    }

public:
    bool countingFragments() const { return fragments_ != VK_NULL_HANDLE; }

    void resetFragments(VkCommandBuffer cmd, unsigned slot) const {
        if (fragments_) vkCmdResetQueryPool(cmd, fragments_, slot * kCounters, kCounters);
    }

    void beginFragments(VkCommandBuffer cmd, unsigned slot, unsigned index) const {
        vkCmdBeginQuery(cmd, fragments_, slot * kCounters + index, 0);
    }

    void endFragments(VkCommandBuffer cmd, unsigned slot, unsigned index) const {
        vkCmdEndQuery(cmd, fragments_, slot * kCounters + index);
        xr::trace.fragmentMask |= 1u << index;
    }

    void open(VkInstance instance, VkPhysicalDevice physical, VkDevice device, bool extension, bool stats) {
        close();
        const char* log = std::getenv("WOWEE_LOG_FILE");
        if (!log || !*log) return;
        if (extension) {
            auto domains = reinterpret_cast<PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsEXT>(
                vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceCalibrateableTimeDomainsEXT"));
            uint32_t n = 0;
            if (domains && domains(physical, &n, nullptr) == VK_SUCCESS && n) {
                std::vector<VkTimeDomainEXT> list(n);
                if (domains(physical, &n, list.data()) == VK_SUCCESS &&
                    std::find(list.begin(), list.end(), VK_TIME_DOMAIN_DEVICE_EXT) != list.end() &&
                    std::find(list.begin(), list.end(), VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_EXT) != list.end()) {
                    calibrate_ = reinterpret_cast<PFN_vkGetCalibratedTimestampsEXT>(
                        vkGetDeviceProcAddr(device, "vkGetCalibratedTimestampsEXT"));
                }
            }
        }
        const std::string path = std::string(log) + ".sync.csv";
        csv_.open(path, std::ios::out | std::ios::trunc);
        if (!csv_) {
            LOG_WARNING("VR trace: could not open ", path);
            return;
        }
        if (stats) {
            VkQueryPoolCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
            info.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
            info.queryCount = kCounters * MAX_FRAMES_IN_FLIGHT;
            info.pipelineStatistics = VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT;
            if (vkCreateQueryPool(device, &info, nullptr, &fragments_) == VK_SUCCESS) {
                device_ = device;
                LOG_INFO("VR fragment invocation counters enabled");
            } else {
                fragments_ = VK_NULL_HANDLE;
                LOG_WARNING("VR: fragment counters could not be created");
            }
        }
        csv_.imbue(std::locale::classic());
        csv_ << std::fixed << std::setprecision(5)
             << "id,slot,previous,slot_ms,uploads_ms,xr_wait_ms,xr_begin_ms,submit_ms,submit_call_ms,"
                "release_ms,end_ms,xr_end_ms,present_ms,period_ms,predicted_ms,gpu_ms,"
                "gpu_start_ms,gpu_end_ms,deviation_ms,x,y,z,dx,dy,dz,"
                "eyes_ms,record_ms,worker_wait_ms,terrain_ms,wmo_ms,m2_ms,char_ms,post_ms,"
                "particle_worker_ms,models_ms,particles_ms,considered,rejected,written,runs,split,"
                "gpu_mode,surface_lights,volume_fog,light_mask,fog_mask,early_wmo,"
                "slot_ready_ms,acquire_ms,xr_images_ms,terrain_chunks,wmo_draws,m2_draws,m2_split,m2_mask,m2_leaf,leaf_draws,specialized_draws,"
                "building,rooms,room_tests,room_shown,floor_tests,enclosure_ms,m2_cull_ms,verify_ms";
        for (auto name : xr::beginNames) csv_ << ",bf_" << name << "_ms";
        csv_ << ",bf_peak_cycles,xr_end_cycles,xr_layers";
        for (unsigned eye = 0; eye < 2; ++eye)
            for (auto name : xr::gpuEyeStages)
                csv_ << ",gpu" << eye << '_' << (name == "to headset" ? "copy" : name) << "_ms";
        csv_ << ",solid_walls,vertex_tint";
        for (unsigned eye = 0; eye < 2; ++eye)
            for (auto name : {"wmo", "m2", "cutout", "foliage"})
                csv_ << ",fs" << eye << '_' << name;
        csv_ << ",upload_submitted,upload_retired,upload_pending,upload_buffers,upload_wait";
        if (xr::frameQueueTrial() != xr::FrameQueueTrial::Off) csv_ << ",prior_wait_ms";
        csv_ << '\n';
        LOG_INFO("VR trace: GPU calibration=", calibrate_ != nullptr, " file=", path);
        // Only this worker touches the stream and the calibration pair from
        // here until close(). No queue, command buffer or pool crosses threads.
        writer_.start([this, device](const Sample& sample) { write(device, sample); });
        active_ = true;
    }

    void close() {
        active_ = false;
        writer_.stop();
        if (fragments_) vkDestroyQueryPool(device_, fragments_, nullptr);
        fragments_ = VK_NULL_HANDLE;
        device_ = VK_NULL_HANDLE;
        if (csv_.is_open()) {
            csv_.close();
            if (!csv_) LOG_WARNING("VR trace: failed writing the profile");
        }
        if (dropped_) LOG_WARNING("VR trace: skipped ", dropped_, " samples (writer busy)");
        dropped_ = 0;
        history_ = {};
        cpu_ = 0;
        calibrate_ = nullptr;
        xr::trace = {};
    }

    void setBits(unsigned bits) { bits_ = bits; }

    void begin(unsigned slot, double slotMs) {
        xr::trace = {};
        if (!xr::trackFrameWaits || !active_) return;
        xr::trace.id = ++history_.next;
        xr::trace.previous = history_.pending.at(slot).id;
        xr::trace.slotReady = xr::traceNowMs();
        xr::trace.slotMs = slotMs;
    }

    void save(unsigned slot) { history_.save(slot, xr::trace); }

    void resolve(unsigned slot, double periodNs, const uint64_t* stamps, unsigned n,
                 const char* const* labels = nullptr) {
        auto f = history_.take(slot);
        if (!f.world || !active_) return;
        // The normal slot fence has signalled. Never wait for missing queries
        // (a pass may be disabled); leave those CSV cells empty.
        if (fragments_ && f.fragmentMask) {
            for (unsigned i = 0; i < kCounters; ++i) {
                if (!(f.fragmentMask & (1u << i))) continue;
                if (vkGetQueryPoolResults(device_, fragments_, slot * kCounters + i, 1,
                        sizeof(uint64_t), &f.fragments[i], sizeof(uint64_t),
                        VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
                    f.fragmentMask &= ~(1u << i);
            }
        }
        const bool hasTail = stamps && n >= 2 && f.tail;
        // Copy the results before Vulkan reuses the slot. In particular, the
        // raw stamps and the label pointers are valid only on this thread.
        Sample sample{f, slot, bits_, periodNs, hasTail ? stamps[n-1] : 0,
            hasTail ? xr::gpuOffsetMs(stamps[n-1], stamps[0], bits_, periodNs) : std::nullopt,
            xr::eyeDurations(hasTail ? stamps : nullptr, labels, n, bits_, periodNs)};
        if (!writer_.push(std::move(sample))) ++dropped_;
    }

private:
    void write(VkDevice device, const Sample& sample) {
        const auto& [f, slot, bits, periodNs, tail, duration, eyes] = sample;
        csv_ << f.id << ',' << slot << ',' << f.previous << ',' << f.slotMs << ',' << f.uploadMs
             << ',' << f.waitMs << ',' << f.beginMs << ',' << f.submit << ',' << f.submitted - f.submit
             << ',' << f.releaseMs << ',' << f.end << ',' << f.returned - f.end << ',' << f.presentMs
             << ',' << f.periodMs << ',';
        if (f.predicted > 0) csv_ << f.predicted;
        csv_ << ',';
        if (duration && *duration >= 0 && *duration < 1000) {
            csv_ << *duration;
            if (calibrate_ && (!cpu_ || xr::traceNowMs() - cpu_ > 250)) calibrate(device);
            const auto offset = xr::gpuOffsetMs(tail, gpu_, bits, periodNs);
            if (cpu_ && offset && std::abs(*offset) < 1000) {
                const double finish = cpu_ + *offset;
                csv_ << ',' << finish - *duration << ',' << finish << ',' << deviationMs_;
            } else csv_ << ",,,";
        } else csv_ << ",,,";
        for (float c : f.position) csv_ << ',' << c;
        for (float c : f.forward) csv_ << ',' << c;
        csv_ << ',' << f.eyeMs << ',' << f.recordMs << ',' << f.workerWaitMs
             << ',' << f.terrainMs << ',' << f.wmoMs << ',' << f.m2Ms << ',' << f.charMs << ',' << f.postMs
             << ',' << f.particleWorkerMs << ',' << f.modelMs << ',' << f.particleMs
             << ',' << f.considered << ',' << f.rejected << ',' << f.written << ',' << f.runs
             << ',' << int(f.split) << ',' << f.gpuMode << ',' << f.surfaceLights << ',' << int(f.volumeFog) << ',' << int(f.lightMask)
             << ',' << int(f.fogMask) << ',' << int(f.earlyWmo)
             << ',' << f.slotReady << ',' << f.acquireMs << ',' << f.imagesMs
             << ',' << f.terrainChunks << ',' << f.wmoDraws << ',' << f.m2Draws
             << ',' << int(f.m2Split) << ',' << int(f.m2Mask)
             << ',' << int(f.m2Leaf) << ',' << f.leafDraws << ',' << f.specializedDraws
             << ',' << f.building << ',' << f.roomCount << ',' << f.roomTests << ',' << f.roomShown
             << ',' << f.floorTests << ',' << f.enclosureMs << ',' << f.m2CullMs << ',' << f.verifyMs;
        for (double ms : f.beginParts.ms) csv_ << ',' << ms;
        csv_ << ',' << f.beginParts.peakCycles << ',' << f.endCycles << ',' << f.layers;
        for (const auto& eye : eyes) {
            for (const auto& ms : eye) {
                csv_ << ',';
                if (ms) csv_ << *ms;
            }
        }
        csv_ << ',' << int(f.solidWalls) << ',' << int(f.vertexTint);
        for (unsigned i = 0; i < kCounters; ++i) {
            csv_ << ',';
            if (f.fragmentMask & (1u << i)) csv_ << f.fragments[i];
        }
        csv_ << ',' << f.uploadSubmitted << ',' << f.uploadRetired << ',' << f.uploadPending
             << ',' << f.uploadBuffers << ',' << int(f.uploadWait);
        if (xr::frameQueueTrial() != xr::FrameQueueTrial::Off) csv_ << ',' << f.priorWaitMs;
        csv_ << '\n';
        if ((f.id & 127) == 0) csv_.flush();
    }
};

inline thread_local VrSyncTrace vrTrace;
} // namespace wowee::rendering
