#include "rendering/spell_visual_system.hpp"
#include "rendering/m2_renderer.hpp"
#include "rendering/renderer.hpp"
#include "rendering/camera.hpp"
#include "rendering/character_renderer.hpp"
#include "rendering/animation/animation_ids.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/dbc_loader.hpp"
#include "pipeline/dbc_layout.hpp"
#include "pipeline/m2_loader.hpp"
#include "core/application.hpp"
#include "core/logger.hpp"
#include "core/thread_pool.hpp"
#include "rendering/spell_model_loads.hpp"
#include <chrono>
#include <optional>
#include <cctype>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <glm/gtc/constants.hpp>
#include <glm/gtc/matrix_transform.hpp>

namespace wowee {
namespace rendering {

namespace {
using SpellClock = std::chrono::steady_clock;

struct PreparedSpell {
    std::unique_ptr<pipeline::M2Model> model;
    std::unordered_map<std::string, pipeline::BLPImage> textures;
    double readMs = 0, parseMs = 0, blpMs = 0;
};

std::string spellKey(const std::string& path) {
    auto key = path.substr(0, path.find('\0'));
    std::replace(key.begin(), key.end(), '/', '\\');
    std::transform(key.begin(), key.end(), key.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return key;
}

PreparedSpell prepareSpell(pipeline::AssetManager& assets, const std::string& path) {
    PreparedSpell out;
    auto last = SpellClock::now();
    auto elapsed = [&] {
        const auto now = SpellClock::now();
        double ms = std::chrono::duration<double, std::milli>(now - last).count();
        last = now;
        return ms;
    };
    auto bytes = assets.readFile(path);
    out.readMs = elapsed();
    if (bytes.empty()) return out;
    auto model = std::make_unique<pipeline::M2Model>(pipeline::M2Loader::load(bytes));
    if (model->name.empty()) model->name = path;
    if (model->vertices.empty() && model->particleEmitters.empty() && model->ribbonEmitters.empty())
        return out;
    out.parseMs = elapsed();
    if (model->version >= 264) {
        auto skin = assets.readFile(pipeline::skinPathForM2(path));
        out.readMs += elapsed();
        if (!skin.empty()) pipeline::M2Loader::loadSkin(skin, *model);
        out.parseMs += elapsed();
    }
    for (const auto& texture : model->textures) {
        auto key = spellKey(texture.filename);
        if (key.empty() || out.textures.contains(key)) continue;
        out.textures.emplace(key, assets.loadTexture(key, true));
    }
    out.blpMs = elapsed();
    out.model = std::move(model);
    return out;
}

auto submitSpell(pipeline::AssetManager* assets) {
    return [assets](const std::string& path) {
        return core::ThreadPool::ioWorkers().submit([assets, path] { return prepareSpell(*assets, path); });
    };
}
} // namespace

struct SpellVisualSystem::VisualTables {
    static std::optional<pipeline::DBCFieldMap> snapshot(const char* name) {
        if (const auto* layout = pipeline::getActiveDBCLayout())
            if (const auto* fields = layout->getLayout(name)) return *fields;
        return std::nullopt;
    }
    std::optional<pipeline::DBCFieldMap> svLayout = snapshot("SpellVisual");
    std::optional<pipeline::DBCFieldMap> kitLayout = snapshot("SpellVisualKit");
    std::optional<pipeline::DBCFieldMap> fxLayout = snapshot("SpellVisualEffectName");
    void build(pipeline::AssetManager& assets);

