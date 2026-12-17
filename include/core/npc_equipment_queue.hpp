#pragma once

#include "core/helm_visual.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <compare>
#include <cstdint>
#include <deque>
#include <future>
#include <list>
#include <optional>
#include <utility>

namespace wowee::core {

enum class NpcPart { Helm, LeftShoulder, RightShoulder, Held, Shield };

// The item display selects the texture as well as the geometry. Different
// characters may share the result while retaining their own pose and slot.
struct NpcEquipmentKey {
    NpcPart part;
    uint32_t itemDisplay;
    uint8_t race = 0, sex = 0;
    auto operator<=>(const NpcEquipmentKey&) const = default;
    bool held() const { return part == NpcPart::Held || part == NpcPart::Shield; }
};

// A remote player's 19-slot snapshot names both shoulders with one display.
// Keep the attachment point even for an empty slot, to clear old equipment.
struct PlayerEquipmentPart {
    NpcPart part;
    unsigned slot;
    uint32_t attachment;
};
inline constexpr std::array playerEquipmentParts{
    PlayerEquipmentPart{NpcPart::Helm, 0, kAttachHelm},
    PlayerEquipmentPart{NpcPart::LeftShoulder, 2, 6},
    PlayerEquipmentPart{NpcPart::RightShoulder, 2, 5},
    PlayerEquipmentPart{NpcPart::Held, 15, 1},
    PlayerEquipmentPart{NpcPart::Held, 16, 2},
};

// Return the end of this tick's upload range. A body composite consumes
// the same budget as one attachment. Clearing slots is always cheap.
template<class Parts>
size_t playerEquipmentEnd(const Parts& parts, size_t first, bool uploadedBody) {
    bool used = uploadedBody;
    for (; first < parts.size(); ++first) {
        if (!parts[first].model) continue;
        if (used) break;
        used = true;
    }
    return first;
}

struct NpcEquipmentTarget {
    uint64_t guid;
    uint32_t instance, display, attachment;
    bool mainHand = false;
    bool sheathed = false;
    uint8_t inventoryType = 0;
    std::chrono::steady_clock::time_point queued = std::chrono::steady_clock::now();
};

// Only the main thread touches the queue. Workers get a key by value and
// return a private result. Even completed jobs occupy a slot until consumed,
// bounding decoded memory if the GPU can't keep up with the readers.
template<class Prepared>
class NpcEquipmentQueue {
    struct Job {
        NpcEquipmentKey key;
        std::deque<NpcEquipmentTarget> targets;
        std::future<Prepared> work;
        std::optional<Prepared> ready;
        explicit Job(NpcEquipmentKey k) : key(k) {}
    };
    std::list<Job> jobs_;

public:
    static constexpr size_t maxActive = 4;
    ~NpcEquipmentQueue() { clear(); }
    bool empty() const { return jobs_.empty(); }

    void enqueue(NpcEquipmentKey key, NpcEquipmentTarget target) {
        if (!key.itemDisplay) return;
        auto it = std::find_if(jobs_.begin(), jobs_.end(),
                               [&](const Job& j) { return j.key == key; });
        auto& job = it == jobs_.end() ? jobs_.emplace_back(key) : *it;
        job.targets.push_back(std::move(target));
    }

    void cancel(uint64_t guid, bool heldOnly = false) {
        for (auto& j : jobs_) {
            if (heldOnly && !j.key.held()) continue;
            std::erase_if(j.targets, [guid](const auto& t) { return t.guid == guid; });
        }
        // A running task may still borrow AssetManager. Retire it in pump()
        // or join it at world teardown, never wait in the despawn callback.
        jobs_.remove_if([](const Job& j) { return j.targets.empty() && !j.work.valid(); });
    }

    void clear() {
        for (auto& j : jobs_) if (j.work.valid()) j.work.wait();
        jobs_.clear();
    }

    template<class Submit, class Resident, class Publish, class OutOfTime>
    void pump(Submit submit, Resident resident, Publish publish, OutOfTime outOfTime) {
        size_t active = 0;
        for (const auto& j : jobs_) active += j.work.valid() || j.ready.has_value();
        unsigned published = 0;
        bool uploaded = false;
        for (auto it = jobs_.begin(); it != jobs_.end() && !outOfTime();) {
            auto& j = *it;
            if (j.work.valid()) {
                if (j.work.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
                    ++it;
                    continue;
                }
                j.ready.emplace(j.work.get());
            }
            if (!j.targets.empty()) {
                const uint32_t id = resident(j.key);
                if (!id && !j.ready) {
                    if (active == maxActive) { ++it; continue; }
                    j.work = submit(j.key);
                    ++active;
                } else if (published < 4 && (id || !uploaded)) {
                    publish(j.key, j.targets.front(), id, j.ready ? &*j.ready : nullptr);
                    uploaded |= !id;
                    ++published;
                    j.targets.pop_front();
                    // Once shared on the GPU, the remaining targets need no
                    // decoded copy. If the last instance leaves, reload it.
                    if (j.ready && !j.targets.empty() && resident(j.key)) {
                        j.ready.reset();
                        --active;
                    }
                }
            }
            if (j.targets.empty()) {
                active -= j.ready.has_value();
                it = jobs_.erase(it);
            } else {
                ++it;
            }
        }
    }
};

} // namespace wowee::core
