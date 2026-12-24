// Loading of the drawn combat ribbons. See xr/xr_combat_art.hpp.

#include "xr/xr_combat_art.hpp"

#include "core/env_flag.hpp"
#include "core/logger.hpp"
#include "rendering/vk_context.hpp"

#include "stb_image.h"

#include <chrono>
#include <fstream>
#include <future>
#include <memory>

namespace wowee::xr::combat {

namespace {

struct Decoded {
    ArtMap map;
    std::unique_ptr<stbi_uc, void (*)(void*)> pixels{nullptr, stbi_image_free};
};

Decoded decode() {
    Decoded out;
    std::ifstream list("assets/vr/hud/crescents.txt");
    if (!list || !out.map.read(list)) return out;
    int width = 0, height = 0, channels = 0;
    out.pixels.reset(stbi_load("assets/vr/hud/crescents.png", &width, &height, &channels, 4));
    if (width != out.map.width || height != out.map.height) out.pixels.reset();
    return out;
}

}  // namespace

const CrescentArt* crescentArt(rendering::VkContext* ctx) {
    enum class State { Idle, Decoding, Ready, None };
    static State state = core::envFlagEnabled("WOWEE_VR_COMBAT_HUD_ART", true) ? State::Idle : State::None;
    static std::future<Decoded> work;
    static CrescentArt art;
    if (state == State::Ready) return &art;
    if (state == State::None || !ctx) return nullptr;
    if (state == State::Idle) {
        work = std::async(std::launch::async, decode);
        state = State::Decoding;
        return nullptr;
    }
    if (work.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return nullptr;
    const Decoded done = work.get();
    if (done.pixels) art.texture = ctx->uploadImGuiTexture(done.pixels.get(), done.map.width, done.map.height);
    if (art.texture == VK_NULL_HANDLE) {
        LOG_WARNING("VR combat crescents: no art, plain ribbons instead");
        state = State::None;
        return nullptr;
    }
    art.map = done.map;
    state = State::Ready;
    LOG_INFO("VR combat crescents: art ", art.map.width, "x", art.map.height);
    return &art;
}

}  // namespace wowee::xr::combat
