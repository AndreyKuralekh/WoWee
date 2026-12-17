#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <future>
#include <list>
#include <string>
#include <utility>

namespace wowee::core {

// WMO display ids are the resident cache keys. The cache is populated only
// after the last incremental upload, so cover both earlier phases too.
inline bool wmoDisplayPending(uint32_t display, const auto& reads, const auto& uploads) {
    return std::any_of(reads.begin(), reads.end(),
                       [display](const auto& job) { return job.displayId == display; }) ||
           std::any_of(uploads.begin(), uploads.end(),
                       [display](const auto& job) { return job.result.displayId == display; });
}

// Main-thread ownership. A job keeps its slot until publication, even when
// the worker is done, so slow uploads cannot build up a queue of decoded BLPs.
template<class Spawn, class Prepared>
class GameObjectLoads {
    struct Job {
        uint32_t display;
        std::string path;
        std::deque<Spawn> targets;
        std::future<Prepared> task;
    };
    std::list<Job> jobs_;

public:
    ~GameObjectLoads() { clear(); }
    bool empty() const { return jobs_.empty(); }

    template<class Submit>
    bool enqueue(const Spawn& spawn, const std::string& path, Submit submit) {
        for (auto& job : jobs_) {
            if (job.display == spawn.displayId && job.path == path) {
                job.targets.push_back(spawn);
                return true;
            }
        }
        if (jobs_.size() >= 2) return false;
        jobs_.push_back({spawn.displayId, path, {spawn}, submit(path)});
        return true;
    }

    void cancel(uint64_t guid) {
        for (auto& job : jobs_)
            std::erase_if(job.targets, [guid](const auto& s) { return s.guid == guid; });
    }

    template<class Publish>
    void publishOne(Publish publish) {
        for (auto it = jobs_.begin(); it != jobs_.end();) {
            if (it->task.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
                ++it;
                continue;
            }
            auto job = std::move(*it);
            it = jobs_.erase(it);
            if (job.targets.empty()) continue;
            publish(std::move(job.targets), job.task.get());
            return;
        }
    }

    // Pool futures do not join on destruction. Drain before releasing assets.
    void clear() {
        for (auto& job : jobs_) job.task.wait();
        jobs_.clear();
    }
};

} // namespace wowee::core
