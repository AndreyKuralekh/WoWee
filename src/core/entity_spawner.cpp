#include "core/entity_spawner.hpp"
#include "core/npc_instance_textures.hpp"
#include "core/thread_pool.hpp"
#include "pipeline/m2_asset_loader.hpp"
#include "rendering/m2_model_classifier.hpp"
#include "core/appearance_composer.hpp"
#include "pipeline/char_sections.hpp"
#include "core/geoset_rules.hpp"
#include "pipeline/item_textures.hpp"
#include "core/helm_visual.hpp"
#include "core/weapon_attachment.hpp"

#include "core/coordinates.hpp"
#include "core/logger.hpp"
#include "core/env_flag.hpp"
#include "rendering/renderer.hpp"
#include "rendering/animation_controller.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/character_renderer.hpp"
#include "rendering/wmo_renderer.hpp"
#include "rendering/m2_renderer.hpp"
#include "audio/npc_voice_manager.hpp"
#include "pipeline/m2_loader.hpp"
#include "pipeline/wmo_loader.hpp"
#include "rendering/animation/animation_ids.hpp"
#include "rendering/animation/emote_registry.hpp"
#include "pipeline/dbc_loader.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/dbc_layout.hpp"
#include "game/game_handler.hpp"
#include "game/game_services.hpp"
#include "game/transport_manager.hpp"

#include <cmath>
#include <algorithm>
#include <cctype>
#include <sstream>
#include <cstring>

#include <set>

