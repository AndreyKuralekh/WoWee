#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <future>
#include <functional>
#include <list>
#include <string>
#include <utility>
#include <vector>

namespace wowee::rendering {

// Owned by the render thread. Reserve a slot through publication, so the
// decoded textures of at most two spells can wait for the GPU.
template<class Prepared>
class SpellModelLoads {
    struct Request {
        uint32_t id;
        std::string path;
    };
    struct Job {
        Request request;
        std::future<Prepared> result;
        bool discard = false;
    };
    std::deque<Request> waiting_;
    std::list<Job> active_;

    void start(auto& submit) {
        while (!waiting_.empty() && active_.size() < 2) {
            auto request = std::move(waiting_.front());
            waiting_.pop_front();
            auto result = submit(request.path);
            active_.push_back({std::move(request), std::move(result)});
        }
    }

public:
    ~SpellModelLoads() {
        // Pool futures do not join on destruction. The AssetManager is still
        // alive at renderer shutdown. Never join on a normal map reset.
        for (auto& job : active_) job.result.wait();
    }

    bool pending(uint32_t id) const {
        if (!id) return false;
        for (const auto& job : active_)
            if (!job.discard && job.request.id == id) return true;
        return std::any_of(waiting_.begin(), waiting_.end(),
                           [id](const Request& r) { return r.id == id; });
    }

    void request(uint32_t id, const std::string& path, auto submit) {
        if (!id || pending(id)) return;
        waiting_.push_back({id, path});
        start(submit);
    }

    void publishOne(auto submit, auto publish) {
        for (auto it = active_.begin(); it != active_.end();) {
            if (it->result.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
                ++it;
                continue;
            }
            auto job = std::move(*it);
            it = active_.erase(it);
            if (job.discard) continue;
            // Publishing can itself enqueue emitter geometry.
            publish(job.request.id, job.request.path, job.result);
            break;
        }
        start(submit);
    }

    void reset() {
        waiting_.clear();
        for (auto& job : active_) job.discard = true;
    }
};


// Effects are requested on the render thread. Only unresolved dependencies
// live here. A callback can schedule another layer while being resumed.
class DeferredSpellEffects {
    struct Item {
        uint32_t id;
        bool precast;
        float age;
        std::function<void(float)> resume;
    };
    std::vector<Item> items_;

public:
    void add(uint32_t id, bool precast, float age, std::function<void(float)> resume) {
        items_.push_back({id, precast, age, std::move(resume)});
    }

    void cancelPrecasts() {
        std::erase_if(items_, [](const Item& d) { return d.precast; });
    }

    void clear() { items_.clear(); }

    void update(float dt, auto pending) {
        // Compact unfinished work in place. Callbacks run after iteration,
        // so appending a follow-up cannot invalidate the current item.
        std::vector<Item> ready;
        auto keep = items_.begin();
        for (auto it = items_.begin(); it != items_.end(); ++it) {
            it->age += dt;
            if (pending(it->id)) {
                if (keep != it) *keep = std::move(*it);
                ++keep;
            } else {
                ready.push_back(std::move(*it));
            }
        }
        items_.erase(keep, items_.end());
        for (auto& d : ready) d.resume(d.age);
    }
};

} // namespace wowee::rendering
