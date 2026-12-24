#pragma once

// Spell icons for the effects on the target plate. Read and decoded on another
// thread and uploaded within the interface's budget: nothing here waits for
// the disk in a frame of a fight.

#include "xr/xr_combat_effects.hpp"

#include <functional>
#include <string>

namespace wowee::pipeline {
class AssetManager;
}
namespace wowee::rendering {
class VkContext;
}

namespace wowee::xr::combat {

/// Fills in the texture of every effect whose icon is ready and asks for the
/// others. `path` gives a spell's picture without its extension, or nothing.
void resolveIcons(Effects& effects, const std::function<std::string(uint32_t)>& path,
                  const pipeline::AssetManager* assets, rendering::VkContext* ctx);

}  // namespace wowee::xr::combat
