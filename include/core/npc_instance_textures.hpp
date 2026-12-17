#pragma once

#include <algorithm>
#include <cstdint>
#include <span>
#include <string>
#include <utility>

namespace wowee::pipeline { class AssetManager; }

namespace wowee::core {

std::string npcCapePath(pipeline::AssetManager& assets, uint32_t displayId, bool female);

// Only these layers are applied to a new instance. The asynchronous skin
// compositor owns the face, clothing regions and baked body textures.
struct NpcInstanceTextures {
    std::string hair, head, skin;

    static NpcInstanceTextures fromSections(std::string hair, std::string head,
                                            std::string body, bool baked,
                                            std::span<const uint32_t> equipment) {
        // Some models have a head-detail slot but no separate detail sheet.
        if (head.empty()) head = body;
        if (baked || std::any_of(equipment.begin(), equipment.end(),
                                [](uint32_t id) { return id != 0; })) {
            body.clear(); // Never cover composited clothing with bare skin.
        }
        return {std::move(hair), std::move(head), std::move(body)};
    }

    template<class Textures>
    void retainModelSlots(const Textures& textures) {
        bool usesHair = false, usesHead = false, usesSkin = false;
        for (const auto& tex : textures) {
            usesHair |= tex.type == 6;
            usesHead |= tex.type == 8;
            usesSkin |= tex.type == 1 || tex.type == 11;
        }
        if (!usesHair) hair.clear();
        if (!usesHead) head.clear();
        if (!usesSkin) skin.clear();
    }
};

} // namespace wowee::core
