#include <atomic>
#include "rendering/placement_transform.hpp"
#include "rendering/m2_renderer.hpp"
#include "rendering/light_budget.hpp"
#include "rendering/rt_bvh.hpp"
#include "rendering/rt_scene.hpp"
#include "core/env_flag.hpp"
#include "rendering/m2_renderer_internal.h"
#include "rendering/m2_blend_mode.hpp"
#include "pipeline/model_bounds.hpp"
#include "rendering/render_constants.hpp"
#include "rendering/m2_model_classifier.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/bone_slots.hpp"
#include "rendering/vk_buffer.hpp"
#include "rendering/vk_texture.hpp"
#include "rendering/vk_pipeline.hpp"
#include "rendering/vk_shader.hpp"
#include "rendering/vk_utils.hpp"
#include "rendering/vk_frame_data.hpp"
#include "rendering/camera.hpp"
#include "rendering/frustum.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/blp_loader.hpp"
#include "core/logger.hpp"
#include <chrono>
#include <cctype>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <glm/gtx/quaternion.hpp>
#include <unordered_set>
#include <functional>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <random>
#include <limits>
#include <future>
#include <thread>
#include <set>

#include <string_view>
#include <fstream>
#include <sstream>

namespace wowee {
namespace rendering {

const M2FoliageLighting& m2FoliageLighting() {
    static const M2FoliageLighting lighting = [] {
        M2FoliageLighting l;
        if (const char* v = std::getenv("WOWEE_FOLIAGE_NORMAL_BLEND"); v && *v) {
            l.normalBlend = std::clamp(static_cast<float>(std::atof(v)), 0.0f, 1.0f);
        }
        if (const char* v = std::getenv("WOWEE_FOLIAGE_WRAP"); v && *v) {
            l.wrap = std::clamp(static_cast<float>(std::atof(v)), 0.0f, 1.0f);
        }
        if (const char* v = std::getenv("WOWEE_FOLIAGE_CROWN_SHADOW"); v && *v) {
            l.crownShadow = std::clamp(static_cast<float>(std::atof(v)), 0.0f, 1.0f);
        }
        if (const char* v = std::getenv("WOWEE_FOLIAGE_LIGHT"); v && !core::envValueEnables(v, true)) {
            l.wrap = -1.0f;
            l.crownShadow = 0.0f;
        }
        LOG_INFO("Foliage lighting: ", l.wrap < 0.0f ? "per card (old)" : "crown",
                 ", normal blend ", l.normalBlend, ", wrap ", l.wrap,
                 ", crown shadow without a shadow map ", l.crownShadow);
        return l;
    }();
    return lighting;
}

namespace {


} // namespace

void M2Instance::updateModelMatrix() {
    // Doodads and buildings compose this identically, in placement_transform.hpp
    // - the header records what it took to establish the order, and a test
    // pins it. Composing it here as well is how the two came to disagree.
    modelMatrix = placementModelMatrix(position, rotation, scale);
    invModelMatrix = glm::inverse(modelMatrix);
}

void M2Instance::recomputeCachedCullFactors() {
    // Matrix instances (notably ADT tree doodads) can have an offset pivot and
    // arbitrary scale. A sphere centered at the placement origin with the M2
    // header radius can therefore exclude much of the visible canopy. Derive
    // the render-cull sphere from transformed vertex bounds instead. The
    // separate worldBounds fields intentionally remain collision bounds.
    if (cachedModel) {
        glm::vec3 visualMin(std::numeric_limits<float>::max());
        glm::vec3 visualMax(std::numeric_limits<float>::lowest());
        for (int x = 0; x < 2; ++x) {
            for (int y = 0; y < 2; ++y) {
                for (int z = 0; z < 2; ++z) {
                    const glm::vec3 local(
                        x ? cachedModel->boundMax.x : cachedModel->boundMin.x,
                        y ? cachedModel->boundMax.y : cachedModel->boundMin.y,
                        z ? cachedModel->boundMax.z : cachedModel->boundMin.z);
                    const glm::vec3 world = glm::vec3(modelMatrix * glm::vec4(local, 1.0f));
                    visualMin = glm::min(visualMin, world);
                    visualMax = glm::max(visualMax, world);
                }
            }
        }
        cachedCullCenter = (visualMin + visualMax) * 0.5f;
        cachedVisualRadius = glm::length(visualMax - visualMin) * 0.5f;
    } else {
        cachedCullCenter = position;
        cachedVisualRadius = cachedBoundRadius * scale;
    }

    float worldRadius = cachedVisualRadius;
    float cullRadius = worldRadius;
    if (cachedDisableAnimation) cullRadius = std::max(cullRadius, 3.0f);
    float factor = std::max(1.0f, cullRadius / rendering::M2_CULL_RADIUS_SCALE_DIVISOR);
    if (cachedDisableAnimation) factor *= 2.6f;
    if (cachedIsGroundDetail)   factor *= 0.9f;
    cachedEffectiveMaxDistSqFactor = factor;
    cachedPaddedRadius = std::max(cullRadius * rendering::M2_PADDED_RADIUS_SCALE,
                                  cullRadius + rendering::M2_PADDED_RADIUS_MIN_MARGIN);
}

M2Renderer::M2Renderer() {
}

M2Renderer::~M2Renderer() {
    shutdown();
}

void M2Renderer::setLocalLights(const glm::vec4* posRadius, uint32_t count) {
    localLightCount_ = posRadius ? std::min<uint32_t>(count, MAX_LOCAL_LIGHTS) : 0;
    for (uint32_t i = 0; i < localLightCount_; ++i) localLights_[i] = posRadius[i];
}

// The lights whose sphere meets the instance's. The centre comes from the
// model matrix as it stands, not the cached cull centre, which is set when an
// instance is placed and so trails anything that moves. The radius is the
// padded cull radius - half again the bounds plus three yards - because
// swaying foliage and animated parts reach past the bounds the file gives,
// and a light left out of the mask is a light that stops at the bound.
std::array<uint32_t, 2> M2Renderer::localLightMask(const M2Instance& instance) const {
    std::array<uint32_t, 2> mask{0u, 0u};
    if (localLightCount_ == 0) return mask;
    const float radius = instance.cachedPaddedRadius;
    if (!(radius > 0.0f)) {
        for (uint32_t i = 0; i < localLightCount_; ++i) mask[i >> 5] |= 1u << (i & 31u);
        return mask;
    }
    const glm::vec3 center = instance.cachedModel
        ? glm::vec3(instance.modelMatrix *
                    glm::vec4((instance.cachedModel->boundMin + instance.cachedModel->boundMax) * 0.5f, 1.0f))
        : instance.position;
    for (uint32_t i = 0; i < localLightCount_; ++i) {
        const glm::vec4& light = localLights_[i];
        // Negative for a room's light (gatherLocalLights): the reach is its size.
        const float lightRadius = std::abs(light.w);
        if (lightRadius <= 0.0f) continue;
        const glm::vec3 d = glm::vec3(light) - center;
        const float reach = lightRadius + radius;
        if (glm::dot(d, d) < reach * reach) mask[i >> 5] |= 1u << (i & 31u);
    }
    return mask;
}

namespace {

// assets/fire_lights.cfg, read once: which models are fires and how they
// light. See the file for its format.
struct FireLightTable {
    struct Entry {
        std::string pattern;
        bool none = false;
        bool lamp = false;  // a flame behind glass, lit by the model's own M2Light
        bool given = false;  // ...or, where it has none, by the numbers of the line
        float radius = 8.0f;
        glm::vec3 color{1.0f, 0.5f, 0.18f};
        float intensity = 1.2f;
    };
    std::vector<Entry> entries;
    float interiorMix = 0.5f;
};

const FireLightTable& fireLightTable() {
    static const FireLightTable table = [] {
        FireLightTable t;
        std::ifstream in("assets/fire_lights.cfg");
        if (!in) {
            LOG_WARNING("fire lights: assets/fire_lights.cfg not found - fires light by size alone");
            return t;
        }
        std::string line;
        while (std::getline(in, line)) {
            if (const auto hash = line.find('#'); hash != std::string::npos) line.resize(hash);
            std::istringstream ls(line);
            std::string key;
            if (!(ls >> key)) continue;
            std::transform(key.begin(), key.end(), key.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (key == "interior_mix") {
                float v = 0.5f;
                if (ls >> v) t.interiorMix = std::clamp(v, 0.0f, 1.0f);
                continue;
            }
            FireLightTable::Entry e;
            e.pattern = key;
            std::string first;
            if (!(ls >> first)) continue;
            if (first == "none") {
                e.none = true;
            } else if (first == "lamp") {
                e.lamp = true;
                float radius = 0.0f;
                if (ls >> radius >> e.color.r >> e.color.g >> e.color.b >> e.intensity) {
                    e.given = true;
                    e.radius = std::clamp(radius, 1.0f, 30.0f);
                }
            } else {
                e.radius = std::clamp(static_cast<float>(std::atof(first.c_str())), 1.0f, 30.0f);
                if (!(ls >> e.color.r >> e.color.g >> e.color.b >> e.intensity)) continue;
            }
            t.entries.push_back(std::move(e));
        }
        LOG_INFO("fire lights: ", t.entries.size(), " lines from assets/fire_lights.cfg, interior mix ",
                 t.interiorMix);
        return t;
    }();
    return table;
}

// Whether, and how, a model is a fire that lights its surroundings.
M2ModelGPU::FireLight resolveFireLight(const M2ModelGPU& gpu, const pipeline::M2Model& model) {
    M2ModelGPU::FireLight f;
    const std::string name = [&] {
        std::string n = gpu.name;
        const auto slash = n.find_last_of("\\/");
        if (slash != std::string::npos) n = n.substr(slash + 1);
        std::transform(n.begin(), n.end(), n.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return n;
    }();
    const FireLightTable::Entry* entry = nullptr;
    for (const auto& e : fireLightTable().entries) {
        if (name.find(e.pattern) != std::string::npos) { entry = &e; break; }
    }
    if (entry && entry->none) return f;
    if (entry) {
        f.valid = true;
        f.lamp = entry->lamp;
        f.given = entry->given;
        f.radius = entry->radius;
        f.color = entry->color;
        f.intensity = entry->intensity;
    } else if (gpu.isBrazierOrFire || gpu.isTorch || gpu.isForge) {
        // Known for a fire, no line: as far as its size says, 6 to 10 yards.
        const glm::vec3 size = gpu.boundMax - gpu.boundMin;
        f.valid = true;
        f.radius = std::clamp(5.0f + std::max(size.x, size.y), 6.0f, 10.0f);
        f.color = gpu.isTorch ? glm::vec3(1.0f, 0.55f, 0.20f) : glm::vec3(1.0f, 0.5f, 0.17f);
        f.intensity = gpu.isTorch ? 1.1f : 1.25f;
    }
    if (!f.valid) return f;
    // Its own light where it carries one: a torch's colour and reach.
    for (const auto& light : model.lights) {
        if (light.type != 1) continue;
        const glm::vec3 c = light.diffuseColor;
        if (std::max({c.r, c.g, c.b}) > 0.05f) f.color = c / std::max({c.r, c.g, c.b});
        if (light.diffuseIntensity > 0.0f) f.intensity = std::clamp(light.diffuseIntensity, 0.5f, 2.5f);
        if (light.attenuationEnd > 0.0f) f.radius = std::clamp(light.attenuationEnd, 4.0f, 12.0f);
        f.atLight = true;
        f.bone = light.bone;
        f.position = light.position;
        break;
    }
    // A lamp has no light but the model's own to give, or its line's.
    if (f.atLight) f.given = false;
    if (f.lamp && !f.atLight && !f.given) f.valid = false;
    return f;
}

} // namespace

float M2Renderer::fireInteriorMix() { return fireLightTable().interiorMix; }

void M2Renderer::gatherFireSounds(const glm::vec3& center, float radius, std::vector<FireSound>& out) const {
    out.clear();
    const float radiusSq = radius * radius;
    for (const size_t index : lightInstanceIndices_) {
        if (index >= instances.size()) continue;
        const auto& instance = instances[index];
        const M2ModelGPU* model = instance.cachedModel;
        if (!model || !model->fireLight.valid || model->fireLight.lamp) continue;
        glm::vec3 pos = instance.cachedCullCenter;
        if (model->fireLight.atLight) {
            // Where the model's own light is - a torch's head - as the light does.
            glm::mat4 bone(1.0f);
            const auto& fl = model->fireLight;
            if (fl.bone >= 0 && static_cast<size_t>(fl.bone) < instance.boneMatrices.size()) {
                bone = instance.boneMatrices[static_cast<size_t>(fl.bone)];
            }
            pos = glm::vec3(instance.modelMatrix * bone * glm::vec4(fl.position, 1.0f));
        } else if (!model->particleEmitters.empty()) {
            pos = glm::vec3(0.0f);
            for (const auto& emitter : model->particleEmitters) {
                glm::mat4 bone(1.0f);
                if (emitter.bone < instance.boneMatrices.size()) bone = instance.boneMatrices[emitter.bone];
                pos += glm::vec3(instance.modelMatrix * bone * glm::vec4(emitter.position, 1.0f));
            }
            pos /= static_cast<float>(model->particleEmitters.size());
        }
        const glm::vec3 d = pos - center;
        if (glm::dot(d, d) > radiusSq) continue;
        bool merged = false;
        for (const auto& f : out) {
            if (glm::distance(f.position, pos) < 2.5f) { merged = true; break; }
        }
        if (merged) continue;
        const glm::vec3 size = (model->boundMax - model->boundMin) * instance.scale;
        int kind = 0;
        if (model->isTorch) kind = 2;
        else if (std::max(size.x, size.y) > 3.0f || model->name.find("onfire") != std::string::npos) kind = 1;
        out.push_back({.position = pos, .kind = kind});
    }
}

void M2Renderer::gatherWaterSounds(const glm::vec3& center, float radius, std::vector<WaterSound>& out) const {
    out.clear();
    const float radiusSq = radius * radius;
    for (const auto& instance : instances) {
        const M2ModelGPU* model = instance.cachedModel;
        if (!model || !(model->isWaterfall || model->isFountain)) continue;
        const glm::vec3 lo = instance.worldBoundsMin;
        const glm::vec3 hi = instance.worldBoundsMax;
        const glm::vec2 mid(0.5f * (lo.x + hi.x), 0.5f * (lo.y + hi.y));
        // A quick reject before the water query: the box's nearest point.
        const glm::vec3 nearBox = glm::clamp(center, lo, hi);
        if (glm::dot(nearBox - center, nearBox - center) > radiusSq) continue;
        glm::vec3 pos(mid, lo.z);
        int kind = 2;
        if (model->isWaterfall) {
            // From the pool it falls into - the model's own foot can stand
            // yards under the ground - up to its top, the point of that span
            // nearest the listener: a tall fall is heard beside you as you
            // climb past it, not from its foot.
            float foot = lo.z;
            if (waterLevelQuery_) {
                if (const auto level = waterLevelQuery_(glm::vec3(mid, lo.z), hi.z - lo.z)) foot = *level;
            }
            const float top = std::max(hi.z, foot);
            pos.z = std::clamp(center.z, foot, top);
            kind = (top - foot) > 12.0f ? 1 : 0;
        } else {
            pos.z = 0.5f * (lo.z + hi.z);
        }
        if (glm::dot(pos - center, pos - center) > radiusSq) continue;
        bool merged = false;
        for (const auto& w : out) {
            if (glm::distance(w.position, pos) < 4.0f) { merged = true; break; }
        }
        if (!merged) out.push_back({.position = pos, .kind = kind});
    }
}

uint32_t M2Renderer::gatherLocalLights(const glm::vec3& cameraPos,
                                       glm::vec4* outPosRadius,
                                       glm::vec4* outColorIntensity,
                                       uint32_t maxLights) const {
    lastFireLightCount_ = 0;
    lastRoomHaloMask_ = 0;
    for (const size_t i : fireVolumeInstances_) {
        if (i < instances.size()) instances[i].flameParticleFade = 1.0f;
    }
    fireVolumeInstances_.clear();
    fireVolumes_.clear();
    // The feet of the near waterfalls, where their spray hangs in the air
    // and the view through it wavers (TASK_12): the lowest fifth of each,
    // a little wider, within 45 yards, the four nearest.
    waterfallMists_.clear();
    waterfallFeet_.clear();
    if (fireVolumeParams_.enabled && fireVolumeParams_.waterfallMist) {
        std::vector<std::pair<float, FireVolume>> falls;
        for (const auto& instance : instances) {
            const M2ModelGPU* model = instance.cachedModel;
            if (!model || !model->isWaterfall) continue;
            const glm::vec3 lo = instance.worldBoundsMin;
            const glm::vec3 hi = instance.worldBoundsMax;
            glm::vec3 foot(0.5f * (lo.x + hi.x), 0.5f * (lo.y + hi.y), lo.z);
            // Where the fall meets its pool, if it falls into water: the
            // model's own foot can stand yards under the ground (Elwynn's tall
            // fall has it twenty under its pool).
            float pool = -1.0e6f;
            if (waterLevelQuery_) {
                if (const auto level = waterLevelQuery_(foot, hi.z - lo.z)) {
                    foot.z = *level;
                    pool = *level;
                }
            }
            const float dist = glm::distance(foot, cameraPos);
            if (dist > 45.0f) continue;
            FireVolume mist;
            const glm::vec3 grow(1.5f, 1.5f, 0.0f);
            mist.boxMin = glm::vec3(lo.x, lo.y, foot.z - 0.5f) - grow;
            mist.boxMax = glm::vec3(hi.x, hi.y, foot.z + std::clamp(0.15f * (hi.z - lo.z), 3.0f, 8.0f)) + grow;
            mist.pool = pool;
            // Strong enough to see against the falling water: at 0.6 it moved
            // the view three pixels and nobody saw it.
            mist.brightness = 1.6f * std::clamp((45.0f - dist) / 10.0f, 0.0f, 1.0f);
            mist.seed = std::fmod(std::abs(foot.x * 0.37f + foot.y * 0.11f), 97.0f);
            falls.push_back({dist, mist});
        }
        std::sort(falls.begin(), falls.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        for (size_t i = 0; i < falls.size() && i < 4; ++i) {
            const FireVolume& m = falls[i].second;
            waterfallMists_.push_back(m);
            // The foot: the middle of the fall's bottom, the width across its
            // longer side less the mist's margin.
            const glm::vec3 lo = m.boxMin + glm::vec3(1.5f, 1.5f, 0.0f);
            const glm::vec3 hi = m.boxMax - glm::vec3(1.5f, 1.5f, 0.0f);
            waterfallFeet_.push_back(glm::vec4(0.5f * (lo.x + hi.x), 0.5f * (lo.y + hi.y), lo.z + 0.5f,
                                               std::max(hi.x - lo.x, hi.y - lo.y)));
        }
        static size_t saidFalls = static_cast<size_t>(-1);
        if (waterfallMists_.size() != saidFalls) {
            saidFalls = waterfallMists_.size();
            LOG_INFO("Waterfall mist: ", waterfallMists_.size(), " near",
                     falls.empty() ? std::string() : ", nearest " + std::to_string(falls.front().first) + " yd");
        }
    }
    if (!outPosRadius || !outColorIntensity || maxLights == 0) return 0;

    struct Candidate {
        float distSq;
        float rank = 0.0f;  // distance as the budget weighs it (light_budget.hpp)
        glm::vec4 posRadius;
        glm::vec4 colorIntensity;
        bool flame = false;  // lamps/torches/braziers gutter; lava burns steady
        bool slowFlicker = false;  // behind glass: a slow breath, not a gutter
        uint32_t lampId = 0;
        // Fixture placement, used only to seed the flicker phase. The light's own
        // position animates with the flame, which would re-roll the phase every frame.
        glm::vec3 phaseSeed{0.0f};
        // A light of a model standing in a building's room: handed on with
        // its radius negative, and the building shader keeps it to rooms. A
        // candle in a window niche lit the outside of the abbey round it.
        bool roomOnly = false;
        // ...and that room has this light baked into its walls, so it is drawn
        // weaker. A ship's cabin is kept to its rooms without being one of these.
        bool bakedRoom = false;
        // Kept to its rooms, but its halo still shows in the air outside.
        bool keepsHalo = false;
    };
    std::vector<Candidate> candidates;
    std::vector<Candidate> fires;
    // Per fire: the box round all its flames (a grate's fires merged) and
    // which instances they are - for the fire volumes.
    struct FireGroup {
        glm::vec3 boxMin{0.0f};
        glm::vec3 boxMax{0.0f};
        bool volume = false;
        std::vector<size_t> members;
    };
    std::vector<FireGroup> fireGroups;
    const bool fireListWanted = fireParams_.enabled || fireVolumeParams_.enabled;
    // Candles throw a stronger pool than their size says: a shop's
    // candelabrum lights the wall and counter round it in a warm halo, as the
    // Reforged client shows, where at a lamp's strength the pool was lost on
    // the light round it. Less in a room: its walls have the candle baked in,
    // and at the full boost the abbey's stone burned white round every
    // candelabrum. WOWEE_CANDLE_LIGHT overrides the outdoor one to compare.
    constexpr float kRoomCandleBoost = 1.5f;
    static const float candleBoost = [] {
        const char* v = std::getenv("WOWEE_CANDLE_LIGHT");
        return v && *v ? std::clamp(static_cast<float>(std::atof(v)), 0.0f, 5.0f) : 2.0f;
    }();

    for (const size_t lightIndex : lightInstanceIndices_) {
        if (lightIndex >= instances.size()) continue;
        const auto& instance = instances[lightIndex];
        const M2ModelGPU* model = instance.cachedModel;
        const uint32_t lampId = model && model->isLanternLike ? instance.id : 0;
        if (!model || (!model->isLanternLike && !model->isTorch &&
                       !model->isBrazierOrFire && !model->isForge &&
                       !model->isLavaModel && !model->fireLight.valid &&
                       !model->isHeldLight)) continue;

        // A held light is the light its model describes, where the model puts
        // it, a little under full: it sits a few inches from the hand and hip
        // that it lights.
        if (model->isHeldLight) {
            if (model->heldLightReach <= 0.0f) continue;
            glm::mat4 boneXform(1.0f);
            if (model->heldLightBone >= 0 &&
                static_cast<size_t>(model->heldLightBone) < instance.boneMatrices.size()) {
                boneXform = instance.boneMatrices[static_cast<size_t>(model->heldLightBone)];
            }
            const glm::vec3 worldPos(instance.modelMatrix * boneXform * glm::vec4(model->heldLightPosition, 1.0f));
            const glm::vec3 delta = worldPos - cameraPos;
            const float distSq = glm::dot(delta, delta);
            if (distSq > 300.0f * 300.0f) continue;
            constexpr float kHeldLightStrength = 0.8f;
            candidates.push_back({.distSq = distSq, .posRadius = glm::vec4(worldPos, model->heldLightReach),
                                  .colorIntensity = glm::vec4(model->heldLightColor, kHeldLightStrength),
                                  .flame = true, .slowFlicker = true, .lampId = lampId, .phaseSeed = instance.position});
            continue;
        }

        // A fire, in the headset: its own light from the flames, the nearest
        // few of them first in the list (see FireLightParams).
        // A lamp lit by its line's numbers shines there too, in rooms, but as
        // the lamp it is: off the list, or a room's lanterns would push its
        // hearth out. Outdoors it stays the lamp it was, its pool for the night.
        if ((fireListWanted || model->fireLight.lamp) && model->fireLight.valid &&
            (!model->fireLight.given || (fireParams_.enabled && instance.roomAmbient.w > 0.5f))) {
            const auto& fl = model->fireLight;
            glm::vec3 worldPos(0.0f);
            if (fl.atLight) {
                glm::mat4 boneXform(1.0f);
                if (fl.bone >= 0 && static_cast<size_t>(fl.bone) < instance.boneMatrices.size()) {
                    boneXform = instance.boneMatrices[static_cast<size_t>(fl.bone)];
                }
                worldPos = glm::vec3(instance.modelMatrix * boneXform * glm::vec4(fl.position, 1.0f));
            } else if (!model->particleEmitters.empty()) {
                for (const auto& emitter : model->particleEmitters) {
                    glm::mat4 boneXform(1.0f);
                    if (emitter.bone < instance.boneMatrices.size()) boneXform = instance.boneMatrices[emitter.bone];
                    worldPos += glm::vec3(instance.modelMatrix * boneXform * glm::vec4(emitter.position, 1.0f));
                }
                worldPos /= static_cast<float>(model->particleEmitters.size());
            } else {
                worldPos = instance.cachedCullCenter;
            }
            const glm::vec3 delta = worldPos - cameraPos;
            const float distSq = glm::dot(delta, delta);
            if (distSq > 300.0f * 300.0f) continue;
            // A real lamp competes with other lamps, not with the small
            // set reserved for fires. Keep the authored point on its bone.
            if (fl.given || fl.lamp) {
                const bool inRoom = fl.given || instance.roomAmbient.w > 0.5f;
                candidates.push_back({.distSq = distSq,
                    .posRadius = glm::vec4(worldPos, fl.radius * std::clamp(instance.scale, 0.5f, 2.0f)),
                    .colorIntensity = glm::vec4(fl.color, fl.intensity),
                    .flame = true, .slowFlicker = true, .lampId = lampId, .phaseSeed = instance.position,
                    .roomOnly = inRoom || instance.lightStaysInRoom,
                    .bakedRoom = inRoom,
                    .keepsHalo = instance.lightStaysInRoom});
                continue;
            }
            // Fires laid together in one grate - the Goldshire inn has four
            // Cozy Fires in one hearth - are one light, or four pools stacked
            // into a blind white one.
            // Not a spell's flames, though they are named for fire as well: a
            // cast's are on the hands, and in the headset the volume round them
            // took in the eyes and was marched over the whole picture.
            const bool hearthLike = model->isBrazierOrFire && !model->isTorch && !model->isForge &&
                                    !model->isLanternLike && !model->followsEmitterEnabled;
            bool merged = false;
            for (size_t f = 0; f < fires.size(); ++f) {
                if (glm::distance(glm::vec3(fires[f].posRadius), worldPos) < 2.5f) {
                    merged = true;
                    if (hearthLike && fireGroups[f].volume) {
                        fireGroups[f].boxMin = glm::min(fireGroups[f].boxMin, instance.worldBoundsMin);
                        fireGroups[f].boxMax = glm::max(fireGroups[f].boxMax, instance.worldBoundsMax);
                        fireGroups[f].members.push_back(lightIndex);
                    }
                    break;
                }
            }
            if (merged) continue;
            const float radius = fl.radius * std::clamp(instance.scale, 0.5f, 2.0f);
            fires.push_back({.distSq = distSq, .posRadius = glm::vec4(worldPos, radius),
                             .colorIntensity = glm::vec4(fl.color, fl.intensity),
                             .flame = true, .lampId = lampId, .phaseSeed = instance.position,
                             .roomOnly = instance.roomAmbient.w > 0.5f || instance.lightStaysInRoom,
                                  .bakedRoom = instance.roomAmbient.w > 0.5f,
                                  .keepsHalo = instance.lightStaysInRoom});
            FireGroup group;
            group.volume = hearthLike;
            group.boxMin = instance.worldBoundsMin;
            group.boxMax = instance.worldBoundsMax;
            group.members.push_back(lightIndex);
            fireGroups.push_back(std::move(group));
            continue;
        }

        if (model->isLavaModel) {
            const glm::vec3 worldPos = instance.cachedCullCenter;
            const glm::vec3 delta = worldPos - cameraPos;
            const float distSq = glm::dot(delta, delta);
            if (distSq <= 300.0f * 300.0f) {
                const float radius = std::clamp(instance.cachedVisualRadius * 0.8f,
                                                10.0f, 35.0f);
                candidates.push_back({.distSq = distSq, .posRadius = glm::vec4(worldPos, radius),
                                      .colorIntensity = glm::vec4(1.0f, 0.28f, 0.035f, 1.75f),
                                      .flame = false, .lampId = lampId, .phaseSeed = instance.position,
                                      .roomOnly = instance.roomAmbient.w > 0.5f || instance.lightStaysInRoom,
                                  .bakedRoom = instance.roomAmbient.w > 0.5f,
                                  .keepsHalo = instance.lightStaysInRoom});
            }
        }

        bool hasBatchLight = false;
        for (const auto& batch : model->batches) {
            if (!batch.glowCardLike || !batch.lanternGlowHint) continue;
            // One light a fixture. Reforged's candelabrum carries two glow
            // batches over the same four candles, and each threw its own pool
            // twelve yards round - two dozen candelabra in the Goldshire inn
            // and the room was a blaze from floor to rafters.
            if (hasBatchLight) break;

            glm::vec3 worldPos;
            if (model->isGroundFire &&
                !model->particleEmitters.empty()) {
                worldPos = glm::vec3(std::numeric_limits<float>::max());
                for (const auto& emitter : model->particleEmitters) {
                    glm::mat4 boneXform(1.0f);
                    if (emitter.bone < instance.boneMatrices.size()) {
                        boneXform = instance.boneMatrices[emitter.bone];
                    }
                    const glm::vec3 emitterWorld = glm::vec3(
                        instance.modelMatrix * boneXform * glm::vec4(emitter.position, 1.0f));
                    if (emitterWorld.z < worldPos.z) worldPos = emitterWorld;
                }
            } else {
                worldPos = animatedBatchLightWorldCenter(instance, batch);
            }
            const glm::vec3 delta = worldPos - cameraPos;
            const float distSq = glm::dot(delta, delta);
            // Keep tunnel/interior fixtures resident well before their lit
            // surfaces enter view; the shader's radius still bounds the work.
            if (distSq > 300.0f * 300.0f) continue;

            // The reach comes from the glow card's size - a lamp's card is
            // about its flame. Cards spread over several candles have the
            // spread for a size, not a flame's, so they light as a candle does.
            float radius = std::clamp(batch.glowSize * instance.scale * 8.0f, 5.0f, 12.0f);
            float intensity = 1.35f;
            if (batch.glowSpread) {
                radius = 6.0f * std::max(instance.scale, 0.5f);
                intensity = 1.1f;
            }
            if (model->isCandle) intensity *= instance.roomAmbient.w > 0.5f ? kRoomCandleBoost : candleBoost;
            glm::vec3 color(1.0f, 0.58f, 0.22f);
            if (batch.glowTint == 1) color = glm::vec3(0.42f, 0.68f, 1.0f);
            else if (batch.glowTint == 2) color = glm::vec3(1.0f, 0.24f, 0.14f);
            candidates.push_back({.distSq = distSq, .posRadius = glm::vec4(worldPos, radius),
                                  .colorIntensity = glm::vec4(color, intensity), .flame = true,
                                  .lampId = lampId, .phaseSeed = instance.position,
                                  .roomOnly = instance.roomAmbient.w > 0.5f || instance.lightStaysInRoom,
                                  .bakedRoom = instance.roomAmbient.w > 0.5f,
                                  .keepsHalo = instance.lightStaysInRoom});
            hasBatchLight = true;
        }

        // Candles, hearth fires, campfires, torches and forges express their
        // flame purely as particle emitters, with no glow-card batch for the
        // path above - so without this they lit nothing at all. One light at
        // the emitter centroid; chandeliers with an authored glow batch stay
        // represented by that batch rather than by five separate lights.
        const bool openFlame = model->isBrazierOrFire || model->isTorch ||
                               model->isGroundFire || model->isForge;
        if (!hasBatchLight && (model->isLanternLike || openFlame) &&
            !model->particleEmitters.empty()) {
            glm::vec3 worldPos(0.0f);
            uint32_t emitterCount = 0;
            for (const auto& emitter : model->particleEmitters) {
                glm::mat4 boneXform(1.0f);
                if (emitter.bone < instance.boneMatrices.size()) {
                    boneXform = instance.boneMatrices[emitter.bone];
                }
                worldPos += glm::vec3(instance.modelMatrix * boneXform *
                                      glm::vec4(emitter.position, 1.0f));
                emitterCount++;
            }
            if (emitterCount > 0) {
                worldPos /= static_cast<float>(emitterCount);
                const glm::vec3 delta = worldPos - cameraPos;
                const float distSq = glm::dot(delta, delta);
                if (distSq <= 300.0f * 300.0f) {
                    const bool chandelier =
                        model->name.find("Chandelier") != std::string::npos ||
                        model->name.find("chandelier") != std::string::npos;
                    // A hearth or campfire throws light much further than a
                    // candle, and burns oranger than a lamp wick.
                    float radius    = chandelier ? 10.0f : 5.0f;
                    float intensity = chandelier ? 1.25f : 0.85f;
                    // A lamp on a post hangs its flame three yards up or more,
                    // where five yards of reach left the ground a faint
                    // smudge. Reach the ground and as far again round it.
                    const float flameHeight = worldPos.z - instance.position.z;
                    if (!chandelier && !openFlame && flameHeight > 2.5f) {
                        radius    = flameHeight + 6.5f;
                        intensity = 1.2f;
                    }
                    glm::vec3 color(1.0f, 0.58f, 0.22f);
                    if (openFlame) {
                        // Local lights are not shadowed, so this radius is the
                        // distance the glow reaches straight through whatever
                        // surrounds the fire. At 11 a hearth fire lit its entire
                        // chimney from the inside out and the brickwork read as
                        // though it were glowing. Keep the reach close to the
                        // firebox and let the sprite and flames carry the rest.
                        radius    = model->isTorch ? 3.0f : 3.5f;
                        intensity = model->isTorch ? 0.95f : 1.05f;
                        color     = glm::vec3(1.0f, 0.50f, 0.18f);
                    }
                    if (model->isCandle) intensity *= instance.roomAmbient.w > 0.5f ? kRoomCandleBoost : candleBoost;
                    candidates.push_back({.distSq = distSq,
                        .posRadius = glm::vec4(worldPos, radius),
                        .colorIntensity = glm::vec4(color, intensity),
                        .flame = true, .slowFlicker = model->hasLanternGlass,
                        .lampId = lampId, .phaseSeed = instance.position,
                        .roomOnly = instance.roomAmbient.w > 0.5f || instance.lightStaysInRoom,
                                  .bakedRoom = instance.roomAmbient.w > 0.5f,
                                  .keepsHalo = instance.lightStaysInRoom});
                }
            }
        }
    }

    for (Candidate& c : candidates) c.rank = std::sqrt(c.distSq) * (c.bakedRoom ? kBakedRoomRank : 1.0f);
    const auto nearer = [](const Candidate& a, const Candidate& b) { return a.rank < b.rank; };
    std::vector<uint32_t> fireOrder(fires.size());
    for (uint32_t i = 0; i < fireOrder.size(); ++i) fireOrder[i] = i;
    std::sort(fireOrder.begin(), fireOrder.end(),
              [&](uint32_t a, uint32_t b) { return fires[a].distSq < fires[b].distSq; });

    // The nearest hearths burn as volumes: full inside the distance less two
    // yards, fading out over those two, their flame particles fading in.
    if (fireVolumeParams_.enabled && fireVolumeParams_.volumes && fireVolumePipeline_) {
        constexpr uint32_t kMaxVolumes = 4;
        const float reach = std::max(fireVolumeParams_.maxDistance, 3.0f);
        for (const uint32_t f : fireOrder) {
            if (fireVolumes_.size() >= kMaxVolumes) break;
            const float dist = std::sqrt(fires[f].distSq);
            if (dist >= reach) break;
            const FireGroup& group = fireGroups[f];
            if (!group.volume) continue;
            const float fade = std::clamp((reach - dist) / 2.0f, 0.0f, 1.0f);
            FireVolume v;
            v.boxMin = group.boxMin;
            v.boxMax = group.boxMax;
            // The flames rise above the logs: at least 1.3 yards over the
            // grate's floor, and 0.6 over the top of the wood.
            v.boxMax.z = std::max(group.boxMax.z + 0.6f, group.boxMin.z + 1.3f);
            v.brightness = fade * fireFlicker(fires[f].phaseSeed, fireParams_.seconds,
                                              fireParams_.flicker);
            v.seed = std::fmod(std::abs(fires[f].phaseSeed.x * 0.37f + fires[f].phaseSeed.y * 0.11f), 97.0f);
            fireVolumes_.push_back(v);
            for (const size_t i : group.members) {
                if (i < instances.size()) {
                    instances[i].flameParticleFade = 1.0f - fade;
                    fireVolumeInstances_.push_back(i);
                }
            }
        }
    }

    const uint32_t fireCount = fireParams_.enabled
        ? std::min<uint32_t>({static_cast<uint32_t>(fires.size()), fireParams_.maxLights, maxLights})
        : 0u;
    lastFireLightCount_ = fireCount;
    if (fireCount > 0) {
        const float fireCutoff = fireCount < fires.size()
            ? std::min(std::sqrt(fires[fireOrder[fireCount]].distSq), kLocalLightReach) : kLocalLightReach;
        for (uint32_t i = 0; i < fireCount; ++i) {
            const Candidate& c = fires[fireOrder[i]];
            outPosRadius[i] = c.posRadius;
            if (c.roomOnly) outPosRadius[i].w = -outPosRadius[i].w;
            if (c.keepsHalo && i < 64) lastRoomHaloMask_ |= uint64_t{1} << i;
            outColorIntensity[i] = c.colorIntensity;
            outColorIntensity[i].w *= c.slowFlicker
                ? lanternBreath(c.phaseSeed)
                : fireFlicker(c.phaseSeed, fireParams_.seconds, fireParams_.flicker);
            if (c.slowFlicker && !c.bakedRoom) outColorIntensity[i].w *= headsetNightLamp();
            outColorIntensity[i].w *= lightBudgetFade(std::sqrt(c.distSq), fireCutoff);
        }
        outPosRadius += fireCount;
        outColorIntensity += fireCount;
        maxLights -= fireCount;
    }
    const uint32_t count = std::min<uint32_t>(maxLights,
        static_cast<uint32_t>(candidates.size()));
    // One more than is taken: the first left out says where the rest fade.
    const size_t ranked = std::min<size_t>(static_cast<size_t>(count) + 1, candidates.size());
    std::partial_sort(candidates.begin(), candidates.begin() + static_cast<std::ptrdiff_t>(ranked),
                      candidates.end(), nearer);
    const float cutoff = count < candidates.size() ? std::min(candidates[count].rank, kLocalLightReach)
                                                   : kLocalLightReach;
    lastLightCandidates_ = candidates.size();
    lastLightCutoff_ = cutoff;
    // Trace local illumination separately from geometry and billboard glow.
    // A single fixture may have multiple emitters in the light budget.
    static const bool trace = core::envFlagEnabled("WOWEE_VISIBILITY_TRACE", false);
    if (trace) {
        std::vector<uint32_t> selected;
        selected.reserve(count + fireCount);
        for (uint32_t i = 0; i < fireCount; ++i)
            if (auto id = fires[fireOrder[i]].lampId) selected.push_back(id);
        for (uint32_t i = 0; i < count; ++i)
            if (auto id = candidates[i].lampId) selected.push_back(id);
        std::sort(selected.begin(), selected.end());
        selected.erase(std::unique(selected.begin(), selected.end()), selected.end());
        const auto report = [&](uint32_t id, const char* event) {
            auto it = instanceIndexById.find(id);
            if (it == instanceIndexById.end()) return;
            const auto& lamp = instances[it->second];
            LOG_INFO("Lamp light event=", event, " instance=", id,
                     " distance=", glm::distance(lamp.position, cameraPos),
                     " selected=", count + fireCount, " candidates=", candidates.size() + fires.size());
        };
        for (auto id : selected)
            if (!std::binary_search(tracedLampLights_.begin(), tracedLampLights_.end(), id)) report(id, "on");
        for (auto id : tracedLampLights_)
            if (!std::binary_search(selected.begin(), selected.end(), id)) report(id, "off");
        tracedLampLights_.swap(selected);
    }
    if (count == 0) return fireCount;
    // Guttering is applied to the light itself, not just the glow sprite: the
    // pool of light a lamp throws on the ground and nearby walls is what the eye
    // actually reads as firelight, so modulating the sprite alone was too subtle
    // to notice.
    const float flickerSeconds = lampFlickerClockSeconds();
    for (uint32_t i = 0; i < count; ++i) {
        outPosRadius[i] = candidates[i].posRadius;
        if (candidates[i].roomOnly) outPosRadius[i].w = -outPosRadius[i].w;
        if (candidates[i].keepsHalo && fireCount + i < 64) lastRoomHaloMask_ |= uint64_t{1} << (fireCount + i);
        outColorIntensity[i] = candidates[i].colorIntensity;
        outColorIntensity[i].w *= lightBudgetFade(candidates[i].rank, cutoff);
        if (candidates[i].flame) {
            // A flame behind a lantern's glass breathes, with its glass.
            outColorIntensity[i].w *= candidates[i].slowFlicker
                ? lanternBreath(candidates[i].phaseSeed)
                : lampFlicker(candidates[i].phaseSeed, flickerSeconds, 0.82f, 0.12f, 0.06f);
            // A lamp is lit for the night: by day its pool is lost in the sun.
            // Not in a room, which has no sun to lose it in and no night either.
            if (!candidates[i].bakedRoom) outColorIntensity[i].w *= (1.0f + 0.6f * nightGlow_) * headsetNightLamp();
        }
    }
    return fireCount + count;
}

/// The nine main-pass pipelines, built once at startup and again after a
/// device loss.
///
/// Both paths used to build them: initialize() here and recreatePipelines() in
/// m2_renderer_instance.cpp, which was a copy of these 190 lines that had
/// drifted only in its comments. Eighty-seven overlapping twelve-line blocks -
/// the largest duplicate in the tree. A change to any blend state, depth mode
/// or vertex layout landed in whichever copy was in front of whoever made it,
/// and the one that did not get it only showed after a device loss.
///
/// The one thing that genuinely differed is the ribbon pipeline layout, which
/// is created here and is now created only when there is not one already: the
/// rebuild destroys pipelines and keeps layouts.
bool M2Renderer::buildMainPassPipelines(VkDescriptorSetLayout perFrameLayout) {
    VkDevice device = vkCtx_->getDevice();

    // --- Load shaders ---
    rendering::VkShaderModule m2Vert, m2Frag;
    rendering::VkShaderModule particleVert, particleFrag;
    rendering::VkShaderModule smokeVert, smokeFrag;

    (void)m2Vert.loadFromFile(device, "assets/shaders/m2.vert.spv");
    (void)m2Frag.loadFromFile(device, "assets/shaders/m2.frag.spv");
    (void)particleVert.loadFromFile(device, "assets/shaders/m2_particle.vert.spv");
    (void)particleFrag.loadFromFile(device, "assets/shaders/m2_particle.frag.spv");
    (void)smokeVert.loadFromFile(device, "assets/shaders/m2_smoke.vert.spv");
    (void)smokeFrag.loadFromFile(device, "assets/shaders/m2_smoke.frag.spv");

    if (!m2Vert.isValid() || !m2Frag.isValid()) {
        LOG_ERROR("M2: Missing required shaders, cannot build pipelines");
        return false;
    }

    VkRenderPass mainPass = vkCtx_->getImGuiRenderPass();

    // --- Build M2 model pipelines ---
    // Vertex input: 18 floats = 72 bytes stride
    // loc 0: vec3 pos (0), loc 1: vec3 normal (12), loc 2: vec2 uv0 (24),
    // loc 5: vec2 uv1 (32), loc 3: vec4 boneWeights (40), loc 4: vec4 boneIndices (56)
    VkVertexInputBindingDescription m2Binding{};
    m2Binding.binding = 0;
    m2Binding.stride = 18 * sizeof(float);
    m2Binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

    std::vector<VkVertexInputAttributeDescription> m2Attrs = {
        {.location = 0, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = 0},                     // position
        {.location = 1, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = 3 * sizeof(float)},     // normal
        {.location = 2, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT, .offset = 6 * sizeof(float)},        // texCoord0
        {.location = 5, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT, .offset = 8 * sizeof(float)},        // texCoord1
        {.location = 3, .binding = 0, .format = VK_FORMAT_R32G32B32A32_SFLOAT, .offset = 10 * sizeof(float)}, // boneWeights
        {.location = 4, .binding = 0, .format = VK_FORMAT_R32G32B32A32_SFLOAT, .offset = 14 * sizeof(float)}, // boneIndices (float)
    };

    // Pipeline derivatives - opaque is the base, others derive from it for shared state optimization
    auto buildM2Pipeline = [&](VkPipelineColorBlendAttachmentState blendState, bool depthWrite,
                               VkPipelineCreateFlags flags = 0, VkPipeline basePipeline = VK_NULL_HANDLE,
                               bool alphaToCoverage = false, uint32_t leafMode = 0) -> VkPipeline {
        const uint32_t enabled = leafMode;
        const VkSpecializationMapEntry entry{0, 0, sizeof(enabled)};
        const VkSpecializationInfo spec{1, &entry, sizeof(enabled), &enabled};
        auto fragment = m2Frag.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT);
        auto vertex = m2Vert.stageInfo(VK_SHADER_STAGE_VERTEX_BIT);
        if (leafMode) vertex.pSpecializationInfo = fragment.pSpecializationInfo = &spec;
        auto builder = PipelineBuilder()
            .setShaders(vertex, fragment)
            .setVertexInput({m2Binding}, m2Attrs)
            .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
            .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE)
            // The sky model tests depth but never writes it. Its vertices are
            // pushed to the far plane, so the test is what lets ground drawn
            // before it occlude it, and a write would put the far plane over
            // everything drawn after.
            .setDepthTest(true, skyMode_ ? false : depthWrite, VK_COMPARE_OP_LESS_OR_EQUAL)
            .setColorBlendAttachment(blendState)
            .setMultisample(vkCtx_->getMsaaSamples());
        // MSAA alpha-to-coverage dithers the shader's sharpened cutout alpha
        // across samples for smooth foliage/leaf silhouettes.
        if (alphaToCoverage) builder.setAlphaToCoverage(true);
        return builder
            .setLayout(pipelineLayout_)
            .setRenderPass(mainPass)
            .setDynamicStates(viewportAndScissorDynamic())
            .setFlags(flags)
            .setBasePipeline(basePipeline)
            .build(device, vkCtx_->getPipelineCache());
    };

    opaquePipeline_ = buildM2Pipeline(PipelineBuilder::blendDisabled(), true,
                                      VK_PIPELINE_CREATE_ALLOW_DERIVATIVES_BIT);
    alphaTestPipeline_ = buildM2Pipeline(PipelineBuilder::blendAlpha(), true,
                                         VK_PIPELINE_CREATE_DERIVATIVE_BIT, opaquePipeline_);
    // Every alpha-tested batch - a canopy, a fern, a tuft of clutter - is drawn
    // through this one. Alpha-to-coverage spreads the shader's sharpened alpha
    // across the samples, so a leaf edge is a coverage ramp rather than a
    // binary in-or-out, and the distance fade has somewhere to land: on the
    // opaque pipeline the cutout path used to bind, both were computed and
    // then thrown away, which is why a canopy read as one hard-edged blob and
    // a doodad popped rather than faded. Blending stays off, so it is still an
    // opaque pass: order-independent, depth written, no halo where a leaf
    // drawn early sits over the sky.
    cutoutPipeline_ = buildM2Pipeline(PipelineBuilder::blendDisabled(), true,
                                      VK_PIPELINE_CREATE_DERIVATIVE_BIT, opaquePipeline_,
                                      /*alphaToCoverage=*/true);
#ifdef WOWEE_VR
    if (!skyMode_ && (core::envFlagEnabled("WOWEE_VR_LEAF_COMPARE", false) ||
                     core::envFlagEnabled("WOWEE_VR_LEAF", true))) {
        leafPipeline_ = buildM2Pipeline(PipelineBuilder::blendDisabled(), true,
                                        VK_PIPELINE_CREATE_DERIVATIVE_BIT, opaquePipeline_, true, 1);
        if (core::envFlagEnabled("WOWEE_VR_VERTEX_TINT", false) ||
            core::envFlagEnabled("WOWEE_VR_SURFACE_COMPARE", false)) {
            tintedLeafPipeline_ = buildM2Pipeline(PipelineBuilder::blendDisabled(), true,
                                                  VK_PIPELINE_CREATE_DERIVATIVE_BIT, opaquePipeline_, true, 2);
            if (!tintedLeafPipeline_) LOG_WARNING("M2: vertex tint unavailable, keeping fragment tint");
        }
    }
#endif
    alphaPipeline_ = buildM2Pipeline(PipelineBuilder::blendAlpha(), false,
                                     VK_PIPELINE_CREATE_DERIVATIVE_BIT, opaquePipeline_);
    // A blended material without the no-depth-write flag (0x10) writes depth,
    // as the client does: a translucent statue's near faces must hide its far
    // ones, or its inside shows through.
    alphaDepthPipeline_ = buildM2Pipeline(PipelineBuilder::blendAlpha(), true,
                                          VK_PIPELINE_CREATE_DERIVATIVE_BIT, opaquePipeline_);
    additivePipeline_ = buildM2Pipeline(PipelineBuilder::blendAdditive(), false,
                                        VK_PIPELINE_CREATE_DERIVATIVE_BIT, opaquePipeline_);

    // --- Build particle pipelines ---
    if (particleVert.isValid() && particleFrag.isValid()) {
        VkVertexInputBindingDescription pBind{};
        pBind.binding = 0;
        pBind.stride = 9 * sizeof(float); // pos3 + color4 + size1 + tile1
        pBind.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

        std::vector<VkVertexInputAttributeDescription> pAttrs = {
            {.location = 0, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = 0},                    // position
            {.location = 1, .binding = 0, .format = VK_FORMAT_R32G32B32A32_SFLOAT, .offset = 3 * sizeof(float)}, // color
            {.location = 2, .binding = 0, .format = VK_FORMAT_R32_SFLOAT, .offset = 7 * sizeof(float)},          // size
            {.location = 3, .binding = 0, .format = VK_FORMAT_R32_SFLOAT, .offset = 8 * sizeof(float)},          // tile
        };

        auto buildParticlePipeline = [&](VkPipelineColorBlendAttachmentState blend) -> VkPipeline {
            return PipelineBuilder()
                .setShaders(particleVert.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
                            particleFrag.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
                .setVertexInput({pBind}, pAttrs)
                .setTopology(VK_PRIMITIVE_TOPOLOGY_POINT_LIST)
                .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE)
                .setDepthTest(true, false, VK_COMPARE_OP_LESS_OR_EQUAL)
                .setColorBlendAttachment(blend)
                .setMultisample(vkCtx_->getMsaaSamples())
                .setLayout(particlePipelineLayout_)
                .setRenderPass(mainPass)
                .setDynamicStates(viewportAndScissorDynamic())
                .build(device, vkCtx_->getPipelineCache());
        };

        // m2_particle.frag writes its colour already multiplied by its alpha,
        // so the blended pipeline takes the source colour as it is. Blending
        // it by its alpha again drew every smoke and mist at alpha squared:
        // the green fog round a diseased wolf came out a dark smudge. The
        // additive one keeps it - fires and glows were tuned that way.
        VkPipelineColorBlendAttachmentState premultiplied = PipelineBuilder::blendAlpha();
        premultiplied.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
        particlePipeline_ = buildParticlePipeline(premultiplied);
        particleAdditivePipeline_ = buildParticlePipeline(PipelineBuilder::blendAdditive());
    }

    // --- Fire volume pipeline (TASK_10): a box with no vertex buffer, every
    // face drawn (the shader keeps the far one), no depth test - the ray
    // stops at the scene's depth itself - and light added to what is there.
    if (fireVolumeLayout_) {
        rendering::VkShaderModule volVert, volFrag;
        if (volVert.loadFromFile(device, "assets/shaders/fire_volume.vert.spv") &&
            volFrag.loadFromFile(device, "assets/shaders/fire_volume.frag.spv")) {
            VkPipelineColorBlendAttachmentState add{};
            add.blendEnable = VK_TRUE;
            add.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
            add.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
            add.colorBlendOp = VK_BLEND_OP_ADD;
            add.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
            add.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            add.alphaBlendOp = VK_BLEND_OP_ADD;
            add.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                 VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
            fireVolumePipeline_ = PipelineBuilder()
                .setShaders(volVert.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
                            volFrag.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
                .setVertexInput({}, {})
                .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
                .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE)
                .setDepthTest(false, false, VK_COMPARE_OP_ALWAYS)
                .setColorBlendAttachment(add)
                .setMultisample(vkCtx_->getMsaaSamples())
                .setLayout(fireVolumeLayout_)
                .setRenderPass(mainPass)
                .setDynamicStates(viewportAndScissorDynamic())
                .build(device, vkCtx_->getPipelineCache());
        } else {
            LOG_WARNING("Fire volume shaders missing - no fire volumes");
        }
        // Heat haze: the same box, writing the shifted copy of the scene
        // over what is there, unblended.
        rendering::VkShaderModule hazeFrag;
        if (fireHazeLayout_ && volVert.isValid() &&
            hazeFrag.loadFromFile(device, "assets/shaders/fire_haze.frag.spv")) {
            // Colour only: the eye's alpha is what its glow is masked by, and
            // written as one the haze's box showed through the glow as a
            // darker rectangle.
            VkPipelineColorBlendAttachmentState colourOnly = PipelineBuilder::blendDisabled();
            colourOnly.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
            fireHazePipeline_ = PipelineBuilder()
                .setShaders(volVert.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
                            hazeFrag.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
                .setVertexInput({}, {})
                .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
                .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE)
                .setDepthTest(false, false, VK_COMPARE_OP_ALWAYS)
                .setColorBlendAttachment(colourOnly)
                .setMultisample(vkCtx_->getMsaaSamples())
                .setLayout(fireHazeLayout_)
                .setRenderPass(mainPass)
                .setDynamicStates(viewportAndScissorDynamic())
                .build(device, vkCtx_->getPipelineCache());
        }
        hazeFrag.destroy();
        volVert.destroy();
        volFrag.destroy();
    }

    // --- Build smoke pipeline ---
    if (smokeVert.isValid() && smokeFrag.isValid()) {
        VkVertexInputBindingDescription sBind{};
        sBind.binding = 0;
        sBind.stride = 6 * sizeof(float); // pos3 + lifeRatio1 + size1 + isSpark1
        sBind.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

        std::vector<VkVertexInputAttributeDescription> sAttrs = {
            {.location = 0, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = 0},           // position
            {.location = 1, .binding = 0, .format = VK_FORMAT_R32_SFLOAT, .offset = 3 * sizeof(float)}, // lifeRatio
            {.location = 2, .binding = 0, .format = VK_FORMAT_R32_SFLOAT, .offset = 4 * sizeof(float)}, // size
            {.location = 3, .binding = 0, .format = VK_FORMAT_R32_SFLOAT, .offset = 5 * sizeof(float)}, // isSpark
        };

        smokePipeline_ = PipelineBuilder()
            .setShaders(smokeVert.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
                        smokeFrag.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
            .setVertexInput({sBind}, sAttrs)
            .setTopology(VK_PRIMITIVE_TOPOLOGY_POINT_LIST)
            .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE)
            .setDepthTest(true, false, VK_COMPARE_OP_LESS_OR_EQUAL)
            .setColorBlendAttachment(PipelineBuilder::blendAlpha())
            .setMultisample(vkCtx_->getMsaaSamples())
            .setLayout(smokePipelineLayout_)
            .setRenderPass(mainPass)
            .setDynamicStates(viewportAndScissorDynamic())
            .build(device, vkCtx_->getPipelineCache());
    }

    // --- Build ribbon pipelines ---
    // Vertex format: pos(3) + color(3) + alpha(1) + uv(2) = 9 floats = 36 bytes
    {
        rendering::VkShaderModule ribVert, ribFrag;
        (void)ribVert.loadFromFile(device, "assets/shaders/m2_ribbon.vert.spv");
        (void)ribFrag.loadFromFile(device, "assets/shaders/m2_ribbon.frag.spv");
        if (ribVert.isValid() && ribFrag.isValid()) {
            // Reuse particleTexLayout_ for set 1 (single texture sampler).
            // Only once: a pipeline layout outlives the pipelines built from
            // it, and a device-loss rebuild destroys the pipelines alone. The
            // rebuild path used to be a copy of this function that simply did
            // not have these six lines, which is the whole reason the two
            // could drift.
            if (ribbonPipelineLayout_ == VK_NULL_HANDLE) {
                VkDescriptorSetLayout ribLayouts[] = {perFrameLayout, particleTexLayout_};
                VkPipelineLayoutCreateInfo lci{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
                lci.setLayoutCount = 2;
                lci.pSetLayouts = ribLayouts;
                vkCreatePipelineLayout(device, &lci, nullptr, &ribbonPipelineLayout_);
            }

            VkVertexInputBindingDescription rBind{};
            rBind.binding = 0;
            rBind.stride = 9 * sizeof(float);
            rBind.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

            std::vector<VkVertexInputAttributeDescription> rAttrs = {
                {.location = 0, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = 0},                    // pos
                {.location = 1, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = 3 * sizeof(float)},    // color
                {.location = 2, .binding = 0, .format = VK_FORMAT_R32_SFLOAT,       .offset = 6 * sizeof(float)},    // alpha
                {.location = 3, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT,    .offset = 7 * sizeof(float)},    // uv
            };

            auto buildRibbonPipeline = [&](VkPipelineColorBlendAttachmentState blend) -> VkPipeline {
                return PipelineBuilder()
                    .setShaders(ribVert.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
                                ribFrag.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
                    .setVertexInput({rBind}, rAttrs)
                    .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP)
                    .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE)
                    .setDepthTest(true, false, VK_COMPARE_OP_LESS_OR_EQUAL)
                    .setColorBlendAttachment(blend)
                    .setMultisample(vkCtx_->getMsaaSamples())
                    .setLayout(ribbonPipelineLayout_)
                    .setRenderPass(mainPass)
                    .setDynamicStates(viewportAndScissorDynamic())
                    .build(device, vkCtx_->getPipelineCache());
            };

            ribbonPipeline_         = buildRibbonPipeline(PipelineBuilder::blendAlpha());
            ribbonAdditivePipeline_ = buildRibbonPipeline(PipelineBuilder::blendAdditive());
        }
        ribVert.destroy(); ribFrag.destroy();
    }

    // Clean up shader modules
    m2Vert.destroy(); m2Frag.destroy();
    particleVert.destroy(); particleFrag.destroy();
    smokeVert.destroy(); smokeFrag.destroy();

    return true;
}

bool M2Renderer::initialize(VkContext* ctx, VkDescriptorSetLayout perFrameLayout,
                            pipeline::AssetManager* assets) {
    if (initialized_) { assetManager = assets; return true; }
    vkCtx_ = ctx;
    assetManager = assets;

    // Announce the renderer diagnostics this build understands, and which of
    // them are active. A run that logs this line is definitely a build that has
    // them, which takes the guesswork out of "did that binary include the fix?".
    LOG_INFO("M2 render diagnostics available (NO_PARTICLES/NO_RIBBONS/NO_SKINNING): ",
             "particles=", core::envFlagEnabled("WOWEE_M2_NO_PARTICLES") ? "OFF" : "on",
             " ribbons=", core::envFlagEnabled("WOWEE_M2_NO_RIBBONS") ? "OFF" : "on",
             " skinning=", core::envFlagEnabled("WOWEE_M2_NO_SKINNING") ? "OFF" : "on",
             " maxBonesPerInstance=", kMaxBonesPerInstance);

    // Instance storage grows to tens of thousands as a session explores, and
    // each doubling reallocates the whole thing mid-frame: measured at 8.9ms
    // crossing 32k and 18.5ms crossing 64k, doubling again each time. Take that
    // allocation up front, where a stall is invisible.
    instances.reserve(65536);

    const unsigned hc = std::thread::hardware_concurrency();
    const size_t availableCores = (hc > 1u) ? static_cast<size_t>(hc - 1u) : 1ull;
    // Keep headroom for other frame tasks: M2 gets about half of non-main cores by default.
    const size_t defaultAnimThreads = std::max<size_t>(1, availableCores / 2);
    numAnimThreads_ = static_cast<uint32_t>(std::max<size_t>(
        1, envSizeOrDefault("WOWEE_M2_ANIM_THREADS", defaultAnimThreads)));
    LOG_INFO("Initializing M2 renderer (Vulkan, ", numAnimThreads_, " anim threads)...");

    VkDevice device = vkCtx_->getDevice();

    // --- Descriptor set layouts ---

    // Material set layout (set 1): binding 0 = sampler2D, binding 2 = M2Material UBO
    // (M2Params moved to push constants alongside model matrix)
    {
        VkDescriptorSetLayoutBinding bindings[3] = {};
        bindings[0].binding = 0;
        bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[0].descriptorCount = 1;
        bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        bindings[1].binding = 2;
        bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        bindings[1].descriptorCount = 1;
        bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        // binding 3: the batch's second texture (white for a one-texture batch)
        bindings[2].binding = 3;
        bindings[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[2].descriptorCount = 1;
        bindings[2].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

        VkDescriptorSetLayoutCreateInfo ci{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        ci.bindingCount = 3;
        ci.pBindings = bindings;
        vkCreateDescriptorSetLayout(device, &ci, nullptr, &materialSetLayout_);
    }

    // Bone set layout (set 2): binding 0 = STORAGE_BUFFER (bone matrices)
    {
        VkDescriptorSetLayoutBinding binding{};
        binding.binding = 0;
        binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        binding.descriptorCount = 1;
        binding.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;

        VkDescriptorSetLayoutCreateInfo ci{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        ci.bindingCount = 1;
        ci.pBindings = &binding;
        vkCreateDescriptorSetLayout(device, &ci, nullptr, &boneSetLayout_);
    }

    // Instance data set layout (set 3): binding 0 = STORAGE_BUFFER (per-instance data)
    {
        VkDescriptorSetLayoutBinding binding{};
        binding.binding = 0;
        binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        binding.descriptorCount = 1;
        binding.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;

        VkDescriptorSetLayoutCreateInfo ci{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        ci.bindingCount = 1;
        ci.pBindings = &binding;
        vkCreateDescriptorSetLayout(device, &ci, nullptr, &instanceSetLayout_);
    }

    // Particle texture set layout (set 1 for particles): binding 0 = sampler2D
    {
        VkDescriptorSetLayoutBinding binding{};
        binding.binding = 0;
        binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        binding.descriptorCount = 1;
        binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

        VkDescriptorSetLayoutCreateInfo ci{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        ci.bindingCount = 1;
        ci.pBindings = &binding;
        vkCreateDescriptorSetLayout(device, &ci, nullptr, &particleTexLayout_);
    }

    // --- Descriptor pools ---
    {
        VkDescriptorPoolSize sizes[] = {
            {.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 2 * MAX_MATERIAL_SETS + 256},  // two textures a batch
            {.type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .descriptorCount = MAX_MATERIAL_SETS + 256},
        };
        VkDescriptorPoolCreateInfo ci{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.maxSets = MAX_MATERIAL_SETS + 256;
        ci.poolSizeCount = 2;
        ci.pPoolSizes = sizes;
        ci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        vkCreateDescriptorPool(device, &ci, nullptr, &materialDescPool_);
    }
    {
        VkDescriptorPoolSize sizes[] = {
            {.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = MAX_BONE_SETS},
        };
        VkDescriptorPoolCreateInfo ci{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.maxSets = MAX_BONE_SETS;
        ci.poolSizeCount = 1;
        ci.pPoolSizes = sizes;
        ci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        vkCreateDescriptorPool(device, &ci, nullptr, &boneDescPool_);
    }

    // Create a small identity-bone SSBO + descriptor set so that non-animated
    // draws always have a valid set 2 bound.  The Intel ANV driver segfaults
    // on vkCmdDrawIndexed when a declared descriptor set slot is unbound.
    {
        // Single identity matrix (bone 0 = identity)
        glm::mat4 identity(1.0f);
        VkBufferCreateInfo bci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = sizeof(glm::mat4);
        bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
        aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo allocInfo{};
        vmaCreateBuffer(ctx->getAllocator(), &bci, &aci,
                        &dummyBoneBuffer_, &dummyBoneAlloc_, &allocInfo);
        if (allocInfo.pMappedData) {
            memcpy(allocInfo.pMappedData, &identity, sizeof(identity));
        }

        dummyBoneSet_ = allocateBoneSet();
        if (dummyBoneSet_) {
            VkDescriptorBufferInfo bufInfo{};
            bufInfo.buffer = dummyBoneBuffer_;
            bufInfo.offset = 0;
            bufInfo.range = sizeof(glm::mat4);
            VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            write.dstSet = dummyBoneSet_;
            write.dstBinding = 0;
            write.descriptorCount = 1;
            write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            write.pBufferInfo = &bufInfo;
            vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
        }
    }

    // Mega bone SSBO - consolidates all animated instance bones into one buffer per frame.
    // Slot 0 = identity matrix (for non-animated instances), slots 1..N = animated instances.
    {
        const VkDeviceSize megaSize = VkDeviceSize(MEGA_BONE_MATRIX_CAPACITY) * sizeof(glm::mat4);
        glm::mat4 identity(1.0f);
        for (int i = 0; i < 2; i++) {
            VkBufferCreateInfo bci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bci.size = megaSize;
            bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
            VmaAllocationCreateInfo aci{};
            aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
            aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
            VmaAllocationInfo allocInfo{};
            vmaCreateBuffer(ctx->getAllocator(), &bci, &aci,
                            &megaBoneBuffer_[i], &megaBoneAlloc_[i], &allocInfo);
            megaBoneMapped_[i] = allocInfo.pMappedData;

            // Slot 0: identity matrix (for non-animated instances)
            if (megaBoneMapped_[i]) {
                memcpy(megaBoneMapped_[i], &identity, sizeof(identity));
            }

            megaBoneSet_[i] = allocateBoneSet();
            if (megaBoneSet_[i]) {
                VkDescriptorBufferInfo bufInfo{};
                bufInfo.buffer = megaBoneBuffer_[i];
                bufInfo.offset = 0;
                bufInfo.range = megaSize;
                VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                write.dstSet = megaBoneSet_[i];
                write.dstBinding = 0;
                write.descriptorCount = 1;
                write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                write.pBufferInfo = &bufInfo;
                vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
            }
        }

        // Fresh buffers hold no bone data - invalidate any per-instance upload
        // tracking so prepareRender() re-uploads everything (defensive: instances
        // are normally empty when this runs, but re-init must not skip uploads).
        for (auto& inst : instances) {
            inst.megaBoneUploadedSlot[0] = inst.megaBoneUploadedSlot[1] = 0;
        }
    }

    // Instance data SSBO - per-frame buffer holding per-instance transforms, fade, bones.
    // Shader reads instanceData[push.instanceDataOffset + gl_InstanceIndex].
    {
        static_assert(sizeof(M2InstanceGPU) == 160, "M2InstanceGPU must be 160 bytes (std430)");

        // Descriptor pool for 2 sets (double-buffered)
        VkDescriptorPoolSize poolSize{.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 2};
        VkDescriptorPoolCreateInfo poolCi{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        poolCi.maxSets = 2;
        poolCi.poolSizeCount = 1;
        poolCi.pPoolSizes = &poolSize;
        if (vkCreateDescriptorPool(device, &poolCi, nullptr, &instanceDescPool_) != VK_SUCCESS)
            return false;

        for (uint32_t i = 0; i < 2; i++) {
            VkDescriptorSetAllocateInfo setAi{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            setAi.descriptorPool = instanceDescPool_;
            setAi.descriptorSetCount = 1;
            setAi.pSetLayouts = &instanceSetLayout_;
            if (vkAllocateDescriptorSets(device, &setAi, &instanceSet_[i]) != VK_SUCCESS ||
                !allocateInstanceBuffer(i, INITIAL_INSTANCE_DATA)) {
                LOG_ERROR("M2Renderer: failed to allocate instance data for slot ", i);
                return false;
            }
        }
    }

    // GPU frustum culling - compute pipeline, buffers, descriptors.
    // Compute shader tests each instance bounding sphere against 6 frustum planes + distance.
    // Output: uint visibility[] read back by CPU to skip culled instances in sortedVisible_ build.
    {
        static_assert(sizeof(CullInstanceGPU) == 32, "CullInstanceGPU must be 32 bytes (std430)");
        static_assert(sizeof(CullUniformsGPU) == 272, "CullUniformsGPU must be 272 bytes (std140)");

        // Descriptor set layout: binding 0 = UBO (frustum+camera), 1 = SSBO (input), 2 = SSBO (output)
        VkDescriptorSetLayoutBinding bindings[3] = {};
        bindings[0].binding = 0;
        bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        bindings[0].descriptorCount = 1;
        bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        bindings[1].binding = 1;
        bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bindings[1].descriptorCount = 1;
        bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        bindings[2].binding = 2;
        bindings[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bindings[2].descriptorCount = 1;
        bindings[2].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

        VkDescriptorSetLayoutCreateInfo layoutCi{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        layoutCi.bindingCount = 3;
        layoutCi.pBindings = bindings;
        vkCreateDescriptorSetLayout(device, &layoutCi, nullptr, &cullSetLayout_);

        // Pipeline layout (no push constants - everything via UBO)
        VkPipelineLayoutCreateInfo plCi{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        plCi.setLayoutCount = 1;
        plCi.pSetLayouts = &cullSetLayout_;
        vkCreatePipelineLayout(device, &plCi, nullptr, &cullPipelineLayout_);

        // Load compute shader
        rendering::VkShaderModule cullComp;
        if (!cullComp.loadFromFile(device, "assets/shaders/m2_cull.comp.spv")) {
            LOG_ERROR("M2Renderer: failed to load m2_cull.comp.spv - GPU culling disabled");
        } else {
            VkComputePipelineCreateInfo cpCi{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            cpCi.stage = cullComp.stageInfo(VK_SHADER_STAGE_COMPUTE_BIT);
            cpCi.layout = cullPipelineLayout_;
            if (vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpCi, nullptr, &cullPipeline_) != VK_SUCCESS) {
                LOG_ERROR("M2Renderer: failed to create cull compute pipeline");
                cullPipeline_ = VK_NULL_HANDLE;
            }
            cullComp.destroy();
        }

        // HiZ-aware cull pipeline (Phase 6.3 Option B)
        // Uses set 0 (same as frustum-only) + set 1 (HiZ pyramid sampler from HiZSystem).
        // The HiZ descriptor set layout is created lazily when hizSystem_ is set, but the
        // pipeline layout and shader are created now if the shader is available.
        rendering::VkShaderModule cullHiZComp;
        if (cullHiZComp.loadFromFile(device, "assets/shaders/m2_cull_hiz.comp.spv")) {
            // HiZ cull set 1 layout: single combined image sampler (the HiZ pyramid)
            VkDescriptorSetLayoutBinding hizBinding{};
            hizBinding.binding = 0;
            hizBinding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            hizBinding.descriptorCount = 1;
            hizBinding.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

            VkDescriptorSetLayout hizSamplerLayout = VK_NULL_HANDLE;
            VkDescriptorSetLayoutCreateInfo hizLayoutCi{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            hizLayoutCi.bindingCount = 1;
            hizLayoutCi.pBindings = &hizBinding;
            vkCreateDescriptorSetLayout(device, &hizLayoutCi, nullptr, &hizSamplerLayout);

            VkDescriptorSetLayout hizSetLayouts[2] = {cullSetLayout_, hizSamplerLayout};
            VkPipelineLayoutCreateInfo hizPlCi{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
            hizPlCi.setLayoutCount = 2;
            hizPlCi.pSetLayouts = hizSetLayouts;
            vkCreatePipelineLayout(device, &hizPlCi, nullptr, &cullHiZPipelineLayout_);

            VkComputePipelineCreateInfo hizCpCi{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            hizCpCi.stage = cullHiZComp.stageInfo(VK_SHADER_STAGE_COMPUTE_BIT);
            hizCpCi.layout = cullHiZPipelineLayout_;
            if (vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &hizCpCi, nullptr, &cullHiZPipeline_) != VK_SUCCESS) {
                LOG_WARNING("M2Renderer: failed to create HiZ cull compute pipeline - HiZ disabled");
                cullHiZPipeline_ = VK_NULL_HANDLE;
                vkDestroyPipelineLayout(device, cullHiZPipelineLayout_, nullptr);
                cullHiZPipelineLayout_ = VK_NULL_HANDLE;
            } else {
                LOG_INFO("M2Renderer: HiZ occlusion cull pipeline created");
            }

            // The hizSamplerLayout is now owned by the pipeline layout; we don't track it
            // separately because the pipeline layout keeps a ref. But actually Vulkan
            // requires us to keep it alive. Store it where HiZSystem will provide it.
            // For now, we can destroy it since the pipeline layout was already created.
            vkDestroyDescriptorSetLayout(device, hizSamplerLayout, nullptr);

            cullHiZComp.destroy();
        } else {
            LOG_INFO("M2Renderer: m2_cull_hiz.comp.spv not found - HiZ occlusion culling not available");
        }

        // Descriptor pool: 2 sets × 3 descriptors each (1 UBO + 2 SSBO)
        VkDescriptorPoolSize poolSizes[2] = {};
        poolSizes[0] = {.type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .descriptorCount = 2};
        poolSizes[1] = {.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 4};  // 2 input + 2 output
        VkDescriptorPoolCreateInfo poolCi{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        poolCi.maxSets = 2;
        poolCi.poolSizeCount = 2;
        poolCi.pPoolSizes = poolSizes;
        vkCreateDescriptorPool(device, &poolCi, nullptr, &cullDescPool_);

        const VkDeviceSize uniformSize = sizeof(CullUniformsGPU);
        const VkDeviceSize inputSize   = MAX_CULL_INSTANCES * sizeof(CullInstanceGPU);
        const VkDeviceSize outputSize  = MAX_CULL_INSTANCES * sizeof(uint32_t);

        for (int i = 0; i < 2; i++) {
            // Uniform buffer (frustum planes + camera)
            {
                VkBufferCreateInfo bci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
                bci.size = uniformSize;
                bci.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
                VmaAllocationCreateInfo aci{};
                aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
                aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
                VmaAllocationInfo ai{};
                vmaCreateBuffer(ctx->getAllocator(), &bci, &aci,
                                &cullUniformBuffer_[i], &cullUniformAlloc_[i], &ai);
                cullUniformMapped_[i] = ai.pMappedData;
            }
            // Input SSBO (per-instance cull data)
            {
                VkBufferCreateInfo bci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
                bci.size = inputSize;
                bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
                VmaAllocationCreateInfo aci{};
                aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
                aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
                VmaAllocationInfo ai{};
                vmaCreateBuffer(ctx->getAllocator(), &bci, &aci,
                                &cullInputBuffer_[i], &cullInputAlloc_[i], &ai);
                cullInputMapped_[i] = ai.pMappedData;
            }
            // Output SSBO (visibility flags - GPU writes, CPU reads)
            {
                VkBufferCreateInfo bci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
                bci.size = outputSize;
                bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
                VmaAllocationCreateInfo aci{};
                aci.usage = VMA_MEMORY_USAGE_GPU_TO_CPU;
                aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
                VmaAllocationInfo ai{};
                vmaCreateBuffer(ctx->getAllocator(), &bci, &aci,
                                &cullOutputBuffer_[i], &cullOutputAlloc_[i], &ai);
                cullOutputMapped_[i] = ai.pMappedData;
            }

            // Allocate and write descriptor set
            VkDescriptorSetAllocateInfo setAi{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            setAi.descriptorPool = cullDescPool_;
            setAi.descriptorSetCount = 1;
            setAi.pSetLayouts = &cullSetLayout_;
            vkAllocateDescriptorSets(device, &setAi, &cullSet_[i]);

            VkDescriptorBufferInfo uboInfo{.buffer = cullUniformBuffer_[i], .offset = 0, .range = uniformSize};
            VkDescriptorBufferInfo inputInfo{.buffer = cullInputBuffer_[i], .offset = 0, .range = inputSize};
            VkDescriptorBufferInfo outputInfo{.buffer = cullOutputBuffer_[i], .offset = 0, .range = outputSize};

            VkWriteDescriptorSet writes[3] = {};
            writes[0] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            writes[0].dstSet = cullSet_[i];
            writes[0].dstBinding = 0;
            writes[0].descriptorCount = 1;
            writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            writes[0].pBufferInfo = &uboInfo;

            writes[1] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            writes[1].dstSet = cullSet_[i];
            writes[1].dstBinding = 1;
            writes[1].descriptorCount = 1;
            writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[1].pBufferInfo = &inputInfo;

            writes[2] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            writes[2].dstSet = cullSet_[i];
            writes[2].dstBinding = 2;
            writes[2].descriptorCount = 1;
            writes[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[2].pBufferInfo = &outputInfo;

            vkUpdateDescriptorSets(device, 3, writes, 0, nullptr);
        }
    }

    // --- Pipeline layouts ---

    // Main M2 pipeline layout: set 0 = perFrame, set 1 = material, set 2 = bones, set 3 = instances
    // Push constant: int texCoordSet + int isFoliage + int instanceDataOffset
    //              + float swayRefHeight + float swayAmp + float plantHeight
    //              + vec3 crown centre + vec3 crown half size, as scalars (48 bytes)
    {
        VkDescriptorSetLayout setLayouts[] = {perFrameLayout, materialSetLayout_, boneSetLayout_, instanceSetLayout_};
        VkPushConstantRange pushRange{};
        pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
        pushRange.offset = 0;
        pushRange.size = 48;

        VkPipelineLayoutCreateInfo ci{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        ci.setLayoutCount = 4;
        ci.pSetLayouts = setLayouts;
        ci.pushConstantRangeCount = 1;
        ci.pPushConstantRanges = &pushRange;
        vkCreatePipelineLayout(device, &ci, nullptr, &pipelineLayout_);
    }

    // Particle pipeline layout: set 0 = perFrame, set 1 = particleTex,
    // set 2 = scene depth for soft particles (same single-sampler layout).
    // Push constant: vec2 tileCount + int alphaKey + int flags (16 bytes)
    {
        VkDescriptorSetLayout setLayouts[] = {perFrameLayout, particleTexLayout_, particleTexLayout_};
        VkPushConstantRange pushRanges[2]{};
        pushRanges[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        pushRanges[0].offset = 0;
        pushRanges[0].size = 16; // vec2 + int + int
        pushRanges[1].stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
        pushRanges[1].offset = kParticleSizePushOffset;
        pushRanges[1].size = sizeof(ParticleSizePush);

        VkPipelineLayoutCreateInfo ci{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        ci.setLayoutCount = 3;
        ci.pSetLayouts = setLayouts;
        ci.pushConstantRangeCount = 2;
        ci.pPushConstantRanges = pushRanges;
        vkCreatePipelineLayout(device, &ci, nullptr, &particlePipelineLayout_);
    }

    // Fire volume layout: set 0 = perFrame, set 1 = scene depth; push: box
    // min/max and parameters, three vec4 for both stages.
    {
        VkDescriptorSetLayout setLayouts[] = {perFrameLayout, particleTexLayout_};
        VkPushConstantRange range{};
        range.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
        range.offset = 0;
        range.size = 3 * sizeof(glm::vec4);
        VkPipelineLayoutCreateInfo ci{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        ci.setLayoutCount = 2;
        ci.pSetLayouts = setLayouts;
        ci.pushConstantRangeCount = 1;
        ci.pPushConstantRanges = &range;
        vkCreatePipelineLayout(device, &ci, nullptr, &fireVolumeLayout_);
        // The heat haze adds the scene's colour copy as set 2.
        VkDescriptorSetLayout hazeLayouts[] = {perFrameLayout, particleTexLayout_, particleTexLayout_};
        ci.setLayoutCount = 3;
        ci.pSetLayouts = hazeLayouts;
        vkCreatePipelineLayout(device, &ci, nullptr, &fireHazeLayout_);
    }

    // Smoke pipeline layout: set 0 = perFrame
    // Push constant: float screenHeight (4 bytes)
    {
        VkDescriptorSetLayout setLayouts[] = {perFrameLayout};
        VkPushConstantRange pushRange{};
        pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
        pushRange.offset = 0;
        pushRange.size = 4;

        VkPipelineLayoutCreateInfo ci{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        ci.setLayoutCount = 1;
        ci.pSetLayouts = setLayouts;
        ci.pushConstantRangeCount = 1;
        ci.pPushConstantRanges = &pushRange;
        vkCreatePipelineLayout(device, &ci, nullptr, &smokePipelineLayout_);
    }

    perFrameLayout_ = perFrameLayout;
    if (!buildMainPassPipelines(perFrameLayout)) return false;

    // --- Create dynamic particle buffers (mapped for CPU writes) ---
    {
        VkBufferCreateInfo bci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;

        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
        aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;

        const auto createMapped = [&](VkDeviceSize bytes, ::VkBuffer& buffer, VmaAllocation& alloc) -> void* {
            bci.size = bytes;
            VmaAllocationInfo info{};
            if (vmaCreateBuffer(vkCtx_->getAllocator(), &bci, &aci, &buffer, &alloc, &info) != VK_SUCCESS ||
                !info.pMappedData) {
                LOG_ERROR("M2Renderer: could not allocate a mapped effect buffer of ", bytes, " bytes");
                return nullptr;
            }
            return info.pMappedData;
        };
        static_assert(kFlameBufferFrames == MAX_FRAMES_IN_FLIGHT);
        for (uint32_t f = 0; f < kFlameBufferFrames; ++f) {
            smokeVBMapped_[f] = createMapped(MAX_SMOKE_PARTICLES * 6 * sizeof(float), smokeVB_[f], smokeVBAlloc_[f]);
            ribbonVBMapped_[f] = createMapped(MAX_RIBBON_VERTS * 9 * sizeof(float), ribbonVB_[f], ribbonVBAlloc_[f]);
            m2ParticleVBMapped_[f] = createMapped(MAX_M2_PARTICLE_VERTS * 9 * sizeof(float), m2ParticleVB_[f], m2ParticleVBAlloc_[f]);
            glowVBMapped_[f] = createMapped(MAX_GLOW_SPRITES * 9 * sizeof(float), glowVB_[f], glowVBAlloc_[f]);
        }
    }

    // --- Create white fallback texture ---
    {
        uint8_t white[] = {255, 255, 255, 255};
        whiteTexture_ = std::make_unique<VkTexture>();
        whiteTexture_->upload(*vkCtx_, white, 1, 1, VK_FORMAT_R8G8B8A8_UNORM);
        whiteTexture_->createSampler(device, VK_FILTER_LINEAR, VK_FILTER_LINEAR, VK_SAMPLER_ADDRESS_MODE_REPEAT);
    }

    // --- Generate soft radial gradient glow texture ---
    {
        static constexpr int SZ = 64;
        std::vector<uint8_t> px(SZ * SZ * 4);
        float half = SZ / 2.0f;
        for (int y = 0; y < SZ; y++) {
            for (int x = 0; x < SZ; x++) {
                float dx = (x + 0.5f - half) / half;
                float dy = (y + 0.5f - half) / half;
                float r = std::sqrt(dx * dx + dy * dy);
                float a = std::max(0.0f, 1.0f - r);
                a = a * a; // Quadratic falloff
                int idx = (y * SZ + x) * 4;
                px[idx + 0] = 255;
                px[idx + 1] = 255;
                px[idx + 2] = 255;
                px[idx + 3] = static_cast<uint8_t>(a * 255);
            }
        }
        glowTexture_ = std::make_unique<VkTexture>();
        glowTexture_->upload(*vkCtx_, px.data(), SZ, SZ, VK_FORMAT_R8G8B8A8_UNORM);
        glowTexture_->createSampler(device, VK_FILTER_LINEAR, VK_FILTER_LINEAR, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
        // Pre-allocate glow texture descriptor set (reused every frame).
        //
        // Valid, not merely built: upload and createSampler both answer nothing
        // here, and a texture missing either writes a null view and sampler
        // into this set for the glow pass to sample. The bind site already
        // skips a null set, so leaving it unallocated loses the glow sprites
        // rather than the device.
        if (glowTexture_->isValid() && particleTexLayout_ && materialDescPool_) {
            VkDescriptorSetAllocateInfo ai{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            ai.descriptorPool = materialDescPool_;
            ai.descriptorSetCount = 1;
            ai.pSetLayouts = &particleTexLayout_;
            if (vkAllocateDescriptorSets(device, &ai, &glowTexDescSet_) == VK_SUCCESS) {
                VkDescriptorImageInfo imgInfo = glowTexture_->descriptorInfo();
                VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                write.dstSet = glowTexDescSet_;
                write.dstBinding = 0;
                write.descriptorCount = 1;
                write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                write.pImageInfo = &imgInfo;
                vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
            }
        }
    }
    textureCacheBudgetBytes_ =
        envSizeMBOrDefault("WOWEE_M2_TEX_CACHE_MB", 4096) * 1024ull * 1024ull;
    modelCacheLimit_ = envSizeMBOrDefault("WOWEE_M2_MODEL_LIMIT", 6000);
    LOG_INFO("M2 texture cache budget: ", textureCacheBudgetBytes_ / (1024 * 1024), " MB");
    LOG_INFO("M2 model cache limit: ", modelCacheLimit_);

    LOG_INFO("M2 renderer initialized (Vulkan)");
    initialized_ = true;
    return true;
}

bool M2Renderer::allocateInstanceBuffer(uint32_t slot, uint32_t capacity) {
    const auto alloc = vkCtx_->getAllocator();
    VkBufferCreateInfo bci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = sizeof(M2InstanceGPU) * capacity;
    bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
    aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocationInfo info{};
    ::VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = nullptr;
    if (vmaCreateBuffer(alloc, &bci, &aci, &buffer, &allocation, &info) != VK_SUCCESS)
        return false;
    if (!info.pMappedData) {
        vmaDestroyBuffer(alloc, buffer, allocation);
        return false;
    }

    VkDescriptorBufferInfo binding{buffer, 0, bci.size};
    VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = instanceSet_[slot];
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    write.pBufferInfo = &binding;
    vkUpdateDescriptorSets(vkCtx_->getDevice(), 1, &write, 0, nullptr);

    // Retain the previous buffer on any allocation failure.
    destroy(alloc, instanceBuffer_[slot], instanceAlloc_[slot]);
    instanceBuffer_[slot] = buffer;
    instanceAlloc_[slot] = allocation;
    instanceMapped_[slot] = info.pMappedData;
    instanceCapacity_[slot] = capacity;
    return true;
}

void M2Renderer::invalidateCullOutput(uint32_t frameIndex) {
    // Called once after the slot fence, before recording either eye.
    if (frameIndex < 2) instanceCanGrow_[frameIndex] = true;
    // On non-HOST_COHERENT memory, VMA-mapped GPU→CPU buffers need explicit
    // invalidation so the CPU cache sees the latest GPU writes.
    if (frameIndex < 2 && cullOutputAlloc_[frameIndex]) {
        vmaInvalidateAllocation(vkCtx_->getAllocator(), cullOutputAlloc_[frameIndex], 0, VK_WHOLE_SIZE);
    }
}

void M2Renderer::shutdown() {
    LOG_INFO("Shutting down M2 renderer...");
    if (!vkCtx_) return;

    vkDeviceWaitIdle(vkCtx_->getDevice());
    VkDevice device = vkCtx_->getDevice();
    VmaAllocator alloc = vkCtx_->getAllocator();

    // Delete model GPU resources
    for (auto& [id, model] : models) {
        destroyModelGPU(model);
    }
    models.clear();
    pinnedModelIds_.clear();

    // Destroy instance bone buffers
    for (auto& inst : instances) {
        destroyInstanceBones(inst);
    }
    instances.clear();
    signFades_.clear();
    clearAuxIndices();
    spatialGrid.clear();
    instanceIndexById.clear();
    modelParticleOwner_.clear();
    modelParticlePool_.clear();
    deadModelParticles_.clear();
    instanceDedupMap_.clear();
    // Model and bone destruction above is deferred; drain it now while the
    // descriptor pools are still alive.
    vkCtx_->flushDeferredCleanup();

    // Delete cached textures. ~VkTexture is empty by design -- it has no device
    // or allocator to free with -- so clearing the map on its own drops the
    // unique_ptrs and leaks every image, view and allocation behind them.
    for (auto& [path, entry] : textureCache) {
        if (entry.texture) entry.texture->destroy(device, alloc);
    }
    textureCache.clear();
    // The singletons the cache never held. Same reason as above: a
    // unique_ptr<VkTexture> releases nothing on its own.
    if (whiteTexture_) { whiteTexture_->destroy(device, alloc); whiteTexture_.reset(); }
    if (glowTexture_)  { glowTexture_->destroy(device, alloc);  glowTexture_.reset(); }
    textureCacheBytes_ = 0;
    textureCacheCounter_ = 0;
    texturePropsByPtr_.clear();
    failedTextureCache_.clear();
    failedTextureRetryAt_.clear();
    loggedTextureLoadFails_.clear();
    textureLookupSerial_ = 0;
    textureBudgetRejectWarnings_ = 0;
    whiteTexture_.reset();
    glowTexture_.reset();

    // Clean up particle/ribbon buffers
    for (uint32_t f = 0; f < kFlameBufferFrames; ++f) {
        destroy(alloc, smokeVB_[f], smokeVBAlloc_[f]);
        destroy(alloc, ribbonVB_[f], ribbonVBAlloc_[f]);
        smokeVBMapped_[f] = nullptr;
        ribbonVBMapped_[f] = nullptr;
        destroy(alloc, m2ParticleVB_[f], m2ParticleVBAlloc_[f]);
        destroy(alloc, glowVB_[f], glowVBAlloc_[f]);
        m2ParticleVBMapped_[f] = nullptr;
        glowVBMapped_[f] = nullptr;
    }
    smokeParticles.clear();

    // Destroy pipelines
    auto destroyPipeline = [&](VkPipeline& p) { if (p) { vkDestroyPipeline(device, p, nullptr); p = VK_NULL_HANDLE; } };
    destroyPipeline(opaquePipeline_);
    destroyPipeline(cutoutPipeline_);
    destroyPipeline(tintedLeafPipeline_);
    destroyPipeline(leafPipeline_);
    destroyPipeline(alphaTestPipeline_);
    destroyPipeline(alphaPipeline_);
    destroyPipeline(alphaDepthPipeline_);
    destroyPipeline(additivePipeline_);
    destroyPipeline(particlePipeline_);
    destroyPipeline(particleAdditivePipeline_);
    destroyPipeline(fireVolumePipeline_);
    destroyPipeline(fireHazePipeline_);
    destroyPipeline(smokePipeline_);
    destroyPipeline(ribbonPipeline_);
    destroyPipeline(ribbonAdditivePipeline_);

    destroy(device, pipelineLayout_);
    destroy(device, particlePipelineLayout_);
    destroy(device, fireVolumeLayout_);
    destroy(device, fireHazeLayout_);
    if (particleDepthPool_) {
        vkDestroyDescriptorPool(device, particleDepthPool_, nullptr);
        particleDepthPool_ = VK_NULL_HANDLE;
        for (auto& set : particleDepthSets_) set = VK_NULL_HANDLE;
        for (auto& view : particleDepthViews_) view = VK_NULL_HANDLE;
        for (auto& set : sceneColorSets_) set = VK_NULL_HANDLE;
        for (auto& view : sceneColorViews_) view = VK_NULL_HANDLE;
    }
    destroy(device, smokePipelineLayout_);
    destroy(device, ribbonPipelineLayout_);

    // Destroy descriptor pools and layouts
    destroy(alloc, dummyBoneBuffer_, dummyBoneAlloc_);
    // dummyBoneSet_ is freed implicitly when boneDescPool_ is destroyed
    dummyBoneSet_ = VK_NULL_HANDLE;
    // Mega bone SSBO cleanup (sets freed implicitly with boneDescPool_)
    for (int i = 0; i < 2; i++) {
        destroy(alloc, megaBoneBuffer_[i], megaBoneAlloc_[i]);
        megaBoneMapped_[i] = nullptr;
        megaBoneSet_[i] = VK_NULL_HANDLE;
    }
    destroy(device, materialDescPool_);
    if (boneDescPool_) {
        if (boneDescPoolGeneration_) boneDescPoolGeneration_->fetch_add(1, std::memory_order_relaxed);
        vkDestroyDescriptorPool(device, boneDescPool_, nullptr);
        boneDescPool_ = VK_NULL_HANDLE;
    }
    // Instance data SSBO cleanup (sets freed with instanceDescPool_)
    for (int i = 0; i < 2; i++) {
        destroy(alloc, instanceBuffer_[i], instanceAlloc_[i]);
        instanceMapped_[i] = nullptr;
        instanceCapacity_[i] = 0;
        instanceCanGrow_[i] = false;
        instanceSet_[i] = VK_NULL_HANDLE;
    }
    destroy(device, instanceDescPool_);

    // GPU frustum culling compute pipeline + buffers cleanup
    destroy(device, cullHiZPipeline_);
    destroy(device, cullHiZPipelineLayout_);
    destroy(device, cullPipeline_);
    destroy(device, cullPipelineLayout_);
    for (int i = 0; i < 2; i++) {
        destroy(alloc, cullUniformBuffer_[i], cullUniformAlloc_[i]);
        destroy(alloc, cullInputBuffer_[i], cullInputAlloc_[i]);
        destroy(alloc, cullOutputBuffer_[i], cullOutputAlloc_[i]);
        cullUniformMapped_[i] = cullInputMapped_[i] = cullOutputMapped_[i] = nullptr;
        cullSet_[i] = VK_NULL_HANDLE;
    }
    destroy(device, cullDescPool_);
    destroy(device, cullSetLayout_);

    destroy(device, materialSetLayout_);
    destroy(device, boneSetLayout_);
    destroy(device, instanceSetLayout_);
    destroy(device, particleTexLayout_);

    // Destroy shadow resources
    destroyPipeline(shadowPipeline_);
    destroy(device, shadowPipelineLayout_);
    for (auto& pool : shadowTexPool_) { if (pool) { vkDestroyDescriptorPool(device, pool, nullptr); pool = VK_NULL_HANDLE; } }
    destroyShadowParamsSet(device, alloc, shadowParams_);

    initialized_ = false;
}

void M2Renderer::destroyModelGPU(M2ModelGPU& model) {
    if (!vkCtx_) return;
    releaseRtModel(model);
    VmaAllocator alloc = vkCtx_->getAllocator();
    destroy(alloc, model.vertexBuffer, model.vertexAlloc);
    destroy(alloc, model.indexBuffer, model.indexAlloc);
    VkDevice device = vkCtx_->getDevice();
    for (auto& batch : model.batches) {
        if (batch.materialSet) { vkFreeDescriptorSets(device, materialDescPool_, 1, &batch.materialSet); batch.materialSet = VK_NULL_HANDLE; }
        destroy(alloc, batch.materialUBO, batch.materialUBOAlloc);
    }
    // Free pre-allocated particle texture descriptor sets
    for (auto& pSet : model.particleTexSets) {
        if (pSet) { vkFreeDescriptorSets(device, materialDescPool_, 1, &pSet); pSet = VK_NULL_HANDLE; }
    }
    model.particleTexSets.clear();
    // Free ribbon texture descriptor sets
    for (auto& rSet : model.ribbonTexSets) {
        if (rSet) { vkFreeDescriptorSets(device, materialDescPool_, 1, &rSet); rSet = VK_NULL_HANDLE; }
    }
    model.ribbonTexSets.clear();
}

void M2Renderer::destroyInstanceBones(M2Instance& inst, bool defer) {
    if (!vkCtx_) return;
    releaseInstanceBones(*vkCtx_, boneDescPool_, boneDescPoolGeneration_, inst, defer);
}

VkDescriptorSet M2Renderer::allocateMaterialSet() {
    VkDescriptorSetAllocateInfo ai{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = materialDescPool_;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &materialSetLayout_;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkResult result = vkAllocateDescriptorSets(vkCtx_->getDevice(), &ai, &set);
    if (result != VK_SUCCESS) {
        LOG_ERROR("M2Renderer: material descriptor set allocation failed (", result, ")");
        return VK_NULL_HANDLE;
    }
    return set;
}

VkDescriptorSet M2Renderer::allocateBoneSet() {
    VkDescriptorSetAllocateInfo ai{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = boneDescPool_;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &boneSetLayout_;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkResult result = vkAllocateDescriptorSets(vkCtx_->getDevice(), &ai, &set);
    if (result != VK_SUCCESS) {
        LOG_ERROR("M2Renderer: bone descriptor set allocation failed (", result, ")");
        return VK_NULL_HANDLE;
    }
    return set;
}

// ---------------------------------------------------------------------------
// M2 collision mesh: build spatial grid + classify triangles
// ---------------------------------------------------------------------------
void M2ModelGPU::CollisionMesh::build() {
    if (indices.size() < 3 || vertices.empty()) return;
    triCount = static_cast<uint32_t>(indices.size() / 3);

    // Bounding box for grid
    glm::vec3 bmin(std::numeric_limits<float>::max());
    glm::vec3 bmax(-std::numeric_limits<float>::max());
    for (const auto& v : vertices) {
        bmin = glm::min(bmin, v);
        bmax = glm::max(bmax, v);
    }

    boundsMin = bmin;
    boundsMax = bmax;
    gridOrigin = glm::vec2(bmin.x, bmin.y);
    gridCellsX = std::max(1, std::min(32, static_cast<int>(std::ceil((bmax.x - bmin.x) / CELL_SIZE))));
    gridCellsY = std::max(1, std::min(32, static_cast<int>(std::ceil((bmax.y - bmin.y) / CELL_SIZE))));

    cellFloorTris.resize(static_cast<size_t>(gridCellsX) * static_cast<size_t>(gridCellsY));
    cellWallTris.resize(static_cast<size_t>(gridCellsX) * static_cast<size_t>(gridCellsY));
    triBounds.resize(triCount);

    for (uint32_t ti = 0; ti < triCount; ti++) {
        uint16_t i0 = indices[ti * 3];
        uint16_t i1 = indices[ti * 3 + 1];
        uint16_t i2 = indices[ti * 3 + 2];
        if (i0 >= vertices.size() || i1 >= vertices.size() || i2 >= vertices.size()) continue;

        const auto& v0 = vertices[i0];
        const auto& v1 = vertices[i1];
        const auto& v2 = vertices[i2];

        triBounds[ti].minZ = std::min({v0.z, v1.z, v2.z});
        triBounds[ti].maxZ = std::max({v0.z, v1.z, v2.z});

        glm::vec3 normal = glm::cross(v1 - v0, v2 - v0);
        float normalLen = glm::length(normal);
        float absNz = (normalLen > 0.001f) ? std::abs(normal.z / normalLen) : 0.0f;
        bool isFloor = (absNz >= 0.35f);  // ~70° max slope (relaxed for steep stairs)
        bool isWall  = (absNz < 0.65f);

        float triMinX = std::min({v0.x, v1.x, v2.x});
        float triMaxX = std::max({v0.x, v1.x, v2.x});
        float triMinY = std::min({v0.y, v1.y, v2.y});
        float triMaxY = std::max({v0.y, v1.y, v2.y});

        int cxMin = std::clamp(static_cast<int>((triMinX - gridOrigin.x) / CELL_SIZE), 0, gridCellsX - 1);
        int cxMax = std::clamp(static_cast<int>((triMaxX - gridOrigin.x) / CELL_SIZE), 0, gridCellsX - 1);
        int cyMin = std::clamp(static_cast<int>((triMinY - gridOrigin.y) / CELL_SIZE), 0, gridCellsY - 1);
        int cyMax = std::clamp(static_cast<int>((triMaxY - gridOrigin.y) / CELL_SIZE), 0, gridCellsY - 1);

        for (int cy = cyMin; cy <= cyMax; cy++) {
            for (int cx = cxMin; cx <= cxMax; cx++) {
                int ci = cy * gridCellsX + cx;
                if (isFloor) cellFloorTris[ci].push_back(ti);
                if (isWall)  cellWallTris[ci].push_back(ti);
            }
        }
    }
}

/// The triangles of one cell array that a query box reaches, deduplicated.
///
/// Floors and walls are asked separately and the two queries differed in one
/// token: which array they read. A triangle spanning several cells is filed
/// under each, so the sort and unique are not tidiness - a caller that tests
/// the same triangle twice counts two hits, and a raycast then reports an even
/// number of crossings where there was one surface.
void M2ModelGPU::CollisionMesh::gatherTrisInRange(
        const std::vector<std::vector<uint32_t>>& cells,
        float minX, float minY, float maxX, float maxY,
        std::vector<uint32_t>& out) const {
    out.clear();
    if (gridCellsX == 0 || gridCellsY == 0) return;

    const int cxMin = std::clamp(static_cast<int>((minX - gridOrigin.x) / CELL_SIZE), 0, gridCellsX - 1);
    const int cxMax = std::clamp(static_cast<int>((maxX - gridOrigin.x) / CELL_SIZE), 0, gridCellsX - 1);
    const int cyMin = std::clamp(static_cast<int>((minY - gridOrigin.y) / CELL_SIZE), 0, gridCellsY - 1);
    const int cyMax = std::clamp(static_cast<int>((maxY - gridOrigin.y) / CELL_SIZE), 0, gridCellsY - 1);

    const size_t cellCount = static_cast<size_t>(cxMax - cxMin + 1) *
                             static_cast<size_t>(cyMax - cyMin + 1);
    out.reserve(cellCount * 8);
    for (int cy = cyMin; cy <= cyMax; cy++) {
        for (int cx = cxMin; cx <= cxMax; cx++) {
            const auto& cell = cells[cy * gridCellsX + cx];
            out.insert(out.end(), cell.begin(), cell.end());
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
}

void M2ModelGPU::CollisionMesh::getFloorTrisInRange(
        float minX, float minY, float maxX, float maxY,
        std::vector<uint32_t>& out) const {
    gatherTrisInRange(cellFloorTris, minX, minY, maxX, maxY, out);
}

void M2ModelGPU::CollisionMesh::getWallTrisInRange(
        float minX, float minY, float maxX, float maxY,
        std::vector<uint32_t>& out) const {
    gatherTrisInRange(cellWallTris, minX, minY, maxX, maxY, out);
}

bool M2Renderer::hasModel(uint32_t modelId) const {
    return models.find(modelId) != models.end();
}

namespace {

// Which batches of a forge are the fire, as opposed to the stone and iron it is
// built from. classifyBatchTexture already recognises flame and glow cards; the
// forge adds coals, lava and the reflect textures Blizzard uses for hot metal,
// none of which carry a flame token in their name.
bool isForgeFireTexture(const std::string& texKeyLower,
                        const M2BatchTexClassification& tcls) {
    if (tcls.hasFlameToken || tcls.likelyFlame || tcls.hasGlowToken
        || tcls.hasGlowCardToken) {
        return true;
    }
    static constexpr std::string_view kEmberTokens[] = {
        "cinder", "coal", "ember", "lava", "magma", "reflect", "smoke",
    };
    for (auto tok : kEmberTokens) {
        if (texKeyLower.find(tok) != std::string::npos) return true;
    }
    return false;
}

} // namespace

void M2Renderer::markModelAsSpellEffect(uint32_t modelId, bool followsEmitterEnabled) {
    auto it = models.find(modelId);
    if (it != models.end()) {
        it->second.isSpellEffect = true;
        // A spell visual's own model; see followsEmitterEnabled.
        it->second.followsEmitterEnabled = followsEmitterEnabled;
        // Spell effects MUST have bone animation for ribbons/particles to work.
        // The classifier may have set disableAnimation=true based on name tokens
        // (e.g. "chest" in HolySmite_Low_Chest.m2) - override that for spell effects.
        if (it->second.disableAnimation && it->second.hasAnimation) {
            it->second.disableAnimation = false;
            LOG_INFO("SpellEffect: re-enabled animation for '", it->second.name, "'");
        }
    }
}

void M2Renderer::censusInstance(const M2Instance& instance) {
    static const bool kCensus = std::getenv("WOWEE_M2_CENSUS") != nullptr;
    if (!kCensus) return;
    auto it = models.find(instance.modelId);
    if (it == models.end()) return;
    const M2ModelGPU& gpu = it->second;
    static std::set<std::string> said;
    if (!said.insert(gpu.name).second) return;
    const float authored = gpu.boundMax.z - gpu.boundMin.z;
    LOG_WARNING("M2 census instance: '", gpu.name, "' scale=", instance.scale,
                " authoredH=", authored, " drawnH=", authored * instance.scale,
                " top=", instance.position.z + gpu.boundMax.z * instance.scale);
}

bool M2Renderer::loadModel(const pipeline::M2Model& model, uint32_t modelId, LoadTimes* times) {
    using Clock = std::chrono::steady_clock;
    auto last = times ? Clock::now() : Clock::time_point{};
    const auto mark = [&](double LoadTimes::*field) {
        if (!times) return;
        const auto now = Clock::now();
        times->*field = std::chrono::duration<double, std::milli>(now - last).count();
        last = now;
    };
    if (models.find(modelId) != models.end()) {
        // Already loaded
        return true;
    }
    if (models.size() >= modelCacheLimit_) {
        if (modelLimitRejectWarnings_ < 3) {
            LOG_WARNING("M2 model cache full (", models.size(), "/", modelCacheLimit_,
                        "), skipping model load: id=", modelId, " name=", model.name);
        }
        ++modelLimitRejectWarnings_;
        return false;
    }

    // Every model this renderer takes on, named once.
    //
    // Creatures say what they draw through the spawner, and doodads are placed
    // from ADTs that can be read offline - but a spell visual, an attached
    // effect or anything else spawned at runtime appears in no list at all.
    // The Elemental Slave's white sheets are the case: its own model, skins,
    // particles, ribbons, bones and vertex weights were each measured and
    // found correct, which leaves something drawn beside it that nothing names.
    //
    // Cheap enough to leave on - once per model, and a session loads a few
    // hundred - and it is the list every "what is that thing" question starts
    // from.
    // Off unless asked for. This is an inventory, not a fault: it names every
    // model the renderer takes on, which is 197 lines of a 884-line log and
    // the largest single source in it. Worth having - it is what finally
    // showed that an imported override, not the shipped model, was what the
    // client drew - and not worth carrying every session.
    //
    // Two budgets, because one is eaten by the other. A zone's terrain streams
    // in hundreds of doodads within a second or two of arriving, and on the
    // first run of this the four hundred were spent before the creature that
    // prompted it had even spawned. Doodads are placed from ADTs and can be
    // enumerated offline; what cannot is anything spawned at runtime, so that
    // gets the larger share and its own allowance.
    static const bool kLoadDiag = core::envFlagEnabled("WOWEE_M2_LOAD_DIAG", false);
    if (kLoadDiag) {
        const bool placedDoodad = model.name.rfind("WORLD\\", 0) == 0 ||
                                  model.name.rfind("world\\", 0) == 0;
        static core::LogBudget doodadLoadBudget(120, "placed doodad models named at load");
        static core::LogBudget spawnedLoadBudget(600, "spawned models named at load");
        core::LogBudget& budget = placedDoodad ? doodadLoadBudget : spawnedLoadBudget;
        if (budget.take()) {
            LOG_WARNING("M2 load: '", model.name.empty() ? "<unnamed>" : model.name,
                        "' id=", modelId,
                        " verts=", model.vertices.size(),
                        " emitters=", model.particleEmitters.size(),
                        " ribbons=", model.ribbonEmitters.size());
        }
    }

    bool hasGeometry = !model.vertices.empty() && !model.indices.empty();
    bool hasParticles = !model.particleEmitters.empty();
    bool hasRibbons   = !model.ribbonEmitters.empty();
    if (!hasGeometry && !hasParticles && !hasRibbons) {
        LOG_WARNING("M2 model has no renderable content: id=", modelId,
                    " name=", model.name.empty() ? "<unnamed>" : model.name);
        return false;
    }

    M2ModelGPU gpuModel;
    gpuModel.name = model.name;

    // Use tight bounds from actual vertices for collision/camera occlusion.
    // Header bounds in some M2s are overly conservative.
    glm::vec3 tightMin(0.0f);
    glm::vec3 tightMax(0.0f);
    if (hasGeometry) {
        tightMin = glm::vec3(std::numeric_limits<float>::max());
        tightMax = glm::vec3(-std::numeric_limits<float>::max());
        for (const auto& v : model.vertices) {
            // Skip NaN-positioned vertices - would corrupt the bounds
            // (glm::min on NaN is implementation-defined) and feed NaN
            // into the camera-occlusion / culling AABB.
            if (!std::isfinite(v.position.x) || !std::isfinite(v.position.y) ||
                !std::isfinite(v.position.z)) continue;
            tightMin = glm::min(tightMin, v.position);
            tightMax = glm::max(tightMax, v.position);
        }
        // If all vertices were NaN (very unlikely after the loader scrub
        // but defense in depth), fall back to a unit box around origin.
        if (tightMin.x > tightMax.x) {
            tightMin = glm::vec3(-1.0f);
            tightMax = glm::vec3(1.0f);
        }
    }

    // Classify model from name and geometry - pure function, no GPU dependencies.
    auto cls = classifyM2Model(model.name, tightMin, tightMax,
                                model.vertices.size(),
                                model.particleEmitters.size());
    const bool isInvisibleTrap   = cls.isInvisibleTrap;
    const bool groundDetailModel = cls.isGroundDetail;
    if (isInvisibleTrap) {
        LOG_INFO("Loading InvisibleTrap model: ", model.name, " (will be invisible, no collision)");
    }

    gpuModel.isInvisibleTrap             = cls.isInvisibleTrap;
    gpuModel.collisionSteppedFountain    = cls.collisionSteppedFountain;
    gpuModel.collisionSteppedLowPlatform = cls.collisionSteppedLowPlatform;
    gpuModel.collisionBridge             = cls.collisionBridge;
    gpuModel.collisionPlanter            = cls.collisionPlanter;
    gpuModel.collisionStatue             = cls.collisionStatue;
    gpuModel.collisionTreeTrunk          = cls.collisionTreeTrunk;
    gpuModel.collisionNarrowVerticalProp = cls.collisionNarrowVerticalProp;
    gpuModel.collisionSmallSolidProp     = cls.collisionSmallSolidProp;
    gpuModel.collisionNoBlock            = cls.collisionNoBlock;
    gpuModel.isGroundDetail              = cls.isGroundDetail;
    gpuModel.isFoliageLike               = cls.isFoliageLike;
    gpuModel.disableAnimation            = cls.disableAnimation;
    gpuModel.shadowWindFoliage           = cls.shadowWindFoliage;
    // A banner whose own bones move its cloth does not want the procedural
    // sway on top of it. forsakenbanner01 at the Undercity gate is the shape:
    // 51 of its 85 vertices sit on a root bone with no keys at all - the pole
    // - and the other 34 hang off a four-bone chain the artist animated. The
    // sway is weighted by how far a vertex is below the model's top, which on
    // a planted standard throws the foot of the pole furthest and the cloth
    // least. That is the pole swinging like the banner.
    //
    // A tapestry with no animation of its own still gets the sway; it is the
    // only motion it will ever have.
    // A banner with no cloth anywhere in its texture list is a post.
    //
    // flagpole01, which carries the blue standards at the Undercity gate, is
    // one bone, no animation, and a single texture called POLE1 - ten yards of
    // timber that the name test claimed because "flagpole" contains "flag".
    // Nothing about its geometry says otherwise either: it is uniform top to
    // bottom, so the foot-width test below reads it as a hanging sheet.
    //
    // What does say so is what it is painted with. Over every cloth-named
    // model the client ships, four have a texture list that names only
    // structure and no cloth at all - this pole, a signpost, a wooden banner
    // stand and a stone banner post - and every genuine banner names its own
    // cloth. There are no near misses to trade off.
    bool allStructure = false;
    if (cls.isHangingCloth) {
        static constexpr std::string_view kStructure[] = {
            "pole", "post", "wood", "timber", "plank", "iron", "metal",
            "stone", "rim", "chain", "rope",
        };
        static constexpr std::string_view kCloth[] = {
            "banner", "flag", "tapestry", "pennant", "cloth", "silk",
            "fabric", "drape",
        };
        bool anyNamed = false, everyOneStructure = true, anyCloth = false;
        for (const auto& tex : model.textures) {
            if (tex.filename.empty()) continue;
            anyNamed = true;
            std::string file = tex.filename;
            if (const size_t slash = file.find_last_of("\\/"); slash != std::string::npos) {
                file = file.substr(slash + 1);
            }
            for (char& c : file) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            const auto names = [&file](const auto& list) {
                for (std::string_view token : list) {
                    if (file.find(token) != std::string_view::npos) return true;
                }
                return false;
            };
            if (!names(kStructure)) everyOneStructure = false;
            if (names(kCloth)) anyCloth = true;
        }
        allStructure = anyNamed && everyOneStructure && !anyCloth;
        if (allStructure) {
            LOG_INFO("Not cloth: '", model.name,
                     "' is named for a banner but painted only as structure");
        }
    }

    bool clothMovesItself = false;
    if (cls.isHangingCloth && !allStructure) {
        const auto keyed = [](const pipeline::M2AnimationTrack& track) {
            for (const auto& seq : track.sequences) {
                if (seq.timestamps.size() > 1) return true;
            }
            return false;
        };
        for (const auto& bone : model.bones) {
            if (keyed(bone.rotation) || keyed(bone.translation)) {
                clothMovesItself = true;
                break;
            }
        }
    }
    gpuModel.isHangingCloth              =
        cls.isHangingCloth && !clothMovesItself && !allStructure;

    // Held at the foot, not the head.
    //
    // A tapestry nailed to a bar and a standard on a planted pole both reach
    // z=0 and neither bound says which is which, so the geometry does: down at
    // the ground a standard has only the cross-section of its pole, while a
    // hanging cloth still has its full hem. Measured over the shipped models
    // the two do not overlap - forsakenbanner01 is 0.10 of its width down
    // there and diremaul_banner_post 0.04, against 0.35 and up for everything
    // that hangs - so a quarter separates them with room on both sides.
    if (gpuModel.isHangingCloth) {
        const float span = tightMax.z - tightMin.z;
        if (span > 0.01f) {
            const float footTop = tightMin.z + span * 0.15f;
            float footW = 0.0f;
            bool anyFoot = false;
            glm::vec2 footMin(std::numeric_limits<float>::max());
            glm::vec2 footMax(-std::numeric_limits<float>::max());
            for (const auto& v : model.vertices) {
                if (!std::isfinite(v.position.z) || v.position.z > footTop) continue;
                if (!std::isfinite(v.position.x) || !std::isfinite(v.position.y)) continue;
                footMin = glm::min(footMin, glm::vec2(v.position));
                footMax = glm::max(footMax, glm::vec2(v.position));
                anyFoot = true;
            }
            const float fullW = std::max(tightMax.x - tightMin.x, tightMax.y - tightMin.y);
            if (anyFoot && fullW > 0.01f) {
                footW = std::max(footMax.x - footMin.x, footMax.y - footMin.y);
                gpuModel.isStandingCloth = (footW / fullW) < 0.25f;
            }
        }
    }
    gpuModel.isFireflyEffect             = cls.isFireflyEffect;
    gpuModel.isSmallFoliage              = cls.isSmallFoliage;
    gpuModel.isSmoke                     = cls.isSmoke;
    gpuModel.isSpellEffect               = cls.isSpellEffect;
    gpuModel.isLavaModel                 = cls.isLavaModel;
    gpuModel.isInstancePortal            = cls.isInstancePortal;
    gpuModel.isPicturePortal             = cls.isPicturePortal;
    gpuModel.isWaterVegetation           = cls.isWaterVegetation;
    gpuModel.isElvenLike                 = cls.isElvenLike;
    gpuModel.isLanternLike               = cls.isLanternLike;
    {
        std::string lower = model.name;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        gpuModel.isCandle = cls.isLanternLike &&
                            (lower.find("candle") != std::string::npos || lower.find("candelabra") != std::string::npos);
    }
    gpuModel.isKoboldFlame               = cls.isKoboldFlame;
    gpuModel.isWaterfall                 = cls.isWaterfall;
    gpuModel.isFountain                  = cls.isFountain && !cls.isWaterfall;
    gpuModel.isBrazierOrFire             = cls.isBrazierOrFire;
    gpuModel.isGroundFire                = cls.isGroundFire;
    gpuModel.isForge                     = cls.isForge;
    gpuModel.isTorch                     = cls.isTorch;
    // Data-driven flight-path detection: name tokens miss many flying doodads
    // (buzzards, swallows, bird swarms, ...). A small mesh whose bone animation
    // translates it tens of units is a flight-path doodad - it visibly freezes
    // mid-air whenever distance culling stops its bone updates, so give it the
    // same treatment as named sky birds.
    bool flightPathDoodad = cls.isSkyBird;
    if (!flightPathDoodad && !cls.disableAnimation) {
        glm::vec3 meshExtent = tightMax - tightMin;
        const bool smallMesh = meshExtent.x < 6.0f && meshExtent.y < 6.0f &&
                               meshExtent.z < 6.0f;
        if (smallMesh) {
            constexpr float kFlightPathRange = 15.0f;
            for (const auto& bone : model.bones) {
                for (const auto& seq : bone.translation.sequences) {
                    for (const auto& v : seq.vec3Values) {
                        if (std::abs(v.x) > kFlightPathRange ||
                            std::abs(v.y) > kFlightPathRange ||
                            std::abs(v.z) > kFlightPathRange) {
                            flightPathDoodad = true;
                            break;
                        }
                    }
                    if (flightPathDoodad) break;
                }
                if (flightPathDoodad) break;
            }
            if (flightPathDoodad) {
                LOG_DEBUG("Flight-path doodad detected (unnamed sky bird): ", model.name);
            }
        }
    }
    gpuModel.isSkyBird                   = flightPathDoodad;
    gpuModel.isLightBeam                 = cls.isLightBeam;
    gpuModel.isVolumetricBeam            = cls.isVolumetricBeam;
    // WOWEE_M2_CENSUS=1: every model that loads, once, with what it is made
    // of and what the classifier made of it.
    //
    // Gated on the fire classification, this said nothing at all - and that
    // was the answer: hasWord(n, "bonfire") wants "bonfire" delimited, so
    // ORCPVPBONFIRELARGE is not a fire as far as the classifier is concerned,
    // and neither is anything else whose name runs its words together. A
    // screenshot cannot be grepped and guessing at the model has cost two
    // rounds, so this just lists them.
    static const bool kCensus = std::getenv("WOWEE_M2_CENSUS") != nullptr;
    if (kCensus) {
        LOG_WARNING("M2 census: '", gpuModel.name,
                    "' h=", tightMax.z - tightMin.z,
                    " top=", tightMax.z,
                    " verts=", model.vertices.size(),
                    " batches=", model.batches.size(),
                    " emitters=", model.particleEmitters.size(),
                    " ribbons=", model.ribbonEmitters.size(),
                    " bones=", model.bones.size(),
                    " fire=", cls.isBrazierOrFire ? 1 : 0,
                    " torch=", cls.isTorch ? 1 : 0,
                    " spellFx=", cls.isSpellEffect ? 1 : 0);
    }
    if (cls.isVolumetricBeam) {
        // Said once per model, because "the beams look the same" has no way
        // of telling a softening that did nothing from one that never ran.
        LOG_INFO("Volumetric beam: '", gpuModel.name,
                 "' will be softened and hazed");
    }
    gpuModel.isTransportDoodad           = cls.isTransportDoodad;
    gpuModel.isBoat                      = cls.isBoat;
    gpuModel.ambientEmitterType          = cls.ambientEmitterType;
    gpuModel.boundMin = tightMin;
    gpuModel.boundMax = tightMax;
    gpuModel.fireLight = resolveFireLight(gpuModel, model);
    if (model.heldLight) {
        // Not a fixture: no fire registry, so no looping fire sound in a hand.
        gpuModel.fireLight = M2ModelGPU::FireLight{};
        gpuModel.isHeldLight = true;
        for (const auto& light : model.lights) {
            if (light.type != 1 || light.attenuationEnd <= 0.0f) continue;
            gpuModel.heldLightReach = std::clamp(light.attenuationEnd, 2.0f, 8.0f);
            gpuModel.heldLightBone = light.bone;
            gpuModel.heldLightPosition = light.position;
            gpuModel.heldLightColor = light.diffuseColor;
            break;
        }
    }
    // A fixture may be part of a larger object (the Stormwind vendor
    // wagon). Its configured M2 light identifies it even when the model
    // filename has no lantern token. Keep held items on their own path.
    if (gpuModel.fireLight.valid && gpuModel.fireLight.lamp && gpuModel.fireLight.atLight)
        gpuModel.isLanternLike = true;
    if (gpuModel.isHangingCloth) {
        // Named, once each, so a banner that does not move can be told from a
        // banner this never saw: cloth built into a building's own mesh is not
        // an M2 at all and nothing here can sway it.
        static core::LogBudget clothBudget(12, "Cloth models given a sway");
        if (clothBudget.take()) {
            LOG_INFO("Cloth sway: '", model.name, "' drop=",
                        tightMax.z - tightMin.z, " yards");
        }
    }
    gpuModel.boundRadius = model.boundRadius;
    // Fallback when the M2 header reports 0. Measured from the model origin,
    // like the header value it stands in for: the sphere this feeds is centred
    // there, not on the box. See pipeline/model_bounds.hpp.
    if (gpuModel.boundRadius < 0.01f && !model.vertices.empty()) {
        gpuModel.boundRadius =
            pipeline::modelBoundsOf(model.vertices,
                                    [](const pipeline::M2Vertex& v) {
                                        return v.position;
                                    })
                .radius;
    }
    gpuModel.indexCount = static_cast<uint32_t>(model.indices.size());
    gpuModel.vertexCount = static_cast<uint32_t>(model.vertices.size());

    // Store bone/sequence data for animation
    gpuModel.bones = model.bones;
    gpuModel.sequences = model.sequences;
    gpuModel.globalSequenceDurations = model.globalSequenceDurations;
    gpuModel.hasAnimation = false;
    for (const auto& bone : model.bones) {
        if (bone.translation.hasData() || bone.rotation.hasData() || bone.scale.hasData()) {
            gpuModel.hasAnimation = true;
            break;
        }
    }

    mark(&LoadTimes::setup);
    // Build collision mesh + spatial grid from M2 bounding geometry
    gpuModel.collision.vertices = model.collisionVertices;
    gpuModel.collision.indices = model.collisionIndices;
    gpuModel.collision.build();
    if (gpuModel.collision.valid()) {
        core::Logger::getInstance().debug("  M2 collision mesh: ", gpuModel.collision.triCount,
            " tris, grid ", gpuModel.collision.gridCellsX, "x", gpuModel.collision.gridCellsY);
    }

    mark(&LoadTimes::collision);
    // Identify idle variation sequences (animation ID 0 = Stand)
    for (int i = 0; i < static_cast<int>(model.sequences.size()); i++) {
        if (model.sequences[i].id == 0 && model.sequences[i].duration > 0) {
            gpuModel.idleVariationIndices.push_back(i);
        }
    }

    // Batch all GPU uploads (VB, IB, textures) into a single command buffer
    // submission with one fence wait, instead of one fence wait per upload.
    vkCtx_->beginUploadBatch();

    if (hasGeometry) {
        // Create VBO with interleaved vertex data
        // Format: position (3), normal (3), texcoord0 (2), texcoord1 (2), boneWeights (4), boneIndices (4 as float)
        const size_t floatsPerVertex = 18;
        std::vector<float> vertexData;
        vertexData.reserve(model.vertices.size() * floatsPerVertex);

        for (const auto& v : model.vertices) {
            vertexData.push_back(v.position.x);
            vertexData.push_back(v.position.y);
            vertexData.push_back(v.position.z);
            vertexData.push_back(v.normal.x);
            vertexData.push_back(v.normal.y);
            vertexData.push_back(v.normal.z);
            vertexData.push_back(v.texCoords[0].x);
            vertexData.push_back(v.texCoords[0].y);
            vertexData.push_back(v.texCoords[1].x);
            vertexData.push_back(v.texCoords[1].y);
            float w0 = v.boneWeights[0] / 255.0f;
            float w1 = v.boneWeights[1] / 255.0f;
            float w2 = v.boneWeights[2] / 255.0f;
            float w3 = v.boneWeights[3] / 255.0f;
            vertexData.push_back(w0);
            vertexData.push_back(w1);
            vertexData.push_back(w2);
            vertexData.push_back(w3);
            vertexData.push_back(static_cast<float>(std::min(v.boneIndices[0], uint8_t(127))));
            vertexData.push_back(static_cast<float>(std::min(v.boneIndices[1], uint8_t(127))));
            vertexData.push_back(static_cast<float>(std::min(v.boneIndices[2], uint8_t(127))));
            vertexData.push_back(static_cast<float>(std::min(v.boneIndices[3], uint8_t(127))));
        }

        mark(&LoadTimes::geometry);
        // Upload vertex buffer to GPU
        {
            auto buf = uploadBuffer(*vkCtx_,
                vertexData.data(), vertexData.size() * sizeof(float),
                VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
            gpuModel.vertexBuffer = buf.buffer;
            gpuModel.vertexAlloc = buf.allocation;
        }

        // Upload index buffer to GPU
        {
            auto buf = uploadBuffer(*vkCtx_,
                model.indices.data(), model.indices.size() * sizeof(uint16_t),
                VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
            gpuModel.indexBuffer = buf.buffer;
            gpuModel.indexAlloc = buf.allocation;
        }

        if (!gpuModel.vertexBuffer || !gpuModel.indexBuffer) {
            LOG_ERROR("M2Renderer::loadModel: GPU buffer upload failed for model ", modelId);
        }
    }

    mark(&LoadTimes::buffers);
    // Load ALL textures from the model into a local vector.
    // textureLoadFailed[i] is true if texture[i] had a named path that failed to load.
    // Such batches are hidden (batchOpacity=0) rather than rendered white.
    std::vector<VkTexture*> allTextures;
    std::vector<bool> textureLoadFailed;
    std::vector<std::string> textureKeysLower;
    if (assetManager) {
        for (size_t ti = 0; ti < model.textures.size(); ti++) {
            const auto& tex = model.textures[ti];
            std::string texPath = tex.filename;
            // Some extracted M2 texture strings contain embedded NUL + garbage suffix.
            // Truncate at first NUL so valid paths like "...foo.blp\0junk" still resolve.
            size_t nul = texPath.find('\0');
            if (nul != std::string::npos) {
                texPath.resize(nul);
            }
            if (!texPath.empty()) {
                std::string texKey = texPath;
                std::replace(texKey.begin(), texKey.end(), '/', '\\');
                std::transform(texKey.begin(), texKey.end(), texKey.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                VkTexture* texPtr = loadTexture(texPath, tex.flags);
                bool failed = (texPtr == whiteTexture_.get());
                if (failed) {
                    static uint32_t loggedModelTextureFails = 0;
                    static bool loggedModelTextureFailSuppressed = false;
                    if (loggedModelTextureFails < 250) {
                        LOG_WARNING("M2 model ", model.name, " texture[", ti, "] failed to load: ", texPath);
                        ++loggedModelTextureFails;
                    } else if (!loggedModelTextureFailSuppressed) {
                        LOG_WARNING("M2 model texture-failure warnings suppressed after ",
                                    loggedModelTextureFails, " entries");
                        loggedModelTextureFailSuppressed = true;
                    }
                }
                if (isInvisibleTrap) {
                    LOG_INFO("  InvisibleTrap texture[", ti, "]: ", texPath, " -> ", (failed ? "WHITE" : "OK"));
                }
                allTextures.push_back(texPtr);
                textureLoadFailed.push_back(failed);
                textureKeysLower.push_back(std::move(texKey));
            } else {
                if (isInvisibleTrap) {
                    LOG_INFO("  InvisibleTrap texture[", ti, "]: EMPTY (using white fallback)");
                }
                // A slot with no filename is one the model expects someone
                // else to fill: a creature skin from CreatureDisplayInfo
                // (types 11-13), a character component, an item texture. When
                // nothing fills it the batch draws the white fallback, flat
                // and unlit, and the only sign is on screen - which is what
                // "glow cards rendered as white 2D meshes" turned out to be
                // every previous time it was reported.
                //
                // Not an error: plenty of these are filled a moment later by
                // setModelTexture or setTextureSlotOverride, and the renderer
                // cannot see that from here. It is worth naming anyway,
                // because when it is not filled nothing else says so and the
                // model has to be guessed at from a screenshot.
                // Type 0 means the model names its own texture, so an empty
                // name is a broken model - and it draws flat white, which
                // reads as a missing texture rather than as a bad file.
                //
                // This was written the other way round at first, warning for
                // types 11-13, where an empty name is how a creature says its
                // skin comes from CreatureDisplayInfo. It never fired once.
                // Meanwhile the Elemental Slave's white sheets were an
                // imported override with three type-0 slots and no names in
                // them, which this would have found in a single run.
                if (tex.type == 0) {
                    static core::LogBudget unnamedSlotBudget(
                        24, "M2 models with an unnamed texture of their own");
                    if (unnamedSlotBudget.take()) {
                        LOG_WARNING("M2 '", model.name, "' texture[", ti,
                                    "] names no file but is type 0, which means it"
                                    " should - it draws white");
                    }
                }
                allTextures.push_back(whiteTexture_.get());
                textureLoadFailed.push_back(false);  // Empty filename = intentional white (type!=0)
                textureKeysLower.emplace_back();
            }
        }
    }

    mark(&LoadTimes::textures);
    static const bool kGlowDiag = core::envFlagEnabled("WOWEE_M2_GLOW_DIAG", false);
    if (kGlowDiag) {
        if (gpuModel.isLanternLike) {
            for (size_t ti = 0; ti < model.textures.size(); ++ti) {
                const std::string key = (ti < textureKeysLower.size()) ? textureKeysLower[ti] : std::string();
                LOG_DEBUG("M2 GLOW TEX '", model.name, "' tex[", ti, "]='", key, "' flags=0x",
                          std::hex, model.textures[ti].flags, std::dec);
            }
        }
    }

    // Copy particle emitter data and resolve textures
    gpuModel.particleEmitters = model.particleEmitters;
    // A torch whose flame emitter stands far off it - the HD torch.m2 (also
    // Reforged's) puts it 17 yards up its own bone with a 16-yard sphere, a
    // scale the original client copes with and this one does not - burns at
    // its head instead: the emitter's place across the model kept, raised to
    // the top of the wood, its sphere a tenth of a yard, on no bone.
    if (gpuModel.isTorch) {
        const glm::vec3 size = gpuModel.boundMax - gpuModel.boundMin;
        // The head: the middle of the wood's top eighth.
        glm::vec3 headSum(0.0f);
        uint32_t headCount = 0;
        for (const auto& v : model.vertices) {
            if (v.position.z >= gpuModel.boundMax.z - 0.125f * size.z) {
                headSum += v.position;
                ++headCount;
            }
        }
        for (size_t ei = 0; ei < gpuModel.particleEmitters.size(); ++ei) {
            auto& em = gpuModel.particleEmitters[ei];
            const glm::vec3 nearest = glm::clamp(em.position, gpuModel.boundMin, gpuModel.boundMax);
            if (glm::length(em.position - nearest) <= std::max(2.0f, 2.0f * glm::length(size))) continue;
            glm::vec3 head(nearest.x, nearest.y, gpuModel.boundMax.z - 0.12f * size.z);
            if (headCount > 0) head = headSum / static_cast<float>(headCount);
            // Where the model's own light is, if it has one: the author put
            // that at the flame, and it is where the torch is lit on screen -
            // the wood's top vertices are moved by its bones when drawn.
            for (const auto& light : model.lights) {
                if (light.type == 1 && light.bone >= 0 && static_cast<size_t>(light.bone) < model.bones.size() &&
                    model.bones[static_cast<size_t>(light.bone)].translation.sequences.empty() &&
                    model.bones[static_cast<size_t>(light.bone)].rotation.sequences.empty()) {
                    head = light.position + glm::vec3(0.0f, 0.0f, 0.2f);  // the flame rises off the light's heart
                    break;
                }
            }
            LOG_INFO("Torch emitter off its torch, moved to its head: '", gpuModel.name, "' #", ei,
                     " from (", em.position.x, ",", em.position.y, ",", em.position.z, ") to z=", head.z);
            em.position = head;
            em.bone = 0xFFFF;  // no bone: placed in the model's own space
            for (auto* track : {&em.emissionAreaLength, &em.emissionAreaWidth}) {
                for (auto& keys : track->sequences) {
                    for (float& v : keys.floatValues) v = std::min(v, 0.1f);
                }
            }
        }
    }
    gpuModel.particleTextures.resize(model.particleEmitters.size(), whiteTexture_.get());
    for (size_t ei = 0; ei < model.particleEmitters.size(); ei++) {
        uint16_t texIdx = model.particleEmitters[ei].texture;
        if (texIdx < allTextures.size() && allTextures[texIdx] != nullptr) {
            gpuModel.particleTextures[ei] = allTextures[texIdx];
        } else {
            LOG_WARNING("M2 '", model.name, "' particle emitter[", ei,
                        "] texture index ", texIdx, " out of range (", allTextures.size(),
                        " textures) - using white fallback");
        }
    }

    // Pre-allocate one stable descriptor set per particle emitter to avoid per-frame allocation.
    // This prevents materialDescPool_ exhaustion when many emitters are active each frame.
    if (particleTexLayout_ && materialDescPool_ && !model.particleEmitters.empty()) {
        VkDevice device = vkCtx_->getDevice();
        gpuModel.particleTexSets.resize(model.particleEmitters.size(), VK_NULL_HANDLE);
        for (size_t ei = 0; ei < model.particleEmitters.size(); ei++) {
            VkDescriptorSetAllocateInfo ai{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            ai.descriptorPool = materialDescPool_;
            ai.descriptorSetCount = 1;
            ai.pSetLayouts = &particleTexLayout_;
            if (vkAllocateDescriptorSets(device, &ai, &gpuModel.particleTexSets[ei]) == VK_SUCCESS) {
                // Valid, not merely non-null: descriptorInfo() returns the
                // texture's handles as they are, so one whose upload failed
                // writes a null view and sampler into a live descriptor and
                // declares SHADER_READ_ONLY_OPTIMAL over it.
                VkTexture* tex = gpuModel.particleTextures[ei];
                if (!tex || !tex->isValid()) tex = whiteTexture_.get();
                if (!tex || !tex->isValid()) continue;
                VkDescriptorImageInfo imgInfo = tex->descriptorInfo();
                VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                write.dstSet = gpuModel.particleTexSets[ei];
                write.dstBinding = 0;
                write.descriptorCount = 1;
                write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                write.pImageInfo = &imgInfo;
                vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
            }
        }
    }

    // Copy ribbon emitter data and resolve textures
    gpuModel.ribbonEmitters = model.ribbonEmitters;
    if (!model.ribbonEmitters.empty()) {
        VkDevice device = vkCtx_->getDevice();
        gpuModel.ribbonTextures.resize(model.ribbonEmitters.size(), whiteTexture_.get());
        gpuModel.ribbonTexSets.resize(model.ribbonEmitters.size(), VK_NULL_HANDLE);
        for (size_t ri = 0; ri < model.ribbonEmitters.size(); ri++) {
            // Resolve texture: ribbon textureIndex is a direct index into the
            // model's texture array (NOT through the textureLookup table).
            uint16_t texDirect = model.ribbonEmitters[ri].textureIndex;
            if (texDirect < allTextures.size() && allTextures[texDirect] != nullptr) {
                gpuModel.ribbonTextures[ri] = allTextures[texDirect];
            } else {
                // Fallback: try through textureLookup table
                uint32_t texIdx = (texDirect < model.textureLookup.size())
                                  ? model.textureLookup[texDirect] : UINT32_MAX;
                if (texIdx < allTextures.size() && allTextures[texIdx] != nullptr) {
                    gpuModel.ribbonTextures[ri] = allTextures[texIdx];
                } else {
                    LOG_WARNING("M2 '", model.name, "' ribbon emitter[", ri,
                                "] texIndex=", texDirect, " lookup failed"
                                " (direct=", (texDirect < allTextures.size() ? "yes" : "OOB"),
                                " lookup=", texIdx,
                                " textures=", allTextures.size(),
                                ") - using white fallback");
                }
            }
            // Allocate descriptor set (reuse particleTexLayout_ = single sampler)
            if (particleTexLayout_ && materialDescPool_) {
                VkDescriptorSetAllocateInfo ai{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                ai.descriptorPool = materialDescPool_;
                ai.descriptorSetCount = 1;
                ai.pSetLayouts = &particleTexLayout_;
                if (vkAllocateDescriptorSets(device, &ai, &gpuModel.ribbonTexSets[ri]) == VK_SUCCESS) {
                    VkTexture* tex = gpuModel.ribbonTextures[ri];
                    if (!tex || !tex->isValid()) tex = whiteTexture_.get();
                    if (!tex || !tex->isValid()) continue;
                    VkDescriptorImageInfo imgInfo = tex->descriptorInfo();
                    VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                    write.dstSet = gpuModel.ribbonTexSets[ri];
                    write.dstBinding = 0;
                    write.descriptorCount = 1;
                    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                    write.pImageInfo = &imgInfo;
                    vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
                }
            }
        }
        LOG_DEBUG("  Ribbon emitters loaded: ", model.ribbonEmitters.size());
    }

    // Copy texture transform data for UV animation
    gpuModel.textureTransforms = model.textureTransforms;
    gpuModel.textureTransformLookup = model.textureTransformLookup;
    // An index of zero often points at an empty transform. Draws only
    // sample translation, so resolve the two channels independently here.
    const auto scrollIndex = [&](uint32_t lookup) -> uint16_t {
        if (lookup < 0xFFFF && lookup < model.textureTransformLookup.size()) {
            const auto transform = model.textureTransformLookup[lookup];
            if (transform != 0xFFFF && transform < model.textureTransforms.size() &&
                model.textureTransforms[transform].translation.hasData())
                return static_cast<uint16_t>(lookup);
        }
        return 0xFFFF;
    };

    // Build per-batch GPU entries
    if (!model.batches.empty()) {
        bool beamBatchSeen = false;
        for (const auto& batch : model.batches) {
            // A submesh that reaches past the model's own indices is not drawn.
            //
            // vkCmdDrawIndexed does not check this and the GPU does not survive
            // it: validation caught a batch starting at index 6,290,784 of a
            // 768-index buffer - an ending offset 25 MB past the end - repeated
            // 46 times over twelve seconds before the device was lost. The same
            // start every time, so it is a submesh read from the wrong offset
            // rather than memory going bad, and this client parses two M2
            // layouts whose skin data does not sit in the same place.
            //
            // Dropping the submesh loses a piece of one doodad. Drawing it
            // loses the device.
            const uint64_t end = static_cast<uint64_t>(batch.indexStart) + batch.indexCount;
            if (end > gpuModel.indexCount) {
                LOG_WARNING("M2 '", gpuModel.name, "': submesh indices ",
                            batch.indexStart, "..", end, " lie past the model's ",
                            gpuModel.indexCount, " - not drawn");
                continue;
            }
            M2ModelGPU::BatchGPU bgpu;
            bgpu.indexStart = batch.indexStart;
            bgpu.indexCount = batch.indexCount;
            bgpu.priorityPlane = batch.priorityPlane;

            bgpu.textureAnimIndex = scrollIndex(batch.textureAnimIndex);

            // Store blend mode and flags from material
            if (batch.materialIndex < model.materials.size()) {
                bgpu.blendMode = model.materials[batch.materialIndex].blendMode;
                bgpu.materialFlags = model.materials[batch.materialIndex].flags;
                if (bgpu.blendMode >= 2) gpuModel.hasTransparentBatches = true;
            }

            // Copy LOD level from batch
            bgpu.submeshLevel = batch.submeshLevel;

            // Resolve texture: batch.textureIndex → textureLookup → allTextures
            VkTexture* tex = whiteTexture_.get();
            bool texFailed = false;
            std::string batchTexKeyLower;
            if (batch.textureIndex < model.textureLookup.size()) {
                uint16_t texIdx = model.textureLookup[batch.textureIndex];
                if (texIdx < allTextures.size()) {
                    tex = allTextures[texIdx];
                    texFailed = (texIdx < textureLoadFailed.size()) && textureLoadFailed[texIdx];
                    if (texIdx < textureKeysLower.size()) {
                        batchTexKeyLower = textureKeysLower[texIdx];
                    }
                }
                if (texIdx < model.textures.size()) {
                    bgpu.texFlags = static_cast<uint8_t>(model.textures[texIdx].flags & 0x3);
                }
            } else if (!allTextures.empty()) {
                LOG_WARNING("M2 '", model.name, "' batch textureIndex ", batch.textureIndex,
                            " out of range (textureLookup size=", model.textureLookup.size(),
                            ") - falling back to texture[0]");
                tex = allTextures[0];
                texFailed = !textureLoadFailed.empty() && textureLoadFailed[0];
                if (!textureKeysLower.empty()) {
                    batchTexKeyLower = textureKeysLower[0];
                }
            }

            if (texFailed && groundDetailModel) {
                static const std::string kDetailFallbackTexture = "World\\NoDXT\\Detail\\8des_detaildoodads01.blp";
                VkTexture* fallbackTex = loadTexture(kDetailFallbackTexture, 0);
                if (fallbackTex != nullptr && fallbackTex != whiteTexture_.get()) {
                    tex = fallbackTex;
                    texFailed = false;
                }
            }
            bgpu.texture = tex;
            // The second texture, and how it is combined: the op from the
            // combiner table when the model carries one (globalFlags 0x08),
            // otherwise from the low bits of the batch's shader id; its UV set
            // from the texture coordinate table; its animation the next entry
            // of the transform lookup.
            if (batch.textureCount >= 2 && batch.textureIndex + 1u < model.textureLookup.size()) {
                const uint16_t texIdx2 = model.textureLookup[batch.textureIndex + 1];
                if (texIdx2 < allTextures.size() && allTextures[texIdx2] && allTextures[texIdx2] != whiteTexture_.get()) {
                    bgpu.texture2 = allTextures[texIdx2];
                    int op = 1;  // mod
                    if ((model.globalFlags & 0x08) && batch.shader + 1u < model.textureCombinerCombos.size()) {
                        op = model.textureCombinerCombos[batch.shader + 1] & 7;
                    } else if (!(batch.shader & 0x8000)) {
                        op = batch.shader & 7;
                    }
                    bgpu.combine2 = static_cast<int8_t>(op);
                    if (batch.textureUnit + 1u < model.textureCoordCombos.size()) {
                        bgpu.uvSet2 = model.textureCoordCombos[batch.textureUnit + 1] == 1 ? 1 : 0;
                    }
                    bgpu.textureAnimIndex2 = scrollIndex(batch.textureAnimIndex + 1u);
                }
            }            // The searchlight's cone.
            //
            // It took a texture dump to find: the beam is a batch of
            // HordeZepAnimation drawn additively with particles\gradient64b,
            // a generic gradient shared by all sorts of effects. Nothing in
            // the model's name, the batch's name or the material says light,
            // which is why looking for spotlights, light shafts, additive
            // materials and blended WMO geometry all missed it.
            //
            // Scoped to the model, because that gradient on its own would
            // catch half the spell effects in the game. glow.blp beside it is
            // the lens at the emitter - already a small bright card, and
            // hidden behind the cone, so it is left alone.
            {
                const bool zepModel =
                    gpuModel.name.find("ZepAnimation") != std::string::npos ||
                    gpuModel.name.find("zepanimation") != std::string::npos;
                bgpu.volumetricBeam =
                    zepModel &&
                    batchTexKeyLower.find("gradient64b") != std::string::npos;
                // A swept beam wants its sweep to come back the way it went -
                // but only the beam. Walk this batch's own indices into the
                // model's vertices and mark every bone they are weighted to,
                // so the reversal reaches the light and not the propeller
                // turning beside it on the same timeline.
                if (bgpu.volumetricBeam) {
                    gpuModel.pingPongAnim = true;
                    beamBatchSeen = true;
                    if (gpuModel.pingPongBones.size() < model.bones.size()) {
                        gpuModel.pingPongBones.assign(model.bones.size(), 0);
                    }
                    for (uint32_t i = batch.indexStart;
                         i < batch.indexStart + batch.indexCount && i < model.indices.size();
                         ++i) {
                        const uint16_t vi = model.indices[i];
                        if (vi >= model.vertices.size()) continue;
                        const auto& v = model.vertices[vi];
                        for (int b = 0; b < 4; ++b) {
                            if (v.boneWeights[b] == 0) continue;
                            const uint8_t bi = v.boneIndices[b];
                            if (bi < gpuModel.pingPongBones.size()) {
                                gpuModel.pingPongBones[bi] = 1;
                            }
                        }
                    }
                }
            }
            const auto tcls = classifyBatchTexture(batchTexKeyLower);
            bgpu.starLayer = tcls.starPointLayer;
            const bool modelLanternFamily = gpuModel.isLanternLike;
            const bool torchGlowCard = gpuModel.isTorch &&
                tcls.hasGlowToken && tcls.hasGlowCardToken;
            // Fire pits and braziers commonly pair an authored flame mesh
            // (for example FLAMELICKSMALL) with a separate flat GLOW32 card.
            // Replace only that glow-textured card; retaining the flame mesh
            // preserves the intended animated fire shape.
            const bool fireGlowCard = gpuModel.isBrazierOrFire &&
                tcls.hasGlowToken && tcls.hasGlowCardToken;
            bgpu.lanternGlowHint =
                tcls.softGlowSurface ||
                tcls.exactLanternGlowTex ||
                torchGlowCard ||
                fireGlowCard ||
                ((tcls.hasGlowToken || (modelLanternFamily && tcls.hasFlameToken)) &&
                 (tcls.lanternFamily || modelLanternFamily) &&
                 (!tcls.likelyFlame || modelLanternFamily));
            bgpu.glowCardLike = bgpu.lanternGlowHint &&
                (tcls.hasGlowCardToken || tcls.softGlowSurface);
            // A flame texture is the fire itself, not a flat card standing in for
            // one, so swapping it for a featureless sprite deletes the visible
            // flame - chandeliers and candelabra lit their surroundings while
            // their candles sat unlit. Braziers already keep their flame mesh for
            // this reason (see fireGlowCard above); FLAMELICK counts as a
            // glow-card token, so lantern-family models were not getting the same
            // treatment. Keep the mesh and let the sprite glow behind it.
            const bool flameCard = tcls.hasFlameToken || tcls.likelyFlame;
            bgpu.preserveGlowMesh = tcls.softGlowSurface ||
                                    (bgpu.lanternGlowHint && flameCard);
            bgpu.glowTint = tcls.glowTint;
            bgpu.lanternGlass = tcls.lanternGlass;
            // A lamp's sprite and emissive boost are sized to read across a
            // street. In a hand, a yard from the eye, they burned the lantern
            // to a white ball; its own additive layers are the look.
            if (model.heldLight) {
                bgpu.lanternGlowHint = false;
                bgpu.glowCardLike = false;
                bgpu.preserveGlowMesh = false;
                bgpu.lanternGlass = false;
            }
            if (tex != nullptr && tex != whiteTexture_.get()) {
                auto pit = texturePropsByPtr_.find(tex);
                if (pit != texturePropsByPtr_.end()) {
                    bgpu.hasAlpha = pit->second.hasAlpha;
                    bgpu.alphaIsSilhouette = pit->second.alphaIsSilhouette;
                    bgpu.colorKeyBlack = pit->second.colorKeyBlack;
                    // Forge fire is drawn on cards with a black backing that has
                    // to be keyed out, and some of them use effect textures
                    // carrying none of the flame/glow tokens the hint looks for
                    // - coals, lava lumps, ARMORREFLECT/ORBREFLECT. Keying the
                    // whole model instead made the masonry and ironwork
                    // translucent, since a forge is mostly those.
                    // And a bonfire's, which is the same thing at a different
                    // scale: OrcBonFire draws its flame on cards textured with
                    // LavaLump2 and FlameLickSmall over a black backing, with
                    // the material marked opaque. Drawn as the material asks,
                    // the black backing is a solid rectangle around the flame -
                    // which is the hard-edged slab standing over Grom'gol. The
                    // wood and ash batches carry neither an ember nor a flame
                    // token, so they stay solid.
                    if ((gpuModel.isForge || gpuModel.isBrazierOrFire) &&
                        isForgeFireTexture(batchTexKeyLower, tcls)) {
                        bgpu.colorKeyBlack = true;
                        bgpu.forgeFireCard = true;
                    }
                }
            }
            // textureCoordIndex is an index into a texture coord combo table, not directly
            // a UV set selector. Most batches have index=0 (UV set 0). We always use UV set 0
            // since we don't have the full combo table - dual-UV effects are rare edge cases.
            bgpu.textureUnit = 0;

            // Start at full opacity; hide only if texture failed to load.
            bgpu.batchOpacity = (texFailed && !groundDetailModel) ? 0.0f : 1.0f;

            // And say so, because invisible is indistinguishable from absent.
            //
            // A tree reported as missing its inner bark, with the top floating
            // over a transparent gap, is one batch of two: the trunk drawn at
            // zero opacity while the canopy draws normally. Nothing named it.
            // The texture loader logs where a file fails, but a batch turned
            // invisible three steps later on the strength of that flag said
            // nothing at all, so the search went to the texture files - which
            // were all present and correct - instead of to the batch.
            if (texFailed && !groundDetailModel) {
                static core::LogBudget hiddenBatchBudget(
                    16, "M2 batches hidden because their texture did not load");
                if (hiddenBatchBudget.take()) {
                    LOG_WARNING("M2 batch drawn invisible: '", model.name, "' batch ",
                                gpuModel.batches.size(), " wanted '", batchTexKeyLower,
                                "' and did not get it");
                }
            }

            // Apply at-rest transparency and color alpha from the M2 animation tracks.
            // These provide per-batch opacity for ghosts, ethereal effects, fading doodads, etc.
            // Skip zero values: some animated tracks start at 0 and animate up, and baking
            // that first keyframe would make the entire batch permanently invisible.
            if (bgpu.batchOpacity > 0.0f) {
                float animAlpha = 1.0f;
                if (batch.colorIndex < model.colorRGB.size()) {
                    // The batch's authored colour. A glow card is painted
                    // white and coloured here, so without it every fire in the
                    // world burns white: Orgrimmar's carries (1.0, 0.329, 0.0).
                    bgpu.tint = model.colorRGB[batch.colorIndex];
                }
                if (batch.colorIndex < model.colorAlphas.size()) {
                    float ca = model.colorAlphas[batch.colorIndex];
                    if (ca > 0.001f) animAlpha *= ca;
                }
                if (batch.transparencyIndex < model.textureWeights.size()) {
                    float tw = model.textureWeights[batch.transparencyIndex];
                    if (tw > 0.001f) animAlpha *= tw;
                }
                bgpu.batchOpacity *= animAlpha;
                bgpu.restAlpha = animAlpha;
                // The tracks themselves, where they move: more than one key
                // in some sequence. Sampled per instance for spell effects.
                const auto animates = [](const pipeline::M2AnimationTrack& track) {
                    for (const auto& seq : track.sequences) {
                        if (seq.floatValues.size() > 1) return true;
                    }
                    return false;
                };
                if (batch.colorIndex < model.colorAlphaTracks.size() &&
                    animates(model.colorAlphaTracks[batch.colorIndex])) {
                    bgpu.alphaTrack = std::make_shared<const pipeline::M2AnimationTrack>(
                        model.colorAlphaTracks[batch.colorIndex]);
                }
                if (batch.transparencyIndex < model.textureWeightLookup.size()) {
                    const uint16_t trackIndex = model.textureWeightLookup[batch.transparencyIndex];
                    // Nothing but zeroes, in every sequence and none elsewhere:
                    // not a start from nothing but a layer never seen - a
                    // marker of a place, with any texture on it.
                    if (trackIndex < model.textureWeightTracks.size()) {
                        const auto& sequences = model.textureWeightTracks[trackIndex].sequences;
                        const bool neverSeen = !sequences.empty() &&
                            std::all_of(sequences.begin(), sequences.end(), [](const auto& keys) {
                                return !keys.floatValues.empty() &&
                                       std::all_of(keys.floatValues.begin(), keys.floatValues.end(),
                                                   [](float v) { return v <= 0.001f; });
                            });
                        // Not a portal's: its particles are not drawn here, and this
                        // layer is what it is drawn from instead.
                        if (neverSeen && !gpuModel.isInstancePortal) bgpu.batchOpacity = 0.0f;
                    }
                    if (trackIndex < model.textureWeightTracks.size() &&
                        animates(model.textureWeightTracks[trackIndex])) {
                        bgpu.weightTrack = std::make_shared<const pipeline::M2AnimationTrack>(
                            model.textureWeightTracks[trackIndex]);
                    }
                }
                if (batch.colorIndex < model.colorRgbTracks.size()) {
                    const auto& rgb = model.colorRgbTracks[batch.colorIndex];
                    const bool moves = std::any_of(rgb.sequences.begin(), rgb.sequences.end(),
                                                   [](const auto& s) { return s.vec3Values.size() > 1; });
                    if (moves) bgpu.rgbTrack = std::make_shared<const pipeline::M2AnimationTrack>(rgb);
                }
                for (const auto* track : {bgpu.alphaTrack.get(), bgpu.weightTrack.get(), bgpu.rgbTrack.get()}) {
                    if (!track) continue;
                    for (const auto& seq : track->sequences) {
                        if (!seq.timestamps.empty()) {
                            gpuModel.trackSpanMs = std::max(gpuModel.trackSpanMs,
                                                            static_cast<float>(seq.timestamps.back()));
                        }
                    }
                }
            }

            // Compute batch center and radius for glow sprite positioning, and
            // for the place of a sky model's moon, which the night light follows.
            bgpu.skyMoon = skyMode_ && batchTexKeyLower.find("moon") != std::string::npos;
            if ((bgpu.blendMode >= 3 || bgpu.colorKeyBlack || bgpu.glowCardLike || bgpu.skyMoon) &&
                batch.indexCount > 0) {
                glm::vec3 sum(0.0f);
                uint32_t counted = 0;
                std::unordered_map<uint16_t, glm::vec4> boneAnchorSums;
                for (uint32_t j = batch.indexStart; j < batch.indexStart + batch.indexCount; j++) {
                    if (j < model.indices.size()) {
                        uint16_t vi = model.indices[j];
                        if (vi < model.vertices.size()) {
                            const auto& vertex = model.vertices[vi];
                            sum += vertex.position;
                            for (size_t influence = 0; influence < 4; ++influence) {
                                const float weight = static_cast<float>(vertex.boneWeights[influence]) / 255.0f;
                                if (weight <= 0.0f) continue;
                                const uint16_t bone = vertex.boneIndices[influence];
                                boneAnchorSums[bone] += glm::vec4(vertex.position * weight, weight);
                            }
                            counted++;
                        }
                    }
                }
                if (counted > 0) {
                    bgpu.center = sum / static_cast<float>(counted);
                    bgpu.lightBoneAnchors.reserve(boneAnchorSums.size());
                    for (const auto& [bone, weightedPoint] : boneAnchorSums) {
                        bgpu.lightBoneAnchors.push_back({
                            .bone = bone, .weightedPoint = weightedPoint / static_cast<float>(counted)});
                    }
                    if (!boneAnchorSums.empty() && !model.bones.empty()) {
                        const auto dominant = std::max_element(
                            boneAnchorSums.begin(), boneAnchorSums.end(),
                            [](const auto& a, const auto& b) {
                                return a.second.w < b.second.w;
                            });
                        size_t suspensionBone = dominant->first;
                        while (suspensionBone < model.bones.size()) {
                            const int16_t parent = model.bones[suspensionBone].parentBone;
                            if (parent < 0 || static_cast<size_t>(parent) >= model.bones.size()) break;
                            const glm::vec3 span = model.bones[parent].pivot -
                                                   model.bones[suspensionBone].pivot;
                            // A hanging chain climbs through parents above the
                            // bulb. Stop before a generic model/root bone at the
                            // placement origin poisons the projection direction.
                            if (span.z <= 0.01f || glm::length(span) > 5.0f) break;
                            suspensionBone = static_cast<size_t>(parent);
                        }
                        if (suspensionBone < model.bones.size() &&
                            suspensionBone != dominant->first) {
                            bgpu.lightSuspensionBone = static_cast<uint16_t>(suspensionBone);
                            bgpu.lightSuspensionPoint = model.bones[suspensionBone].pivot;
                        }
                    }
                    float maxDist = 0.0f;
                    float minDist = std::numeric_limits<float>::max();
                    for (uint32_t j = batch.indexStart; j < batch.indexStart + batch.indexCount; j++) {
                        if (j < model.indices.size()) {
                            uint16_t vi = model.indices[j];
                            if (vi < model.vertices.size()) {
                                float d = glm::length(model.vertices[vi].position - bgpu.center);
                                maxDist = std::max(maxDist, d);
                                minDist = std::min(minDist, d);
                            }
                        }
                    }
                    bgpu.glowSize = std::max(maxDist, 0.5f);
                    // Cards in several places - one over each candle of a
                    // candelabrum (Reforged's GeneralCandelabra01) - have their
                    // centre in empty air, and a glow sprite there hung as a
                    // ball over the fixture. The batch's separate pieces are
                    // found by the triangles that join them; pieces sharing a
                    // centre (a two-sided card) count once. Two to eight flames
                    // apart is a fixture of candles; a bonfire's hundred
                    // tongues or a chandelier's rings keep their one sprite.
                    (void)minDist;
                    std::unordered_map<uint16_t, uint16_t> parent;
                    const auto find = [&parent](uint16_t x) {
                        auto it = parent.try_emplace(x, x).first;
                        while (it->second != x) {
                            x = it->second;
                            it = parent.try_emplace(x, x).first;
                        }
                        return x;
                    };
                    const uint32_t batchEnd = std::min<uint32_t>(batch.indexStart + batch.indexCount,
                                                                 static_cast<uint32_t>(model.indices.size()));
                    for (uint32_t j = batch.indexStart; j + 2 < batchEnd; j += 3) {
                        const uint16_t a = find(model.indices[j]);
                        parent[find(model.indices[j + 1])] = a;
                        parent[find(model.indices[j + 2])] = a;
                    }
                    std::unordered_map<uint16_t, glm::vec4> pieces;  // root -> sum of positions, count
                    for (uint32_t j = batch.indexStart; j < batchEnd; ++j) {
                        const uint16_t vi = model.indices[j];
                        if (vi >= model.vertices.size()) continue;
                        pieces[find(vi)] += glm::vec4(model.vertices[vi].position, 1.0f);
                    }
                    std::vector<glm::vec3> flames;
                    for (const auto& [root, sum] : pieces) {
                        const glm::vec3 c = glm::vec3(sum) / std::max(sum.w, 1.0f);
                        bool seen = false;
                        for (const glm::vec3& f : flames) seen = seen || glm::length(f - c) < 0.15f * maxDist;
                        if (!seen) flames.push_back(c);
                        if (flames.size() > 8) break;
                    }
                    float farthest = 0.0f;
                    for (const glm::vec3& f : flames) farthest = std::max(farthest, glm::length(f - bgpu.center));
                    bgpu.glowSpread = flames.size() >= 2 && flames.size() <= 8 && maxDist > 0.05f &&
                                      farthest > 0.15f * maxDist;
                    // Upright fire glow cards are deliberately tall, so their
                    // geometric center floats above a small ground fire. Keep
                    // the radial halo near the fuel/flame base instead.
                    if (fireGlowCard && gpuModel.isGroundFire) {
                        // Ground-fire sprites follow a particle emitter and its
                        // animated bone at render time. Origin is the fallback
                        // for unusual fire models without an emitter.
                        bgpu.center = glm::vec3(0.0f);
                    }
                }
            }

            // Why a batch of a named model came out the way it did.
            //
            // Set WOWEE_M2_BATCH_DIAG to a substring of the model's name and
            // every batch of every model matching it is printed once, as it is
            // built. A batch that never reaches the screen leaves no other
            // trace: the values that decide its fate are read here and then
            // only compared, so a mesh that vanishes looks the same from the
            // outside as one that was never in the file.
            static const std::string kBatchDiag = [] {
                const char* v = std::getenv("WOWEE_M2_BATCH_DIAG");
                std::string s = v ? v : "";
                std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
                    return static_cast<char>(std::tolower(c));
                });
                return s;
            }();
            if (!kBatchDiag.empty()) {
                std::string lowerName = model.name;
                std::transform(lowerName.begin(), lowerName.end(), lowerName.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (lowerName.find(kBatchDiag) != std::string::npos) {
                    // At warning, because the log carries nothing below it.
                    // Setting WOWEE_M2_BATCH_DIAG is asking for these lines,
                    // and they were being written where nobody could read
                    // them - which is the same as not writing them.
                    LOG_WARNING("M2 BATCH '", model.name, "' #", gpuModel.batches.size(),
                             ": tex='", batchTexKeyLower,
                             "' blend=", static_cast<int>(bgpu.blendMode),
                             " matFlags=0x", std::hex, bgpu.materialFlags, std::dec,
                             " alphaTestWillBe=",
                             m2BatchNeedsAlphaTest(bgpu.blendMode, bgpu.hasAlpha) ? 1 : 0,
                             " hasAlpha=", bgpu.hasAlpha ? "Y" : "N",
                             " alphaIsSilhouette=", bgpu.alphaIsSilhouette ? "Y" : "N",
                             " colorKey=", bgpu.colorKeyBlack ? "Y" : "N",
                             " glowCardLike=", bgpu.glowCardLike ? "Y" : "N",
                             " glowSpread=", bgpu.glowSpread ? "Y" : "N",
                             " preserveGlowMesh=", bgpu.preserveGlowMesh ? "Y" : "N",
                             " opacity=", bgpu.batchOpacity,
                             " idxCount=", bgpu.indexCount,
                             " texFailed=", texFailed ? "Y" : "N");
                }
            }

            // Optional diagnostics for glow/light batches (disabled by default).
            if (kGlowDiag && gpuModel.isLanternLike) {
                LOG_DEBUG("M2 GLOW DIAG '", model.name, "' batch ", gpuModel.batches.size(),
                          ": blend=", bgpu.blendMode, " matFlags=0x",
                          std::hex, bgpu.materialFlags, std::dec,
                          " colorKey=", bgpu.colorKeyBlack ? "Y" : "N",
                          " hasAlpha=", bgpu.hasAlpha ? "Y" : "N",
                          " unlit=", (bgpu.materialFlags & 0x01) ? "Y" : "N",
                          " lanternHint=", bgpu.lanternGlowHint ? "Y" : "N",
                          " glowSize=", bgpu.glowSize,
                          " tex=", bgpu.texture,
                          " idxCount=", bgpu.indexCount);
            }
            gpuModel.batches.push_back(bgpu);
            if (bgpu.glowCardLike && bgpu.lanternGlowHint) gpuModel.hasLanternGlowCard = true;
        }
        // A sky dome is drawn without depth, so its layers cover each other in
        // the order they are drawn, and the model gives that order as priority
        // planes rather than as the order of its batches. The Lordaeron sky
        // lists its cloud layers (planes 32-35) first and the gradient bands
        // (15-19) after them, and drawn as listed the bands hid every cloud.
        if (skyMode_) {
            std::stable_sort(gpuModel.batches.begin(), gpuModel.batches.end(),
                             [](const M2ModelGPU::BatchGPU& a, const M2ModelGPU::BatchGPU& b) {
                                 return a.priorityPlane < b.priorityPlane;
                             });
        }
        if (beamBatchSeen) {
            // A bone's world transform is its parent's times its own, so a
            // beam bone on the reversing clock still snaps at the loop if the
            // arm it hangs off is on the looping one. Four of the zeppelin's
            // 125 bones carry the searchlight and none of them is the mast
            // that swings it. Carry the flag up every ancestor chain.
            const std::size_t boneCount = gpuModel.pingPongBones.size();
            for (std::size_t i = 0; i < boneCount; ++i) {
                if (!gpuModel.pingPongBones[i]) continue;
                int32_t parent = (i < model.bones.size())
                    ? model.bones[i].parentBone : -1;
                // Bounded by the bone count: a malformed parent cycle would
                // otherwise spin here forever.
                for (std::size_t guard = 0; parent >= 0 && guard < boneCount; ++guard) {
                    const std::size_t p = static_cast<std::size_t>(parent);
                    if (p >= boneCount || p >= model.bones.size()) break;
                    gpuModel.pingPongBones[p] = 1;
                    parent = model.bones[p].parentBone;
                }
            }
            // How many bones the reversal actually reaches. An empty set
            // means every bone reads the looping clock and the sweep snaps
            // back exactly as it did before - which is what happened when
            // the ping-pong was moved off animTime onto its own clock.
            std::size_t marked = 0;
            for (uint8_t b : gpuModel.pingPongBones) marked += b ? 1 : 0;
            LOG_INFO("Beam sweep: '", gpuModel.name, "' reverses ", marked,
                     " of ", gpuModel.pingPongBones.size(), " bones");
        }
    } else {
        // Fallback: single batch covering all indices with first texture
        M2ModelGPU::BatchGPU bgpu;
        bgpu.indexStart = 0;
        bgpu.indexCount = gpuModel.indexCount;
        bgpu.texture = allTextures.empty() ? whiteTexture_.get() : allTextures[0];
        if (bgpu.texture != nullptr && bgpu.texture != whiteTexture_.get()) {
            auto pit = texturePropsByPtr_.find(bgpu.texture);
            if (pit != texturePropsByPtr_.end()) {
                bgpu.hasAlpha = pit->second.hasAlpha;
                bgpu.alphaIsSilhouette = pit->second.alphaIsSilhouette;
                bgpu.colorKeyBlack = pit->second.colorKeyBlack;
            }
        }
        gpuModel.batches.push_back(bgpu);
    }

    for (const auto& batch : gpuModel.batches) {
        const bool scroll = batch.textureAnimIndex != 0xFFFF || batch.textureAnimIndex2 != 0xFFFF;
        gpuModel.scrollsTexture |= scroll;
        // Transparent batches always have their own record. Static opaque
        // batches share a single base record within the model/LOD group.
        if (batch.blendMode >= 2 || scroll || gpuModel.isLavaModel)
            ++gpuModel.extraInstanceRecords;
    }

    // The crown: the box around the leaves, the alpha-keyed batches of a
    // foliage model. A crown is a mass of cards each turned its own way, and
    // lit by its own normal each card came out a different shade - a canopy
    // in patches. The fragment shader leans the normal towards the outside of
    // this box instead, so the crown is lit as the one shape it reads as.
    if (gpuModel.isFoliageLike) {
        glm::vec3 lo(std::numeric_limits<float>::max());
        glm::vec3 hi(std::numeric_limits<float>::lowest());
        for (const auto& b : gpuModel.batches) {
            if (b.blendMode != M2_BLEND_ALPHA_KEY) continue;
            const size_t end = std::min<size_t>(size_t(b.indexStart) + b.indexCount, model.indices.size());
            for (size_t i = b.indexStart; i < end; ++i) {
                const uint16_t vi = model.indices[i];
                if (vi >= model.vertices.size()) continue;
                lo = glm::min(lo, model.vertices[vi].position);
                hi = glm::max(hi, model.vertices[vi].position);
            }
        }
        if (lo.x <= hi.x) {
            gpuModel.crownCenter = (lo + hi) * 0.5f;
            gpuModel.crownHalf = glm::max((hi - lo) * 0.5f, glm::vec3(0.05f));
        }
    }

    // Detect particle emitter volume models: box mesh (24 verts, 36 indices)
    // with disproportionately large bounds. These are invisible bounding volumes
    // that only exist to spawn particles - their mesh should never be rendered.
    if (!isInvisibleTrap && !groundDetailModel &&
        gpuModel.vertexCount <= 24 && gpuModel.indexCount <= 36
        && !model.particleEmitters.empty()) {
        glm::vec3 size = gpuModel.boundMax - gpuModel.boundMin;
        float maxDim = std::max({size.x, size.y, size.z});
        if (maxDim > 5.0f) {
            gpuModel.isInvisibleTrap = true;
            LOG_DEBUG("M2 emitter volume hidden: '", model.name, "' size=(",
                      size.x, " x ", size.y, " x ", size.z, ")");
        }
    }

    mark(&LoadTimes::materials);
    vkCtx_->endUploadBatch();

    mark(&LoadTimes::submit);
    // Allocate Vulkan descriptor sets and UBOs for each batch
    for (auto& bgpu : gpuModel.batches) {
        // Create combined UBO for M2Params (binding 1) + M2Material (binding 2)
        // We allocate them as separate buffers for clarity
        VmaAllocationInfo matAllocInfo{};
        {
            VkBufferCreateInfo bci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bci.size = sizeof(M2MaterialUBO);
            bci.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
            VmaAllocationCreateInfo aci{};
            aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
            aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
            vmaCreateBuffer(vkCtx_->getAllocator(), &bci, &aci, &bgpu.materialUBO, &bgpu.materialUBOAlloc, &matAllocInfo);

            // Write initial material data (static per-batch - fadeAlpha/interiorDarken updated at draw time)
            M2MaterialUBO mat{};
            mat.hasTexture = (bgpu.texture != nullptr && bgpu.texture != whiteTexture_.get()) ? 1 : 0;
            mat.alphaTest = m2BatchNeedsAlphaTest(bgpu.blendMode, bgpu.hasAlpha) ? 1 : 0;
            mat.colorKeyBlack =
                m2BatchWantsColorKey(bgpu.blendMode, bgpu.colorKeyBlack) ? 1 : 0;
            mat.tintR = bgpu.tint.r;
            mat.tintG = bgpu.tint.g;
            mat.tintB = bgpu.tint.b;
            mat.colorKeyThreshold = 0.08f;
            mat.unlit = (bgpu.materialFlags & 0x01) ? 1 : 0;
            mat.blendMode = bgpu.blendMode;
            mat.volumetricBeam = bgpu.volumetricBeam ? 1 : 0;
            mat.fadeAlpha = 1.0f;
            mat.interiorDarken = 0.0f;
            // Canvas (negative, see m2.frag): no shine, and pale cloth in full
            // sun stops short of white - the ship's sails burned out in patches.
            {
                std::string lowerName = gpuModel.name;
                std::transform(lowerName.begin(), lowerName.end(), lowerName.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                mat.specularIntensity = lowerName.find("10xp_shipsails") != std::string::npos ? -1.0f : 0.5f;
            }
            // A lantern's glass shows its own lit pattern, not a blown-out white.
            mat.emissiveBoost = bgpu.lanternGlass ? 1.2f : bgpu.preserveGlowMesh ? 2.4f : 1.0f;
            mat.combine2 = bgpu.combine2;
            mat.uvSet2 = bgpu.uvSet2;
            mat.foliageNormalBlend = m2FoliageLighting().normalBlend;
            mat.foliageWrap = m2FoliageLighting().wrap;
            mat.foliageCrownShadow = m2FoliageLighting().crownShadow;
            memcpy(matAllocInfo.pMappedData, &mat, sizeof(mat));
            bgpu.materialUBOMapped = matAllocInfo.pMappedData;

            // What the sky model's layers are actually being given, once each.
            //
            // Three fixes have been aimed at this by reading - the colour key,
            // the alpha test's screen-space rescale, the order of the sky
            // early-out - and the flicker survived all three, which means the
            // reading was wrong about which of these values the sky's blended
            // layers carry. Twenty-three of them is too many to hold in the
            // head, and only this says what they are.
            if (skyMode_) {
                LOG_INFO("skyM2 batch ", &bgpu - gpuModel.batches.data(),
                         ": blend=", static_cast<int>(bgpu.blendMode),
                         " alphaTest=", mat.alphaTest,
                         " colorKey=", mat.colorKeyBlack,
                         " hasAlpha=", bgpu.hasAlpha ? 1 : 0,
                         " unlit=", mat.unlit,
                         " glowCardLike=", bgpu.glowCardLike ? 1 : 0,
                         " lanternHint=", bgpu.lanternGlowHint ? 1 : 0,
                         " preserveGlowMesh=", bgpu.preserveGlowMesh ? 1 : 0,
                         " texAnim=", bgpu.textureAnimIndex,
                         " tint=(", bgpu.tint.r, ",", bgpu.tint.g, ",", bgpu.tint.b, ")");
            }
        }

        // Allocate descriptor set and write all bindings
        bgpu.materialSet = allocateMaterialSet();
        // Valid, not merely non-null - the same shape as the particle and
        // ribbon sets below. descriptorInfo() returns the texture's handles as
        // they are, so one whose upload or view creation failed writes
        // VK_NULL_HANDLE into a live descriptor and declares
        // SHADER_READ_ONLY_OPTIMAL over it, which reaches an NVIDIA driver as a
        // graphics engine exception and a lost device. See #123.
        //
        // The set is dropped when even the white fallback is unsampleable, and
        // the render passes already skip a batch with no set: losing a batch
        // costs part of a model, and a null image view costs the device.
        VkTexture* batchTex = (bgpu.texture && bgpu.texture->isValid())
            ? bgpu.texture : whiteTexture_.get();
        if (!batchTex || !batchTex->isValid()) bgpu.materialSet = VK_NULL_HANDLE;
        if (bgpu.materialSet) {
            VkDescriptorImageInfo imgInfo = batchTex->descriptorInfo();

            VkDescriptorBufferInfo matBufInfo{};
            matBufInfo.buffer = bgpu.materialUBO;
            matBufInfo.offset = 0;
            matBufInfo.range = sizeof(M2MaterialUBO);

            VkTexture* batchTex2 = (bgpu.texture2 && bgpu.texture2->isValid()) ? bgpu.texture2 : batchTex;
            if (!bgpu.texture2 || !bgpu.texture2->isValid()) bgpu.combine2 = -1;  // nothing to combine with
            VkDescriptorImageInfo imgInfo2 = (bgpu.combine2 >= 0 ? batchTex2 : whiteTexture_.get())->descriptorInfo();
            VkWriteDescriptorSet writes[3] = {};
            // binding 0: texture
            writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[0].dstSet = bgpu.materialSet;
            writes[0].dstBinding = 0;
            writes[0].descriptorCount = 1;
            writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[0].pImageInfo = &imgInfo;
            // binding 2: M2Material UBO
            writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[1].dstSet = bgpu.materialSet;
            writes[1].dstBinding = 2;
            writes[1].descriptorCount = 1;
            writes[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            writes[1].pBufferInfo = &matBufInfo;
            // binding 3: second texture
            writes[2].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[2].dstSet = bgpu.materialSet;
            writes[2].dstBinding = 3;
            writes[2].descriptorCount = 1;
            writes[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[2].pImageInfo = &imgInfo2;

            vkUpdateDescriptorSets(vkCtx_->getDevice(), 3, writes, 0, nullptr);
        }
    }

    // Pre-compute available LOD levels to avoid per-instance batch iteration
    gpuModel.availableLODs = 0;
    for (const auto& b : gpuModel.batches) {
        if (b.submeshLevel < 8) gpuModel.availableLODs |= (1u << b.submeshLevel);
    }

    registerRtModel(gpuModel, model);
    for (const auto& b : gpuModel.batches) {
        if (b.lanternGlass) { gpuModel.hasLanternGlass = true; break; }
    }
    models[modelId] = std::move(gpuModel);
    // A rehash moves no model, so the pointers instances keep stay good and
    // the index with them: rebuilding it here took 47 ms, on nearly every frame
    // a tile streamed in on. Only instances already waiting for this model
    // have one to take - left behind by an unload.
    for (const auto& instance : instances) {
        if (instance.modelId == modelId) {
            spatialIndexDirty_ = true;
            break;
        }
    }

    mark(&LoadTimes::descriptors);
    LOG_DEBUG("Loaded M2 model: ", model.name, " (", models[modelId].vertexCount, " vertices, ",
              models[modelId].indexCount / 3, " triangles, ", models[modelId].batches.size(), " batches)");


    return true;
}

} // namespace rendering
} // namespace wowee

namespace wowee {
namespace rendering {

void M2Renderer::registerRtModel(M2ModelGPU& gpuModel, const pipeline::M2Model& model) {
    if (!rtScene_ || model.vertices.empty() || model.indices.empty()) return;
    // What the renderer never draws, what is too small and numerous to be
    // worth its triangles (ground clutter), and what moves: an animated model
    // would cast its bind pose, not the pose on screen.
    if (gpuModel.isInvisibleTrap || gpuModel.isSmoke || gpuModel.isSpellEffect ||
        gpuModel.isGroundDetail || gpuModel.isSkyBird || gpuModel.isLightBeam) {
        return;
    }
    if (gpuModel.hasAnimation && !gpuModel.disableAnimation && !gpuModel.isTransportDoodad) return;

    RtScene::MeshSource src;
    src.positions.reserve(model.vertices.size());
    for (const auto& v : model.vertices) src.positions.push_back(v.position);
    for (const auto& batch : gpuModel.batches) {
        if (batch.submeshLevel != 0 || batch.blendMode >= 2 || batch.batchOpacity < 0.01f ||
            batch.starLayer || batch.glowCardLike) {
            continue;
        }
        glm::vec3 albedo = batch.tint;
        float opacity = 1.0f;
        if (batch.texture) {
            albedo *= batch.texture->averageColor();
            if (m2BatchNeedsAlphaTest(static_cast<uint8_t>(batch.blendMode), batch.hasAlpha)) {
                opacity = batch.texture->alphaCoverage();
            }
        }
        const float surface = packRtSurface(albedo, opacity);
        const size_t end = std::min<size_t>(size_t(batch.indexStart) + batch.indexCount,
                                            model.indices.size());
        for (size_t i = batch.indexStart; i + 2 < end; i += 3) {
            src.indices.push_back(model.indices[i]);
            src.indices.push_back(model.indices[i + 1]);
            src.indices.push_back(model.indices[i + 2]);
            src.surfaces.push_back(surface);
        }
    }
    gpuModel.rtMesh = rtScene_->addMesh(std::move(src));
}

void M2Renderer::releaseRtModel(M2ModelGPU& gpuModel) {
    if (!rtScene_ || gpuModel.rtMesh == RtScene::kInvalid) return;
    // Instances of it are normally gone already; any left are dropped here,
    // and the M2Instance that still names one re-registers on the next sync
    // if its model comes back.
    for (size_t i = 0; i < rtOwned_.size();) {
        const uint32_t id = rtOwned_[i];
        if (rtMeshOf_[id] == gpuModel.rtMesh) {
            rtScene_->removeInstance(id);
            rtSeen_[id] = 0;
            rtOwned_[i] = rtOwned_.back();
            rtOwned_.pop_back();
        } else {
            ++i;
        }
    }
    rtScene_->removeMesh(gpuModel.rtMesh);
    gpuModel.rtMesh = RtScene::kInvalid;
}

void M2Renderer::syncRtScene() {
    if (!rtScene_ || !rtScene_->isActive()) return;
    const uint64_t gen = ++rtSyncGeneration_;
    auto track = [&](uint32_t id, uint32_t mesh) {
        if (id >= rtSeen_.size()) {
            rtSeen_.resize(id + 1, 0);
            rtMeshOf_.resize(id + 1, RtScene::kInvalid);
        }
        rtSeen_[id] = gen;
        rtMeshOf_[id] = mesh;
    };
    for (auto& inst : instances) {
        auto it = models.find(inst.modelId);
        const uint32_t mesh = it != models.end() ? it->second.rtMesh : RtScene::kInvalid;
        const bool wanted = mesh != RtScene::kInvalid && inst.fade >= 1.0f;
        // Still ours, not claimed by another instance this pass (a copied
        // M2Instance carries its original's id), and placing the same mesh.
        const bool valid = inst.rtInstance != RtScene::kInvalid &&
                           inst.rtInstance < rtSeen_.size() && rtSeen_[inst.rtInstance] != 0 &&
                           rtSeen_[inst.rtInstance] != gen && rtMeshOf_[inst.rtInstance] == mesh;
        if (!wanted) {
            inst.rtInstance = RtScene::kInvalid;  // an unseen id is removed below
            continue;
        }
        if (!valid) {
            inst.rtInstance = rtScene_->addInstance(mesh, inst.modelMatrix);
            if (inst.rtInstance == RtScene::kInvalid) continue;
            inst.rtMatrix = inst.modelMatrix;
            rtOwned_.push_back(inst.rtInstance);
            track(inst.rtInstance, mesh);
            continue;
        }
        if (inst.rtMatrix != inst.modelMatrix) {
            rtScene_->setInstanceTransform(inst.rtInstance, inst.modelMatrix);
            inst.rtMatrix = inst.modelMatrix;
        }
        track(inst.rtInstance, mesh);
    }
    for (size_t i = 0; i < rtOwned_.size();) {
        const uint32_t id = rtOwned_[i];
        if (rtSeen_[id] != gen) {
            rtScene_->removeInstance(id);
            rtSeen_[id] = 0;
            rtOwned_[i] = rtOwned_.back();
            rtOwned_.pop_back();
        } else {
            ++i;
        }
    }
}

} // namespace rendering
} // namespace wowee