namespace wowee {
namespace core {

// The geoset numbers come from appearance_composer.hpp, which this file used to
// keep its own copy of.
//
// They were identical when written and stopped being so the moment one of them
// was corrected: group 20 is the feet, an HD human female carries 2001 where an
// HD human male carries 2002, and the fix that names both went into the header's
// copy. This file kept asking for 2002 alone, so every character it draws - an
// NPC, and another player - lost their feet on exactly the models the header's
// copy had been taught about.
//
// One definition, so the next correction cannot land in only half the client.

std::string npcCapePath(pipeline::AssetManager& assets, uint32_t displayId, bool female) {
    if (!displayId) return {};
    auto dbc = assets.loadDBC("ItemDisplayInfo.dbc");
    if (!dbc) return {};
    const auto row = dbc->findRecordById(displayId);
    if (row < 0) return {};
    const auto* layout = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("ItemDisplayInfo") : nullptr;
    for (uint32_t field : {layout ? (*layout)["LeftModelTexture"] : 3u,
                           layout ? (*layout)["RightModelTexture"] : 4u}) {
        const auto name = dbc->getString(static_cast<uint32_t>(row), field);
        if (name.empty()) continue;
        for (const auto& path : pipeline::capeTextureCandidates(name, female))
            if (assets.fileExists(path)) return path;
    }
    return {};
}

namespace {
constexpr float kDetectedStealthOpacity = 0.35f;

// Enclose geometry and all per-display images in the same graphics upload.
// A texture loaded outside a batch waits for a GPU fence on the calling thread.
class NpcUpload {
    rendering::CharacterRenderer& renderer_;
    rendering::VkContext* ctx_;
public:
    NpcUpload(rendering::CharacterRenderer& renderer, rendering::VkContext* ctx)
        : renderer_(renderer), ctx_(ctx) {
        if (ctx_) ctx_->beginUploadBatch();
    }
    ~NpcUpload() {
        renderer_.setPredecodedBLPCache(nullptr);
        if (ctx_) ctx_->endUploadBatch();
    }
};
} // namespace

// --- Constructor / Destructor ---

EntitySpawner::EntitySpawner(rendering::Renderer* renderer,
                             pipeline::AssetManager* assetManager,
                             game::GameHandler* gameHandler,
                             game::GameServices* gameServices)
    : renderer_(renderer)
    , assetManager_(assetManager)
    , gameHandler_(gameHandler)
    , gameServices_(gameServices)
{
}

EntitySpawner::~EntitySpawner() = default;
// --- Lifecycle ---

void EntitySpawner::initialize() {
    buildCharSectionsCache();
    buildCreatureDisplayLookups();
    buildGameObjectDisplayLookups();
}

void EntitySpawner::update() {
    updateDepartures();
    static const bool profile = envFlagEnabled("WOWEE_FRAME_PROFILE", false);
    const auto run = [](const char* queue, auto&& fn) {
        if (!profile) { fn(); return; }
        const auto start = std::chrono::steady_clock::now();
        fn();
        const double ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start).count();
        if (ms >= 2.0) LOG_WARNING("Spawn queue ", queue, " took ", ms, "ms");
    };
    run("players", [&] { processPlayerSpawnQueue(); });
    run("creatures", [&] { processCreatureSpawnQueue(); });
    run("NPC equipment", [&] { processNpcEquipment(); });
    run("NPC skins", [&] { processAsyncNpcCompositeResults(); });
    run("equipment", [&] { processDeferredEquipmentQueue(); });
    run("objects", [&] { processGameObjectSpawnQueue(); });
    run("transport registration", [&] { processPendingTransportRegistrations(); });
    run("transport objects", [&] { processPendingTransportDoodads(); });
    run("mount", [&] { processPendingMount(); });
    run("other mounts", [&] { processPendingRemotePlayerMounts(); });
    run("stealth", [&] { syncCreatureStealthVisuals(); });
}

void EntitySpawner::syncCreatureStealthVisuals() {
    if (!renderer_ || !gameHandler_) return;
    auto* characterRenderer = renderer_->getCharacterRenderer();
    if (!characterRenderer) return;

    // Stealth flags flip rarely, but this scan visits every spawned creature.
    // Doing that each frame with the mutex-locked getEntity() plus a
    // dynamic_pointer_cast per creature was a measurable main-thread cost in
    // crowded areas - a few sweeps per second is visually indistinguishable.
    if (++stealthSyncFrameCounter_ % 15 != 0) return;

    // EntitySpawner::update() runs on the main thread, so the unlocked
    // getEntities() reference is safe and avoids a mutex acquire per creature.
    const auto& entities = gameHandler_->getEntityManager().getEntities();

    // Undetected stealth is culled by the server. Units that are sent with the
    // CREEP visibility flag use the translucent detected-stealth presentation.
    for (const auto& [guid, instanceId] : creatureInstances_) {
        auto entIt = entities.find(guid);
        if (entIt == entities.end() || !entIt->second) continue;
        const game::Entity* entity = entIt->second.get();
        if (entity->getType() != game::ObjectType::UNIT &&
            entity->getType() != game::ObjectType::PLAYER) continue;
        const auto* unit = static_cast<const game::Unit*>(entity);

        const bool stealthed = unit->hasCreepVisibility();
        auto [it, inserted] = creatureWasStealthed_.try_emplace(guid, stealthed);
        if (!inserted && it->second == stealthed) continue;

        it->second = stealthed;
        characterRenderer->setInstanceOpacity(
            instanceId, stealthed ? kDetectedStealthOpacity : 1.0f);
    }
}

void EntitySpawner::shutdown() {
    clearAllQueues();
    displayIdPredecodedTextures_.clear();
    // Clear all instances
    creatureInstances_.clear();
    creatureModelIds_.clear();
    creatureDisplayIds_.clear();
    requestedCreatureDisplayIds_.clear();
    creatureRenderPosCache_.clear();
    creatureWasMoving_.clear();
    creatureWasSwimming_.clear();
    creatureWasFlying_.clear();
    creatureWasWalking_.clear();
    creatureSwimmingState_.clear();
    creatureWalkingState_.clear();
    creatureFlyingState_.clear();
    creatureActiveEmotes_.clear();
    creatureWasStealthed_.clear();
    creatureWeaponsAttached_.clear();
    creatureWeaponAttachAttempts_.clear();
    creatureWeaponSheath_.clear();
    playerInstances_.clear();
    playerModelCache_.clear();
    playerTextureSlotsByModelId_.clear();
    onlinePlayerAppearance_.clear();
    remotePlayerMounts_.clear();
    pendingRemotePlayerMounts_.clear();
    gameObjectInstances_.clear();
}

void EntitySpawner::resetAllState() {
    // Wait for in-flight async loads before clearing state
    for (auto& load : asyncCreatureLoads_) {
        if (load.future.valid()) load.future.wait();
    }

    // Despawn all entities (renderer cleanup)
    despawnAllCreatures();
    despawnAllPlayers();
    // Logout can precede CharacterRenderer::clear; a map change can follow it.
    if (auto* characters = renderer_ ? renderer_->getCharacterRenderer() : nullptr) {
        for (const auto& [key, modelId] : playerModelCache_)
            characters->unloadModelIfUnused(modelId);
    }
    despawnAllGameObjects();
    clearMountState();

    // Clear all queues and async loads
    clearAllQueues();

    // Clear all instance tracking
    creatureInstances_.clear();
    creatureModelIds_.clear();
    creatureDisplayIds_.clear();
    requestedCreatureDisplayIds_.clear();
    creatureRenderPosCache_.clear();
    playerInstances_.clear();
    playerModelCache_.clear();
    playerTextureSlotsByModelId_.clear();
    onlinePlayerAppearance_.clear();
    remotePlayerMounts_.clear();
    pendingRemotePlayerMounts_.clear();
    gameObjectInstances_.clear();

    // Clear animation state maps
    creatureWasMoving_.clear();
    creatureWasSwimming_.clear();
    creatureWasFlying_.clear();
    creatureWasWalking_.clear();
    creatureSwimmingState_.clear();
    creatureWalkingState_.clear();
    creatureFlyingState_.clear();
    creatureActiveEmotes_.clear();
    // Carried over, a stale entry matching the creature's current stealth state
    // suppresses the opacity call that would apply it, so a stealthed NPC came
    // back fully opaque after a relog. shutdown() already cleared this.
    creatureWasStealthed_.clear();
    creatureWeaponsAttached_.clear();
    creatureWeaponAttachAttempts_.clear();
    creatureWeaponSheath_.clear();
    modelIdIsWolfLike_.clear();

    // Clear display/spawn caches
    nonRenderableCreatureDisplayIds_.clear();
    displayIdModelCache_.clear();
    displayIdTexturesApplied_.clear();
    displayIdPredecodedTextures_.clear();
    charSectionsCache_.clear();
    charSectionsCacheBuilt_ = false;

    // Clear GO display caches
    gameObjectDisplayIdModelCache_.clear();
    gameObjectDisplayIdWmoCache_.clear();
    gameObjectDisplayIdFailedCache_.clear();
    // Instance ids in here belong to a renderer that has just been cleared.
    gameObjectPendingAnimPolicy_.clear();
}

void EntitySpawner::rebuildLookups() {
    creatureLookupsBuilt_ = false;
    displayDataMap_.clear();
    humanoidExtraMap_.clear();
    creatureModelIds_.clear();
    creatureRenderPosCache_.clear();
    nonRenderableCreatureDisplayIds_.clear();
    initialize();
}

bool EntitySpawner::hasWorkPending() const {
    return !npcEquipment_.empty() || !pendingCreatureSpawns_.empty() || !asyncCreatureLoads_.empty() ||
           !asyncNpcCompositeLoads_.empty() || !pendingPlayerSpawns_.empty() ||
           !asyncEquipmentLoads_.empty() || !deferredEquipmentQueue_.empty() ||
           !pendingGameObjectSpawns_.empty() || !asyncGameObjectLoads_.empty() ||
           !gameObjectM2Loads_.empty() || !pendingWmoUploads_.empty();
}

void EntitySpawner::clearMountState() {
    if (mountInstanceId_ != 0 && renderer_) {
        if (auto* charRenderer = renderer_->getCharacterRenderer()) {
            charRenderer->removeInstance(mountInstanceId_);
        }
    }
    mountInstanceId_ = 0;
    mountModelId_ = 0;
    pendingMountDisplayId_ = 0;
}

void EntitySpawner::setRemotePlayerMountDisplayId(uint64_t guid, uint32_t displayId) {
    if (guid == 0) return;
    pendingRemotePlayerMounts_[guid] = displayId;
}

void EntitySpawner::removeRemotePlayerMount(uint64_t guid) {
    auto it = remotePlayerMounts_.find(guid);
    if (it == remotePlayerMounts_.end()) return;
    if (renderer_) {
        if (auto* cr = renderer_->getCharacterRenderer()) {
            if (it->second.instanceId != 0) cr->removeInstance(it->second.instanceId);
            if (auto rider = playerInstances_.find(guid); rider != playerInstances_.end()) {
                cr->playAnimation(rider->second, rendering::anim::STAND, true);
            } else if (auto creature = creatureInstances_.find(guid); creature != creatureInstances_.end()) {
                cr->playAnimation(creature->second, rendering::anim::STAND, true);
            }
        }
    }
    remotePlayerMounts_.erase(it);
}

void EntitySpawner::queueTransportRegistration(uint64_t guid, uint32_t entry, uint32_t displayId,
                                                float x, float y, float z, float orientation) {
    pendingTransportRegistrations_.push_back({guid, entry, displayId, x, y, z, orientation});
}

void EntitySpawner::setTransportPendingMove(uint64_t guid, float x, float y, float z, float orientation) {
    pendingTransportMoves_[guid] = {x, y, z, orientation};
}

bool EntitySpawner::hasTransportRegistrationPending(uint64_t guid) const {
    return std::any_of(pendingTransportRegistrations_.begin(), pendingTransportRegistrations_.end(),
                       [guid](const PendingTransportRegistration& reg) { return reg.guid == guid; });
}

void EntitySpawner::updateTransportRegistration(uint64_t guid, uint32_t displayId,
                                                 float x, float y, float z, float orientation) {
    for (auto& reg : pendingTransportRegistrations_) {
        if (reg.guid == guid) {
            reg.displayId = displayId;
            reg.x = x; reg.y = y; reg.z = z; reg.orientation = orientation;
            return;
        }
    }
}

// --- Queue API ---

void EntitySpawner::queueCreatureSpawn(uint64_t guid, uint32_t displayId,
                                        float x, float y, float z, float orientation, float scale) {
    cancelDeparture(guid);
    if (creatureInstances_.count(guid)) return;
    requestedCreatureDisplayIds_[guid] = displayId;
    if (pendingCreatureSpawnGuids_.count(guid)) {
        // Replace any not-yet-started request. An older async result can still
        // finish later; processAsyncCreatureResults rejects it against the map.
        pendingCreatureSpawns_.erase(
            std::remove_if(pendingCreatureSpawns_.begin(), pendingCreatureSpawns_.end(),
                           [guid](const PendingCreatureSpawn& spawn) {
                               return spawn.guid == guid;
                           }),
            pendingCreatureSpawns_.end());
    }
    pendingCreatureSpawns_.push_back({guid, displayId, x, y, z, orientation, scale});
    pendingCreatureSpawnGuids_.insert(guid);
}

void EntitySpawner::queuePlayerSpawn(uint64_t guid, uint8_t raceId, uint8_t genderId,
                                      uint32_t appearanceBytes, uint8_t facialFeatures,
                                      float x, float y, float z, float orientation) {
    if (playerInstances_.count(guid)) return;
    if (pendingPlayerSpawnGuids_.count(guid)) return;
    pendingPlayerSpawns_.push_back({guid, raceId, genderId, appearanceBytes, facialFeatures, x, y, z, orientation});
    pendingPlayerSpawnGuids_.insert(guid);
}

void EntitySpawner::queueGameObjectSpawn(uint64_t guid, uint32_t entry, uint32_t displayId,
                                          float x, float y, float z, float orientation, float scale) {
    cancelDeparture(guid);
    // A second CREATE while the model is loading supersedes its old transform.
    gameObjectM2Loads_.cancel(guid);
    std::erase_if(pendingGameObjectSpawns_, [guid](const auto& s) { return s.guid == guid; });
    pendingGameObjectSpawns_.push_back({guid, entry, displayId, x, y, z, orientation, scale});
}

void EntitySpawner::cancelPlayerEquipment(uint64_t guid) {
    std::erase_if(deferredEquipmentQueue_, [guid](const auto& item) { return item.first == guid; });
    // Destroying a running async future blocks. Drop it only when it is ready.
    for (auto& load : asyncEquipmentLoads_)
        if (load.guid == guid) load.cancelled = true;
}

void EntitySpawner::queuePlayerEquipment(uint64_t guid,
                                          const std::array<uint32_t, 19>& displayInfoIds,
                                          const std::array<uint8_t, 19>& inventoryTypes) {
    // Complete snapshots supersede older decodes, including partially uploaded ones.
    cancelPlayerEquipment(guid);
    if (pendingPlayerSpawnGuids_.count(guid)) {
        pendingOnlinePlayerEquipment_[guid] = {displayInfoIds, inventoryTypes};
        return;
    }
    deferredEquipmentQueue_.push_back({guid, {displayInfoIds, inventoryTypes}});
}

// --- Immediate despawn wrappers ---

void EntitySpawner::clearAllQueues() {
    clearDepartures();
    pendingCreatureSpawns_.clear();
    pendingCreatureSpawnGuids_.clear();
    requestedCreatureDisplayIds_.clear();
    creatureSpawnRetryDeadlines_.clear();
    creaturePermanentFailureGuids_.clear();
    deadCreatureGuids_.clear();
    // Async decoders borrow AssetManager until the last future is released.
    // Join during world teardown, before a new world can reuse the cache keys.
    npcEquipment_.clear();
    npcEquipmentModels_.clear();
    playerModelLoads_.clear();
    playerSkinLoads_.clear();
    mountLoads_.clear();
    pendingPlayerSpawns_.clear();
    pendingPlayerSpawnGuids_.clear();
    pendingOnlinePlayerEquipment_.clear();
    deferredEquipmentQueue_.clear();
    pendingGameObjectSpawns_.clear();
    gameObjectM2Loads_.clear();
    transportPartLoads_.clear();
    gameObjectPendingState_.clear();
    // Including the one that is already partway onto the GPU. An incremental
    // upload survives a map change otherwise: processPendingWmoUploads() only
    // gives up when the renderer pointer is null, and a transition leaves the
    // WMORenderer alive with its contents cleared. The upload then finishes
    // against a renderer that no longer knows the model, calls finishWmoSpawn()
    // on the new map, and puts the old map's building - or a transport, which
    // then registers itself here - into a world it does not belong to.
    pendingWmoUploads_.clear();
    pendingTransportRegistrations_.clear();
    pendingTransportMoves_.clear();
    pendingTransportDoodadBatches_.clear();
    asyncCreatureLoads_.clear();
    asyncCreatureDisplayLoads_.clear();
    asyncEquipmentLoads_.clear();
    asyncNpcCompositeLoads_.clear();
    asyncGameObjectLoads_.clear();
}

void EntitySpawner::despawnAllCreatures() {
    clearDepartures();
    std::vector<uint64_t> guids;
    guids.reserve(creatureInstances_.size());
    for (const auto& [g, _] : creatureInstances_) guids.push_back(g);
    for (auto g : guids) despawnCreature(g);
}

void EntitySpawner::despawnAllPlayers() {
    std::vector<uint64_t> guids;
    guids.reserve(playerInstances_.size());
    for (const auto& [g, _] : playerInstances_) guids.push_back(g);
    for (auto g : guids) despawnPlayer(g);
}

void EntitySpawner::despawnAllGameObjects() {
    clearDepartures();
    std::vector<uint64_t> guids;
    guids.reserve(gameObjectInstances_.size());
    for (const auto& [g, _] : gameObjectInstances_) guids.push_back(g);
    for (auto g : guids) despawnGameObject(g);
}

// --- Methods extracted from Application (with comments preserved) ---

bool EntitySpawner::decodePlayerImage(pipeline::AssetManager& assets, PlayerImages& images,
                                      std::string path) {
    if (path.empty()) return false;
    std::replace(path.begin(), path.end(), '/', '\\');
    std::transform(path.begin(), path.end(), path.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (images.count(path)) return true;
    if (!assets.fileExists(path)) return false;
    auto pixels = assets.loadTexture(path);
    if (!pixels.isValid()) return false;
    images.emplace(std::move(path), std::move(pixels));
    return true;
}

// Read only immutable display data on the worker. The spawner joins these
// jobs before the asset manager or the active expansion can change.
EntitySpawner::PreparedNpcEquipment EntitySpawner::prepareEquipmentPart(
        pipeline::AssetManager& assets, NpcEquipmentKey key, bool playerHeld) {
    if (!key.itemDisplay) return {};
    HelmVisual paths;
    if (key.part == NpcPart::Helm) {
        paths = resolveHelmVisual(assets, key.itemDisplay, key.race, key.sex);
    } else if (!key.held()) {
        paths = resolveShoulderVisual(assets, key.itemDisplay, key.race, key.sex,
                                      key.part == NpcPart::LeftShoulder);
    } else {
        auto table = assets.loadDBC("ItemDisplayInfo.dbc");
        if (!table) return {};
        const auto row = table->findRecordById(key.itemDisplay);
        if (row < 0) return {};
        const auto art = pipeline::readItemDisplayArt(*table, static_cast<uint32_t>(row));
        if (art.modelFile.empty()) return {};
        const std::string dir = key.part == NpcPart::Shield
            ? "Item\\ObjectComponents\\Shield\\" : "Item\\ObjectComponents\\Weapon\\";
        paths.baseModelPath = dir + art.modelFile;
        if (!art.textureName.empty()) paths.texturePath = dir + art.textureName + ".blp";
        if (playerHeld) {
            // For players the model and texture independently fall back to Shield.
            const std::string shield = "Item\\ObjectComponents\\Shield\\";
            paths.racialModelPath = std::move(paths.baseModelPath);
            paths.baseModelPath = shield + art.modelFile;
            if (!paths.texturePath.empty() && !assets.fileExists(paths.texturePath))
                paths.texturePath = shield + art.textureName + ".blp";
        }
    }
    if (!paths.valid()) return {};

    PreparedNpcEquipment result;
    result.model = std::make_shared<pipeline::M2Model>();
    if (paths.racialModelPath.empty() ||
        !pipeline::loadM2WithSkin(assets, paths.racialModelPath, *result.model)) {
        if (!pipeline::loadM2WithSkin(assets, paths.baseModelPath, *result.model)) return {};
    }

    for (const auto& texture : result.model->textures) {
        if (texture.type == 0) decodePlayerImage(assets, result.images, texture.filename);
    }
    if (decodePlayerImage(assets, result.images, paths.texturePath)) result.texture = std::move(paths.texturePath);
    return result;
}

void EntitySpawner::processNpcEquipment() {
    if (npcEquipment_.empty() || !renderer_ || !assetManager_) return;
    auto* characters = renderer_->getCharacterRenderer();
    auto* ctx = renderer_->getVkContext();
    if (!characters || !ctx) return;

    using Clock = std::chrono::steady_clock;
    static const bool profile = envFlagEnabled("WOWEE_FRAME_PROFILE", false);
    const auto start = Clock::now();
    auto submit = [assets = assetManager_](NpcEquipmentKey key) {
        return ThreadPool::ioWorkers().submit([assets, key] {
            try {
                return prepareEquipmentPart(*assets, key);
            } catch (const std::exception& e) {
                LOG_WARNING("NPC equipment read failed for display ", key.itemDisplay, ": ", e.what());
                return PreparedNpcEquipment{};
            }
        });
    };
    auto resident = [&](NpcEquipmentKey key) -> uint32_t {
        // Non-owning. The renderer drops the model with its last instance.
        const auto it = npcEquipmentModels_.find(key);
        if (it == npcEquipmentModels_.end()) return 0;
        if (characters->getModelData(it->second)) return it->second;
        npcEquipmentModels_.erase(it);
        return 0;
    };
    auto publish = [&](NpcEquipmentKey key, const NpcEquipmentTarget& target,
                       uint32_t cached, PreparedNpcEquipment* ready) {
        const auto instance = creatureInstances_.find(target.guid);
        const auto display = creatureDisplayIds_.find(target.guid);
        if (instance == creatureInstances_.end() || instance->second != target.instance ||
            display == creatureDisplayIds_.end() || display->second != target.display) return;
        if (key.held()) {
            const auto state = creatureWeaponSheath_.find(target.guid);
            if (state == creatureWeaponSheath_.end() || state->second != npcHands(target.guid)) {
                // Force a fresh request even if the pose flips back before the next retry tick.
                creatureWeaponsAttached_.erase(target.guid);
                return;
            }
        }
        const auto* model = cached ? characters->getModelData(cached) : ready->model.get();
        const auto before = Clock::now();
        bool attached = false;
        if (model) {
            const uint32_t id = cached ? cached : nextWeaponModelId_++;
            NpcUpload upload(*characters, ctx);
            if (!cached) characters->setPredecodedBLPCache(&ready->images);
            const auto slot = target.mainHand ? game::EquipSlot::MAIN_HAND : game::EquipSlot::OFF_HAND;
            const auto transform = key.held()
                ? weaponLocalTransform(target.sheathed, slot, target.inventoryType) : glm::mat4(1.0f);
            attached = characters->attachWeapon(target.instance, target.attachment, *model, id,
                                                 cached ? std::string{} : ready->texture, transform);
            if (attached && !cached) npcEquipmentModels_[key] = id;
            if (!attached && !cached) characters->unloadModelIfUnused(id);
        }
        if (target.mainHand) {
            if (attached) {
                creatureWeaponAttachAttempts_.erase(target.guid);
            } else {
                creatureWeaponsAttached_.erase(target.guid);
                ++creatureWeaponAttachAttempts_[target.guid];
            }
        }
        if (profile) {
            const auto now = Clock::now();
            LOG_WARNING("NPC equipment: display=", target.display, " slot=", target.attachment,
                        " cached=", cached != 0, " attached=", attached,
                        " publish=", std::chrono::duration<double, std::milli>(now - before).count(),
                        "ms age=", std::chrono::duration<double, std::milli>(now - target.queued).count(), "ms");
        }
    };
    npcEquipment_.pump(submit, resident, publish, [&] {
        return Clock::now() - start >= std::chrono::milliseconds(1);
    });
}

EntitySpawner::NpcHands EntitySpawner::npcHands(uint64_t guid) const {
    const auto entity = gameHandler_ ? gameHandler_->getEntityManager().getEntity(guid) : nullptr;
    if (!entity) return {};
    const uint16_t base = game::fieldIndex(game::UF::UNIT_VIRTUAL_ITEM_SLOT_ID);
    const uint16_t slot = base == 0xFFFF ? 56 : base;
    return {creatureWeaponState(guid), entity->getField(slot), entity->getField(slot + 1)};
}

bool EntitySpawner::tryAttachCreatureVirtualWeapons(uint64_t guid, uint32_t instanceId) {
    if (!renderer_ || !renderer_->getCharacterRenderer() || !assetManager_ || !gameHandler_) return false;
    auto* charRenderer = renderer_->getCharacterRenderer();
    if (!charRenderer) return false;

    auto entity = gameHandler_->getEntityManager().getEntity(guid);
    if (!entity || entity->getType() != game::ObjectType::UNIT) return false;
    auto unit = std::static_pointer_cast<game::Unit>(entity);
    if (!unit) return false;

    // A humanoid-style display - one CreatureDisplayInfoExtra dresses - may
    // also have its weapon found by scanning other fields, below. Any other
    // model holds only what 3.3.5's own virtual item slots name, as the
    // original client does: a sergeant on a mod's custom model holds his sword
    // there, and a wolf, whose slots are empty, holds nothing. It was the
    // scan's guesses that hung floating weapons on wolves and boars, and
    // keeping every other model out of the slots too left such NPCs
    // empty-handed.
    uint32_t displayId = unit->getDisplayId();
    auto dIt = displayDataMap_.find(displayId);
    if (dIt == displayDataMap_.end()) return false;
    uint32_t extraDisplayId = dIt->second.extraDisplayId;
    const bool humanoidDisplay =
        extraDisplayId != 0 && humanoidExtraMap_.find(extraDisplayId) != humanoidExtraMap_.end();

    auto itemDisplayDbc = assetManager_->loadDBC("ItemDisplayInfo.dbc");
    if (!itemDisplayDbc) return false;
    // Item.dbc is not distributed to clients in Vanilla 1.12; on those expansions
    // item display IDs are resolved via the server-sent item cache instead.
    auto itemDbc = assetManager_->loadDBCOptional("Item.dbc");
    const auto* itemL = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("Item") : nullptr;

    auto resolveDisplayInfoId = [&](uint32_t rawId) -> uint32_t {
        if (rawId == 0) return 0;
        // Primary path: AzerothCore uses item entries in UNIT_VIRTUAL_ITEM_SLOT_ID.
        // Resolve strictly through Item.dbc entry -> DisplayID to avoid
        // accidental ItemDisplayInfo ID collisions (staff/hilt mismatches).
        if (itemDbc) {
            int32_t itemRec = itemDbc->findRecordById(rawId); // treat as item entry
            if (itemRec >= 0) {
                const uint32_t dispFieldPrimary = itemL ? (*itemL)["DisplayID"] : 5u;
                uint32_t displayIdA = itemDbc->getUInt32(static_cast<uint32_t>(itemRec), dispFieldPrimary);
                if (displayIdA != 0 && itemDisplayDbc->findRecordById(displayIdA) >= 0) {
                    return displayIdA;
                }
            }
        }
        // Fallback: Vanilla 1.12 does not distribute Item.dbc to clients.
        // Items arrive via SMSG_ITEM_QUERY_SINGLE_RESPONSE and are cached in
        // itemInfoCache_. Use the server-sent displayInfoId when available.
        if (!itemDbc && gameHandler_) {
            if (const auto* info = gameHandler_->getItemInfo(rawId)) {
                uint32_t displayIdB = info->displayInfoId;
                if (displayIdB != 0 && itemDisplayDbc->findRecordById(displayIdB) >= 0) {
                    return displayIdB;
                }
            }
        }
        return 0;
    };

    // The item's inventory type, which says where an off-hand item is held:
    // a shield on the forearm's mount, anything else in the left hand.
    auto inventoryTypeOf = [&](uint32_t rawId) -> uint32_t {
        if (rawId == 0) return 0;
        if (itemDbc) {
            int32_t itemRec = itemDbc->findRecordById(rawId);
            if (itemRec < 0) return 0;
            const uint32_t invField = itemL ? (*itemL)["InventoryType"] : 6u;
            return itemDbc->getUInt32(static_cast<uint32_t>(itemRec), invField);
        }
        const auto* info = gameHandler_->getItemInfo(rawId);
        return info ? info->inventoryType : 0;
    };

    // Drawn or put away, as the unit's sheath state says (UNIT_FIELD_BYTES_2,
    // byte 0: 0 put away, 1 melee drawn, 2 ranged drawn), and hung where the
    // local character's would be: in the hands, or a one-hander on the hip, a
    // two-hander and a shield on the back. Marshal McBride stands with his
    // put away; every NPC used to hold its weapons whatever it said.
    // And the animation it is playing has the last word, as in the original
    // client: a peasant chopping wood (emote state 234, EmoteWorkNoSheathe)
    // is sent with its axe put away and swings it from his hand.
    const auto hands = npcHands(guid);
    const uint8_t weaponState = hands.pose;
    const uint8_t sheathState = weaponState & 0x0F;
    const bool sheathed = (weaponState & 16) ? false : ((weaponState & 32) ? true : sheathState != 1);
    {
        // Said when an emote state overrides the sheath state, so a peasant
        // with its axe in the wrong place can be looked up.
        const auto prev = creatureWeaponSheath_.find(guid);
        if ((weaponState & 48) != 0 && (prev == creatureWeaponSheath_.end() || prev->second.pose != weaponState)) {
            LOG_DEBUG("NPC weapons ", (weaponState & 16) ? "in hand" : "put away", " for its emote state: guid 0x",
                      std::hex, guid, std::dec, " sheath state ", static_cast<int>(sheathState));
        }
    }
    creatureWeaponSheath_[guid] = hands;
    npcEquipment_.cancel(guid, true);
    for (uint32_t point : {kAttachShield, kAttachRightHand, kAttachLeftHand, kAttachBack,
                           kAttachSheathShield, kAttachHipWeaponLeft, kAttachHipWeaponRight}) {
        charRenderer->detachWeapon(instanceId, point);
    }

    // The item in a hand slot, at the attachment its type and the sheath
    // state give. A shield's model is in Shield rather than Weapon, and only
    // a shield's. An item whose type is unknown - found by scanning, on an
    // expansion without Item.dbc - is taken for a one-hander.
    auto attachNpcWeaponDisplay = [&](uint32_t itemDisplayId, game::EquipSlot slot) -> bool {
        uint32_t invType = inventoryTypeOf(itemDisplayId);
        if (invType == 0) invType = game::InvType::ONE_HAND;
        const bool shield = invType == game::InvType::SHIELD;
        const uint32_t attachmentId = weaponAttachment(sheathed, slot, static_cast<uint8_t>(invType));
        if (attachmentId == UINT32_MAX) return true;  // put away where nothing shows
        uint32_t resolvedDisplayId = resolveDisplayInfoId(itemDisplayId);
        if (resolvedDisplayId == 0) return false;
        int32_t recIdx = itemDisplayDbc->findRecordById(resolvedDisplayId);
        if (recIdx < 0) return false;

        const auto art = pipeline::readItemDisplayArt(*itemDisplayDbc,
                                                      static_cast<uint32_t>(recIdx));
        if (art.modelFile.empty()) return false;
        npcEquipment_.enqueue({shield ? NpcPart::Shield : NpcPart::Held, resolvedDisplayId},
                              {guid, instanceId, displayId, attachmentId,
                               slot == game::EquipSlot::MAIN_HAND, sheathed, static_cast<uint8_t>(invType)});
        return true;
    };

    auto hasResolvableWeaponModel = [&](uint32_t itemDisplayId) -> bool {
        uint32_t resolvedDisplayId = resolveDisplayInfoId(itemDisplayId);
        if (resolvedDisplayId == 0) return false;
        int32_t recIdx = itemDisplayDbc->findRecordById(resolvedDisplayId);
        if (recIdx < 0) return false;
        const auto art = pipeline::readItemDisplayArt(*itemDisplayDbc,
                                                      static_cast<uint32_t>(recIdx));
        if (art.modelFile.empty()) return false;
        const std::string& modelFile = art.modelFile;
        return assetManager_->fileExists("Item\\ObjectComponents\\Weapon\\" + modelFile);
    };

    bool attachedMain = false;
    bool hadWeaponCandidate = false;

    // 56 is where 3.3.5 keeps UNIT_VIRTUAL_ITEM_SLOT_ID: main hand, off hand,
    // ranged. The others are guesses at other layouts - made only where the
    // layout does not name the slots. Under 3.3.5 they hung any field that
    // happened to match an item's entry in the hand of an NPC the server
    // gave nothing: a Stormwind townswoman stood holding a turquoise club.
    const uint16_t virtualSlots = game::fieldIndex(game::UF::UNIT_VIRTUAL_ITEM_SLOT_ID);
    const bool slotsKnown = virtualSlots != 0xFFFF;
    const uint16_t slotBase = slotsKnown ? virtualSlots : uint16_t{56};
    const uint16_t candidateBases[] = {slotBase, 57, 58, 70, 148, 149, 150, 151, 152};
    uint16_t mainBase = 0;
    for (uint16_t base : candidateBases) {
        if ((!humanoidDisplay || slotsKnown) && base != slotBase) break;
        uint32_t v0 = entity->getField(static_cast<uint16_t>(base + 0));
        if (v0 != 0) hadWeaponCandidate = true;
        if (!attachedMain && v0 != 0) attachedMain = attachNpcWeaponDisplay(v0, game::EquipSlot::MAIN_HAND);
        if (attachedMain) {
            mainBase = base;
            break;
        }
    }

    uint16_t unitEnd = game::fieldIndex(game::UF::UNIT_END);
    uint16_t scanLo = 60;
    uint16_t scanHi = (unitEnd != 0xFFFF) ? static_cast<uint16_t>(unitEnd + 96) : 320;
    std::map<uint16_t, uint32_t> candidateByIndex;
    for (const auto& [idx, val] : entity->getFields()) {
        if (!humanoidDisplay || slotsKnown) break;
        if (idx < scanLo || idx > scanHi) continue;
        if (val == 0) continue;
        if (hasResolvableWeaponModel(val)) {
            candidateByIndex[idx] = val;
            hadWeaponCandidate = true;
        }
    }
    for (const auto& [idx, val] : candidateByIndex) {
        if (!attachedMain) attachedMain = attachNpcWeaponDisplay(val, game::EquipSlot::MAIN_HAND);
        if (attachedMain) break;
    }

    // The off hand is the slot after the main hand's, and only when the main
    // hand came from the 3.3.5 slots: a value found by scanning the fields has
    // no known neighbour, and guessing one hung shields and hilts on NPCs that
    // hold neither - which is why the off hand was always cleared, and every
    // guard lost its shield. Only what a hand can hold.
    if (mainBase == slotBase) {
        const uint32_t offHand = entity->getField(static_cast<uint16_t>(slotBase + 1));
        const uint32_t invType = inventoryTypeOf(offHand);
        if (invType == game::InvType::SHIELD || invType == game::InvType::ONE_HAND ||
            invType == game::InvType::OFF_HAND || invType == game::InvType::MAIN_HAND ||
            invType == game::InvType::HOLDABLE) {
            attachNpcWeaponDisplay(offHand, game::EquipSlot::OFF_HAND);
        }
    }
    // Empty known slots are settled until a VALUES update changes them.
    return attachedMain || (slotsKnown && !hadWeaponCandidate);
}

uint32_t EntitySpawner::animationWeaponFlags(uint32_t animId) const {
    static std::unordered_map<uint32_t, uint32_t> flags;
    static bool loaded = false;
    if (!loaded && assetManager_) {
        loaded = true;
        if (auto dbc = assetManager_->loadDBCOptional("AnimationData.dbc"); dbc && dbc->isLoaded()) {
            // ID, Name, WeaponFlags, BodyFlags, Flags, Fallback, BehaviorID, BehaviorTier
            for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
                flags[dbc->getUInt32(i, 0)] = dbc->getUInt32(i, 2);
            }
        }
    }
    const auto it = flags.find(animId);
    return it != flags.end() ? it->second : 0u;
}

uint8_t EntitySpawner::creatureWeaponState(uint64_t guid) const {
    if (!gameHandler_) return 1;
    auto entity = gameHandler_->getEntityManager().getEntity(guid);
    if (!entity) return 1;
    const uint16_t bytes2Index = game::fieldIndex(game::UF::UNIT_FIELD_BYTES_2);
    uint8_t state = bytes2Index != 0xFFFF ? static_cast<uint8_t>(entity->getField(bytes2Index) & 0x0F) : uint8_t{1};
    if (entity->getType() == game::ObjectType::UNIT) {
        const uint32_t emote = std::static_pointer_cast<game::Unit>(entity)->getNpcEmoteState();
        const uint32_t anim = emote != 0 ? rendering::AnimationController::getEmoteAnimByEmotesId(emote) : 0;
        const uint32_t weaponFlags = anim != 0 ? animationWeaponFlags(anim) : 0;
        if (weaponFlags & 32) state |= 16;
        else if (weaponFlags & 16) state |= 32;
        // A rider out of a fight carries its weapons put away, as the original
        // client shows it: General Marcus Jonathan at Stormwind's gate is sent
        // with them drawn (sheath state 1) and a mount, and sits with his
        // shield on his back and his hammer at his belt. In a fight they come
        // out again.
        constexpr uint32_t kUnitFlagInCombat = 0x00080000;
        const auto unit = std::static_pointer_cast<game::Unit>(entity);
        if (!(state & 16) && unit->getMountDisplayId() != 0 && !(unit->getUnitFlags() & kUnitFlagInCombat)) {
            state |= 32;
        }
    }
    return state;
}

bool EntitySpawner::retryCreatureVirtualWeapons(uint64_t guid, uint32_t instanceId,
                                                uint8_t maxAttempts) {
    if (creatureWeaponsAttached_.count(guid)) {
        // The server can replace the items without changing the pose.
        if (!gameHandler_) return false;
        const auto now = npcHands(guid);
        auto it = creatureWeaponSheath_.find(guid);
        if (it == creatureWeaponSheath_.end() || it->second == now) return false;
        if (!tryAttachCreatureVirtualWeapons(guid, instanceId)) {
            creatureWeaponsAttached_.erase(guid);
            creatureWeaponAttachAttempts_[guid] = 1;
        }
        return true;
    }
    const auto attemptIt = creatureWeaponAttachAttempts_.find(guid);
    const uint8_t attempts = attemptIt != creatureWeaponAttachAttempts_.end()
        ? attemptIt->second : 0;
    if (attempts >= maxAttempts) return false;

    if (tryAttachCreatureVirtualWeapons(guid, instanceId)) {
        // Clear the failure counter only when publication succeeds.
        creatureWeaponsAttached_.insert(guid);
    } else {
        creatureWeaponAttachAttempts_[guid] = static_cast<uint8_t>(attempts + 1);
    }
    return true;
}


void EntitySpawner::buildCharSectionsCache() {
    if (charSectionsCacheBuilt_ || !assetManager_ || !assetManager_->isInitialized()) return;
    auto dbc = assetManager_->loadDBC("CharSections.dbc");
    if (!dbc) return;
    const auto* csL = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("CharSections") : nullptr;
    auto csF = pipeline::detectCharSectionsFields(dbc.get(), csL);
    for (uint32_t r = 0; r < dbc->getRecordCount(); r++) {
        uint32_t race = dbc->getUInt32(r, csF.raceId);
        uint32_t sex = dbc->getUInt32(r, csF.sexId);
        uint32_t section = dbc->getUInt32(r, csF.baseSection);
        uint32_t variation = dbc->getUInt32(r, csF.variationIndex);
        uint32_t color = dbc->getUInt32(r, csF.colorIndex);
        // We only cache sections 0 (skin), 1 (face), 3 (hair), 4 (underwear)
        if (section != 0 && section != 1 && section != 3 && section != 4) continue;
        for (int ti = 0; ti < 3; ti++) {
            std::string tex = dbc->getString(r, csF.texture1 + ti);
            if (tex.empty()) continue;
            charSectionsCache_.emplace(
                charSectionKey(static_cast<uint8_t>(race), static_cast<uint8_t>(sex),
                               static_cast<uint8_t>(section), static_cast<uint8_t>(variation),
                               static_cast<uint8_t>(color), ti),
                tex);
        }
    }
    charSectionsCacheBuilt_ = true;
    LOG_INFO("CharSections cache built: ", charSectionsCache_.size(), " entries");
}

std::string EntitySpawner::lookupCharSection(uint8_t race, uint8_t sex, uint8_t section,
                                           uint8_t variation, uint8_t color, int texIndex) const {
    auto it = charSectionsCache_.find(
        charSectionKey(race, sex, section, variation, color, texIndex));
    return (it != charSectionsCache_.end()) ? it->second : std::string();
}

void EntitySpawner::buildCreatureDisplayLookups() {
    if (creatureLookupsBuilt_ || !assetManager_ || !assetManager_->isInitialized()) return;

    LOG_INFO("Building creature display lookups from DBC files");

    // CreatureDisplayInfo.dbc structure (3.3.5a):
    // Col 0: displayId
    // Col 1: modelId
    // Col 3: extendedDisplayInfoID (link to CreatureDisplayInfoExtra.dbc)
    // Col 6: Skin1 (texture name)
    // Col 7: Skin2
    // Col 8: Skin3
    if (auto cdi = assetManager_->loadDBC("CreatureDisplayInfo.dbc"); cdi && cdi->isLoaded()) {
        const auto* cdiL = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("CreatureDisplayInfo") : nullptr;
        for (uint32_t i = 0; i < cdi->getRecordCount(); i++) {
            CreatureDisplayData data;
            data.modelId = cdi->getUInt32(i, cdiL ? (*cdiL)["ModelID"] : 1);
            data.extraDisplayId = cdi->getUInt32(i, cdiL ? (*cdiL)["ExtraDisplayId"] : 3);
            data.skin1 = cdi->getString(i, cdiL ? (*cdiL)["Skin1"] : 6);
            data.skin2 = cdi->getString(i, cdiL ? (*cdiL)["Skin2"] : 7);
            data.skin3 = cdi->getString(i, cdiL ? (*cdiL)["Skin3"] : 8);
            // How big this display draws its model. One model serves many
            // displays at many sizes - the boar is 0.6 for a piglet and 1.5
            // for a giant across ten of them - and reading none of it drew
            // every one of them at the model's own size. A helboar is one of
            // the reduced ones, which is where it was noticed.
            //
            // Zero occurs in the file (and in more rows on TBC and vanilla)
            // and means unset, not invisible.
            const uint32_t scaleField = cdiL ? (*cdiL)["CreatureModelScale"] : 4;
            if (scaleField != 0xFFFFFFFF && scaleField < cdi->getFieldCount()) {
                const float displayScale = cdi->getFloat(i, scaleField);
                if (displayScale > 0.0f) data.displayScale = displayScale;
            }
            displayDataMap_[cdi->getUInt32(i, cdiL ? (*cdiL)["ID"] : 0)] = data;
        }
        LOG_INFO("Loaded ", displayDataMap_.size(), " display→model mappings");
    }

    // CreatureDisplayInfoExtra.dbc structure (3.3.5a):
    // Col 0: ID
    // Col 1: DisplayRaceID
    // Col 2: DisplaySexID
    // Col 3: SkinID
    // Col 4: FaceID
    // Col 5: HairStyleID
    // Col 6: HairColorID
    // Col 7: FacialHairID
    // CreatureDisplayInfoExtra.dbc field layout depends on actual field count:
    //   19 fields: 10 equip slots (8-17), BakeName=18 (no Flags field)
    //   21 fields: 11 equip slots (8-18), Flags=19, BakeName=20
    if (auto cdie = assetManager_->loadDBC("CreatureDisplayInfoExtra.dbc"); cdie && cdie->isLoaded()) {
        const auto* cdieL = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("CreatureDisplayInfoExtra") : nullptr;
        const uint32_t cdieEquip0 = cdieL ? (*cdieL)["EquipDisplay0"] : 8;
        // Detect actual field count to determine equip slot count and BakeName position
        const uint32_t dbcFieldCount = cdie->getFieldCount();
        int numEquipSlots;
        uint32_t bakeField;
        if (dbcFieldCount <= 19) {
            // 19 fields: 10 equip slots (8-17), BakeName at 18
            numEquipSlots = 10;
            bakeField = 18;
        } else {
            // 21 fields: 11 equip slots (8-18), Flags=19, BakeName=20
            numEquipSlots = 11;
            bakeField = cdieL ? (*cdieL)["BakeName"] : 20;
        }
        uint32_t withBakeName = 0;
        for (uint32_t i = 0; i < cdie->getRecordCount(); i++) {
            HumanoidDisplayExtra extra;
            extra.raceId = static_cast<uint8_t>(cdie->getUInt32(i, cdieL ? (*cdieL)["RaceID"] : 1));
            extra.sexId = static_cast<uint8_t>(cdie->getUInt32(i, cdieL ? (*cdieL)["SexID"] : 2));
            extra.skinId = static_cast<uint8_t>(cdie->getUInt32(i, cdieL ? (*cdieL)["SkinID"] : 3));
            extra.faceId = static_cast<uint8_t>(cdie->getUInt32(i, cdieL ? (*cdieL)["FaceID"] : 4));
            extra.hairStyleId = static_cast<uint8_t>(cdie->getUInt32(i, cdieL ? (*cdieL)["HairStyleID"] : 5));
            extra.hairColorId = static_cast<uint8_t>(cdie->getUInt32(i, cdieL ? (*cdieL)["HairColorID"] : 6));
            extra.facialHairId = static_cast<uint8_t>(cdie->getUInt32(i, cdieL ? (*cdieL)["FacialHairID"] : 7));
            for (int eq = 0; eq < numEquipSlots; eq++) {
                extra.equipDisplayId[eq] = cdie->getUInt32(i, cdieEquip0 + eq);
            }
            extra.bakeName = cdie->getString(i, bakeField);
            if (!extra.bakeName.empty()) withBakeName++;
            humanoidExtraMap_[cdie->getUInt32(i, cdieL ? (*cdieL)["ID"] : 0)] = extra;
        }
        LOG_DEBUG("Loaded ", humanoidExtraMap_.size(), " humanoid display extra entries (",
                 withBakeName, " with baked textures, ", numEquipSlots, " equip slots, ",
                 dbcFieldCount, " DBC fields, bakeField=", bakeField, ")");
    }

    // CreatureModelData.dbc: modelId (col 0) → modelPath (col 2, .mdx → .m2)
    if (auto cmd = assetManager_->loadDBC("CreatureModelData.dbc"); cmd && cmd->isLoaded()) {
        const auto* cmdL = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("CreatureModelData") : nullptr;
        for (uint32_t i = 0; i < cmd->getRecordCount(); i++) {
            std::string mdx = cmd->getString(i, cmdL ? (*cmdL)["ModelPath"] : 2);
            if (mdx.empty()) continue;
            if (mdx.size() >= 4) {
                mdx = mdx.substr(0, mdx.size() - 4) + ".m2";
            }
            const uint32_t modelId = cmd->getUInt32(i, cmdL ? (*cmdL)["ID"] : 0);
            modelIdToPath_[modelId] = mdx;
            // The other half of a creature's size. Zero appears in the file
            // and means unset rather than invisible, so it keeps 1.0.
            const uint32_t scaleField = cmdL ? (*cmdL)["ModelScale"] : 4;
            if (scaleField != 0xFFFFFFFF && scaleField < cmd->getFieldCount()) {
                const float modelScale = cmd->getFloat(i, scaleField);
                if (modelScale > 0.0f) modelIdToScale_[modelId] = modelScale;
            }
        }
        LOG_INFO("Loaded ", modelIdToPath_.size(), " model→path mappings");
    }

    // Resolve gryphon/wyvern display IDs by exact model path so taxi mounts have textures.
    auto toLower = [](std::string s) {
        for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    };
    auto normalizePath = [&](const std::string& p) {
        std::string s = p;
        for (char& c : s) if (c == '/') c = '\\';
        return toLower(s);
    };
    // A display with no skin of its own, on a model that asks for one.
    //
    // CreatureDisplayInfo leaves Skin1 empty in 545 of its rows. 517 of those
    // carry an ExtraDisplayId: they are characters whose appearance is baked
    // from CreatureDisplayInfoExtra instead, and they have to stay empty or the
    // bake never runs. The other 28 are ordinary creatures with nothing to put
    // in the slot their model marks replaceable (texture type 11), so the slot
    // kept the white fallback and the creature drew untextured.
    //
    // 24 of those 28 have a sibling that names one - another display on the
    // same model FILE. Several model IDs point at one .m2: 110 and 3105 are
    // both WaterElemental.mdx, and 3105's only display is the empty one, so
    // matching by model ID finds nothing and matching by path finds the
    // skin every other water elemental in the game uses. That is the same
    // recovery the taxi mounts below do, for the same reason.
    {
        struct SkinDonor {
            uint32_t displayId = 0;
            std::string skin1, skin2, skin3;
        };
        std::unordered_map<std::string, SkinDonor> donorByPath;
        for (const auto& [dispId, data] : displayDataMap_) {
            if (data.skin1.empty()) continue;
            auto itPath = modelIdToPath_.find(data.modelId);
            if (itPath == modelIdToPath_.end()) continue;
            const std::string key = normalizePath(itPath->second);
            auto it = donorByPath.find(key);
            // Lowest display id wins, so the choice does not depend on the
            // order an unordered_map happens to walk in.
            if (it == donorByPath.end() || dispId < it->second.displayId) {
                donorByPath[key] = SkinDonor{dispId, data.skin1, data.skin2, data.skin3};
            }
        }

        int recovered = 0;
        for (auto& [dispId, data] : displayDataMap_) {
            (void)dispId;
            if (!data.skin1.empty() || data.extraDisplayId != 0) continue;
            auto itPath = modelIdToPath_.find(data.modelId);
            if (itPath == modelIdToPath_.end()) continue;
            auto donor = donorByPath.find(normalizePath(itPath->second));
            if (donor == donorByPath.end()) continue;
            data.skin1 = donor->second.skin1;
            data.skin2 = donor->second.skin2;
            data.skin3 = donor->second.skin3;
            ++recovered;
        }
        if (recovered > 0) {
            // Said out loud: this repairs the table the rest of the client
            // trusts, and an NPC drawn white is the only other sign of it.
            LOG_WARNING("Recovered skins for ", recovered,
                     " creature display(s) whose own CreatureDisplayInfo row names none");
        }
    }

    auto resolveDisplayIdForExactPath = [&](const std::string& exactPath) -> uint32_t {
        const std::string target = normalizePath(exactPath);
        // Collect ALL model IDs that map to this path (multiple model IDs can
        // share the same .m2 file, e.g. modelId 147 and 792 both → Gryphon.m2)
        std::vector<uint32_t> modelIds;
        for (const auto& [mid, path] : modelIdToPath_) {
            if (normalizePath(path) == target) {
                modelIds.push_back(mid);
            }
        }
        if (modelIds.empty()) return 0;
        uint32_t bestDisplayId = 0;
        int bestScore = -1;
        for (const auto& [dispId, data] : displayDataMap_) {
            bool matches = false;
            for (uint32_t mid : modelIds) {
                if (data.modelId == mid) { matches = true; break; }
            }
            if (!matches) continue;
            int score = 0;
            if (!data.skin1.empty()) score += 3;
            if (!data.skin2.empty()) score += 2;
            if (!data.skin3.empty()) score += 1;
            if (score > bestScore) {
                bestScore = score;
                bestDisplayId = dispId;
            }
        }
        return bestDisplayId;
    };

    gryphonDisplayId_ = resolveDisplayIdForExactPath("Creature\\Gryphon\\Gryphon.m2");
    wyvernDisplayId_  = resolveDisplayIdForExactPath("Creature\\Wyvern\\Wyvern.m2");
    gameServices_->gryphonDisplayId = gryphonDisplayId_;
    gameServices_->wyvernDisplayId  = wyvernDisplayId_;
    LOG_INFO("Taxi mount displayIds: gryphon=", gryphonDisplayId_, " wyvern=", wyvernDisplayId_);

    // CharHairGeosets.dbc: maps (race, sex, hairStyleId) → skinSectionId for hair mesh
    // Col 0: ID, Col 1: RaceID, Col 2: SexID, Col 3: VariationID, Col 4: GeosetID, Col 5: Showscalp
    if (auto chg = assetManager_->loadDBC("CharHairGeosets.dbc"); chg && chg->isLoaded()) {
        const auto* chgL = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("CharHairGeosets") : nullptr;
        for (uint32_t i = 0; i < chg->getRecordCount(); i++) {
            uint32_t raceId = chg->getUInt32(i, chgL ? (*chgL)["RaceID"] : 1);
            uint32_t sexId = chg->getUInt32(i, chgL ? (*chgL)["SexID"] : 2);
            uint32_t variation = chg->getUInt32(i, chgL ? (*chgL)["Variation"] : 3);
            uint32_t geosetId = chg->getUInt32(i, chgL ? (*chgL)["GeosetID"] : 4);
            // Showscalp/Bald means this style uses the default scalp instead
            // of the extra hair-cap mesh. Ignoring it makes the cap physically
            // poke through hair authored to expose the normal scalp.
            const bool useDefaultScalp = chg->getFieldCount() > 5 && chg->getUInt32(i, 5) != 0;
            const uint32_t key = appearanceKey(static_cast<uint8_t>(raceId),
                                              static_cast<uint8_t>(sexId),
                                              static_cast<uint8_t>(variation));
            hairGeosetMap_[key] = static_cast<uint16_t>(useDefaultScalp ? 1 : geosetId);
        }
        LOG_INFO("Loaded ", hairGeosetMap_.size(), " hair geoset mappings from CharHairGeosets.dbc");
    }

    // CharacterFacialHairStyles.dbc: maps (race, sex, facialHairId) → geoset IDs
    // No ID column: Col 0: RaceID, Col 1: SexID, Col 2: VariationID
    // Col 3: Geoset100, Col 4: Geoset300, Col 5: Geoset200
    if (auto cfh = assetManager_->loadDBC("CharacterFacialHairStyles.dbc"); cfh && cfh->isLoaded()) {
        const auto* cfhL = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("CharacterFacialHairStyles") : nullptr;
        const auto fhF = pipeline::detectFacialHairFields(cfh.get(), cfhL);
        for (uint32_t i = 0; i < cfh->getRecordCount(); i++) {
            uint32_t raceId = cfh->getUInt32(i, cfhL ? (*cfhL)["RaceID"] : 0);
            uint32_t sexId = cfh->getUInt32(i, cfhL ? (*cfhL)["SexID"] : 1);
            uint32_t variation = cfh->getUInt32(i, cfhL ? (*cfhL)["Variation"] : 2);
            const uint32_t key = appearanceKey(static_cast<uint8_t>(raceId),
                                              static_cast<uint8_t>(sexId),
                                              static_cast<uint8_t>(variation));
            FacialHairGeosets fhg;
            // Which columns those are depends on the copy of the DBC. The
            // nine-column file keeps them at 6-8 with three unused columns
            // before them; the eight-column file - which is what ships here -
            // keeps them at 3-5 and fills 6 and 7 with zero or 0xCCCCCCCC.
            // detectFacialHairFields decides on the field count, since column 8
            // exists only in the longer one.
            fhg.geoset100 = static_cast<uint16_t>(cfh->getUInt32(i, fhF.geoset100));
            fhg.geoset300 = static_cast<uint16_t>(cfh->getUInt32(i, fhF.geoset300));
            fhg.geoset200 = static_cast<uint16_t>(cfh->getUInt32(i, fhF.geoset200));
            facialHairGeosetMap_[key] = fhg;
        }
        LOG_INFO("Loaded ", facialHairGeosetMap_.size(), " facial hair geoset mappings from CharacterFacialHairStyles.dbc");
    }

    creatureLookupsBuilt_ = true;
}

std::string EntitySpawner::getModelPathForDisplayId(uint32_t displayId) const {
    // WotLK 3.3.5a CreatureDisplayInfo tops out around ~32000; values far
    // beyond that are corrupted update-field data or packet parse errors.
    // Silently reject to avoid pointless DBC lookups and log spam.
    constexpr uint32_t kMaxReasonableDisplayId = 100000;
    if (displayId == 0 || displayId > kMaxReasonableDisplayId) {
        return "";
    }

    if (displayId == 30412) return "Creature\\Gryphon\\Gryphon.m2";
    if (displayId == 30413) return "Creature\\Wyvern\\Wyvern.m2";

    // WotLK servers can send display IDs that do not exist in older/local
    // CreatureDisplayInfo datasets. Keep those creatures visible by falling
    // back to a close base model instead of dropping spawn entirely.
    switch (displayId) {
        case 31048: // Diseased Young Wolf variants (AzerothCore WotLK)
        case 31049: // Diseased Wolf variants (AzerothCore WotLK)
            return "Creature\\Wolf\\Wolf.m2";
        default:
            break;
    }

    auto itData = displayDataMap_.find(displayId);
    if (itData == displayDataMap_.end()) {
        // Some sources (e.g., taxi nodes) may provide a modelId directly.
        auto itPath = modelIdToPath_.find(displayId);
        if (itPath != modelIdToPath_.end()) {
            return itPath->second;
        }
        if (displayId == 30412) return "Creature\\Gryphon\\Gryphon.m2";
        if (displayId == 30413) return "Creature\\Wyvern\\Wyvern.m2";
        if (warnedMissingDisplayDataIds_.insert(displayId).second) {
            LOG_WARNING("No display data for displayId ", displayId,
                        " (displayDataMap_ has ", displayDataMap_.size(), " entries)");
        }
        return "";
    }

    auto itPath = modelIdToPath_.find(itData->second.modelId);
    if (itPath == modelIdToPath_.end()) {
        if (warnedMissingModelPathIds_.insert(displayId).second) {
            LOG_WARNING("No model path for modelId ", itData->second.modelId,
                        " from displayId ", displayId,
                        " (modelIdToPath_ has ", modelIdToPath_.size(), " entries)");
        }
        return "";
    }

    // Which model a humanoid display actually resolved to, once. An asset
    // overlay can re-point a display id at a different model, and there is no
    // other way from outside to tell "the re-point never reached the client"
    // from "it reached it and the model looks the same". At debug, with the
    // other per-creature lines: WOWEE_LOG_LEVEL=debug when that is the question.
    if (itData->second.extraDisplayId != 0 &&
        humanoidDisplayCanaryCount_ < 5) {
        ++humanoidDisplayCanaryCount_;
        LOG_DEBUG("Humanoid display ", displayId, " -> model ",
                    itData->second.modelId, " -> ", itPath->second);
    }

    return itPath->second;
}

audio::VoiceType EntitySpawner::detectVoiceTypeFromDisplayId(uint32_t displayId) const {
    // Look up display data
    auto itDisplay = displayDataMap_.find(displayId);
    if (itDisplay == displayDataMap_.end() || itDisplay->second.extraDisplayId == 0) {
        LOG_INFO("Voice detection: displayId ", displayId, " -> GENERIC (no display data)");
        return audio::VoiceType::GENERIC;  // Not a humanoid or no extra data
    }

    // Look up humanoid extra data (race/sex info)
    auto itExtra = humanoidExtraMap_.find(itDisplay->second.extraDisplayId);
    if (itExtra == humanoidExtraMap_.end()) {
        LOG_INFO("Voice detection: displayId ", displayId, " -> GENERIC (no humanoid extra data)");
        return audio::VoiceType::GENERIC;
    }

    uint8_t raceId = itExtra->second.raceId;
    uint8_t sexId = itExtra->second.sexId;

    const char* raceName = "Unknown";
    const char* sexName = (sexId == 0) ? "Male" : "Female";

    // Map (raceId, sexId) to VoiceType
    // Race IDs: 1=Human, 2=Orc, 3=Dwarf, 4=NightElf, 5=Undead, 6=Tauren, 7=Gnome, 8=Troll
    // Sex IDs: 0=Male, 1=Female
    audio::VoiceType result;
    switch (raceId) {
        case 1: raceName = "Human"; result = (sexId == 0) ? audio::VoiceType::HUMAN_MALE : audio::VoiceType::HUMAN_FEMALE; break;
        case 2: raceName = "Orc"; result = (sexId == 0) ? audio::VoiceType::ORC_MALE : audio::VoiceType::ORC_FEMALE; break;
        case 3: raceName = "Dwarf"; result = (sexId == 0) ? audio::VoiceType::DWARF_MALE : audio::VoiceType::DWARF_FEMALE; break;
        case 4: raceName = "NightElf"; result = (sexId == 0) ? audio::VoiceType::NIGHTELF_MALE : audio::VoiceType::NIGHTELF_FEMALE; break;
        case 5: raceName = "Undead"; result = (sexId == 0) ? audio::VoiceType::UNDEAD_MALE : audio::VoiceType::UNDEAD_FEMALE; break;
        case 6: raceName = "Tauren"; result = (sexId == 0) ? audio::VoiceType::TAUREN_MALE : audio::VoiceType::TAUREN_FEMALE; break;
        case 7: raceName = "Gnome"; result = (sexId == 0) ? audio::VoiceType::GNOME_MALE : audio::VoiceType::GNOME_FEMALE; break;
        case 8: raceName = "Troll"; result = (sexId == 0) ? audio::VoiceType::TROLL_MALE : audio::VoiceType::TROLL_FEMALE; break;
        case 10: raceName = "BloodElf"; result = (sexId == 0) ? audio::VoiceType::BLOODELF_MALE : audio::VoiceType::BLOODELF_FEMALE; break;
        case 11: raceName = "Draenei"; result = (sexId == 0) ? audio::VoiceType::DRAENEI_MALE : audio::VoiceType::DRAENEI_FEMALE; break;
        default: result = audio::VoiceType::GENERIC; break;
    }

    LOG_INFO("Voice detection: displayId ", displayId, " -> ", raceName, " ", sexName, " (race=", static_cast<int>(raceId), ", sex=", static_cast<int>(sexId), ")");
    return result;
}

void EntitySpawner::buildGameObjectDisplayLookups() {
    if (gameObjectLookupsBuilt_ || !assetManager_ || !assetManager_->isInitialized()) return;

    LOG_INFO("Building gameobject display lookups from DBC files");

    // GameObjectDisplayInfo.dbc structure (3.3.5a):
    // Col 0: ID (displayId)
    // Col 1: ModelName
    if (auto godi = assetManager_->loadDBC("GameObjectDisplayInfo.dbc"); godi && godi->isLoaded()) {
        const auto* godiL = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("GameObjectDisplayInfo") : nullptr;
        for (uint32_t i = 0; i < godi->getRecordCount(); i++) {
            uint32_t displayId = godi->getUInt32(i, godiL ? (*godiL)["ID"] : 0);
            std::string modelName = godi->getString(i, godiL ? (*godiL)["ModelName"] : 1);
            if (modelName.empty()) continue;
            // GameObjectDisplayInfo names .mdx and .mdl alike; this knew only
            // the first, so a .mdl gameobject had no model path at all.
            modelName = pipeline::modelPathToM2(modelName);
            gameObjectDisplayIdToPath_[displayId] = modelName;
        }
        LOG_INFO("Loaded ", gameObjectDisplayIdToPath_.size(), " gameobject display mappings");
    } else {
        LOG_WARNING("GameObjectDisplayInfo.dbc failed to load - no GO display mappings available");
    }

    if (gameObjectDisplayIdToPath_.empty()) {
        LOG_WARNING("GO display mapping table is EMPTY - game objects will not render");
    }

    gameObjectLookupsBuilt_ = true;
}

std::string EntitySpawner::getGameObjectModelPathForDisplayId(uint32_t displayId) const {
    auto it = gameObjectDisplayIdToPath_.find(displayId);
    if (it == gameObjectDisplayIdToPath_.end()) return "";
    return it->second;
}


/// Which character instance draws `guid`, or 0 for one that is not drawn.
///
/// The player is asked for by name rather than looked up: the local character
/// is not in either map. Three callers - bounds, foot Z and position - each
/// had this, identically, and a fourth reader would have made it four.
uint32_t EntitySpawner::characterInstanceIdForGuid(uint64_t guid) const {
    if (!renderer_) return 0;
    if (gameHandler_ && guid == gameHandler_->getPlayerGuid()) {
        const uint32_t own = renderer_->getCharacterInstanceId();
        if (own != 0) return own;
    }
    auto pit = playerInstances_.find(guid);
    if (pit != playerInstances_.end()) return pit->second;
    auto cit = creatureInstances_.find(guid);
    if (cit != creatureInstances_.end()) return cit->second;
    return 0;
}

bool EntitySpawner::getRenderBoundsForGuid(uint64_t guid, glm::vec3& outCenter, float& outRadius) const {
    if (!renderer_) return false;

    // M2 game objects (mailboxes, chests, nodes, etc.) render via the M2
    // renderer, not the character renderer, so their bounds come from a
    // different instance table. Their true world-space visual sphere makes
    // cursor picking track the actual model instead of a flat fallback.
    //
    // WMO game objects (buildings) are intentionally not resolved here: a
    // bounding sphere from a building's AABB diagonal is enormous and would
    // swallow nearby objects in the picker. They keep the conservative
    // fallback sphere used by the click handlers.
    auto goIt = gameObjectInstances_.find(guid);
    if (goIt != gameObjectInstances_.end()) {
        const auto& go = goIt->second;
        if (go.isWmo) return false;
        auto* m2 = renderer_->getM2Renderer();
        return m2 && m2->getInstanceBounds(go.instanceId, outCenter, outRadius);
    }

    if (!renderer_->getCharacterRenderer()) return false;
    const uint32_t instanceId = characterInstanceIdForGuid(guid);
    if (instanceId == 0) return false;

    return renderer_->getCharacterRenderer()->getInstanceBounds(instanceId, outCenter, outRadius);
}

bool EntitySpawner::getRenderFootZForGuid(uint64_t guid, float& outFootZ) const {
    if (!renderer_ || !renderer_->getCharacterRenderer()) return false;
    const uint32_t instanceId = characterInstanceIdForGuid(guid);
    if (instanceId == 0) return false;

    return renderer_->getCharacterRenderer()->getInstanceFootZ(instanceId, outFootZ);
}

bool EntitySpawner::getRenderPositionForGuid(uint64_t guid, glm::vec3& outPos) const {
    if (!renderer_ || !renderer_->getCharacterRenderer()) return false;
    const uint32_t instanceId = characterInstanceIdForGuid(guid);
    if (instanceId == 0) return false;

    return renderer_->getCharacterRenderer()->getInstancePosition(instanceId, outPos);
}

EntitySpawner::CachedAttachmentModel
EntitySpawner::getOrLoadAttachmentModel(const std::vector<std::string>& candidatePaths,
                                        const std::string& texturePath) {
    // 1) Geometry: first candidate that yields a valid model wins, parsed at most once.
    std::shared_ptr<pipeline::M2Model> model;
    std::string resolvedPath;
    for (const auto& path : candidatePaths) {
        auto it = attachmentModelData_.find(path);
        if (it != attachmentModelData_.end()) {
            if (!it->second) continue;  // known missing - try the next candidate
            model = it->second;
            resolvedPath = path;
            break;
        }

        auto data = assetManager_->readFile(path);
        if (data.empty()) {
            attachmentModelData_[path] = nullptr;
            continue;
        }
        auto parsed = std::make_shared<pipeline::M2Model>(pipeline::M2Loader::load(data));
        if (parsed->name.empty()) parsed->name = path;
        // Skin is a sidecar file for WotLK M2s; vanilla embeds it.
        if (parsed->version >= 264) {
            std::string skinPath = pipeline::skinPathForM2(path);
            auto skinData = assetManager_->readFile(skinPath);
            if (!skinData.empty()) pipeline::M2Loader::loadSkin(skinData, *parsed);
        }
        if (!parsed->isValid()) {
            attachmentModelData_[path] = nullptr;
            continue;
        }
        attachmentModelData_[path] = parsed;
        model = std::move(parsed);
        resolvedPath = path;
        break;
    }
    if (!model) return {};

    // 2) Model id is per (geometry, texture) - see attachmentModelIds_.
    const std::string key = resolvedPath + '|' + texturePath;
    auto idIt = attachmentModelIds_.find(key);
    if (idIt == attachmentModelIds_.end()) {
        idIt = attachmentModelIds_.emplace(key, nextCreatureModelId_++).first;
    }
    return CachedAttachmentModel{.modelId = idIt->second, .model = std::move(model)};
}

std::string EntitySpawner::getHumanoidBakePath(uint32_t displayId) const {
    if (!assetManager_) return "";
    auto disp = displayDataMap_.find(displayId);
    if (disp == displayDataMap_.end() || disp->second.extraDisplayId == 0) return "";
    auto extra = humanoidExtraMap_.find(disp->second.extraDisplayId);
    if (extra == humanoidExtraMap_.end() || extra->second.bakeName.empty()) return "";

    // The bakes live in one directory and the dbc names only the file. It is
    // Textures\BakedNpcTextures, which is where the world path has always
    // looked; Creature\Baked is not a directory in any of this client's data,
    // so this returned nothing for every NPC there has ever been.
    const std::string path = "Textures\\BakedNpcTextures\\" + extra->second.bakeName;
    return assetManager_->fileExists(path) ? path : std::string();
}

bool EntitySpawner::getHumanoidAppearance(uint32_t displayId, uint8_t& race,
                                          uint8_t& sex, uint32_t& appearanceBytes,
                                          uint8_t& facialHair) const {
    auto disp = displayDataMap_.find(displayId);
    if (disp == displayDataMap_.end() || disp->second.extraDisplayId == 0) return false;
    auto extra = humanoidExtraMap_.find(disp->second.extraDisplayId);
    if (extra == humanoidExtraMap_.end()) return false;

    race = extra->second.raceId;
    sex = extra->second.sexId;
    facialHair = extra->second.facialHairId;
    appearanceBytes = static_cast<uint32_t>(extra->second.skinId)
                    | (static_cast<uint32_t>(extra->second.faceId) << 8)
                    | (static_cast<uint32_t>(extra->second.hairStyleId) << 16)
                    | (static_cast<uint32_t>(extra->second.hairColorId) << 24);
    // Only where there is a character model to load. This table gives naga,
    // broken, skeletons and a dozen other NPC-only races the same skin-and-face
    // columns a character has - about one row in fourteen - and the character
    // path answers HumanMale for every one of them. A human standing in the
    // target frame where a naga is standing is worse than the naga's own model
    // with no texture on it, which is what the creature path will give.
    return race != 0 && game::hasPlayerModel(static_cast<game::Race>(race));
}

std::vector<std::pair<uint32_t, uint8_t>>
EntitySpawner::getHumanoidEquipment(uint32_t displayId) const {
    std::vector<std::pair<uint32_t, uint8_t>> out;
    auto disp = displayDataMap_.find(displayId);
    if (disp == displayDataMap_.end() || disp->second.extraDisplayId == 0) return out;
    auto extra = humanoidExtraMap_.find(disp->second.extraDisplayId);
    if (extra == humanoidExtraMap_.end()) return out;

    // CreatureDisplayInfoExtra's slot order, against the inventory types
    // applyEquipment matches on. The order is the dbc's and the numbers are
    // WoW's INVTYPE_*, and the two have nothing to do with each other - which
    // is why this is written out rather than computed.
    static constexpr uint8_t kInvType[11] = {
        1,   // 0  helm      INVTYPE_HEAD
        3,   // 1  shoulder  INVTYPE_SHOULDER
        4,   // 2  shirt     INVTYPE_BODY
        5,   // 3  chest     INVTYPE_CHEST
        6,   // 4  belt      INVTYPE_WAIST
        7,   // 5  legs      INVTYPE_LEGS
        8,   // 6  feet      INVTYPE_FEET
        9,   // 7  wrist     INVTYPE_WRIST
        10,  // 8  hands     INVTYPE_HAND
        19,  // 9  tabard    INVTYPE_TABARD
        16,  // 10 cape      INVTYPE_CLOAK
    };
    for (int slot = 0; slot < 11; ++slot) {
        const uint32_t did = extra->second.equipDisplayId[slot];
        if (did != 0) out.emplace_back(did, kInvType[slot]);
    }
    return out;
}

std::vector<std::pair<uint32_t, std::string>>
EntitySpawner::getCreatureSkinPaths(uint32_t displayId,
                                    const std::string& modelPath) const {
    std::vector<std::pair<uint32_t, std::string>> out;
    if (!assetManager_) return out;
    auto it = displayDataMap_.find(displayId);
    if (it == displayDataMap_.end()) return out;

    std::string modelDir;
    if (const size_t slash = modelPath.rfind('\\'); slash != std::string::npos) {
        modelDir = modelPath.substr(0, slash + 1);
    }

    // Same resolution the spawner makes: the field may carry a directory or
    // not, and may carry the extension or not.
    auto resolve = [&](const std::string& skinField) -> std::string {
        if (skinField.empty()) return "";
        std::string raw = skinField;
        std::replace(raw.begin(), raw.end(), '/', '\\');
        auto isSpace = [](unsigned char c) { return std::isspace(c) != 0; };
        raw.erase(raw.begin(), std::find_if(raw.begin(), raw.end(),
                  [&](unsigned char c) { return !isSpace(c); }));
        raw.erase(std::find_if(raw.rbegin(), raw.rend(),
                  [&](unsigned char c) { return !isSpace(c); }).base(), raw.end());
        if (raw.empty()) return "";

        std::string lower = raw;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        const bool hasExt = lower.size() >= 4 &&
                            lower.compare(lower.size() - 4, 4, ".blp") == 0;
        const bool hasDir = raw.find('\\') != std::string::npos;

        std::vector<std::string> candidates;
        if (hasDir) {
            candidates.push_back(raw);
            if (!hasExt) candidates.push_back(raw + ".blp");
        } else {
            candidates.push_back(modelDir + raw);
            if (!hasExt) candidates.push_back(modelDir + raw + ".blp");
            candidates.push_back(raw);
            if (!hasExt) candidates.push_back(raw + ".blp");
        }
        for (const std::string& c : candidates) {
            if (assetManager_->fileExists(c)) return c;
        }
        return "";
    };

    // The bake first, where the display has one: it is the whole appearance
    // already composited, and the world puts it over these same slots. It is
    // what a goblin, a naga or a broken has instead of skin fields - those are
    // empty on a display whose appearance lives in CreatureDisplayInfoExtra,
    // and a creature loaded from them alone draws as a white silhouette.
    if (const std::string bake = getHumanoidBakePath(displayId); !bake.empty()) {
        for (uint32_t texType : {1u, 11u, 12u, 13u}) out.emplace_back(texType, bake);
    }

    const std::pair<uint32_t, const std::string*> kSkins[] = {
        {11u, &it->second.skin1}, {12u, &it->second.skin2}, {13u, &it->second.skin3},
    };
    for (const auto& [texType, field] : kSkins) {
        std::string path = resolve(*field);
        if (!path.empty()) out.emplace_back(texType, std::move(path));
    }
    return out;
}

// Apply the textures a creature display names: its own skin variations, and
// for a humanoid the composited body, face, hair and equipment. Once per
// display, since the model is shared by every creature that uses it.
//
// Lifted out of spawnOnlineCreature, which was 1477 lines and is now under a
// thousand. Nothing here changed; it moved.
// The animation a creature starts in.
//
// A creature is not always new when the client first draws it. The server may
// have told us it was dead, or working, or eating, before the spawn came off the
// queue - so the pose is chosen from what is already known about it, and only a
// creature with nothing known plays a birth animation. Fades it in either way.
void EntitySpawner::playCreatureSpawnPose(uint64_t guid, uint32_t instanceId) {
    auto* charRenderer = renderer_->getCharacterRenderer();
    if (!charRenderer) return;
// Spawn in the correct pose. If the server marked this creature dead before
// the queued spawn was processed, start directly in death animation.
if (deadCreatureGuids_.count(guid)) {
    charRenderer->playAnimation(instanceId, rendering::anim::DEATH, false);
} else {
    // Check if this NPC has a persistent emote state (e.g. working, eating, dancing)
    uint32_t npcEmote = 0;
    if (gameHandler_) {
        auto entity = gameHandler_->getEntityManager().getEntity(guid);
        if (entity && entity->getType() == game::ObjectType::UNIT) {
            npcEmote = std::static_pointer_cast<game::Unit>(entity)->getNpcEmoteState();
        }
    }
    uint32_t npcEmoteAnim = npcEmote != 0
        ? rendering::AnimationController::getEmoteAnimByEmotesId(npcEmote)
        : 0;
    if (npcEmoteAnim == 0) {
        auto activeIt = creatureActiveEmotes_.find(guid);
        if (activeIt != creatureActiveEmotes_.end()) {
            npcEmoteAnim = activeIt->second;
        }
    }
    if (npcEmoteAnim != 0 && charRenderer->hasAnimation(instanceId, npcEmoteAnim)) {
        creatureActiveEmotes_[guid] = npcEmoteAnim;
        charRenderer->playAnimation(instanceId, npcEmoteAnim, true);
    } else if (charRenderer->hasAnimation(instanceId, rendering::anim::BIRTH)) {
        // Play birth animation (one-shot) - will return to STAND after
        charRenderer->playAnimation(instanceId, rendering::anim::BIRTH, false);
    } else if (charRenderer->hasAnimation(instanceId, rendering::anim::SPAWN)) {
        charRenderer->playAnimation(instanceId, rendering::anim::SPAWN, false);
    } else {
        charRenderer->playAnimation(instanceId, rendering::anim::STAND, true);
    }
}
charRenderer->startFadeIn(instanceId, 0.5f);
}

// Choose one mesh per clothing group for a character-style NPC.
//
// These models carry every alternative the artists authored - six cloaks, a
// robe skirt and the trousers under it, several scalps - and a model drawn with
// all of them on shows a character wearing all of them at once. The player path
// avoids this by building a geoset set from the character's inventory; an NPC
// has no inventory to build one from, so its equipment comes from
// CreatureDisplayInfoExtra and only the clothing groups are touched. Everything
// else the model authored is left exactly as it is, because on a creature the
// same group numbers mean unrelated geometry.
void EntitySpawner::normalizeHumanoidClothingGeosets(uint32_t instanceId, uint32_t modelId,
                                                     uint32_t displayId) {
    auto* charRenderer = renderer_->getCharacterRenderer();
    if (!charRenderer) return;
    auto itDisplayData = displayDataMap_.find(displayId);
// With full humanoid overrides disabled, some character-style NPC models still render
// conflicting clothing geosets at once (global capes, robe skirts over trousers).
// Normalize only clothing groups while leaving all other model batches untouched.
if (const auto* md = charRenderer->getModelData(modelId)) {
    std::unordered_set<uint16_t> allGeosets;
    std::unordered_map<uint16_t, uint16_t> firstByGroup;
    bool hasGroup3 = false;  // glove/forearm variants
    bool hasGroup4 = false;  // glove/forearm variants (some models)
    bool hasGroup5 = false;  // boot/shin variants
    bool hasGroup8 = false;  // sleeve/wrist variants
    bool hasGroup12 = false; // tabard variants
    bool hasGroup13 = false; // trousers/robe skirt variants
    bool hasGroup15 = false; // cloak variants
    for (const auto& b : md->batches) {
        const uint16_t sid = b.submeshId;
        const uint16_t group = static_cast<uint16_t>(sid / 100);
        allGeosets.insert(sid);
        auto itFirst = firstByGroup.find(group);
        if (itFirst == firstByGroup.end() || sid < itFirst->second) {
            firstByGroup[group] = sid;
        }
        if (group == 3) hasGroup3 = true;
        if (group == 4) hasGroup4 = true;
        if (group == 5) hasGroup5 = true;
        if (group == 8) hasGroup8 = true;
        if (group == 12) hasGroup12 = true;
        if (group == 13) hasGroup13 = true;
        if (group == 15) hasGroup15 = true;
    }

    // These numeric submesh groups only mean clothing on player-character
    // models. Creature models reuse the same IDs for unrelated authored
    // geometry (elementals use them for their built-in wrist pieces), so a
    // group-number heuristic alone can manufacture a second floating set of
    // "bracers". CreatureDisplayInfoExtra is the authoritative indication
    // that this display uses humanoid equipment geosets.
    const bool hasHumanoidDisplayExtra =
        itDisplayData != displayDataMap_.end() &&
        itDisplayData->second.extraDisplayId != 0 &&
        humanoidExtraMap_.find(itDisplayData->second.extraDisplayId) != humanoidExtraMap_.end();
    if (hasHumanoidDisplayExtra &&
        (hasGroup3 || hasGroup4 || hasGroup5 || hasGroup8 || hasGroup12 || hasGroup13 || hasGroup15)) {
        bool hasRenderableCape = false;
        std::string capeTexturePath;  // first found cape texture for override
        bool hasEquippedTabard = false;
        bool hasHumanoidExtra = false;
        uint8_t extraRaceId = 0;
        uint8_t extraSexId = 0;
        // 1 is the bald cap, and it is also what a missed lookup leaves here.
        //
        // That ambiguity was the standing suspect for "taking a helmet off does
        // not bring the hair back" - if the CharHairGeosets lookup always
        // missed, the selected scalp would always be bald, hair would be drawn
        // by texture alone, and the helm path's erase-group-0-and-insert-1
        // would be a visual no-op.
        //
        // Measured 2026-08-11 and it is not that. The DBC reads 339 records
        // across 334 distinct (race, sex, variation) keys and all 21 races; 22
        // set Showscalp and 25 more carry GeosetID 0, so 40 of 339 resolve to
        // the bald cap by design and the other 299 select a real geoset. The
        // lookup works. What is left of that bug is updateCharacterTextures,
        // which has not been traced.
        uint16_t selectedHairScalp = 1;
        uint16_t selectedFacial100 = 100;
        uint16_t selectedFacial200 = 200;
        uint16_t selectedFacial300 = 300;
        uint32_t equipChestGG = 0, equipLegsGG = 0, equipFeetGG = 0, equipGlovesGG = 0, equipCapeGG = 0;
        uint32_t equipBeltGG = 0;
        uint32_t equipRobeGG = 0;  // the chest's kilt (GeosetGroup3): a dress over the legs
        if (itDisplayData != displayDataMap_.end() &&
            itDisplayData->second.extraDisplayId != 0) {
            auto itExtra = humanoidExtraMap_.find(itDisplayData->second.extraDisplayId);
            if (itExtra != humanoidExtraMap_.end()) {
                hasHumanoidExtra = true;
                extraRaceId = itExtra->second.raceId;
                extraSexId = itExtra->second.sexId;
                hasEquippedTabard = (itExtra->second.equipDisplayId[9] != 0);
                const uint32_t hairKey = appearanceKey(
                    extraRaceId, extraSexId, itExtra->second.hairStyleId);
                auto itHairGeo = hairGeosetMap_.find(hairKey);
                if (itHairGeo != hairGeosetMap_.end() && itHairGeo->second > 0) {
                    selectedHairScalp = itHairGeo->second;
                }
                // Under a helm that hides it, the bald cap, as on a player.
                if (itExtra->second.equipDisplayId[0] != 0 &&
                    core::helmHidesHair(*assetManager_, itExtra->second.equipDisplayId[0], extraSexId)) {
                    selectedHairScalp = 1;
                }
                const uint32_t facialKey = appearanceKey(
                    extraRaceId, extraSexId, itExtra->second.facialHairId);
                auto itFacial = facialHairGeosetMap_.find(facialKey);
                if (itFacial != facialHairGeosetMap_.end()) {
                    // A zero variant means the character has none of that
                    // feature, and x00 is an id no model carries - which is
                    // what resolveGeoset reads as "none" further down.
                    selectedFacial100 = static_cast<uint16_t>(100 + itFacial->second.geoset100);
                    selectedFacial200 = static_cast<uint16_t>(200 + itFacial->second.geoset200);
                    selectedFacial300 = static_cast<uint16_t>(300 + itFacial->second.geoset300);
                }
                auto itemDisplayDbc = assetManager_->loadDBC("ItemDisplayInfo.dbc");
                const auto* idiL = pipeline::getActiveDBCLayout()
                    ? pipeline::getActiveDBCLayout()->getLayout("ItemDisplayInfo") : nullptr;

                capeTexturePath = npcCapePath(*assetManager_, itExtra->second.equipDisplayId[10],
                                              itExtra->second.sexId == 1);
                hasRenderableCape = !capeTexturePath.empty();

                // Read GeosetGroup1 from equipment to drive clothed mesh selection
                if (itemDisplayDbc) {
                    const uint32_t fGG1 = idiL ? (*idiL)["GeosetGroup1"] : 7;
                    auto readGG = [&](uint32_t did) -> uint32_t {
                        if (did == 0) return 0;
                        int32_t idx = itemDisplayDbc->findRecordById(did);
                        return (idx >= 0) ? itemDisplayDbc->getUInt32(static_cast<uint32_t>(idx), fGG1) : 0;
                    };
                    equipChestGG = readGG(itExtra->second.equipDisplayId[3]);
                    if (equipChestGG == 0) equipChestGG = readGG(itExtra->second.equipDisplayId[2]); // shirt fallback
                    equipLegsGG = readGG(itExtra->second.equipDisplayId[5]);
                    equipFeetGG = readGG(itExtra->second.equipDisplayId[6]);
                    equipGlovesGG = readGG(itExtra->second.equipDisplayId[8]);
                    equipCapeGG = readGG(itExtra->second.equipDisplayId[10]);
                    equipBeltGG = readGG(itExtra->second.equipDisplayId[4]);
                    // A robe or dress names the skirt over the legs in its
                    // third geoset column; the player path reads it, this one
                    // did not, and a Stormwind townswoman in a dress walked in
                    // trousers.
                    const uint32_t fGG3 = idiL ? (*idiL)["GeosetGroup3"] : 9;
                    // So does a skirt worn as legs, in the same column of the
                    // legs item - which is the townswoman's case: the first
                    // column, read below for group 13, is zero on it.
                    for (const uint32_t did : {itExtra->second.equipDisplayId[3], itExtra->second.equipDisplayId[5]}) {
                        if (did == 0 || equipRobeGG != 0) continue;
                        const int32_t idx = itemDisplayDbc->findRecordById(did);
                        if (idx >= 0) equipRobeGG = itemDisplayDbc->getUInt32(static_cast<uint32_t>(idx), fGG3);
                    }
                }
            }
        }

        std::unordered_set<uint16_t> normalizedGeosets;
        for (uint16_t sid : allGeosets) {
            const uint16_t group = static_cast<uint16_t>(sid / 100);
            if (group == 3 || group == 4 || group == 8 || group == 12 || group == 13 || group == 15) continue;
            // One variant of each of these too, chosen below, as a player's
            // are: boots (5), kneepads (9), and the shirt and trouser doublets
            // (10, 11), which a player never shows. The models the game
            // shipped carry few variants of them; a mod's HD human carries
            // five boots, two kneepads and two short skirts, and kept all of
            // them on at once - Marshal McBride wore a white skirt over his
            // tabard.
            if (group == 5 || group == 9 || group == 10 || group == 11) continue;
            // Group 17 = eye glow (DK/Night Elf "shining eyes" overlay), group 18 = related
            // glow geosets. NPCs are never DK/NE players opting into eye glow, so strip
            // these groups so creatures don't get unwanted glowing blue night-elf eyes.
            if (group == 17 || group == 18) continue;
            // Some humanoid models carry cloak cloth in group 16. Strip this too
            // when no cape is equipped to avoid "everyone has a cape".
            if (!hasRenderableCape && group == 16) continue;
            // Group 0 can contain multiple scalp/hair meshes. Keep only the selected
            // race/sex/style scalp to avoid overlapping broken hair.
            if (hasHumanoidExtra && sid < 100 && sid != 0 && sid != selectedHairScalp) {
                continue;
            }
            // Group 1 is the first CharacterFacialHairStyles channel.
            if (hasHumanoidExtra && group == 1) {
                uint16_t resolvedFacial100 = selectedFacial100;
                if (allGeosets.count(resolvedFacial100) == 0)
                    resolvedFacial100 = allGeosets.count(101) > 0 ? 101 : firstByGroup[1];
                if (sid != resolvedFacial100) continue;
            }
            // Group 2 facial variants: keep selected variant; fallback only if missing.
            if (hasHumanoidExtra && group == 2) {
                uint16_t resolvedFacial200 = selectedFacial200;
                if (allGeosets.count(resolvedFacial200) == 0) {
                    if (allGeosets.count(201) > 0) resolvedFacial200 = 201;
                    else if (allGeosets.count(200) > 0) resolvedFacial200 = 200;
                    else {
                        auto itFirst = firstByGroup.find(2);
                        resolvedFacial200 = (itFirst != firstByGroup.end()) ? itFirst->second : 0;
                    }
                }
                if (sid != resolvedFacial200) continue;
            }
            normalizedGeosets.insert(sid);
        }

        // Intentionally do not add group 3 (glove/forearm accessory meshes).
        // Even "bare" variants can produce unwanted looped arm geometry on NPCs.

        // Group 4 is the forearms, so it is driven by the gloves. It used to be
        // driven by the boots - the feet value applied to the arm group, one
        // variant low - which the player and portrait paths never did.
        if (hasGroup4) {
            uint16_t wantForearms = (equipGlovesGG > 0)
                ? equippedGeoset(equipment::kGlovesBare, equipGlovesGG)
                : kGeosetBareForearms;
            uint16_t forearmSid = resolveGeoset(wantForearms, allGeosets);
            if (forearmSid != 0) normalizedGeosets.insert(forearmSid);
        }

        // Group 5 is the shins, driven by the boots. equipFeetGG was read out
        // of equipDisplayId[6] beside its three siblings and then never used,
        // so an NPC's boots changed nothing: the compiler had been reporting it
        // as an unused variable throughout. The comment on group 4 above records
        // the other half: the feet value used to be applied to the arm group,
        // and when that was corrected to gloves no group 5 block was added.
        if (hasGroup5) {
            uint16_t wantShins = (equipFeetGG > 0)
                ? equippedGeoset(equipment::kBootsBare, equipFeetGG)
                : kGeosetBareShins;
            uint16_t shinSid = resolveGeoset(wantShins, allGeosets);
            // Bare shins on a model with no 501 - races whose only shins are
            // another variant - the group's lowest, as for a player.
            if (shinSid == 0 && equipFeetGG == 0) {
                for (uint16_t g : allGeosets) {
                    if (g / 100 == 5 && (shinSid == 0 || g < shinSid)) shinSid = g;
                }
            }
            if (shinSid != 0) normalizedGeosets.insert(shinSid);
        }
        if (allGeosets.count(kGeosetDefaultKneepads) > 0) normalizedGeosets.insert(kGeosetDefaultKneepads);

        // Add sleeve/wrist meshes when chest armor calls for them.
        if (hasGroup8 && equipChestGG > 0) {
            uint16_t wantSleeves = equippedGeoset(equipment::kChestBare, equipChestGG);
            uint16_t sleeveSid = resolveGeoset(wantSleeves, allGeosets);
            if (sleeveSid != 0) normalizedGeosets.insert(sleeveSid);
        }

        // Show tabard mesh only when CreatureDisplayInfoExtra equips one.
        if (hasGroup12 && hasEquippedTabard) {
            uint16_t wantTabard = kGeosetDefaultTabard;  // Default fallback

            // Try to read tabard geoset variant from ItemDisplayInfo.dbc (slot 9)
            if (hasHumanoidExtra && itDisplayData != displayDataMap_.end() &&
                itDisplayData->second.extraDisplayId != 0) {
                auto itExtra = humanoidExtraMap_.find(itDisplayData->second.extraDisplayId);
                if (itExtra != humanoidExtraMap_.end()) {
                    uint32_t tabardDisplayId = itExtra->second.equipDisplayId[9];
                    if (tabardDisplayId != 0) {
                        auto itemDisplayDbc = assetManager_->loadDBC("ItemDisplayInfo.dbc");
                        const auto* idiL = pipeline::getActiveDBCLayout()
                            ? pipeline::getActiveDBCLayout()->getLayout("ItemDisplayInfo") : nullptr;
                        if (itemDisplayDbc && idiL) {
                            int32_t tabardIdx = itemDisplayDbc->findRecordById(tabardDisplayId);
                            if (tabardIdx >= 0) {
                                // Get geoset variant from ItemDisplayInfo GeosetGroup1 field
                                const uint32_t ggField = (*idiL)["GeosetGroup1"];
                                uint32_t tabardGG = itemDisplayDbc->getUInt32(static_cast<uint32_t>(tabardIdx), ggField);
                                if (tabardGG > 0) {
                                    wantTabard = equippedGeoset(equipment::kTabardBase, tabardGG);
                                }
                            }
                        }
                    }
                }
            }

            uint16_t tabardSid = resolveGeoset(wantTabard, allGeosets);
            if (tabardSid != 0) normalizedGeosets.insert(tabardSid);
        }

        // Some mustache/goatee variants are authored in facial group 3xx.
        // Re-add selected facial 3xx plus low-index facial fallbacks.
        if (hasHumanoidExtra) {
            uint16_t facial300Sid = resolveGeoset(selectedFacial300, allGeosets);
            if (facial300Sid != 0) normalizedGeosets.insert(facial300Sid);
            if (facial300Sid == 0) {
                if (allGeosets.count(300) > 0) normalizedGeosets.insert(300);
                else if (allGeosets.count(301) > 0) normalizedGeosets.insert(301);
            }
        }

        // Night Elf NPC eyes require the model's eye overlay. Continue to
        // strip it from other humanoids, but restore exactly one variant
        // for the race that actually uses it.
        if (hasHumanoidExtra && extraRaceId == 4) {
            uint16_t eyeGlowSid = resolveGeoset(kGeosetEyeGlow, allGeosets);
            if (eyeGlowSid != 0) normalizedGeosets.insert(eyeGlowSid);
        }

        // Prefer trousers geoset; use covered variant when legs armor exists.
        if (hasGroup13) {
            uint16_t wantPants = (equipLegsGG > 0)
                ? equippedGeoset(equipment::kLegsBare, equipLegsGG)
                : kGeosetBarePants;
            // The dress hangs over whatever is on the legs.
            if (equipRobeGG > 0) wantPants = equippedGeoset(equipment::kRobeKiltBare, equipRobeGG);
            uint16_t pantsSid = resolveGeoset(wantPants, allGeosets);
            if (pantsSid != 0) normalizedGeosets.insert(pantsSid);
        }

        // Group 18 is the belt, and it was stripped above with the eye glow.
        // On the older models that costs a buckle at most; on the Legion-style
        // HD models 1801 is the waist itself, so every guard stood with a gap
        // between the torso and the legs. Same rule as the player path: the
        // variant the belt names if the model carries it, else the base one.
        {
            uint16_t beltSid = 0;
            if (equipBeltGG > 0) {
                const uint16_t wantBelt = equippedGeoset(equipment::kBeltBase, equipBeltGG);
                if (allGeosets.count(wantBelt) > 0) beltSid = wantBelt;
            }
            if (beltSid == 0 && allGeosets.count(equipment::kBeltBase) > 0) {
                beltSid = equipment::kBeltBase;
            }
            if (beltSid != 0) normalizedGeosets.insert(beltSid);
        }

        // Group 15: cloak mesh. Use "with cape" when equipped, otherwise
        // use "no cape" back panel to cover the single-sided torso.
        if (hasGroup15) {
            if (hasRenderableCape) {
                uint16_t capeSid = resolveGeoset(cloakGeoset(equipCapeGG), allGeosets);
                if (capeSid != 0) normalizedGeosets.insert(capeSid);
            } else if (allGeosets.count(kGeosetNoCape) > 0) {
                // Only the real "no cape" panel, never a substitute. The
                // group's other members are cloaks, so falling back to the
                // first one hands a cape to a character wearing none - and
                // with no cloak texture bound, a white sheet. The HD models
                // have no 1501 at all, which is how every one of them came
                // to be wearing one.
                normalizedGeosets.insert(kGeosetNoCape);
            }
        }

        if (!normalizedGeosets.empty()) {
            charRenderer->setActiveGeosets(instanceId, normalizedGeosets);
        }

        // Apply cape texture override so the cloak mesh shows the actual cape
        // instead of the default body texture.
        if (hasRenderableCape && !capeTexturePath.empty()) {
            rendering::VkTexture* capeTex = charRenderer->loadTexture(capeTexturePath);
            const rendering::VkTexture* whiteTex = charRenderer->loadTexture("");
            if (capeTex && capeTex != whiteTex) {
                charRenderer->setGroupTextureOverride(instanceId, 15, capeTex);
                if (const auto* md2 = charRenderer->getModelData(modelId)) {
                    for (size_t ti = 0; ti < md2->textures.size(); ti++) {
                        if (md2->textures[ti].type == 2) {
                            charRenderer->setTextureSlotOverride(instanceId, static_cast<uint16_t>(ti), capeTex);
                        }
                    }
                }
            }
        }
    } else if (!hasHumanoidDisplayExtra) {
        // A whole-creature model ported from a later client packs its
        // variants as geosets - two helms, two pairs of shoulders, four pairs
        // of gloves, a sword and shield besides the weapon the server hands
        // it - and leaves the choice to a geoset table this client does not
        // have. Drawn whole, an elite guard wore every set at once. Where
        // several groups each carry more than one variant, one of each is
        // shown: the first. Groups with a single member, and group 0, stay
        // as they were.
        std::unordered_map<uint16_t, std::unordered_set<uint16_t>> variantsByGroup;
        for (uint16_t sid : allGeosets) variantsByGroup[static_cast<uint16_t>(sid / 100)].insert(sid);
        int packedGroups = 0;
        for (const auto& [group, ids] : variantsByGroup) {
            if (group != 0 && ids.size() >= 2) ++packedGroups;
        }
        if (packedGroups >= 3) {
            std::unordered_set<uint16_t> chosen;
            for (const auto& [group, ids] : variantsByGroup) {
                if (group == 0) {
                    chosen.insert(ids.begin(), ids.end());
                } else {
                    chosen.insert(firstByGroup[group]);
                }
            }
            charRenderer->setActiveGeosets(instanceId, chosen);
            static core::LogBudget packedBudget(8, "Creature models shown one variant per geoset group");
            if (packedBudget.take()) {
                LOG_INFO("Creature model ", modelId, " (display ", displayId, ") packs ", packedGroups,
                         " geoset groups with variants; showing the first of each");
            }
        }
    }
}
}

// The per-instance colouring of a humanoid NPC: its hair, its skin, and the
// head-detail sheet an HD model draws its ears and eyes from.
//
// Per instance rather than per model, because two NPCs sharing one model still
// have their own hair colour - which is why these are texture slot overrides on
// the instance and not textures on the model.
NpcInstanceTextures EntitySpawner::npcInstanceTextures(const HumanoidDisplayExtra& extra) const {
    return NpcInstanceTextures::fromSections(
        lookupCharSection(extra.raceId, extra.sexId, 3, extra.hairStyleId, extra.hairColorId, 0),
        lookupCharSection(extra.raceId, extra.sexId, 0, 0, extra.skinId, 1),
        lookupCharSection(extra.raceId, extra.sexId, 0, 0, extra.skinId, 0),
        !extra.bakeName.empty(), extra.equipDisplayId);
}

void EntitySpawner::applyHumanoidInstanceOverrides(uint32_t instanceId, uint32_t modelId,
                                                   uint32_t displayId) {
    auto* charRenderer = renderer_->getCharacterRenderer();
    if (!charRenderer) return;
    if (!charSectionsCacheBuilt_) buildCharSectionsCache();
    auto itDD = displayDataMap_.find(displayId);
    if (itDD != displayDataMap_.end() && itDD->second.extraDisplayId != 0) {
        auto itExtra2 = humanoidExtraMap_.find(itDD->second.extraDisplayId);
        if (itExtra2 != humanoidExtraMap_.end()) {
            const auto& extra = itExtra2->second;
            const auto* md = charRenderer->getModelData(modelId);
            if (md) {
                    auto layers = npcInstanceTextures(extra);
                    layers.retainModelSlots(md->textures);
                    rendering::VkTexture* whiteTex = charRenderer->loadTexture("");
                    const auto& hairPath = layers.hair;
                    if (!hairPath.empty()) {
                        rendering::VkTexture* hairTex = charRenderer->loadTexture(hairPath);
                        if (hairTex && hairTex != whiteTex) {
                            for (size_t ti = 0; ti < md->textures.size(); ti++) {
                                if (md->textures[ti].type == 6) {
                                    charRenderer->setTextureSlotOverride(instanceId, static_cast<uint16_t>(ti), hairTex);
                                }
                            }
                        }
                    }

                    // The head detail sheet - eyes, mouth, ears, eyelashes -
                    // which an HD humanoid model asks for as texture type 8
                    // and the stock ones have no slot for. CharSections'
                    // second texture on the skin row is where it comes from,
                    // the same as for the player. Without it these slots
                    // keep whatever the model was authored with, and one of
                    // these models was authored with the word 'Ohren' - so
                    // the face detail fell back to the body art and every
                    // NPC wore its skin colour where its eyes should be.
                    {
                        const auto& extraPath = layers.head;
                        int extraSlots = 0;
                        rendering::VkTexture* extraTex =
                            extraPath.empty() ? nullptr : charRenderer->loadTexture(extraPath);
                        if (extraTex && extraTex != whiteTex) {
                            for (size_t ti = 0; ti < md->textures.size(); ti++) {
                                if (md->textures[ti].type == 8) {
                                    charRenderer->setTextureSlotOverride(
                                        instanceId, static_cast<uint16_t>(ti), extraTex);
                                    ++extraSlots;
                                }
                            }
                        }
                        // Three things decide whether an NPC's face is right,
                        // and a wrong face looks the same whichever failed:
                        // the table having the art, the art loading, and the
                        // model having a slot to put it in.
                        if (npcHeadDetailCanaryCount_ < 8) {
                            ++npcHeadDetailCanaryCount_;
                            // The face art this NPC was given, beside the
                            // face it was asked for. CharSections is keyed
                            // on (variation, colour) and a lookup that misses
                            // does not fail - it returns another row, and
                            // another row is another face.
                            const std::string faceLower = lookupCharSection(
                                extra.raceId, extra.sexId, 1, extra.faceId, extra.skinId, 0);
                            const std::string faceUpper = lookupCharSection(
                                extra.raceId, extra.sexId, 1, extra.faceId, extra.skinId, 1);
                            LOG_DEBUG("NPC head detail: displayId=", displayId,
                                        " race=", static_cast<int>(extra.raceId),
                                        " sex=", static_cast<int>(extra.sexId),
                                        " skin=", static_cast<int>(extra.skinId),
                                        " face=", static_cast<int>(extra.faceId),
                                        " extra='", extraPath,
                                        "' loaded=", (extraTex && extraTex != whiteTex ? "yes" : "NO"),
                                        " type8 slots=", extraSlots,
                                        " of ", md->textures.size(), " textures",
                                        " | faceLower='", faceLower,
                                        "' faceUpper='", faceUpper, "'");
                        }
                    }

                    // Look up skin texture (section 0) for per-instance skin color.
                    // Skip when the NPC has a baked texture or composited equipment -
                    // those already encode armor over skin and must not be replaced.
                    if (!layers.skin.empty()) {
                        if (auto* skinTex = charRenderer->loadTexture(layers.skin)) {
                            for (size_t ti = 0; ti < md->textures.size(); ++ti) {
                                const uint32_t tt = md->textures[ti].type;
                                if (tt == 1 || tt == 11) {
                                    charRenderer->setTextureSlotOverride(instanceId, static_cast<uint16_t>(ti), skinTex);
                                }
                            }
                        }
                    }
            }
        }
    }
}

void EntitySpawner::applyCreatureDisplayTextures(uint32_t displayId, uint32_t modelId,
                                                 const CreatureDisplayData& dispData) {
    auto* charRenderer = renderer_->getCharacterRenderer();
    if (!charRenderer) return;
    auto texStart = std::chrono::steady_clock::now();
    displayIdTexturesApplied_.insert(displayId);

    // Creature skin names are relative to the model's own directory, so the
    // path is asked for here rather than passed in - the caller had it only
    // because it needed it for something else.
    const std::string m2Path = getModelPathForDisplayId(displayId);
    std::string modelDir;
    const size_t lastSlash = m2Path.find_last_of("\\/");
    if (lastSlash != std::string::npos) {
        modelDir = m2Path.substr(0, lastSlash + 1);
    }

    LOG_DEBUG("DisplayId ", displayId, " skins: '", dispData.skin1, "', '", dispData.skin2, "', '", dispData.skin3,
              "' extraDisplayId=", dispData.extraDisplayId);

    // Get model data from CharacterRenderer for texture iteration
    const auto* modelData = charRenderer->getModelData(modelId);
    if (!modelData) {
        LOG_WARNING("Model data not found for modelId ", modelId);
    }

    // Log texture types in the model
    if (modelData) {
    for (size_t ti = 0; ti < modelData->textures.size(); ti++) {
        LOG_DEBUG("  Model texture ", ti, ": type=", modelData->textures[ti].type, " filename='", modelData->textures[ti].filename, "'");
    }
    }

    // Check if this is a humanoid NPC with extra display info
    bool hasHumanoidTexture = false;
    if (dispData.extraDisplayId != 0) {
        auto itExtra = humanoidExtraMap_.find(dispData.extraDisplayId);
        if (itExtra != humanoidExtraMap_.end()) {
            const auto& extra = itExtra->second;
            LOG_DEBUG("  Found humanoid extra: raceId=", static_cast<int>(extra.raceId), " sexId=", static_cast<int>(extra.sexId),
                      " hairStyle=", static_cast<int>(extra.hairStyleId), " hairColor=", static_cast<int>(extra.hairColorId),
                      " bakeName='", extra.bakeName, "'");

            // Collect model texture slot info (type 1 = skin, type 6 = hair)
            std::vector<uint32_t> skinSlots, hairSlots;
            // Is this one of the replacement character models, rather than a
            // model the game shipped? The baked NPC textures were composited
            // for the shipped ones and are not interchangeable.
            //
            // Told by size, because size separates them cleanly and nothing
            // else does. The twenty character models the game ships run from
            // 3078 vertices to 8737; the twenty replacements run from 15051
            // to 87569. There is no overlap and the gap is wide.
            //
            // A Skin Extra slot was tried as the marker first and is not
            // one: only twelve of the twenty replacements carry it, and the
            // eight without - human male, dwarf, undead male, gnome, troll
            // male, draenei female - were exactly the ones left wrong.
            constexpr size_t kShippedCharacterVertexCeiling = 12000;
            const bool isHdCharacterModel =
                modelData && modelData->vertices.size() > kShippedCharacterVertexCeiling;
            if (modelData) {
                for (size_t ti = 0; ti < modelData->textures.size(); ti++) {
                    uint32_t texType = modelData->textures[ti].type;
                    if (texType == 1 || texType == 11 || texType == 12 || texType == 13)
                        skinSlots.push_back(static_cast<uint32_t>(ti));
                    if (texType == 6)
                        hairSlots.push_back(static_cast<uint32_t>(ti));
                }
            }

            // Copy extra data for the async task (avoid dangling reference)
            HumanoidDisplayExtra extraCopy = extra;

            // Launch async task: ALL DBC lookups, path resolution, and BLP pre-decode
            // happen on a background thread. Only GPU texture upload runs on main thread
            // (in processAsyncNpcCompositeResults).
            auto* am = assetManager_;
            AsyncNpcCompositeLoad load;
            load.future = std::async(std::launch::async,
                [am, extraCopy, skinSlots = std::move(skinSlots),
                 hairSlots = std::move(hairSlots), modelId, displayId, isHdCharacterModel]() mutable -> PreparedNpcComposite {
                    PreparedNpcComposite result;
                    DeferredNpcComposite& def = result.info;
                    def.modelId = modelId;
                    def.displayId = displayId;
                    def.skinTextureSlots = std::move(skinSlots);
                    def.hairTextureSlots = std::move(hairSlots);

                    std::vector<std::string> allPaths;  // paths to pre-decode

                    // --- Baked skin texture ---
                    //
                    // A bake is one image with the skin, the face and the
                    // armour already composited into it, made for a
                    // particular model. Taking it means CharSections is
                    // never read at all - which is the whole difference
                    // between this path and the portrait's, and why a
                    // portrait's face is right where the same NPC's is not.
                    //
                    // It is only right for the model it was baked for. These
                    // displays now point at the HD character models, whose
                    // faces the bakes know nothing about, so those composite
                    // from the table instead - the same way the portrait
                    // always has.
                    //
                    // Unless the bake itself was made for them: the HD client
                    // builds ship their own, named ..._HD.blp, and rewrite
                    // BakeName to match. Compositing those NPCs from the item
                    // regions instead paints the old armour pieces onto a
                    // layout they were not drawn for.
                    auto bakeIsForHdModel = [](const std::string& name) {
                        static constexpr std::string_view kSuffix = "_hd.blp";
                        if (name.size() < kSuffix.size()) return false;
                        return std::equal(kSuffix.begin(), kSuffix.end(), name.end() - kSuffix.size(),
                                          [](char want, char got) {
                                              return want == static_cast<char>(std::tolower(
                                                  static_cast<unsigned char>(got)));
                                          });
                    };
                    //
                    // Or the bake is laid out for a later model: twice as wide
                    // as it is tall, where every bake made for a model this
                    // game shipped is square. That is the replacement models'
                    // own art - a Kul Tiran Catherine Leland's dress, 174
                    // Vrykul - and the item regions, drawn for the square
                    // layout, land on bare skin there.
                    auto bakeHasLaterLayout = [am](const std::string& path) {
                        const auto blp = am->readFileOptional(path);
                        if (blp.size() < 20 || std::memcmp(blp.data(), "BLP2", 4) != 0) return false;
                        uint32_t w = 0, h = 0;
                        std::memcpy(&w, blp.data() + 12, 4);
                        std::memcpy(&h, blp.data() + 16, 4);
                        return h != 0 && w == 2 * h;
                    };
                    const std::string bakePath = extraCopy.bakeName.empty()
                        ? std::string() : "Textures\\BakedNpcTextures\\" + extraCopy.bakeName;
                    if (!bakePath.empty() &&
                        (!isHdCharacterModel || bakeIsForHdModel(extraCopy.bakeName) ||
                         bakeHasLaterLayout(bakePath))) {
                        def.bakedSkinPath = bakePath;
                        def.hasBakedSkin = true;
                        allPaths.push_back(def.bakedSkinPath);
                    }

                    // --- CharSections fallback (skin/face/underwear) ---
                    if (!def.hasBakedSkin) {
                        auto csDbc = am->loadDBC("CharSections.dbc");
                        if (csDbc) {
                            const auto* csL = pipeline::getActiveDBCLayout()
                                ? pipeline::getActiveDBCLayout()->getLayout("CharSections") : nullptr;
                            auto csF = pipeline::detectCharSectionsFields(csDbc.get(), csL);
                            uint32_t npcRace = static_cast<uint32_t>(extraCopy.raceId);
                            uint32_t npcSex = static_cast<uint32_t>(extraCopy.sexId);
                            uint32_t npcSkin = static_cast<uint32_t>(extraCopy.skinId);
                            uint32_t npcFace = static_cast<uint32_t>(extraCopy.faceId);
                            std::string npcFaceLower, npcFaceUpper;
                            std::vector<std::string> npcUnderwear;

                            // The one reader, in pipeline/char_sections.hpp.
                            //
                            // This copy had no fallback for a face the
                            // table does not carry, and no reading of the
                            // skin row's second texture. Both come with the
                            // conversion; the second is what an HD model
                            // draws its ears and eyelashes from.
                            pipeline::CharacterAppearance who;
                            who.raceId = npcRace;
                            who.sexId = npcSex;
                            who.skinId = static_cast<uint8_t>(npcSkin);
                            who.faceId = static_cast<uint8_t>(npcFace);
                            who.hairStyleId = extraCopy.hairStyleId;
                            who.hairColorId = extraCopy.hairColorId;

                            const auto sections = pipeline::resolveCharacterSections(
                                csDbc.get(), csF, who,
                                [](const std::string& path, void* ctx) {
                                    return static_cast<pipeline::AssetManager*>(ctx)->fileExists(path);
                                },
                                am);

                            def.basePath = sections.bodySkin;
                            npcFaceLower = sections.faceLower;
                            npcFaceUpper = sections.faceUpper;
                            npcUnderwear = sections.underwear;

                            if (!def.basePath.empty()) {
                                allPaths.push_back(def.basePath);
                                if (!npcFaceLower.empty()) { def.overlayPaths.push_back(npcFaceLower); allPaths.push_back(npcFaceLower); }
                                if (!npcFaceUpper.empty()) { def.overlayPaths.push_back(npcFaceUpper); allPaths.push_back(npcFaceUpper); }
                                for (const auto& uw : npcUnderwear) { def.overlayPaths.push_back(uw); allPaths.push_back(uw); }
                            }
                        }
                    }

                    // --- Equipment region layers (ItemDisplayInfo DBC) ---
                    auto idiDbc = am->loadDBC("ItemDisplayInfo.dbc");
                    if (idiDbc) {
                        const auto* idiL = pipeline::getActiveDBCLayout()
                            ? pipeline::getActiveDBCLayout()->getLayout("ItemDisplayInfo") : nullptr;
                        uint32_t texRegionFields[8];
                        pipeline::getItemDisplayInfoTextureFields(*idiDbc, idiL, texRegionFields);
                        const bool npcIsFemale = (extraCopy.sexId == 1);
                        const bool npcHasArmArmor = (extraCopy.equipDisplayId[7] != 0 || extraCopy.equipDisplayId[8] != 0);

                        // Which regions of the skin atlas a piece of equipment paints.
                        //
                        // ItemDisplayInfo already answers that: a row names a
                        // texture for each region the item covers and leaves
                        // the rest empty. It is why the player path reads all
                        // eight and filters nothing at all - see the loop in
                        // entity_spawner_player.cpp, which the same items go
                        // through when a player wears them.
                        //
                        // The list here was narrower and dropped texture the
                        // items do name: across a 3.3.5 install's NPC displays,
                        // every belt's LegUpper (12790 of them), every boot's
                        // LegLower (10597), every glove's ArmLower (7908) and
                        // every bracer's ArmLower (3814). The bracers are where
                        // it was noticed - forearms wearing nothing on an NPC
                        // whose CreatureDisplayInfoExtra names a bracer and
                        // whose bracer names a texture.
                        //
                        // Helm, shoulder and cape stay out. Those are geometry
                        // rather than skin, they name no regions to begin with,
                        // and a helm painting a face would be worse than a helm
                        // that does not paint at all.
                        auto regionAllowedForNpcSlot = [](int eqSlot, int region) -> bool {
                            (void)region;
                            switch (eqSlot) {
                                case 0: case 1: case 10: return false;
                                default: return true;
                            }
                        };

                        for (int eqSlot = 0; eqSlot < 11; eqSlot++) {
                            uint32_t did = extraCopy.equipDisplayId[eqSlot];
                            if (did == 0) continue;
                            int32_t recIdx = idiDbc->findRecordById(did);
                            if (recIdx < 0) continue;

                            for (int region = 0; region < 8; region++) {
                                if (!regionAllowedForNpcSlot(eqSlot, region)) continue;
                                if (eqSlot == 2 && !npcHasArmArmor && !(region == 3 || region == 4)) continue;
                                std::string texName = idiDbc->getString(
                                    static_cast<uint32_t>(recIdx), texRegionFields[region]);
                                if (texName.empty()) continue;

                                std::string fullPath = pipeline::resolveItemRegionTexture(
                                    *am, region, texName, npcIsFemale);
                                if (fullPath.empty()) continue;

                                def.regionLayers.emplace_back(region, fullPath);
                                allPaths.push_back(fullPath);
                            }
                        }
                    }

                    // Determine compositing mode
                    if (!def.basePath.empty()) {
                        bool needsComposite = !def.overlayPaths.empty() || !def.regionLayers.empty();
                        if (needsComposite && !def.skinTextureSlots.empty()) {
                            def.hasComposite = true;
                        } else if (!def.skinTextureSlots.empty()) {
                            def.hasSimpleSkin = true;
                        }
                    }

                    // --- Hair texture from CharSections ---
                    // The one reader again, rather than a sixth scan of the
                    // table written out by hand. Only the hair is wanted here.
                    {
                        auto csDbc = am->loadDBC("CharSections.dbc");
                        if (csDbc) {
                            const auto* csL = pipeline::getActiveDBCLayout()
                                ? pipeline::getActiveDBCLayout()->getLayout("CharSections") : nullptr;
                            const auto csF = pipeline::detectCharSectionsFields(csDbc.get(), csL);
                            pipeline::CharacterAppearance who;
                            who.raceId = extraCopy.raceId;
                            who.sexId = extraCopy.sexId;
                            who.skinId = extraCopy.skinId;
                            who.faceId = extraCopy.faceId;
                            who.hairStyleId = extraCopy.hairStyleId;
                            who.hairColorId = extraCopy.hairColorId;
                            def.hairTexturePath =
                                pipeline::resolveCharacterSections(csDbc.get(), csF, who).hair;

                            if (!def.hairTexturePath.empty()) {
                                allPaths.push_back(def.hairTexturePath);
                            } else if (def.hasBakedSkin && !def.hairTextureSlots.empty()) {
                                def.useBakedForHair = true;
                                // bakedSkinPath already in allPaths
                            }
                        }
                    }

                    // --- Pre-decode all BLP textures on this background thread ---
                    for (const auto& path : allPaths) {
                        std::string key = path;
                        std::replace(key.begin(), key.end(), '/', '\\');
                        std::transform(key.begin(), key.end(), key.begin(),
                                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                        if (result.predecodedTextures.count(key)) continue;
                        auto blp = am->loadTexture(key);
                        if (blp.isValid()) {
                            result.predecodedTextures[key] = std::move(blp);
                        }
                    }

                    return result;
                });
            asyncNpcCompositeLoads_.push_back(std::move(load));
            hasHumanoidTexture = true;  // skip non-humanoid skin block
        } else {
            LOG_WARNING("  extraDisplayId ", dispData.extraDisplayId, " not found in humanoidExtraMap");
        }
    }

    // Apply creature skin textures (for non-humanoid creatures)
    if (!hasHumanoidTexture && modelData) {
        auto resolveCreatureSkinPath = [&](const std::string& skinField) -> std::string {
            if (skinField.empty()) return "";

            std::string raw = skinField;
            std::replace(raw.begin(), raw.end(), '/', '\\');
            auto isSpace = [](unsigned char c) { return std::isspace(c) != 0; };
            raw.erase(raw.begin(), std::find_if(raw.begin(), raw.end(), [&](unsigned char c) { return !isSpace(c); }));
            raw.erase(std::find_if(raw.rbegin(), raw.rend(), [&](unsigned char c) { return !isSpace(c); }).base(), raw.end());
            if (raw.empty()) return "";

            auto hasBlpExt = [](const std::string& p) {
                if (p.size() < 4) return false;
                std::string ext = p.substr(p.size() - 4);
                std::transform(ext.begin(), ext.end(), ext.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                return ext == ".blp";
            };
            auto addCandidate = [](std::vector<std::string>& out, const std::string& p) {
                if (p.empty()) return;
                if (std::find(out.begin(), out.end(), p) == out.end()) out.push_back(p);
            };

            std::vector<std::string> candidates;
            const bool hasDir = (raw.find('\\') != std::string::npos || raw.find('/') != std::string::npos);
            const bool hasExt = hasBlpExt(raw);

            if (hasDir) {
                addCandidate(candidates, raw);
                if (!hasExt) addCandidate(candidates, raw + ".blp");
            } else {
                addCandidate(candidates, modelDir + raw);
                if (!hasExt) addCandidate(candidates, modelDir + raw + ".blp");
                addCandidate(candidates, raw);
                if (!hasExt) addCandidate(candidates, raw + ".blp");
            }

            for (const auto& c : candidates) {
                if (assetManager_->fileExists(c)) return c;
            }
            return "";
        };

        for (size_t ti = 0; ti < modelData->textures.size(); ti++) {
            const auto& tex = modelData->textures[ti];
            std::string skinPath;

            // Creature skin types: 11 = skin1, 12 = skin2, 13 = skin3
            if (tex.type == 11 && !dispData.skin1.empty()) {
                skinPath = resolveCreatureSkinPath(dispData.skin1);
            } else if (tex.type == 12 && !dispData.skin2.empty()) {
                skinPath = resolveCreatureSkinPath(dispData.skin2);
            } else if (tex.type == 13 && !dispData.skin3.empty()) {
                skinPath = resolveCreatureSkinPath(dispData.skin3);
            }

            if (!skinPath.empty()) {
                rendering::VkTexture* skinTex = charRenderer->loadTexture(skinPath);
                if (skinTex) {
                    charRenderer->setModelTexture(modelId, static_cast<uint32_t>(ti), skinTex);
                    LOG_DEBUG("Applied creature skin texture: ", skinPath, " to slot ", ti);
                } else {
                    // The row named a skin, the path was built, and the file
                    // behind it did not load. Said nothing before: the slot
                    // kept whatever it had and the creature drew wrong with
                    // no line anywhere saying which texture had not arrived.
                    LOG_WARNING("Creature skin did not load for displayId ", displayId,
                                " slot ", ti, " type ", tex.type, ": ", skinPath);
                }
            } else if ((tex.type == 11 && !dispData.skin1.empty()) ||
                       (tex.type == 12 && !dispData.skin2.empty()) ||
                       (tex.type == 13 && !dispData.skin3.empty())) {
                LOG_WARNING("Creature skin texture not found for displayId ", displayId,
                            " slot ", ti, " type ", tex.type,
                            " (skin fields: '", dispData.skin1, "', '",
                            dispData.skin2, "', '", dispData.skin3, "')");
            }
        }
    }

    {
        auto texEnd = std::chrono::steady_clock::now();
        float texMs = std::chrono::duration<float, std::milli>(texEnd - texStart).count();
        if (texMs > 50.0f) {
            LOG_WARNING("spawnCreature texture setup took ", texMs, "ms displayId=", displayId,
                        " extra=", dispData.extraDisplayId);
        }
    }
}

float EntitySpawner::creatureModelScale(uint32_t displayId) const {
    auto disp = displayDataMap_.find(displayId);
    if (disp == displayDataMap_.end()) return 1.0f;
    auto it = modelIdToScale_.find(disp->second.modelId);
    return it != modelIdToScale_.end() ? it->second : 1.0f;
}

float EntitySpawner::creatureDisplayScale(uint32_t displayId) const {
    auto it = displayDataMap_.find(displayId);
    return it != displayDataMap_.end() ? it->second.displayScale : 1.0f;
}

void EntitySpawner::spawnOnlineCreature(uint64_t guid, uint32_t displayId, float x, float y, float z, float orientation, float scale) {
    if (!renderer_ || !renderer_->getCharacterRenderer() || !assetManager_) return;

    // Skip if lookups not yet built (asset manager not ready)
    if (!creatureLookupsBuilt_) return;

    // Skip if already spawned
    if (creatureInstances_.count(guid)) return;
    if (nonRenderableCreatureDisplayIds_.count(displayId)) {
        creaturePermanentFailureGuids_.insert(guid);
        return;
    }

    static const bool profile = envFlagEnabled("WOWEE_FRAME_PROFILE", false);
    using Clock = std::chrono::steady_clock;
    auto started = profile ? Clock::now() : Clock::time_point{};
    auto mark = [&](const char* stage) {
        if (!profile) return;
        const auto now = Clock::now();
        const double ms = std::chrono::duration<double, std::milli>(now - started).count();
        if (ms >= 2.0) {
            LOG_WARNING("NPC spawn ", stage, " took ", ms, "ms displayId=", displayId);
        }
        started = now;
    };

    // Get model path from displayId
    std::string m2Path = getModelPathForDisplayId(displayId);
    if (m2Path.empty()) {
        nonRenderableCreatureDisplayIds_.insert(displayId);
        creaturePermanentFailureGuids_.insert(guid);
        return;
    }
    {
        // Intentionally invisible helper creatures should not consume retry budget.
        std::string lowerPath = m2Path;
        std::transform(lowerPath.begin(), lowerPath.end(), lowerPath.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (rendering::isHelperCreatureModel(lowerPath)) {
            nonRenderableCreatureDisplayIds_.insert(displayId);
            creaturePermanentFailureGuids_.insert(guid);
            return;
        }
    }

    auto* charRenderer = renderer_->getCharacterRenderer();

    // The model must already be in the cache: callers spawn only once the async load
    // has published it. Reading and parsing the M2 here instead would put file I/O on
    // the main thread mid-frame, so treat a miss as "not ready" and let the caller
    // re-queue the spawn through the async path.
    auto cacheIt = displayIdModelCache_.find(displayId);
    if (cacheIt == displayIdModelCache_.end()) {
        LOG_WARNING("spawnOnlineCreature: model not loaded yet for displayId=", displayId,
                    " - deferring to async load");
        return;
    }
    const uint32_t modelId = cacheIt->second;

    // What the server sent is only one of the three terms. A creature draws at
    // the model's own scale, times the size this display asks for, times the
    // per-unit scale the server sets - and only the last of those was applied,
    // so every display sharing a model came out the same size. That is one
    // model at 0.6 and at 1.5 both drawing at 1.0.
    const float dispScale = creatureDisplayScale(displayId);
    const float serverScale = scale;
    scale *= dispScale * creatureModelScale(displayId);

    // Measured: this server sends 1.0 for every creature whose display asks
    // for a size of its own, so it does not fold CreatureDisplayInfo's scale
    // into the unit field and the multiply above is the client's to make.
    // What each display actually resolves to, once per display, because the
    // three terms are in three files and only their product is visible. This
    // is how the Greater Duskbat was settled: entry 1553, display 4734, a
    // FelBat at 0.15, which is a 2.2 yard wingspan and exactly what the data
    // asks for - the size came from CreatureDisplayInfo, not from here.
    {
        static std::set<uint32_t> saidDisplay;
        if (saidDisplay.size() < 60 && saidDisplay.insert(displayId).second) {
            std::string path = "?";
            uint32_t entry = 0;
            std::string name;
            if (auto disp = displayDataMap_.find(displayId); disp != displayDataMap_.end()) {
                if (auto pi = modelIdToPath_.find(disp->second.modelId); pi != modelIdToPath_.end()) {
                    path = pi->second;
                }
            }
            if (gameHandler_) {
                if (auto e = gameHandler_->getEntityManager().getEntity(guid)) {
                    if (e->getType() == game::ObjectType::UNIT) {
                        auto u = std::static_pointer_cast<game::Unit>(e);
                        entry = u->getEntry();
                        name = u->getName();
                    }
                }
            }
            // What every creature question needs first - a bat's size, a
            // goblin's portrait, an elemental's skin and an elemental's
            // geometry each began by working out which model a creature name
            // draws. At debug: sixty displays once each is most of a session's
            // log, and WOWEE_LOG_LEVEL=debug brings it back for the question.
            LOG_DEBUG("Creature display ", displayId, " (", (name.empty() ? "?" : name),
                        ", entry ", entry, ") draws ", path,
                        " at ", scale, " (server ", serverScale,
                        " x display ", dispScale,
                        " x model ", creatureModelScale(displayId), ")");
        }
    }

    // Use the entity's latest server-authoritative position rather than the stale spawn
    // position. Movement packets (SMSG_MONSTER_MOVE) can arrive while a creature is still
    // queued in pendingCreatureSpawns_ and get silently dropped. getLatestX/Y/Z returns
    // the movement destination if the entity is mid-move, which is always up-to-date
    // regardless of distance culling (unlike getX/Y/Z which requires updateMovement).
    if (gameHandler_) {
        if (auto entity = gameHandler_->getEntityManager().getEntity(guid)) {
            x = entity->getLatestX();
            y = entity->getLatestY();
            z = entity->getLatestZ();
            orientation = entity->getOrientation();
        }
    }

    // Convert canonical → render coordinates
    glm::vec3 renderPos = core::coords::canonicalToRender(glm::vec3(x, y, z));

    // Keep authoritative server Z for online creature spawns.
    // Terrain-based lifting can incorrectly move elevated NPCs (e.g. flight masters on
    // Stormwind ramparts) to bad heights relative to WMO geometry.

    // Convert canonical WoW orientation (0=north) -> render yaw (0=west)
    float renderYaw = orientation + glm::radians(90.0f);

    mark("lookup");
    uint32_t instanceId = 0;
    {
        // Both the display and the first instance consume this worker result.
        // Detach the borrowed pointer before its storage goes away, including
        // when createInstance fails. Later spawns use the GPU texture cache.
        auto prepared = displayIdPredecodedTextures_.extract(displayId);
        NpcUpload upload(*charRenderer, renderer_->getVkContext());
        if (!prepared.empty()) charRenderer->setPredecodedBLPCache(&prepared.mapped());

        if (!displayIdTexturesApplied_.count(displayId)) {
            auto data = displayDataMap_.find(displayId);
            if (data != displayDataMap_.end()) {
                applyCreatureDisplayTextures(displayId, modelId, data->second);
            }
        }
        mark("display textures");
        instanceId = charRenderer->createInstance(modelId, renderPos,
            glm::vec3(0.0f, 0.0f, renderYaw), scale);
        if (instanceId == 0) {
            LOG_WARNING("Failed to create creature instance for guid 0x", std::hex, guid, std::dec);
            return;
        }
        mark("create instance");
        applyHumanoidInstanceOverrides(instanceId, modelId, displayId);
        mark("instance textures");
        // The cloak is a body mesh. It consumes its texture from this batch.
        normalizeHumanoidClothingGeosets(instanceId, modelId, displayId);
        mark("geosets");
    }
    mark("submit textures");

    // The helm and shoulders a humanoid NPC wears are models, not skin, and
    // CreatureDisplayInfoExtra names them as it names the rest: slots 0 and 1.
    // Nothing hung them on an NPC - every guard went bareheaded.
    {
        auto itDD = displayDataMap_.find(displayId);
        if (itDD != displayDataMap_.end() && itDD->second.extraDisplayId != 0) {
            auto itExtra = humanoidExtraMap_.find(itDD->second.extraDisplayId);
            if (itExtra != humanoidExtraMap_.end()) {
                const auto& extra = itExtra->second;
                const auto request = [&](NpcPart part, uint32_t item, uint32_t point) {
                    npcEquipment_.enqueue({part, item, extra.raceId, extra.sexId},
                                          {guid, instanceId, displayId, point});
                };
                request(NpcPart::Helm, extra.equipDisplayId[0], kAttachHelm);
                request(NpcPart::LeftShoulder, extra.equipDisplayId[1], 6);
                request(NpcPart::RightShoulder, extra.equipDisplayId[1], 5);
            }
        }
    }

    mark("request head and shoulders");

    // Try attaching NPC held weapons; if update fields are not ready yet,
    // IN_GAME retry loop will attempt again shortly.
    bool weaponsAttachedNow = tryAttachCreatureVirtualWeapons(guid, instanceId);
    mark("request held items");

    // Start the creature in the pose the server says it is already in: dead,
    // mid-emote, or newly arrived.
    playCreatureSpawnPose(guid, instanceId);

    // Track instance
    creatureInstances_[guid] = instanceId;
    // Its mount field came with its first values, before this instance: it
    // rides from the start, as a player does (see spawnOnlinePlayer).
    if (gameHandler_) {
        auto unit = std::dynamic_pointer_cast<game::Unit>(gameHandler_->getEntityManager().getEntity(guid));
        if (unit) {
            // Apply the target before the first draw, including replacements
            // with an existing GUID. The periodic scan only handles changes.
            const bool stealth = unit->hasCreepVisibility();
            creatureWasStealthed_[guid] = stealth;
            if (stealth) charRenderer->setInstanceOpacity(instanceId, kDetectedStealthOpacity);
            if (unit->getMountDisplayId() != 0) setRemotePlayerMountDisplayId(guid, unit->getMountDisplayId());
        }
    }
    mark("pose and mount");
    creatureModelIds_[guid] = modelId;
    creatureDisplayIds_[guid] = displayId;
    creatureRenderPosCache_[guid] = renderPos;
    if (weaponsAttachedNow) {
        creatureWeaponsAttached_.insert(guid);
        creatureWeaponAttachAttempts_.erase(guid);
    } else {
        creatureWeaponsAttached_.erase(guid);
        creatureWeaponAttachAttempts_[guid] = 1;
    }
    LOG_DEBUG("Spawned creature: guid=0x", std::hex, guid, std::dec,
             " displayId=", displayId, " at (", x, ", ", y, ", ", z, ")");
}

} // namespace core
} // namespace wowee
