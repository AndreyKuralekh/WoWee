#pragma once

#include "game/character.hpp"
#include <algorithm>
#include <chrono>
#include <future>
#include <memory>
#include <optional>
#include <unordered_map>

namespace wowee::pipeline { struct M2Model; }

namespace wowee::core {

// Match getPlayerModelPath's fallback. Only the base body is shared. Skin,
// appearance, equipment and animation state belong to the instance.
inline uint32_t playerModelKey(game::Race race, game::Gender gender) {
    if (!game::hasPlayerModel(race)) return static_cast<uint32_t>(game::Race::HUMAN) << 8;
    return (static_cast<uint32_t>(race) << 8) | (gender == game::Gender::FEMALE ? 1u : 0u);
}

// Main-thread queue of CPU-only decodes. A completed task may be waiting
// for its player to come round again, so only running tasks use a slot.
template<class Result>
class PlayerAssetLoads {
public:
    using Model = Result;

    // nullopt means retry later. An engaged null pointer is a failed decode.
    template<class Start>
    std::optional<Model> poll(uint64_t key, Start&& start) {
        auto it = loads_.find(key);
        if (it == loads_.end()) {
            if (std::count_if(loads_.begin(), loads_.end(),
                              [](const auto& item) { return !ready(item.second); }) < 2)
                loads_.emplace(key, start());
            return std::nullopt;
        }
        if (!ready(it->second)) return std::nullopt;
        auto task = std::move(it->second);
        loads_.erase(it);
        return task.get();
    }

    // No players left waiting. Never destroy a running async task mid-frame.
    void discardFinished() {
        std::erase_if(loads_, [](const auto& item) { return ready(item.second); });
    }

    // World teardown joins async tasks while their AssetManager still exists.
    void clear() { loads_.clear(); }

private:
    static bool ready(const std::future<Model>& task) {
        return task.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    }
    std::unordered_map<uint64_t, std::future<Model>> loads_;
};

using PlayerModelLoads = PlayerAssetLoads<std::shared_ptr<pipeline::M2Model>>;

inline uint64_t playerSkinKey(uint8_t race, uint8_t gender, uint32_t appearance) {
    return (uint64_t{race} << 40) | (uint64_t{gender} << 32) | appearance;
}

} // namespace wowee::core