    std::unordered_map<uint32_t, std::string> missilePath; // visualId → missile M2 path
    std::unordered_map<uint32_t, std::string> areaPath;    // visualId → persistent area M2 path
    // TargetImpactKit: on the units hit, and only there - unlike the impact
    // path above it is never a stand-in for a cast effect at the caster.
    std::unordered_map<uint32_t, std::string> targetImpactPath;
    std::unordered_map<uint32_t, std::string> precastPath; // visualId → precast M2 path
    std::unordered_map<uint32_t, std::string> castPath;   // visualId → cast M2 path
    std::unordered_map<uint32_t, std::string> impactPath; // visualId → impact M2 path
    std::unordered_map<uint32_t, std::vector<StateEffectDef>> state; // visualId → state kit
    std::unordered_map<uint32_t, std::vector<StateEffectDef>> precastKit; // visualId → precast kit, by slot
    std::unordered_map<uint32_t, std::vector<StateEffectDef>> castKit;    // visualId → cast kit, by slot
};

struct SpellVisualSystem::Loads {
    std::future<std::unique_ptr<VisualTables>> tables;
    ~Loads() {
        if (tables.valid()) tables.wait(); // AssetManager outlives renderer shutdown.
    }
    SpellModelLoads<PreparedSpell> models;
    DeferredSpellEffects deferred;
    float replayTime = 0;
    unsigned replayIndex = 0;
};

SpellVisualSystem::SpellVisualSystem() : loads_(std::make_unique<Loads>()) {}
SpellVisualSystem::~SpellVisualSystem() = default;

void SpellVisualSystem::initialize(M2Renderer* m2Renderer, Renderer* renderer, pipeline::AssetManager* assets) {
    m2Renderer_ = m2Renderer;
    renderer_ = renderer;
    if (!assets || !assets->isInitialized()) return;
    cachedAssetManager_ = assets;
    // The active expansion layout belongs to Application. Copy only the
    // relevant field maps here. The worker never touches live renderer state.
    loads_->tables = core::ThreadPool::ioWorkers().submit(
        [assets, tables = std::make_unique<VisualTables>()]() mutable {
            const auto start = SpellClock::now();
            tables->build(*assets);
            LOG_INFO("SpellVisual: DBC prepared in background ms=",
                     std::chrono::duration<double, std::milli>(SpellClock::now() - start).count());
            return std::move(tables);
        });
}

void SpellVisualSystem::shutdown() {
    reset();
    loads_ = std::make_unique<Loads>(); // Join remaining asset reads before shutdown.
    tables_.reset();
    m2Renderer_ = nullptr;
    renderer_ = nullptr;
    cachedAssetManager_ = nullptr;
}

void SpellVisualSystem::loadSpellVisualDbc() {
    if (tables_ || !cachedAssetManager_ || !cachedAssetManager_->isInitialized()) return;
    const auto start = SpellClock::now();
    if (loads_->tables.valid()) {
        // A first cast during world initialization still needs the correct
        // tables. Normal updates only call this once the job is ready.
        try {
            tables_ = loads_->tables.get();
        } catch (const std::exception& e) {
            LOG_WARNING("SpellVisual: DBC preload failed: ", e.what());
        }
    }
    if (!tables_) {
        tables_ = std::make_unique<VisualTables>();
        tables_->build(*cachedAssetManager_);
    }
    LOG_INFO("SpellVisual: DBC published mainMs=",
             std::chrono::duration<double, std::milli>(SpellClock::now() - start).count());
}

// SpellVisualEffectName -> SpellVisualKit -> SpellVisual.
void SpellVisualSystem::VisualTables::build(pipeline::AssetManager& assets) {
    uint32_t svCastKitField   = svLayout  ? (*svLayout)["CastKit"]       : 2;
    uint32_t svPrecastKitField = svLayout  ? (*svLayout)["PrecastKit"]    : 1;
    uint32_t svImpactKitField = svLayout  ? (*svLayout)["ImpactKit"]     : 3;
    uint32_t svMissileField   = svLayout  ? (*svLayout)["MissileModel"]  : 8;
    uint32_t fxFilePathField  = fxLayout  ? (*fxLayout)["FilePath"]       : 2;

    // Kit effect fields to probe, in priority order.
    // SpecialEffect0 > BaseEffect > LeftHand > RightHand > Chest > Head > Breath
    struct KitField { const char* name; uint32_t fallback; };
    static constexpr KitField kitFieldDefs[] = {
        {.name = "SpecialEffect0",  .fallback = 11}, {.name = "BaseEffect",       .fallback = 5},
        {.name = "LeftHandEffect",   .fallback = 6}, {.name = "RightHandEffect",  .fallback = 7},
        {.name = "ChestEffect",      .fallback = 4}, {.name = "HeadEffect",       .fallback = 3},
        {.name = "BreathEffect",     .fallback = 8}, {.name = "SpecialEffect1",  .fallback = 12},
        {.name = "SpecialEffect2",  .fallback = 13},
    };
    constexpr size_t numKitFields = sizeof(kitFieldDefs) / sizeof(kitFieldDefs[0]);
    uint32_t kitFields[numKitFields];
    for (size_t k = 0; k < numKitFields; ++k)
        kitFields[k] = kitLayout ? kitLayout->field(kitFieldDefs[k].name) : kitFieldDefs[k].fallback;

    // Load SpellVisualEffectName.dbc - ID → M2 path
    auto fxDbc = assets.loadDBC("SpellVisualEffectName.dbc");
    if (!fxDbc || !fxDbc->isLoaded() || fxDbc->getFieldCount() <= fxFilePathField) {
        LOG_DEBUG("SpellVisual: SpellVisualEffectName.dbc unavailable (fc=",
                  fxDbc ? fxDbc->getFieldCount() : 0, ")");
        return;
    }
    std::unordered_map<uint32_t, std::string> effectPaths; // effectNameId → path
    for (uint32_t i = 0; i < fxDbc->getRecordCount(); ++i) {
        uint32_t id   = fxDbc->getUInt32(i, 0);
        std::string p = fxDbc->getString(i, fxFilePathField);
        if (id && !p.empty()) {
            // The DBC stores the extension the art was authored with; what
            // shipped is .m2.
            p = pipeline::modelPathToM2(p);
            effectPaths[id] = p;
        }
    }

    // Load SpellVisualKit.dbc - kitId → best SpellVisualEffectName ID
    // Probes all effect slots in priority order and keeps the first valid hit.
    auto kitDbc = assets.loadDBC("SpellVisualKit.dbc");
    std::unordered_map<uint32_t, uint32_t> kitToEffectName; // kitId → effectNameId
    // A kit's WorldEffect (field 14, WotLK): the model an area kit puts on the
    // ground. The persistent area kits carry nothing else - Blizzard's is
    // Blizzard_AreaBase in that one field.
    std::unordered_map<uint32_t, uint32_t> kitToWorldEffect;
    constexpr uint32_t kKitWorldEffectField = 14;
    // Every slot of a kit, for the state kits, which put one model on each
    // part of the unit they name rather than the first one found.
    std::unordered_map<uint32_t, std::vector<std::pair<size_t, uint32_t>>> kitSlots; // kitId → (kitFieldDefs index, effect)
    if (kitDbc && kitDbc->isLoaded()) {
        uint32_t fc = kitDbc->getFieldCount();
        for (uint32_t i = 0; i < kitDbc->getRecordCount(); ++i) {
            uint32_t kitId = kitDbc->getUInt32(i, 0);
            if (!kitId) continue;
            uint32_t eff = 0;
            for (size_t k = 0; k < numKitFields && !eff; ++k) {
                if (kitFields[k] < fc)
                    eff = kitDbc->getUInt32(i, kitFields[k]);
            }
            if (eff) kitToEffectName[kitId] = eff;
            for (size_t k = 0; k < numKitFields; ++k) {
                if (kitFields[k] >= fc) continue;
                if (const uint32_t e = kitDbc->getUInt32(i, kitFields[k])) kitSlots[kitId].emplace_back(k, e);
            }
            if (fc == 38 && kKitWorldEffectField < fc) {
                if (const uint32_t world = kitDbc->getUInt32(i, kKitWorldEffectField)) kitToWorldEffect[kitId] = world;
            }
        }
    }

    // Helper: resolve path for a given kit ID
    auto kitPath = [&](uint32_t kitId) -> std::string {
        if (!kitId) return {};
        auto kitIt = kitToEffectName.find(kitId);
        if (kitIt == kitToEffectName.end()) return {};
        auto fxIt = effectPaths.find(kitIt->second);
        return (fxIt != effectPaths.end()) ? fxIt->second : std::string{};
    };
    auto pathForEffect = [&](uint32_t effId) -> std::string {
        if (!effId) return {};
        auto fxIt = effectPaths.find(effId);
        return (fxIt != effectPaths.end()) ? fxIt->second : std::string{};
    };

    // Every model of a kit with the point on the unit its slot names:
    // attachments to try, by kitFieldDefs order - special 0, base, left and
    // right hand, chest, head, breath, special 1 and 2. An empty list is the
    // unit's middle.
    auto slotDefs = [&](uint32_t kitId) {
        static const std::vector<uint32_t> kSlotAttachments[numKitFields] = {
            {}, {19}, {21, 2}, {22, 1}, {15}, {11, 20}, {17, 11}, {}, {},
        };
        std::vector<StateEffectDef> defs;
        auto slots = kitSlots.find(kitId);
        if (!kitId || slots == kitSlots.end()) return defs;
        for (const auto& [slot, effect] : slots->second) {
            std::string path = pathForEffect(effect);
            if (path.empty()) continue;
            defs.push_back({.path = std::move(path), .attachments = kSlotAttachments[slot],
                            .atFeet = slot == 1, .aroundBody = slot == 0 || slot == 1 || slot == 4});
        }
        return defs;
    };

    // Load SpellVisual.dbc - visualId → cast/impact M2 paths via kit chain
    auto svDbc = assets.loadDBC("SpellVisual.dbc");
    if (!svDbc || !svDbc->isLoaded()) {
        LOG_DEBUG("SpellVisual: SpellVisual.dbc unavailable");
        return;
    }
    uint32_t svFc = svDbc->getFieldCount();
    uint32_t loadedPrecast = 0, loadedCast = 0, loadedImpact = 0;
    for (uint32_t i = 0; i < svDbc->getRecordCount(); ++i) {
        uint32_t vid = svDbc->getUInt32(i, 0);
        if (!vid) continue;

        // Precast path: PrecastKit → SpecialEffect0/BaseEffect
        {
            std::string path;
            if (svPrecastKitField < svFc)
                path = kitPath(svDbc->getUInt32(i, svPrecastKitField));
            if (!path.empty()) { precastPath[vid] = path; ++loadedPrecast; }
            if (svPrecastKitField < svFc) {
                auto defs = slotDefs(svDbc->getUInt32(i, svPrecastKitField));
                if (!defs.empty()) precastKit[vid] = std::move(defs);
            }
            if (svCastKitField < svFc) {
                auto defs = slotDefs(svDbc->getUInt32(i, svCastKitField));
                if (!defs.empty()) castKit[vid] = std::move(defs);
            }
        }
        // Persistent area: SpellVisual field 25 in WotLK's 32-field layout.
        if (svFc == 32) {
            const uint32_t areaKit = svDbc->getUInt32(i, 25);
            std::string path;
            if (auto w = kitToWorldEffect.find(areaKit); w != kitToWorldEffect.end()) path = pathForEffect(w->second);
            if (path.empty()) path = kitPath(areaKit);
            if (!path.empty()) areaPath[vid] = std::move(path);
        }
        // State: what stays on a unit while the aura lasts. StateKit is field
        // 4 of WotLK's 32; the layouts do not name it.
        if (svFc == 32) {
            auto defs = slotDefs(svDbc->getUInt32(i, 4));
            if (!defs.empty()) state[vid] = std::move(defs);
        }
        // Missile: the model that travels from caster to target
        if (svMissileField < svFc) {
            std::string path = pathForEffect(svDbc->getUInt32(i, svMissileField));
            if (!path.empty()) missilePath[vid] = std::move(path);
        }
        // Cast path: CastKit → SpecialEffect0/BaseEffect, fallback to MissileModel
        {
            std::string path;
            if (svCastKitField < svFc)
                path = kitPath(svDbc->getUInt32(i, svCastKitField));
            if (path.empty() && svMissileField < svFc)
                path = pathForEffect(svDbc->getUInt32(i, svMissileField));
            if (!path.empty()) { castPath[vid] = path; ++loadedCast; }
        }
        // Impact path: ImpactKit → SpecialEffect0/BaseEffect, fallback to MissileModel
        {
            std::string path;
            if (svImpactKitField < svFc)
                path = kitPath(svDbc->getUInt32(i, svImpactKitField));
            // TargetImpactKit (field 15 of WotLK's 32): what plays on each unit
            // a spell hits. A periodic spell's ticks have only this - every
            // shard of Blizzard falling on a target is one.
            if (svFc == 32) {
                std::string onTarget = kitPath(svDbc->getUInt32(i, 15));
                if (!onTarget.empty()) targetImpactPath[vid] = std::move(onTarget);
            }            if (path.empty() && svMissileField < svFc)
                path = pathForEffect(svDbc->getUInt32(i, svMissileField));
            if (!path.empty()) { impactPath[vid] = path; ++loadedImpact; }
        }
    }
    LOG_INFO("SpellVisual: ", state.size(), " visuals with a state kit");
    LOG_INFO("SpellVisual: loaded precast=", loadedPrecast, " cast=", loadedCast, " impact=", loadedImpact,
             " visual\u2192M2 mappings (of ", svDbc->getRecordCount(), " records)");
}

// ---------------------------------------------------------------------------
// Classify model path to a character attachment point for bone tracking
// ---------------------------------------------------------------------------
uint32_t SpellVisualSystem::classifyAttachmentId(const std::string& modelPath) {
    std::string lower = modelPath;
    for (auto& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

    // "hand" effects track the right hand (attachment 1)
    if (lower.find("_hand") != std::string::npos || lower.find("hand_") != std::string::npos)
        return 1; // RightHand
    // "chest" effects track chest/torso (attachment 5 in M2 spec)
    if (lower.find("_chest") != std::string::npos || lower.find("chest_") != std::string::npos)
        return 5; // Chest
    // "head" effects track head (attachment 11)
    if (lower.find("_head") != std::string::npos || lower.find("head_") != std::string::npos)
        return 11; // Head
    return 0; // No bone tracking (static position or base effect)
}

// ---------------------------------------------------------------------------
// Height offset for spell effect placement (fallback when no bone tracking)
// ---------------------------------------------------------------------------
glm::vec3 SpellVisualSystem::applyEffectHeightOffset(const glm::vec3& basePos, const std::string& modelPath) {
    // Lowercase the path for case-insensitive matching
    std::string lower = modelPath;
    for (auto& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

    // "hand" effects go at hand height (~0.8m above feet)
    if (lower.find("_hand") != std::string::npos || lower.find("hand_") != std::string::npos) {
        return basePos + glm::vec3(0.0f, 0.0f, 0.8f);
    }
    // "chest" effects go at chest height (~1.0m above feet)
    if (lower.find("_chest") != std::string::npos || lower.find("chest_") != std::string::npos) {
        return basePos + glm::vec3(0.0f, 0.0f, 1.0f);
    }
    // "head" effects go at head height (~1.6m above feet)
    if (lower.find("_head") != std::string::npos || lower.find("head_") != std::string::npos) {
        return basePos + glm::vec3(0.0f, 0.0f, 1.6f);
    }
    // "base" / "feet" / ground effects stay at ground level
    return basePos;
}

void SpellVisualSystem::playSpellVisualPrecast(uint32_t visualId, const glm::vec3& worldPosition,
                                              uint32_t castTimeMs, uint32_t attachInstanceId) {
    playTransient(visualId, worldPosition, false, attachInstanceId, true, castTimeMs);
}

void SpellVisualSystem::playSpellVisual(uint32_t visualId, const glm::vec3& worldPosition,
                                       bool useImpactKit, uint32_t attachInstanceId) {
    playTransient(visualId, worldPosition, useImpactKit, attachInstanceId, false, 0);
}

void SpellVisualSystem::playTransient(uint32_t visualId, glm::vec3 position, bool impact,
                                      uint32_t caster, bool precast, uint32_t castMs, float age) {
    if (!m2Renderer_ || !visualId) return;
    if (!cachedAssetManager_) cachedAssetManager_ = core::Application::getInstance().getAssetManager();
    if (!cachedAssetManager_) return;
    if (!tables_) loadSpellVisualDbc();
    if (!tables_) return;

    const float castDuration = precast && castMs >= 500
        ? std::clamp(castMs / 1000.0f, 0.5f, 30.0f) : 0.0f;
    // Don't play an obsolete burst after a long load. The shortest
    // one-shot lifetime below is half a second.
    if (age >= (castDuration > 0 ? castDuration : 0.5f)) {
        LOG_DEBUG("SpellVisual: expired visual=", visualId, " ageMs=", age * 1000.0f);
        return;
    }
    auto* characters = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
    if (age > 0 && caster && (!characters || !characters->getInstancePosition(caster, position)))
        return; // The original instance has gone away.

    const auto first = activeSpellVisuals_.size();
    auto adjustLife = [&] {
        if (age > 0 && first < activeSpellVisuals_.size()) {
            LOG_INFO("SpellVisual: deferred visual=", visualId, " ageMs=", age * 1000.0f,
                     " count=", activeSpellVisuals_.size() - first, " precast=", precast, " impact=", impact);
        }
        for (size_t i = first; i < activeSpellVisuals_.size(); ++i) {
            auto& instance = activeSpellVisuals_[i];
            instance.elapsed = age;
            if (precast) instance.isPrecast = true;
        }
    };
    auto defer = [&](uint32_t id) {
        loads_->deferred.add(id, precast, age,
            [this, visualId, position, impact, caster, precast, castMs](float elapsed) {
                playTransient(visualId, position, impact, caster, precast, castMs, elapsed);
            });
    };
    // Resolve the whole kit before creating any instance. Two hand slots can
    // share one M2, and a second model can finish before the first one.
    auto kit = [&](const auto& kits, bool preparing) {
        if (!caster || !characters || impact) return false;
        const auto it = kits.find(visualId);
        if (it == kits.end()) return false;
        uint32_t waiting = 0;
        for (const auto& def : it->second) {
            const uint32_t id = requestEffectModel(def.path);
            if (loads_->models.pending(id)) waiting = id;
        }
        if (waiting) {
            defer(waiting);
            return true;
        }
        if (!playKitOnCaster(it->second, position, caster, preparing ? castDuration : 0.0f, preparing))
            return false;
        adjustLife();
        return true;
    };
    auto pathIn = [visualId](const auto& paths) -> const std::string* {
        const auto it = paths.find(visualId);
        return it == paths.end() ? nullptr : &it->second;
    };
    if (precast) {
        if (kit(tables_->precastKit, true)) return;
        if (auto path = pathIn(tables_->precastPath)) {
            const auto id = requestEffectModel(*path);
            if (loads_->models.pending(id)) return defer(id);
            if (id) {
                spawnPrecast(visualId, position, castMs, caster, *path, id);
                adjustLife();
                return;
            }
        }
        // A missing precast can borrow a cast kit. Keep it cancellable.
    }
    if (kit(tables_->castKit, false)) return;
    const auto* path = pathIn(impact ? tables_->impactPath : tables_->castPath);
    if (!path && impact) path = pathIn(tables_->targetImpactPath);
    if (!path) path = pathIn(impact ? tables_->castPath : tables_->impactPath);
    if (!path) return;
    const uint32_t id = requestEffectModel(*path);
    if (loads_->models.pending(id)) return defer(id);
    if (id) {
        spawnCast(visualId, position, impact, caster, *path, id);
        adjustLife();
    }
}

void SpellVisualSystem::spawnPrecast(uint32_t visualId, const glm::vec3& worldPosition,
                                     uint32_t castTimeMs, uint32_t attachInstanceId,
                                     const std::string& modelPath, uint32_t modelId) {
    // Determine attachment point for bone tracking (hand/chest/head → follow
    // the CASTER's bones; attachInstanceId=0 means a non-tracked caster, so
    // the effect stays static at their world position).
    uint32_t attachId = classifyAttachmentId(modelPath);
    if (attachInstanceId == 0) attachId = 0;
    glm::vec3 spawnPos = worldPosition;
    if (attachId != 0 && renderer_) {
        auto* charRenderer = renderer_->getCharacterRenderer();
        if (charRenderer) {
            glm::mat4 attachMat;
            if (charRenderer->getAttachmentTransform(attachInstanceId, attachId, attachMat)) {
                spawnPos = glm::vec3(attachMat[3]);
            } else {
                spawnPos = applyEffectHeightOffset(worldPosition, modelPath);
                attachId = 0;
            }
        } else {
            spawnPos = applyEffectHeightOffset(worldPosition, modelPath);
            attachId = 0;
        }
    } else {
        spawnPos = applyEffectHeightOffset(worldPosition, modelPath);
    }

    uint32_t instanceId = m2Renderer_->createInstance(modelId,
                                                       spawnPos,
                                                       glm::vec3(0.0f), 1.0f);
    if (instanceId == 0) {
        LOG_WARNING("SpellVisual: createInstance returned 0 for precast model=", modelPath);
        return;
    }
    m2Renderer_->restartInstanceAnimation(instanceId);

    // Duration: prefer server cast time if available (long casts like Hearthstone=10s),
    // otherwise fall back to M2 animation duration, then default.
    float duration;
    if (castTimeMs >= 500) {
        // Server cast time available - precast should last the full cast duration
        duration = std::clamp(static_cast<float>(castTimeMs) / 1000.0f, 0.5f, 30.0f);
    } else {
        float animDurMs = m2Renderer_->getInstanceAnimDuration(instanceId);
        duration = (animDurMs > 100.0f)
            ? std::clamp(animDurMs / 1000.0f, 0.5f, SPELL_VISUAL_MAX_DURATION)
            : SPELL_VISUAL_DEFAULT_DURATION;
    }
    activeSpellVisuals_.push_back({.instanceId = instanceId, .elapsed = 0.0f, .duration = duration, .isPrecast = true, .attachmentId = attachId, .attachInstanceId = attachInstanceId});
    LOG_INFO("SpellVisual: spawned precast visualId=", visualId, " instanceId=", instanceId,
             " duration=", duration, "s castTimeMs=", castTimeMs, " attach=", attachId,
             " model=", modelPath,
             " active=", activeSpellVisuals_.size());

    // Hand effects: spawn a mirror copy on the caster's left hand (attachment 2)
    if (attachId == 1 /* RightHand */) {
        glm::vec3 leftPos = worldPosition;
        if (renderer_) {
            auto* cr = renderer_->getCharacterRenderer();
            if (cr) {
                glm::mat4 lm;
                if (cr->getAttachmentTransform(attachInstanceId, 2, lm))
                    leftPos = glm::vec3(lm[3]);
            }
        }
        uint32_t leftId = m2Renderer_->createInstance(modelId, leftPos, glm::vec3(0.0f), 1.0f);
        if (leftId != 0) {
            m2Renderer_->restartInstanceAnimation(leftId);
            activeSpellVisuals_.push_back({.instanceId = leftId, .elapsed = 0.0f, .duration = duration, .isPrecast = true, .attachmentId = 2 /* LeftHand */, .attachInstanceId = attachInstanceId});
        }
    }
}

void SpellVisualSystem::spawnCast(uint32_t visualId, const glm::vec3& worldPosition,
                                  bool useImpactKit, uint32_t attachInstanceId,
                                  const std::string& modelPath, uint32_t modelId) {
    // Determine attachment point for bone tracking on cast effects. Only the
    // caster identified by attachInstanceId may be tracked - never default to
    // the local player (that glued every nearby unit's cast kit to the
    // player's hands).
    uint32_t attachId = 0;
    if (!useImpactKit && attachInstanceId != 0) {
        attachId = classifyAttachmentId(modelPath);
    }
    glm::vec3 spawnPos = worldPosition;
    if (attachId != 0 && renderer_) {
        auto* charRenderer = renderer_->getCharacterRenderer();
        if (charRenderer) {
            glm::mat4 attachMat;
            if (charRenderer->getAttachmentTransform(attachInstanceId, attachId, attachMat)) {
                spawnPos = glm::vec3(attachMat[3]);
            } else {
                spawnPos = applyEffectHeightOffset(worldPosition, modelPath);
                attachId = 0;
            }
        } else {
            spawnPos = applyEffectHeightOffset(worldPosition, modelPath);
            attachId = 0;
        }
    } else {
        spawnPos = applyEffectHeightOffset(worldPosition, modelPath);
    }

    // Spawn instance at world position
    uint32_t instanceId = m2Renderer_->createInstance(modelId,
                                                       spawnPos,
                                                       glm::vec3(0.0f), 1.0f);
    if (instanceId == 0) {
        LOG_WARNING("SpellVisual: failed to create instance for visualId=", visualId);
        return;
    }
    m2Renderer_->restartInstanceAnimation(instanceId);
    // Determine lifetime from M2 animation duration (clamp to reasonable range)
    float animDurMs = m2Renderer_->getInstanceAnimDuration(instanceId);
    float duration = (animDurMs > 100.0f)
        ? std::clamp(animDurMs / 1000.0f, 0.5f, SPELL_VISUAL_MAX_DURATION)
        : SPELL_VISUAL_DEFAULT_DURATION;
    activeSpellVisuals_.push_back({.instanceId = instanceId, .elapsed = 0.0f, .duration = duration, .isPrecast = false, .attachmentId = attachId, .attachInstanceId = attachInstanceId});
    LOG_INFO("SpellVisual: spawned ", (useImpactKit ? "impact" : "cast"), " visualId=", visualId,
             " instanceId=", instanceId, " duration=", duration, "s animDurMs=", animDurMs,
             " attach=", attachId, " model=", modelPath, " active=", activeSpellVisuals_.size());

    // Hand effects: spawn a mirror copy on the caster's left hand (attachment 2)
    if (attachId == 1 /* RightHand */) {
        glm::vec3 leftPos = worldPosition;
        if (renderer_) {
            auto* cr = renderer_->getCharacterRenderer();
            if (cr) {
                glm::mat4 lm;
                if (cr->getAttachmentTransform(attachInstanceId, 2, lm))
                    leftPos = glm::vec3(lm[3]);
            }
        }
        uint32_t leftId = m2Renderer_->createInstance(modelId, leftPos, glm::vec3(0.0f), 1.0f);
        if (leftId != 0) {
            m2Renderer_->restartInstanceAnimation(leftId);
            activeSpellVisuals_.push_back({.instanceId = leftId, .elapsed = 0.0f, .duration = duration, .isPrecast = false, .attachmentId = 2 /* LeftHand */, .attachInstanceId = attachInstanceId});
        }
    }
}

bool SpellVisualSystem::playKitOnCaster(const std::vector<StateEffectDef>& defs, const glm::vec3& worldPosition,
                                        uint32_t attachInstanceId, float duration, bool isPrecast) {
    auto* charRenderer = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
    if (!charRenderer || !m2Renderer_) return false;
    bool placed = false;
    for (const auto& def : defs) {
        const uint32_t modelId = requestEffectModel(def.path);
        if (modelId == 0) continue;
        uint32_t attachId = 0;
        glm::vec3 position = worldPosition;
        glm::mat4 attachMat;
        for (uint32_t attachment : def.attachments) {
            if (charRenderer->getAttachmentTransform(attachInstanceId, attachment, attachMat)) {
                attachId = attachment;
                position = glm::vec3(attachMat[3]);
                break;
            }
        }
        // No such point on this model: its middle, or its feet for a base
        // effect, where it stays.
        if (attachId == 0) {
            float radius = 0.0f;
            glm::vec3 centre;
            if (charRenderer->getInstanceBounds(attachInstanceId, centre, radius)) position = centre;
            float height = 0.0f;
            if (def.atFeet && charRenderer->getInstanceHeight(attachInstanceId, height)) position.z -= height * 0.5f;
        }
        if (attachId != 0) position = kitPosition(attachInstanceId, attachId, position);
        const uint32_t instanceId = m2Renderer_->createInstance(modelId, position, glm::vec3(0.0f), 1.0f);
        if (instanceId == 0) continue;
        m2Renderer_->restartInstanceAnimation(instanceId);
        float life = duration;
        if (life <= 0.0f) {
            const float animMs = m2Renderer_->getInstanceAnimDuration(instanceId);
            life = animMs > 100.0f ? std::clamp(animMs / 1000.0f, 0.5f, SPELL_VISUAL_MAX_DURATION)
                                   : SPELL_VISUAL_DEFAULT_DURATION;
        }
        // A precast flame grows through its Birth and burns on in its Hold,
        // which loops. Left on its first sequence, the Birth looped instead:
        // the flame went out every two seconds and grew again from nothing,
        // and the big flames, which it starts most of a second in, were
        // hardly seen. The Birth is drawn out over most of the cast, so it
        // is at its fullest as the spell goes.
        float birthSeconds = 0.0f;
        const float birthMs = m2Renderer_->getInstanceSequenceDuration(instanceId, anim::BIRTH);
        if (isPrecast && birthMs > 0.0f && m2Renderer_->hasAnimation(instanceId, anim::HOLD)) {
            constexpr float kBirthShareOfCast = 0.9f;
            birthSeconds = life > 0.0f ? life * kBirthShareOfCast : birthMs / 1000.0f;
            m2Renderer_->setInstanceAnimationTime(instanceId, anim::BIRTH, 0.0f);
        }
        activeSpellVisuals_.push_back({.instanceId = instanceId, .elapsed = 0.0f, .duration = life,
                                       .isPrecast = isPrecast, .attachmentId = attachId,
                                       .attachInstanceId = attachInstanceId,
                                       .birthSeconds = birthSeconds, .birthMs = birthMs});
        LOG_INFO("SpellVisual: ", (isPrecast ? "precast" : "cast"), " kit ", def.path, " at attachment ",
                 attachId, " for ", life, "s");
        placed = true;
    }
    return placed;
}

glm::vec3 SpellVisualSystem::kitPosition(uint32_t attachInstanceId, uint32_t attachmentId,
                                         const glm::vec3& point) const {
#ifdef WOWEE_VR
    // A fireball's flames sit in the middle of the palm. Seen from the
    // character's own eyes, with the backs of the hands turned to them as the
    // player holds the controllers, the hand hid all of the flame but its
    // halo. Brought towards the eyes, the flame is in front of the hand
    // however it is turned.
    const bool hand = attachmentId == 1 || attachmentId == 2 || attachmentId == 21 || attachmentId == 22;
    const bool own = renderer_ && attachInstanceId == renderer_->getCharacterInstanceId();
    // The Base point of the player's own body sways with the head; an effect
    // at the feet stands where the character is (see placeStateEffect).
    constexpr uint32_t kBase = 19;
    if (own && attachmentId == kBase && renderer_->vrInCharacterEyes()) return renderer_->getCharacterPosition();
    const bool ownHand = hand && own;
    // Without the body (Hands only) its hands are wherever its animation has
    // them, by the waist: the player's own hand instead. 1 is the right
    // hand, 22 the right hand's spell point.
    glm::vec3 playerHand;
    if (ownHand && renderer_->vrHandInWorld(attachmentId == 1 || attachmentId == 22 ? 1 : 0, playerHand)) {
        return playerHand;
    }
    glm::vec3 eyes;
    if (ownHand && renderer_->vrEyesInBody(eyes)) {
        constexpr float kInFrontOfHand = 0.1f;
        const glm::vec3 toEyes = eyes - point;
        const float distance = glm::length(toEyes);
        if (distance > 2.0f * kInFrontOfHand) return point + toEyes * (kInFrontOfHand / distance);
    }
#else
    (void)attachInstanceId;
    (void)attachmentId;
#endif
    return point;
}

uint32_t SpellVisualSystem::requestEffectModel(const std::string& path) {
    const auto key = spellKey(path);
    if (key.empty()) return 0;
    auto it = spellVisualModelIds_.find(key);
    if (it == spellVisualModelIds_.end()) {
        if (nextSpellVisualModelId_ >= 999800) {
            LOG_WARNING("SpellVisual: model ID pool exhausted");
            return 0;
        }
        it = spellVisualModelIds_.emplace(key, nextSpellVisualModelId_++).first;
    }
    const uint32_t id = it->second;
    if (spellVisualFailedModels_.contains(id)) return 0;
    if (!m2Renderer_->hasModel(id))
        loads_->models.request(id, path, submitSpell(cachedAssetManager_));
    return id;
}

void SpellVisualSystem::publishSpellModels(float deltaTime) {
    if (!cachedAssetManager_ || !m2Renderer_) return;
    loads_->models.publishOne(submitSpell(cachedAssetManager_),
        [&](uint32_t id, const std::string& path, std::future<PreparedSpell>& future) {
        PreparedSpell ready;
        try {
            ready = future.get();
        } catch (const std::exception& error) {
            LOG_WARNING("SpellVisual: worker failed for ", path, ": ", error.what());
        }
        if (!ready.model) {
            spellVisualFailedModels_.insert(id);
            LOG_WARNING("SpellVisual: cannot prepare ", path);
            return;
        }
        auto& model = *ready.model;
        const auto start = SpellClock::now();
        M2Renderer::LoadTimes times{};
        const size_t textures = ready.textures.size();
        bool uploaded;
        {
            struct ClearCache {
                M2Renderer* renderer;
                ~ClearCache() { renderer->setPredecodedBLPCache(nullptr); }
            } guard{m2Renderer_};
            m2Renderer_->setPredecodedBLPCache(&ready.textures);
            uploaded = m2Renderer_->loadModel(model, id, &times);
        }
        if (!uploaded) {
            spellVisualFailedModels_.insert(id);
            LOG_WARNING("SpellVisual: GPU upload failed for ", path);
            return;
        }
        m2Renderer_->markModelAsSpellEffect(id, true);
        // Geometry emitters may refer to a different M2, even cyclically.
        // The parent is already resident, and children use the same queue.
        for (size_t e = 0; e < model.particleEmitters.size(); ++e) {
            auto child = model.particleEmitters[e].geometryModelPath;
            if (child.empty()) continue;
            if (auto dot = child.find_last_of('.'); dot != std::string::npos)
                child = child.substr(0, dot) + ".m2";
            const uint32_t particle = requestEffectModel(child);
            if (!particle || particle == id) continue;
            auto bind = [this, id, e, particle](float) {
                if (m2Renderer_->hasModel(id) && m2Renderer_->hasModel(particle))
                    m2Renderer_->setEmitterParticleModel(id, e, particle);
            };
            if (loads_->models.pending(particle))
                loads_->deferred.add(particle, false, 0, bind);
            else bind(0);
        }
        const auto ms = std::chrono::duration<double, std::milli>(SpellClock::now() - start).count();
        LOG_INFO("SpellVisual: published id=", id, " readMs=", ready.readMs,
                 " parseMs=", ready.parseMs, " blpMs=", ready.blpMs, " textures=", textures,
                 " textureUploadMs=", times.textures, " submitMs=", times.submit,
                 " mainMs=", ms, " path=", path);
    });
    loads_->deferred.update(deltaTime, [this](uint32_t id) { return loads_->models.pending(id); });
}

// Missile models are authored flying along +X; turn that onto the heading.
static glm::mat4 missileTransform(const glm::vec3& position, const glm::vec3& heading) {
    const float horizontal = std::sqrt(heading.x * heading.x + heading.y * heading.y);
    glm::mat4 m = glm::translate(glm::mat4(1.0f), position);
    m = glm::rotate(m, std::atan2(heading.y, heading.x), glm::vec3(0.0f, 0.0f, 1.0f));
    m = glm::rotate(m, -std::atan2(heading.z, std::max(horizontal, 0.001f)), glm::vec3(0.0f, 1.0f, 0.0f));
    return m;
}

bool SpellVisualSystem::playSpellMissile(uint32_t visualId, const glm::vec3& start, float speed,
                                         std::function<bool(glm::vec3&)> target,
                                         std::function<void()> onArrive) {
    if (!m2Renderer_ || visualId == 0 || speed <= 0.0f || !target) return false;
    if (!cachedAssetManager_)
        cachedAssetManager_ = core::Application::getInstance().getAssetManager();
    if (!cachedAssetManager_) return false;
    if (!tables_) loadSpellVisualDbc();
    if (!tables_) return false;

    auto pathIt = tables_->missilePath.find(visualId);
    if (pathIt == tables_->missilePath.end()) return false;
    glm::vec3 end;
    if (!target(end)) return false;
    const uint32_t modelId = requestEffectModel(pathIt->second);
    if (!modelId) return false;

    // Flight starts immediately even on a cold cache. A late mesh joins the
    // existing flight, never delaying the hit/sound or replaying the launch.
    const bool pending = loads_->models.pending(modelId);
    const uint32_t instanceId = pending ? 0 : m2Renderer_->createInstance(
        modelId, start, glm::vec3(0.0f), 1.0f, /*allowPositionDedup=*/false);
    if (!pending && !instanceId) return false;
    const glm::vec3 toEnd = end - start;
    if (instanceId) {
        if (glm::dot(toEnd, toEnd) > 1e-6f)
            m2Renderer_->setInstanceTransform(instanceId, missileTransform(start, glm::normalize(toEnd)));
        m2Renderer_->restartInstanceAnimation(instanceId);
    }

    LOG_INFO("SpellVisual: missile visualId=", visualId, " model=", pathIt->second,
             " speed=", speed, " distance=", glm::length(toEnd));
    spellMissiles_.push_back({.waitingModel = pending ? modelId : 0u, .instanceId = instanceId, .position = start, .end = end,
                              .remaining = glm::length(toEnd) / speed,
                              .target = std::move(target), .onArrive = std::move(onArrive)});
    return true;
}

uint32_t SpellVisualSystem::playAreaVisual(uint32_t visualId, const glm::vec3& worldPosition, float radius) {
    if (!m2Renderer_ || visualId == 0) return 0;
    if (!cachedAssetManager_)
        cachedAssetManager_ = core::Application::getInstance().getAssetManager();
    if (!cachedAssetManager_) return 0;
    if (!tables_) loadSpellVisualDbc();
    if (!tables_) return 0;
    auto pathIt = tables_->areaPath.find(visualId);
    if (pathIt == tables_->areaPath.end()) {
        LOG_INFO("SpellVisual: area visualId=", visualId, " has no persistent area model");
        return 0;
    }
    const uint32_t modelId = requestEffectModel(pathIt->second);
    if (!modelId) return 0;
    const uint32_t handle = nextAreaVisualHandle_++;
    areaVisualInstances_[handle] = 0;
    if (loads_->models.pending(modelId)) {
        loads_->deferred.add(modelId, false, 0, [this, handle, modelId, worldPosition](float) {
            startArea(handle, modelId, worldPosition);
        });
    } else {
        startArea(handle, modelId, worldPosition);
        if (!areaVisualInstances_.contains(handle)) return 0;
    }
    LOG_INFO("SpellVisual: area visualId=", visualId, " model=", pathIt->second, " radius=", radius);
    return handle;
}

void SpellVisualSystem::startArea(uint32_t handle, uint32_t modelId, const glm::vec3& position) {
    auto it = areaVisualInstances_.find(handle);
    if (it == areaVisualInstances_.end()) return; // Already stopped while loading.
    auto& id = it->second;
    if (m2Renderer_->hasModel(modelId))
        id = m2Renderer_->createInstance(modelId, position, glm::vec3(0.0f), 1.0f, false);
    if (id) m2Renderer_->restartInstanceAnimation(id);
    else areaVisualInstances_.erase(it);
}

void SpellVisualSystem::stopAreaVisual(uint32_t handle) {
    auto it = areaVisualInstances_.find(handle);
    if (it == areaVisualInstances_.end()) return;
    if (m2Renderer_ && it->second) m2Renderer_->removeInstance(it->second);
    areaVisualInstances_.erase(it);
}

void SpellVisualSystem::playPhysicalProjectile(const std::string& modelPath,
                                                const std::string& texturePath,
                                                const glm::vec3& start,
                                                const glm::vec3& end,
                                                float duration,
                                                bool spin) {
    if (!renderer_ || modelPath.empty()) return;
    auto* characterRenderer = renderer_->getCharacterRenderer();
    if (!characterRenderer) return;
    if (!cachedAssetManager_)
        cachedAssetManager_ = core::Application::getInstance().getAssetManager();
    if (!cachedAssetManager_) return;

    const std::string cacheKey = modelPath + "|" + texturePath;
    uint32_t modelId = 0;
    auto cached = projectileModelIds_.find(cacheKey);
    if (cached != projectileModelIds_.end()) {
        modelId = cached->second;
    } else {
        if (nextProjectileModelId_ >= 999000) return;
        modelId = nextProjectileModelId_++;
        projectileModelIds_[cacheKey] = modelId;
    }

    if (!characterRenderer->getModelData(modelId)) {
        auto bytes = cachedAssetManager_->readFile(modelPath);
        if (bytes.empty()) return;
        pipeline::M2Model model = pipeline::M2Loader::load(bytes);
        if (model.name.empty()) model.name = modelPath;
        if (model.version >= 264) {
            const std::string skinPath = pipeline::skinPathForM2(modelPath);
            auto skin = cachedAssetManager_->readFile(skinPath);
            if (!skin.empty()) pipeline::M2Loader::loadSkin(skin, model);
        }
        if (model.vertices.empty() || !characterRenderer->loadModel(model, modelId)) return;
        if (!texturePath.empty()) {
            if (auto* texture = characterRenderer->loadTexture(texturePath))
                characterRenderer->setModelTexture(modelId, 0, texture);
        }
    }

    const glm::vec3 delta = end - start;
    const float horizontal = std::sqrt(delta.x * delta.x + delta.y * delta.y);
    glm::vec3 rotation(0.0f);
    rotation.z = std::atan2(delta.y, delta.x);
    rotation.y = -std::atan2(delta.z, std::max(horizontal, 0.001f));

    const uint32_t instanceId = characterRenderer->createInstance(modelId, start, rotation, 1.0f);
    if (instanceId == 0) return;
    physicalProjectiles_.push_back({.instanceId = instanceId, .start = start, .end = end, .rotation = rotation, .elapsed = 0.0f,
                                    .duration = std::max(duration, 0.05f), .spin = spin});
}

void SpellVisualSystem::update(float deltaTime) {
    if (!tables_ && loads_->tables.valid() &&
        loads_->tables.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
        loadSpellVisualDbc();
    publishSpellModels(deltaTime);
    // Local visual replay only. SpellVisual IDs from the three slow world
    // events. No spell casts or packets. Repeat once with the resident models.
    static const bool replay = [] {
        const char* flag = std::getenv("WOWEE_SPELL_LOAD_DIAG");
        return flag && std::strcmp(flag, "1") == 0;
    }();
    if (replay && renderer_ && renderer_->getCamera() && renderer_->getCharacterInstanceId() &&
        loads_->replayIndex < 6) {
        loads_->replayTime += deltaTime;
        if (loads_->replayTime >= 6.0f + 4.0f * loads_->replayIndex) {
            constexpr uint32_t visuals[] = {7986, 278, 9179};
            const auto id = visuals[loads_->replayIndex % 3];
            const auto caster = renderer_->getCharacterInstanceId();
            const auto feet = renderer_->getCharacterPosition();
            auto forward = renderer_->getCamera()->getForward();
            forward.z = 0.0f;
            if (glm::dot(forward, forward) > 1e-6f) forward = glm::normalize(forward);
            const auto begin = SpellClock::now();
            playSpellVisualPrecast(id, feet, 0, caster);
            playSpellVisual(id, feet, false, caster);
            playSpellVisual(id, feet + forward * 4.0f, true);
            const auto ms = std::chrono::duration<double, std::milli>(SpellClock::now() - begin).count();
            ++loads_->replayIndex;
            LOG_INFO("SpellVisual: replay n=", loads_->replayIndex, " visual=", id, " requestMs=", ms);
        }
    }
    // WOWEE_SPELL_MISSILE_DIAG=<SpellVisual id>[:<speed>]: every three seconds, fly that
    // (or, for a visual with no missile, play its impact six yards ahead)
    // visual's missile across the view in front of the character and play its
    // impact where it lands. Looking at a missile needs no target this way.
    static const uint32_t diagVisual = [] {
        const char* v = std::getenv("WOWEE_SPELL_MISSILE_DIAG");
        return v ? static_cast<uint32_t>(std::strtoul(v, nullptr, 10)) : 0u;
    }();
    static const float diagSpeed = [] {
        const char* v = std::getenv("WOWEE_SPELL_MISSILE_DIAG");
        const char* colon = v ? std::strchr(v, ':') : nullptr;
        const float speed = colon ? std::strtof(colon + 1, nullptr) : 0.0f;
        return speed > 0.0f ? speed : 12.0f;
    }();
    if (diagVisual != 0 && renderer_ && renderer_->getCamera()) {
        static float sinceLast = 0.0f;
        sinceLast += deltaTime;
        if (sinceLast >= 3.0f) {
            sinceLast = 0.0f;
            const glm::vec3 right = renderer_->getCamera()->getRight();
            const glm::vec3 centre = renderer_->getCharacterPosition() + glm::vec3(0.0f, 0.0f, 1.5f);
            const glm::vec3 end = centre + right * 10.0f;
            // A visual with no missile has its impact played in front instead.
            if (tables_ && !tables_->missilePath.count(diagVisual)) {
                const glm::vec3 feet = renderer_->getCharacterPosition();
                const glm::vec3 fwd = glm::normalize(glm::vec3(renderer_->getCamera()->getForward().x, renderer_->getCamera()->getForward().y, 0.0f));
                playSpellVisual(diagVisual, feet + fwd * 6.0f, /*useImpactKit=*/true);
            } else
            playSpellMissile(diagVisual, centre - right * 10.0f, diagSpeed,
                             [end](glm::vec3& pos) { pos = end; return true; },
                             [this, end]() { playSpellVisual(diagVisual, end, /*useImpactKit=*/true); });
        }
    }
    // WOWEE_SPELL_CAST_DIAG=<SpellVisual id>[:<cast ms>]: every five seconds the
    // character casts it at nothing - the precast for the cast time, then the
    // cast kit and the missile flying ten yards ahead - as a real cast would.
    // 23465 is Fireball.
    static const uint32_t castDiagVisual = [] {
        const char* v = std::getenv("WOWEE_SPELL_CAST_DIAG");
        return v ? static_cast<uint32_t>(std::strtoul(v, nullptr, 10)) : 0u;
    }();
    static const uint32_t castDiagMs = [] {
        const char* v = std::getenv("WOWEE_SPELL_CAST_DIAG");
        const char* colon = v ? std::strchr(v, ':') : nullptr;
        const uint32_t ms = colon ? static_cast<uint32_t>(std::strtoul(colon + 1, nullptr, 10)) : 0u;
        return ms > 0 ? ms : 2500u;
    }();
    if (castDiagVisual != 0 && renderer_ && renderer_->getCamera()) {
        static float castClock = 0.0f;
        static bool released = false;
        castClock += deltaTime;
        const uint32_t caster = renderer_->getCharacterInstanceId();
        const glm::vec3 feet = renderer_->getCharacterPosition();
        if (castClock >= 5.0f) {
            castClock = 0.0f;
            released = false;
            playSpellVisualPrecast(castDiagVisual, feet, castDiagMs, caster);
        } else if (!released && castClock >= castDiagMs / 1000.0f) {
            released = true;
            playSpellVisual(castDiagVisual, feet, /*useImpactKit=*/false, caster);
            glm::vec3 start = feet + glm::vec3(0.0f, 0.0f, 1.0f);
            glm::mat4 hand(1.0f);
            if (auto* characters = renderer_->getCharacterRenderer();
                characters && characters->getAttachmentTransform(caster, 1, hand))
                start = glm::vec3(hand[3]);
            const glm::vec3 fwd = renderer_->getCamera()->getForward();
            const glm::vec3 end = start + glm::normalize(glm::vec3(fwd.x, fwd.y, 0.0f)) * 10.0f;
            playSpellMissile(castDiagVisual, start, 12.0f,
                             [end](glm::vec3& pos) { pos = end; return true; },
                             [this, end]() { playSpellVisual(castDiagVisual, end, /*useImpactKit=*/true); });
        }
    }
    // State effects follow their unit's attachment points every frame.
    for (const auto& [guid, unit] : unitStateVisuals_) {
        for (const auto& effect : unit.effects) placeStateEffect(unit.charInstanceId, effect);
    }
    if (activeSpellVisuals_.empty() && physicalProjectiles_.empty() && spellMissiles_.empty()) return;

    // Missiles first, and their arrivals after the list is settled: an
    // arrival plays an impact, which adds to the lists walked below.
    std::vector<std::function<void()>> arrivals;
    for (auto it = spellMissiles_.begin(); it != spellMissiles_.end(); ) {
        if (glm::vec3 aim; it->target && it->target(aim)) it->end = aim;
        if (it->remaining <= deltaTime) {
            if (it->instanceId) m2Renderer_->removeInstance(it->instanceId);
            if (it->onArrive) arrivals.push_back(std::move(it->onArrive));
            it = spellMissiles_.erase(it);
        } else {
            // The share of the way left that this frame is of the time left:
            // it lands on time wherever the target has got to. The server
            // decided the hit at launch, and a missile flown at fixed speed
            // was still in the air when its target, already hit, came running.
            const glm::vec3 toEnd = it->end - it->position;
            it->position += toEnd * (deltaTime / it->remaining);
            it->remaining -= deltaTime;
            if (it->waitingModel && !loads_->models.pending(it->waitingModel)) {
                if (m2Renderer_->hasModel(it->waitingModel)) {
                    it->instanceId = m2Renderer_->createInstance(it->waitingModel, it->position,
                                                               glm::vec3(0.0f), 1.0f, false);
                    if (it->instanceId) m2Renderer_->restartInstanceAnimation(it->instanceId);
                }
                it->waitingModel = 0;
            }
            if (it->instanceId && glm::dot(toEnd, toEnd) > 1e-6f) {
                m2Renderer_->setInstanceTransform(it->instanceId,
                                                  missileTransform(it->position, glm::normalize(toEnd)));
            }
            ++it;
        }
    }
    for (auto& arrive : arrivals) arrive();

    // Get character bone tracking context (once per frame)
    CharacterRenderer* charRenderer = renderer_ ? renderer_->getCharacterRenderer() : nullptr;

    for (auto it = activeSpellVisuals_.begin(); it != activeSpellVisuals_.end(); ) {
        it->elapsed += deltaTime;
        if (it->elapsed >= it->duration) {
            m2Renderer_->removeInstance(it->instanceId);
            it = activeSpellVisuals_.erase(it);
        } else {
            if (it->birthSeconds > 0.0f) {
                if (it->elapsed < it->birthSeconds) {
                    m2Renderer_->setInstanceAnimationTime(it->instanceId, anim::BIRTH,
                                                          it->birthMs * (it->elapsed / it->birthSeconds));
                } else {
                    m2Renderer_->setInstanceAnimation(it->instanceId, anim::HOLD);
                    it->birthSeconds = 0.0f;
                }
            }
            // Update position for bone-tracked effects - follow the CASTER's
            // hands/chest/head, not the local player's.
            if (it->attachmentId != 0 && it->attachInstanceId != 0 && charRenderer) {
                glm::mat4 attachMat;
                if (charRenderer->getAttachmentTransform(it->attachInstanceId, it->attachmentId, attachMat)) {
                    const glm::vec3 bonePos = kitPosition(it->attachInstanceId, it->attachmentId,
                                                          glm::vec3(attachMat[3]));
                    m2Renderer_->setInstancePosition(it->instanceId, bonePos);
                }
            }
            ++it;
        }
    }


    if (charRenderer) {
        for (auto it = physicalProjectiles_.begin(); it != physicalProjectiles_.end(); ) {
            it->elapsed += deltaTime;
            const float t = std::min(it->elapsed / it->duration, 1.0f);
            charRenderer->setInstancePosition(
                it->instanceId, glm::mix(it->start, it->end, t));
            if (it->spin) {
                glm::vec3 rotation = it->rotation;
                rotation.x += t * glm::two_pi<float>() * 2.0f;
                charRenderer->setInstanceRotation(it->instanceId, rotation);
            }
            if (t >= 1.0f) {
                charRenderer->removeInstance(it->instanceId);
                it = physicalProjectiles_.erase(it);
            } else {
                ++it;
            }
        }
    }
}

void SpellVisualSystem::cancelAllPrecastVisuals() {
    loads_->deferred.cancelPrecasts();
    if (!m2Renderer_) return;
    for (auto it = activeSpellVisuals_.begin(); it != activeSpellVisuals_.end(); ) {
        if (it->isPrecast) {
            LOG_INFO("SpellVisual: precast instance ", it->instanceId, " cancelled after ", it->elapsed, "s");
            m2Renderer_->removeInstance(it->instanceId);
            it = activeSpellVisuals_.erase(it);
        } else {
            ++it;
        }
    }
}

void SpellVisualSystem::placeStateEffect(uint32_t charInstanceId, const UnitStateEffect& effect) {
    auto* charRenderer = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
    if (!charRenderer || !m2Renderer_ || !effect.def) return;
#ifdef WOWEE_VR
    // Round the player's own body, seen from its eyes: where the character
    // is, half a metre off the ground, turning slowly - not on a point of the
    // body. In a headset the body is moved under the head every frame, with
    // each lean and the run's sway, and its chest bobs with every step: Liska's
    // frost armour tilted as she nodded and jumped as she ran.
    if (effect.def->aroundBody && renderer_ && renderer_->vrInCharacterEyes() &&
        charInstanceId == renderer_->getCharacterInstanceId()) {
        constexpr float kAboveGround = 0.55f;          // yards, half a metre
        constexpr float kTurnRadiansPerSecond = 0.35f;  // a turn in eighteen seconds
        const float seconds = std::chrono::duration<float>(std::chrono::steady_clock::now().time_since_epoch()).count();
        const float turn = std::fmod(seconds * kTurnRadiansPerSecond, glm::two_pi<float>());
        // Laid flat, its middle at that height: such a model is made to face
        // the camera - the mod's frost armour is a disc on a billboard bone,
        // drawn a yard over its own origin, facing along its X - and this
        // client draws no billboards, so it stood upright and, turned, swept
        // round the player. Its face turned up, it is a ring round the feet.
        glm::vec3 middle(0.0f);
        glm::vec3 boundMin;
        glm::vec3 boundMax;
        if (m2Renderer_->getInstanceModelBounds(effect.m2Instance, boundMin, boundMax)) {
            middle = 0.5f * (boundMin + boundMax);
        }
        glm::mat4 transform = glm::translate(glm::mat4(1.0f),
                                             renderer_->getCharacterPosition() + glm::vec3(0.0f, 0.0f, kAboveGround));
        transform = glm::rotate(transform, turn, glm::vec3(0.0f, 0.0f, 1.0f));
        transform = glm::rotate(transform, -glm::half_pi<float>(), glm::vec3(0.0f, 1.0f, 0.0f));  // its X up
        transform = glm::translate(transform, -middle);
        m2Renderer_->setInstanceTransform(effect.m2Instance, transform);
        return;
    }
#endif
    glm::mat4 attachMat;
    for (uint32_t attachment : effect.def->attachments) {
        if (charRenderer->getAttachmentTransform(charInstanceId, attachment, attachMat)) {
            m2Renderer_->setInstancePosition(effect.m2Instance, glm::vec3(attachMat[3]));
            return;
        }
    }
    // A base effect on a model with no Base point: at its feet, the model's
    // own origin.
    if (effect.def->atFeet) {
        glm::vec3 feet;
        if (!charRenderer->getInstancePosition(charInstanceId, feet)) return;
        m2Renderer_->setInstancePosition(effect.m2Instance, feet);
        return;
    }
    // No such point on this model: its middle.
    glm::vec3 centre;
    float radius = 0.0f;
    if (!charRenderer->getInstanceBounds(charInstanceId, centre, radius)) return;
    m2Renderer_->setInstancePosition(effect.m2Instance, centre);
}

void SpellVisualSystem::removeUnitStateEffects(UnitStateVisuals& unit) {
    for (const auto& effect : unit.effects) {
        if (m2Renderer_) m2Renderer_->removeInstance(effect.m2Instance);
    }
    unit.effects.clear();
}

void SpellVisualSystem::setUnitStateVisuals(uint64_t unitGuid, uint32_t charInstanceId,
                                            const std::vector<uint32_t>& visualIds) {
    if (!m2Renderer_) return;
    if (!cachedAssetManager_) cachedAssetManager_ = core::Application::getInstance().getAssetManager();
    if (!cachedAssetManager_) return;
    if (!tables_) loadSpellVisualDbc();
    if (!tables_) return;

    UnitStateVisuals& unit = unitStateVisuals_[unitGuid];
    unit.given = true;
    // A new model for the unit - a shapeshift, a respawn - takes the effects
    // off the old one.
    if (unit.charInstanceId != charInstanceId) {
        removeUnitStateEffects(unit);
        unit.charInstanceId = charInstanceId;
    }
    std::erase_if(unit.effects, [&](const UnitStateEffect& effect) {
        if (std::find(visualIds.begin(), visualIds.end(), effect.visualId) != visualIds.end()) return false;
        m2Renderer_->removeInstance(effect.m2Instance);
        return true;
    });
    for (uint32_t visualId : visualIds) {
        auto defs = tables_->state.find(visualId);
        if (defs == tables_->state.end()) continue;
        for (const auto& def : defs->second) {
            if (std::any_of(unit.effects.begin(), unit.effects.end(), [&](const UnitStateEffect& e) {
                    return e.visualId == visualId && e.def == &def;
                })) continue;
            const uint32_t modelId = requestEffectModel(def.path);
            if (loads_->models.pending(modelId)) continue;
            if (modelId == 0) continue;
            const uint32_t instance = m2Renderer_->createInstance(modelId, glm::vec3(0.0f), glm::vec3(0.0f), 1.0f);
            if (instance == 0) continue;
            // An effect that lasts as long as the aura is authored in Hold:
            // BestowDisease_Impact_Chest bursts its skulls for one second in
            // four there, and streams them with sparks without a break in
            // Stand. A no-op for a model without Hold.
            m2Renderer_->setInstanceAnimation(instance, anim::HOLD, true);
            UnitStateEffect effect{.visualId = visualId, .m2Instance = instance, .def = &def};
            placeStateEffect(charInstanceId, effect);
            unit.effects.push_back(effect);
            LOG_INFO("SpellVisual: state effect ", def.path, " on unit 0x", std::hex, unitGuid, std::dec,
                     " (visual ", visualId, ")");
        }
    }
}

bool SpellVisualSystem::hasPrecastEffect(uint32_t visualId) {
    if (!cachedAssetManager_) cachedAssetManager_ = core::Application::getInstance().getAssetManager();
    if (!cachedAssetManager_) return true;  // unknown: assume it has, and add nothing
    if (!tables_) loadSpellVisualDbc();
    if (!tables_) return true;
    const auto onHand = [](uint32_t point) { return point == 1 || point == 2 || point == 21 || point == 22; };
    if (auto kit = tables_->precastKit.find(visualId); kit != tables_->precastKit.end()) {
        for (const auto& def : kit->second) {
            if (std::any_of(def.attachments.begin(), def.attachments.end(), onHand)) return true;
        }
    }
    if (auto path = tables_->precastPath.find(visualId); path != tables_->precastPath.end()) {
        return onHand(classifyAttachmentId(path->second));
    }
    return false;
}

void SpellVisualSystem::endUnitStateVisuals() {
    for (auto it = unitStateVisuals_.begin(); it != unitStateVisuals_.end(); ) {
        if (!it->second.given) {
            // Said, as their coming is: skulls left over a dead wolf were
            // reported, and whether they were taken off is the first question.
            if (!it->second.effects.empty()) {
                LOG_INFO("SpellVisual: state effects off unit 0x", std::hex, it->first, std::dec,
                         " (", it->second.effects.size(), ")");
            }
            removeUnitStateEffects(it->second);
            it = unitStateVisuals_.erase(it);
        } else {
            it->second.given = false;
            ++it;
        }
    }
}

void SpellVisualSystem::reset() {
    loads_->replayTime = 0;
    loads_->replayIndex = 0;
    loads_->deferred.clear();
    loads_->models.reset();
    // Clear lingering spell visual instances from the previous map/combat session.
    // Without this, old effects could remain visible after teleport or map change.
    for (auto& [guid, unit] : unitStateVisuals_) removeUnitStateEffects(unit);
    unitStateVisuals_.clear();
    for (auto& sv : activeSpellVisuals_) {
        if (m2Renderer_) m2Renderer_->removeInstance(sv.instanceId);
    }
    activeSpellVisuals_.clear();
    if (renderer_ && renderer_->getCharacterRenderer()) {
        for (const auto& projectile : physicalProjectiles_)
            renderer_->getCharacterRenderer()->removeInstance(projectile.instanceId);
    }
    physicalProjectiles_.clear();
    // Dropped without arriving: what they were flying at is gone with the map.
    for (const auto& missile : spellMissiles_) {
        if (m2Renderer_ && missile.instanceId) m2Renderer_->removeInstance(missile.instanceId);
    }
    spellMissiles_.clear();
    for (const auto& [handle, instanceId] : areaVisualInstances_) {
        if (m2Renderer_ && instanceId) m2Renderer_->removeInstance(instanceId);
    }
    areaVisualInstances_.clear();
    // Reset the negative cache so models that failed during asset loading can retry.
    spellVisualFailedModels_.clear();
}

} // namespace rendering
} // namespace wowee
