#pragma once

#include <chrono>
#include <cstdint>
#include <vector>

namespace wowee::core {

// No entity references, transforms or gameplay state survive here. A GUID
// only identifies an old visual to discard if a new CREATE arrives early.
class DepartingVisuals {
public:
    using Clock = std::chrono::steady_clock;
    enum class Kind { Creature, Sign };
    struct Item {
        uint64_t guid;
        Kind kind;
        uint32_t id;
        float alpha;
        uint32_t mount = 0;
        float mountAlpha = 0;
        Clock::time_point start{};
    };

    // A distant sign covers only a few pixels. Give its silhouette longer
    // to disappear without keeping a frozen moving character around.
    static constexpr auto durationFor(Kind kind) {
        return std::chrono::milliseconds(kind == Kind::Sign ? 800 : 250);
    }
    bool empty() const { return items_.empty(); }

    void add(Item item, Clock::time_point now = Clock::now()) {
        item.start = now;
        items_.push_back(item);
    }

    template<class Remove>
    void cancel(uint64_t guid, Remove remove) {
        std::erase_if(items_, [&](const Item& item) {
            if (item.guid != guid) return false;
            remove(item);
            return true;
        });
    }

    template<class Remove>
    void clear(Remove remove) {
        for (const Item& item : items_) remove(item);
        items_.clear();
    }

    template<class Apply, class Remove>
    void update(Apply apply, Remove remove, Clock::time_point now = Clock::now()) {
        std::erase_if(items_, [&](const Item& item) {
            const auto duration = durationFor(item.kind);
            const auto elapsed = now - item.start;
            if (elapsed >= duration) {
                remove(item);
                return true;
            }
            const float t = elapsed > Clock::duration::zero()
                ? std::chrono::duration<float>(elapsed).count() /
                  std::chrono::duration<float>(duration).count() : 0.0f;
            apply(item, 1.0f - t * t * (3.0f - 2.0f * t));
            return false;
        });
    }

private:
    std::vector<Item> items_;
};

} // namespace wowee::core
