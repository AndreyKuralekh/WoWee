// Spell icons on the target plate. See xr/xr_effect_icons.hpp.

#include "xr/xr_effect_icons.hpp"

#include "pipeline/asset_manager.hpp"
#include "pipeline/blp_loader.hpp"
#include "rendering/vk_context.hpp"
#include "ui/ui_upload_budget.hpp"

#include <imgui.h>

#include <chrono>
#include <future>
#include <unordered_map>

namespace wowee::xr::combat {

namespace {

struct Icon {
    std::future<pipeline::BLPImage> work;
    pipeline::BLPImage image;
    uint64_t texture = 0;
    bool settled = false;  // uploaded, or there is none: not asked for again
};

// By picture, since ranks and related spells share one.
Icon& iconOf(const std::string& path, const pipeline::AssetManager* assets) {
    static std::unordered_map<std::string, Icon> icons;
    const auto [it, fresh] = icons.try_emplace(path);
    if (fresh) {
        it->second.work = std::async(std::launch::async, [assets, file = path + ".blp"] {
            const auto bytes = assets->readFile(file);
            return bytes.empty() ? pipeline::BLPImage{} : pipeline::BLPLoader::load(bytes);
        });
    }
    return it->second;
}

}  // namespace

void resolveIcons(Effects& effects, const std::function<std::string(uint32_t)>& path,
                  const pipeline::AssetManager* assets, rendering::VkContext* ctx) {
    if (!assets || !ctx) return;
    static std::unordered_map<uint32_t, std::string> paths;
    for (size_t i = 0; i < effects.count; ++i) {
        Effect& effect = effects.shown[i];
        const auto [known, fresh] = paths.try_emplace(effect.spellId);
        if (fresh) known->second = path(effect.spellId);
        if (known->second.empty()) continue;
        Icon& icon = iconOf(known->second, assets);
        if (icon.work.valid() && icon.work.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            icon.image = icon.work.get();
            icon.settled = icon.image.data.empty();
        }
        if (!icon.settled && !icon.work.valid() && ui::claimUiTextureUpload()) {
            const VkDescriptorSet set =
                ctx->uploadImGuiTexture(icon.image.data.data(), icon.image.width, icon.image.height);
            icon.texture = static_cast<uint64_t>(reinterpret_cast<ImTextureID>(set));
            icon.image = {};
            icon.settled = true;
        }
        effect.texture = icon.texture;
    }
}

}  // namespace wowee::xr::combat
