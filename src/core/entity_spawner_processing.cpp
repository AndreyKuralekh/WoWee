#include "core/entity_spawner.hpp"
#include "core/npc_instance_textures.hpp"
#include "core/env_flag.hpp"
#include "core/thread_pool.hpp"

#include <set>
#include "rendering/m2_model_classifier.hpp"
#include "game/transport_path_repository.hpp"
#include "core/coordinates.hpp"
#include "core/logger.hpp"
#include "rendering/renderer.hpp"
#include "rendering/camera_controller.hpp"
#include "rendering/animation_controller.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/character_renderer.hpp"
#include "rendering/wmo_renderer.hpp"
#include "rendering/wmo_texture_preload.hpp"
#include "rendering/m2_renderer.hpp"
#include "audio/npc_voice_manager.hpp"
#include "pipeline/m2_loader.hpp"
#include "pipeline/wmo_loader.hpp"
#include "pipeline/wmo_group_path.hpp"
#include "rendering/animation/animation_ids.hpp"
#include "pipeline/dbc_loader.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/dbc_layout.hpp"
#include "pipeline/m2_asset_loader.hpp"
#include "pipeline/item_textures.hpp"
#include "game/game_handler.hpp"
#include "game/game_services.hpp"
#include "game/game_utils.hpp"
#include "game/transport_manager.hpp"

#include <cmath>
#include <algorithm>
#include <cctype>
#include <sstream>
#include <cstring>
#include <limits>

namespace wowee {
namespace core {

void EntitySpawner::processAsyncCreatureResults(bool unlimited) {
    // Check completed async model loads and finalize on main thread (GPU upload + instance creation).
    // Limit GPU model uploads per tick to avoid long main-thread stalls that can starve socket updates.
    // Even in unlimited mode (load screen), keep a small cap and budget to prevent multi-second stalls.
    static constexpr int kMaxModelUploadsPerTick = 1;
    static constexpr int kMaxModelUploadsPerTickWarmup = 1;
    static constexpr float kFinalizeBudgetMs = 2.0f;
    static constexpr float kFinalizeBudgetWarmupMs = 2.0f;
    const int maxUploadsThisTick = unlimited ? kMaxModelUploadsPerTickWarmup : kMaxModelUploadsPerTick;
    const float budgetMs = unlimited ? kFinalizeBudgetWarmupMs : kFinalizeBudgetMs;
    const auto tickStart = std::chrono::steady_clock::now();
    int modelUploads = 0;

    for (auto it = asyncCreatureLoads_.begin(); it != asyncCreatureLoads_.end(); ) {
        if (std::chrono::duration<float, std::milli>(
                std::chrono::steady_clock::now() - tickStart).count() >= budgetMs) {
            break;
        }

        if (!it->future.valid() ||
            it->future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
            ++it;
            continue;
        }

        auto result = it->future.get();
        it = asyncCreatureLoads_.erase(it);
        asyncCreatureDisplayLoads_.erase(result.displayId);

        auto requested = requestedCreatureDisplayIds_.find(result.guid);
        if (requested == requestedCreatureDisplayIds_.end() ||
            requested->second != result.displayId) {
            // A VALUES update changed the display while this model was loading.
            // The replacement request is already queued; never instantiate stale
            // geometry (notably the lumberjack's log-carrying model while chopping).
            // Release the pending marker unless a replacement queue entry still
            // holds it - a stranded marker blocks the resync sweep forever.
            erasePendingGuidIfUnqueued(result.guid);
            continue;
        }

        // Failures and cache hits need no GPU work - process them even when the
        // upload budget is exhausted. Previously the budget check was above this
        // point, blocking ALL ready futures (including zero-cost ones) after a
        // single upload, which throttled creature spawn throughput during world load.
        if (result.permanent_failure) {
            nonRenderableCreatureDisplayIds_.insert(result.displayId);
            creaturePermanentFailureGuids_.insert(result.guid);
            pendingCreatureSpawnGuids_.erase(result.guid);
            creatureSpawnRetryDeadlines_.erase(result.guid);
            continue;
        }
        if (!result.valid || !result.model) {
            pendingCreatureSpawnGuids_.erase(result.guid);
            creatureSpawnRetryDeadlines_.erase(result.guid);
            continue;
        }

        // Another async result may have already uploaded this displayId while this
        // task was still running; in that case, skip duplicate GPU upload.
        if (displayIdModelCache_.find(result.displayId) != displayIdModelCache_.end()) {
            pendingCreatureSpawnGuids_.erase(result.guid);
            creatureSpawnRetryDeadlines_.erase(result.guid);
            if (!creatureInstances_.count(result.guid) &&
                !creaturePermanentFailureGuids_.count(result.guid)) {
                PendingCreatureSpawn s{};
                s.guid = result.guid;
                s.displayId = result.displayId;
                s.x = result.x;
                s.y = result.y;
                s.z = result.z;
                s.orientation = result.orientation;
                s.scale = result.scale;
                pendingCreatureSpawns_.push_back(s);
                pendingCreatureSpawnGuids_.insert(result.guid);
            }
            continue;
        }

        // Only actual GPU uploads count toward the per-tick budget.
        if (modelUploads >= maxUploadsThisTick) {
            // Re-queue this result - it needs a GPU upload but we're at budget.
            // Push a new pending spawn so it's retried next frame.
            pendingCreatureSpawnGuids_.erase(result.guid);
            creatureSpawnRetryDeadlines_.erase(result.guid);
            PendingCreatureSpawn s{};
            s.guid = result.guid;
            s.displayId = result.displayId;
            s.x = result.x; s.y = result.y; s.z = result.z;
            s.orientation = result.orientation;
            s.scale = result.scale;
            pendingCreatureSpawns_.push_back(s);
            pendingCreatureSpawnGuids_.insert(result.guid);
            continue;
        }

        // Model parsed on background thread - upload to GPU on main thread.
        auto* charRenderer = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
        if (!charRenderer) {
            pendingCreatureSpawnGuids_.erase(result.guid);
            continue;
        }

        // Count upload attempts toward the frame budget even if upload fails.
        // Otherwise repeated failures can consume an unbounded amount of frame time.
        modelUploads++;

        // Upload model to GPU (must happen on main thread)
        // Use pre-decoded BLP cache to skip main-thread texture decode
        auto uploadStart = std::chrono::steady_clock::now();
        charRenderer->setPredecodedBLPCache(&result.predecodedTextures);
        if (!charRenderer->loadModel(std::move(*result.model), result.modelId)) {
            charRenderer->setPredecodedBLPCache(nullptr);
            nonRenderableCreatureDisplayIds_.insert(result.displayId);
            creaturePermanentFailureGuids_.insert(result.guid);
            pendingCreatureSpawnGuids_.erase(result.guid);
            creatureSpawnRetryDeadlines_.erase(result.guid);
            continue;
        }
        charRenderer->setPredecodedBLPCache(nullptr);
        {
            auto uploadEnd = std::chrono::steady_clock::now();
            float uploadMs = std::chrono::duration<float, std::milli>(uploadEnd - uploadStart).count();
            if (uploadMs > 100.0f) {
                LOG_WARNING("charRenderer->loadModel took ", uploadMs, "ms displayId=", result.displayId,
                            " preDecoded=", result.predecodedTextures.size());
            }
        }
        // Save remaining pre-decoded textures (display skins) for spawnOnlineCreature
        if (!result.predecodedTextures.empty()) {
            displayIdPredecodedTextures_[result.displayId] = std::move(result.predecodedTextures);
        }
        displayIdModelCache_[result.displayId] = result.modelId;
        pendingCreatureSpawnGuids_.erase(result.guid);
        creatureSpawnRetryDeadlines_.erase(result.guid);

        // Re-queue as a normal pending spawn - model is now cached, so sync spawn is fast
        // (only creates instance + applies textures, no file I/O).
        if (!creatureInstances_.count(result.guid) &&
            !creaturePermanentFailureGuids_.count(result.guid)) {
            PendingCreatureSpawn s{};
            s.guid = result.guid;
            s.displayId = result.displayId;
            s.x = result.x;
            s.y = result.y;
            s.z = result.z;
            s.orientation = result.orientation;
            s.scale = result.scale;
            pendingCreatureSpawns_.push_back(s);
            pendingCreatureSpawnGuids_.insert(result.guid);
        }
    }
}

void EntitySpawner::processAsyncNpcCompositeResults(bool unlimited) {
    // Every texture this loop loads or composites goes through immediateSubmit,
    // which submits and then blocks on a fence - unless a batch is open, in
    // which case it records and returns. loadModel and processPendingNormalMaps
    // already open one; this path did not, so each texture was a full GPU
    // round-trip and one NPC's skin was dozens of them back to back.
    //
    // That is what the 2 ms budget could not catch: it gates whether a new item
    // starts and cannot interrupt one already running. The stage was measured at
    // 406-675 ms against a 2 ms budget, and the device was lost inside one of
    // these waits.
    auto* batchCtx = renderer_ ? renderer_->getVkContext() : nullptr;
    if (batchCtx) batchCtx->beginUploadBatch();
    struct BatchGuard {
        rendering::VkContext* ctx;
        ~BatchGuard() { if (ctx) ctx->endUploadBatchSync(); }
    } batchGuard{batchCtx};

    auto* charRenderer = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
    if (!charRenderer) return;

    // Budget: 2ms per frame to avoid stalling when many NPCs complete skin compositing
    // simultaneously. In unlimited mode (load screen), process everything without cap.
    static constexpr float kCompositeBudgetMs = 2.0f;
    auto startTime = std::chrono::steady_clock::now();

    for (auto it = asyncNpcCompositeLoads_.begin(); it != asyncNpcCompositeLoads_.end(); ) {
        if (!unlimited) {
            float elapsed = std::chrono::duration<float, std::milli>(
                std::chrono::steady_clock::now() - startTime).count();
            if (elapsed >= kCompositeBudgetMs) break;
        }
        if (!it->future.valid() ||
            it->future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
            ++it;
            continue;
        }
        auto result = it->future.get();
        it = asyncNpcCompositeLoads_.erase(it);

        const auto& info = result.info;

        // Set pre-decoded cache so texture loads skip synchronous BLP decode
        charRenderer->setPredecodedBLPCache(&result.predecodedTextures);

        // --- Apply skin to type-1 slots ---
        rendering::VkTexture* skinTex = nullptr;

        if (info.hasBakedSkin) {
            // Baked skin: load from pre-decoded cache
            skinTex = charRenderer->loadTexture(info.bakedSkinPath);
        }

        if (info.hasComposite) {
            // Composite with face/underwear/equipment regions on top of base skin
            rendering::VkTexture* compositeTex = nullptr;
            if (!info.regionLayers.empty()) {
                compositeTex = charRenderer->compositeWithRegions(info.basePath,
                    info.overlayPaths, info.regionLayers);
            } else if (!info.overlayPaths.empty()) {
                std::vector<std::string> skinLayers;
                skinLayers.push_back(info.basePath);
                for (const auto& op : info.overlayPaths) skinLayers.push_back(op);
                compositeTex = charRenderer->compositeTextures(skinLayers);
            }
            if (compositeTex) skinTex = compositeTex;
        } else if (info.hasSimpleSkin) {
            // Simple skin: just base texture, no compositing
            auto* baseTex = charRenderer->loadTexture(info.basePath);
            if (baseTex) skinTex = baseTex;
        }

        if (skinTex) {
            for (uint32_t slot : info.skinTextureSlots) {
                charRenderer->setModelTexture(info.modelId, slot, skinTex);
            }
        }

        // --- Apply hair texture to type-6 slots ---
        if (!info.hairTexturePath.empty()) {
            rendering::VkTexture* hairTex = charRenderer->loadTexture(info.hairTexturePath);
            rendering::VkTexture* whTex = charRenderer->loadTexture("");
            if (hairTex && hairTex != whTex) {
                for (uint32_t slot : info.hairTextureSlots) {
                    charRenderer->setModelTexture(info.modelId, slot, hairTex);
                }
            }
        } else if (info.useBakedForHair && skinTex) {
            // Bald NPC: use skin/baked texture for scalp cap
            for (uint32_t slot : info.hairTextureSlots) {
                charRenderer->setModelTexture(info.modelId, slot, skinTex);
            }
        }

        charRenderer->setPredecodedBLPCache(nullptr);
    }
}

void EntitySpawner::processCreatureSpawnQueue(bool unlimited) {
    auto startTime = std::chrono::steady_clock::now();
    // Budget: max 2ms per frame for creature spawning to prevent stutter.
    // In unlimited mode (load screen), process everything without budget cap.
    static constexpr float kSpawnBudgetMs = 2.0f;

    // First, finalize any async model loads that completed on background threads.
    processAsyncCreatureResults(unlimited);
    {
        auto now = std::chrono::steady_clock::now();
        float asyncMs = std::chrono::duration<float, std::milli>(now - startTime).count();
        if (asyncMs > 100.0f) {
            LOG_WARNING("processAsyncCreatureResults took ", asyncMs, "ms");
        }
    }

    if (pendingCreatureSpawns_.empty()) return;
    if (!creatureLookupsBuilt_) {
        buildCreatureDisplayLookups();
        if (!creatureLookupsBuilt_) return;
    }

    int processed = 0;
    int asyncLaunched = 0;
    size_t rotationsLeft = pendingCreatureSpawns_.size();
    while (!pendingCreatureSpawns_.empty() &&
           (unlimited || processed < MAX_SPAWNS_PER_FRAME) &&
           rotationsLeft > 0) {
        // Check time budget every iteration (including first - async results may
        // have already consumed the budget via GPU model uploads).
        if (!unlimited) {
            auto now = std::chrono::steady_clock::now();
            float elapsedMs = std::chrono::duration<float, std::milli>(now - startTime).count();
            if (elapsedMs >= kSpawnBudgetMs) break;
        }

        PendingCreatureSpawn s = pendingCreatureSpawns_.front();
        pendingCreatureSpawns_.pop_front();

        auto requested = requestedCreatureDisplayIds_.find(s.guid);
        if (requested == requestedCreatureDisplayIds_.end() ||
            requested->second != s.displayId) {
            // Stale entry superseded by a newer display request for this guid.
            erasePendingGuidIfUnqueued(s.guid);
            continue;
        }

        if (nonRenderableCreatureDisplayIds_.count(s.displayId)) {
            pendingCreatureSpawnGuids_.erase(s.guid);
            creatureSpawnRetryDeadlines_.erase(s.guid);
            processed++;
            rotationsLeft = pendingCreatureSpawns_.size();
            continue;
        }

        const bool needsNewModel = (displayIdModelCache_.find(s.displayId) == displayIdModelCache_.end());

        // For new models: launch async load on background thread instead of blocking.
        if (needsNewModel) {
            // Keep exactly one background load per displayId. Additional spawns for
            // the same displayId stay queued and will spawn once cache is populated.
            if (asyncCreatureDisplayLoads_.count(s.displayId)) {
                pendingCreatureSpawns_.push_back(s);
                rotationsLeft--;
                continue;
            }

            const int maxAsync = unlimited ? (MAX_ASYNC_CREATURE_LOADS * 4) : MAX_ASYNC_CREATURE_LOADS;
            if (static_cast<int>(asyncCreatureLoads_.size()) + asyncLaunched >= maxAsync) {
                // Too many in-flight - defer to next frame
                pendingCreatureSpawns_.push_back(s);
                rotationsLeft--;
                continue;
            }

            std::string m2Path = getModelPathForDisplayId(s.displayId);
            if (m2Path.empty()) {
                nonRenderableCreatureDisplayIds_.insert(s.displayId);
                creaturePermanentFailureGuids_.insert(s.guid);
                pendingCreatureSpawnGuids_.erase(s.guid);
                creatureSpawnRetryDeadlines_.erase(s.guid);
                processed++;
                rotationsLeft = pendingCreatureSpawns_.size();
                continue;
            }

            // Check for invisible stalkers
            {
                std::string lowerPath = m2Path;
                std::transform(lowerPath.begin(), lowerPath.end(), lowerPath.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (rendering::isHelperCreatureModel(lowerPath)) {
                    nonRenderableCreatureDisplayIds_.insert(s.displayId);
                    creaturePermanentFailureGuids_.insert(s.guid);
                    pendingCreatureSpawnGuids_.erase(s.guid);
                    processed++;
                    rotationsLeft = pendingCreatureSpawns_.size();
                    continue;
                }
            }

            // Launch async M2 load - file I/O and parsing happen off the main thread.
            uint32_t modelId = nextCreatureModelId_++;
            auto* am = assetManager_;

            // Collect display skin texture paths for background pre-decode
            std::vector<std::string> displaySkinPaths;
            NpcInstanceTextures instanceTextures;
            uint32_t capeDisplay = 0;
            bool female = false;
            {
                auto itDD = displayDataMap_.find(s.displayId);
                if (itDD != displayDataMap_.end()) {
                    std::string modelDir;
                    size_t lastSlash = m2Path.find_last_of("\\/");
                    if (lastSlash != std::string::npos) modelDir = m2Path.substr(0, lastSlash + 1);

                    auto resolveForAsync = [&](const std::string& skinField) {
                        if (skinField.empty()) return;
                        std::string raw = skinField;
                        std::replace(raw.begin(), raw.end(), '/', '\\');
                        while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.front()))) raw.erase(raw.begin());
                        while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.back()))) raw.pop_back();
                        if (raw.empty()) return;
                        bool hasExt = raw.size() >= 4 && raw.substr(raw.size()-4) == ".blp";
                        bool hasDir = raw.find('\\') != std::string::npos;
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
                        for (const auto& c : candidates) {
                            if (am->fileExists(c)) { displaySkinPaths.push_back(c); return; }
                        }
                    };
                    // Match applyCreatureDisplayTextures. A humanoid's baked
                    // and composited layers are prepared by its own worker.
                    const auto& data = itDD->second;
                    auto extra = humanoidExtraMap_.find(data.extraDisplayId);
                    if (data.extraDisplayId && extra != humanoidExtraMap_.end()) {
                        if (!charSectionsCacheBuilt_) buildCharSectionsCache();
                        instanceTextures = npcInstanceTextures(extra->second);
                        capeDisplay = extra->second.equipDisplayId[10];
                        female = extra->second.sexId == 1;
                    } else {
                        resolveForAsync(data.skin1);
                        resolveForAsync(data.skin2);
                        resolveForAsync(data.skin3);
                    }
                }
            }

            AsyncCreatureLoad load;
            load.future = std::async(std::launch::async,
                [am, m2Path, modelId, s, capeDisplay, female, skinPaths = std::move(displaySkinPaths),
                 layers = std::move(instanceTextures)]() mutable -> PreparedCreatureModel {
                    PreparedCreatureModel result;
                    result.guid = s.guid;
                    result.displayId = s.displayId;
                    result.modelId = modelId;
                    result.x = s.x;
                    result.y = s.y;
                    result.z = s.z;
                    result.orientation = s.orientation;
                    result.scale = s.scale;

                    auto m2Data = am->readFile(m2Path);
                    if (m2Data.empty()) {
                        result.permanent_failure = true;
                        return result;
                    }

                    auto model = std::make_shared<pipeline::M2Model>(pipeline::M2Loader::load(m2Data));
                    if (model->name.empty()) model->name = m2Path;
                    if (model->vertices.empty()) {
                        LOG_WARNING("Creature model parsed to nothing: displayId=",
                                    s.displayId, " ", m2Path, " (", m2Data.size(), " bytes)");
                        result.permanent_failure = true;
                        return result;
                    }
                    // What was actually read off disk for this display, and how
                    // big it is. A path that resolves to the model wanted and a
                    // model that is drawn are two different claims, and only the
                    // second one is what is on screen.
                    {
                        std::string lower = m2Path;
                        std::transform(lower.begin(), lower.end(), lower.begin(),
                                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                        // Every humanoid NPC in the world announced itself
                        // here, which is thirty-nine lines a session saying a
                        // model loaded correctly. At debug: the log carries
                        // warnings and above, and what belongs there is what
                        // went wrong.
                        if (lower.rfind("character\\", 0) == 0) {
                            LOG_DEBUG("Humanoid NPC model loaded: displayId=", s.displayId,
                                      " ", m2Path, " vertices=", model->vertices.size(),
                                      " bones=", model->bones.size(),
                                      " submeshes=", model->batches.size());
                        }
                    }

                    // Load skin file
                    if (model->version >= 264) {
                        std::string skinPath = pipeline::skinPathForM2(m2Path);
                        auto skinData = am->readFile(skinPath);
                        if (!skinData.empty()) {
                            pipeline::M2Loader::loadSkin(skinData, *model);
                        }
                    }

                    // This runs on a background thread, so every external
                    // sequence can be loaded.
                    pipeline::loadExternalAnimations(*am, m2Path, m2Data, *model);

                    // Pre-decode model textures on background thread
                    for (const auto& tex : model->textures) {
                        if (tex.filename.empty()) continue;
                        std::string texKey = tex.filename;
                        std::replace(texKey.begin(), texKey.end(), '/', '\\');
                        std::transform(texKey.begin(), texKey.end(), texKey.begin(),
                                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                        if (result.predecodedTextures.find(texKey) != result.predecodedTextures.end()) continue;
                        auto blp = am->loadTexture(texKey);
                        if (blp.isValid()) {
                            result.predecodedTextures[texKey] = std::move(blp);
                        }
                    }

                    if (auto cape = npcCapePath(*am, capeDisplay, female); !cape.empty())
                        skinPaths.push_back(std::move(cape));
                    layers.retainModelSlots(model->textures);
                    for (auto* path : {&layers.hair, &layers.head, &layers.skin}) {
                        if (!path->empty()) skinPaths.push_back(std::move(*path));
                    }
                    // Display skins and the per-instance layers use the same cache keys.
                    for (const auto& sp : skinPaths) {
                        std::string key = sp;
                        std::replace(key.begin(), key.end(), '/', '\\');
                        std::transform(key.begin(), key.end(), key.begin(),
                                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                        if (result.predecodedTextures.count(key)) continue;
                        auto blp = am->loadTexture(key);
                        if (blp.isValid()) {
                            result.predecodedTextures[key] = std::move(blp);
                        }
                    }

                    result.model = std::move(model);
                    result.valid = true;
                    return result;
                });
            asyncCreatureLoads_.push_back(std::move(load));
            asyncCreatureDisplayLoads_.insert(s.displayId);
            asyncLaunched++;
            // Don't erase from pendingCreatureSpawnGuids_ - the async result handler will do it
            rotationsLeft = pendingCreatureSpawns_.size();
            processed++;
            continue;
        }

        // Guard the invariant spawnOnlineCreature relies on: it will not load a model
        // itself, so a cache miss here must go back through the async path rather than
        // silently dropping the creature.
        if (displayIdModelCache_.find(s.displayId) == displayIdModelCache_.end()) {
            pendingCreatureSpawns_.push_back(s);
            rotationsLeft--;
            continue;
        }

        // Equipment and GPU uploads can still take time after the model is ready.
        {
            auto spawnStart = std::chrono::steady_clock::now();
            spawnOnlineCreature(s.guid, s.displayId, s.x, s.y, s.z, s.orientation, s.scale);
            auto spawnEnd = std::chrono::steady_clock::now();
            float spawnMs = std::chrono::duration<float, std::milli>(spawnEnd - spawnStart).count();
            if (spawnMs > 100.0f) {
                LOG_WARNING("spawnOnlineCreature took ", spawnMs, "ms displayId=", s.displayId);
            }
        }
        pendingCreatureSpawnGuids_.erase(s.guid);

        // If spawn still failed, retry for a bounded wall-clock window. A frame
        // count made the timeout vary wildly with refresh rate and load stalls.
        if (!creatureInstances_.count(s.guid)) {
            if (creaturePermanentFailureGuids_.erase(s.guid) > 0) {
                creatureSpawnRetryDeadlines_.erase(s.guid);
                processed++;
                continue;
            }
            const auto now = std::chrono::steady_clock::now();
            const auto deadlineIt = creatureSpawnRetryDeadlines_.try_emplace(
                s.guid, now + CREATURE_SPAWN_RETRY_WINDOW).first;
            if (now < deadlineIt->second) {
                pendingCreatureSpawns_.push_back(s);
                pendingCreatureSpawnGuids_.insert(s.guid);
            } else {
                creatureSpawnRetryDeadlines_.erase(s.guid);
                const int used = ++creatureSpawnRetryWindowsUsed_[s.guid];
                if (used < MAX_CREATURE_SPAWN_RETRY_WINDOWS) {
                    // Another window rather than an abandonment. Nothing asks
                    // again once this queue lets go: the server does not
                    // re-send an object already in range, so the creature was
                    // simply missing from then on.
                    LOG_WARNING("Creature spawn still failing after retry window ",
                                used, " of ", MAX_CREATURE_SPAWN_RETRY_WINDOWS,
                                ": guid=0x", std::hex, s.guid, std::dec,
                                " displayId=", s.displayId, " - retrying");
                    pendingCreatureSpawns_.push_back(s);
                    pendingCreatureSpawnGuids_.insert(s.guid);
                } else {
                    creatureSpawnRetryWindowsUsed_.erase(s.guid);
                    LOG_WARNING("Dropping creature spawn after ",
                                MAX_CREATURE_SPAWN_RETRY_WINDOWS,
                                " retry windows: guid=0x",
                                std::hex, s.guid, std::dec,
                                " displayId=", s.displayId);
                }
            }
        } else {
            creatureSpawnRetryDeadlines_.erase(s.guid);
            creatureSpawnRetryWindowsUsed_.erase(s.guid);
        }
        rotationsLeft = pendingCreatureSpawns_.size();
        processed++;
    }
}

void EntitySpawner::processPlayerSpawnQueue() {
    if (pendingPlayerSpawns_.empty()) {
        playerModelLoads_.discardFinished();
        playerSkinLoads_.discardFinished();
        return;
    }
    if (!assetManager_ || !assetManager_->isInitialized()) return;

    // A cold model moves to the back so cached players can still appear.
    // Visit a request at most once per tick. One upload may exceed the
    // budget, but it should never be followed by a second one that tick.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2);
    const size_t attempts = std::min<size_t>(MAX_SPAWNS_PER_FRAME, pendingPlayerSpawns_.size());
    for (size_t i = 0; i < attempts && !pendingPlayerSpawns_.empty(); ++i) {
        if (i && std::chrono::steady_clock::now() >= deadline) break;
        const auto spawn = pendingPlayerSpawns_.front();
        pendingPlayerSpawns_.pop_front();
        const auto result = trySpawnOnlinePlayer(spawn);
        if (result == PlayerSpawnResult::Waiting) {
            pendingPlayerSpawns_.push_back(spawn);
            continue;
        }
        pendingPlayerSpawnGuids_.erase(spawn.guid);
        auto pit = pendingOnlinePlayerEquipment_.find(spawn.guid);
        if (pit != pendingOnlinePlayerEquipment_.end()) {
            if (result == PlayerSpawnResult::Spawned)
                deferredEquipmentQueue_.emplace_back(spawn.guid, pit->second);
            pendingOnlinePlayerEquipment_.erase(pit);
        }
    }
}

void EntitySpawner::prepareEquipmentTextures(pipeline::AssetManager& assets,
    const OnlinePlayerAppearanceState& st, PreparedEquipmentUpdate& result) {
    auto& images = result.predecodedTextures;
    decodePlayerImage(assets, images, st.bodySkinPath);
    for (const auto& path : st.underwearPaths) decodePlayerImage(assets, images, path);
    auto displayInfoDbc = assets.loadDBC("ItemDisplayInfo.dbc");
    if (!displayInfoDbc) return;
    const auto* idiL = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("ItemDisplayInfo") : nullptr;

    uint32_t texRegionFields[8];
    pipeline::getItemDisplayInfoTextureFields(*displayInfoDbc, idiL, texRegionFields);
    const bool isFemale = (st.genderId == 1);

    for (int s = 0; s < 19; s++) {
        uint32_t did = result.displayInfoIds[s];
        if (did == 0) continue;
        int32_t recIdx = displayInfoDbc->findRecordById(did);
        if (recIdx < 0) continue;
        for (int region = 0; region < 8; region++) {
            std::string texName = displayInfoDbc->getString(
                static_cast<uint32_t>(recIdx), texRegionFields[region]);
            if (texName.empty()) continue;
            std::string path = pipeline::resolveItemRegionTexture(
                assets, region, texName, isFemale);
            if (path.empty()) continue;
            decodePlayerImage(assets, images, path);
            result.regionLayers.emplace_back(region, std::move(path));
        }
    }
}

void EntitySpawner::processAsyncEquipmentResults() {
    for (auto it = asyncEquipmentLoads_.begin(); it != asyncEquipmentLoads_.end();) {
        if (!it->ready && it->future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
            ++it;
            continue;
        }
        auto* cr = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
        if (it->cancelled || !cr) {
            it = asyncEquipmentLoads_.erase(it);
            continue;
        }
        const bool applyBody = !it->ready;
        if (applyBody) {
            try {
                it->ready = std::make_unique<PreparedEquipmentUpdate>(it->future.get());
            } catch (const std::exception& e) {
                LOG_WARNING("Remote equipment preparation failed: ", e.what());
                it = asyncEquipmentLoads_.erase(it);
                continue;
            }
        }
        auto& result = *it->ready;
        auto player = playerInstances_.find(result.guid);
        if (player == playerInstances_.end() || player->second != result.instance) {
            it = asyncEquipmentLoads_.erase(it);
            continue;
        }

        // One composite or one GPU model per tick across all remote players.
        // Empty slots can be cleared immediately without spending an upload.
        if (applyBody) {
            cr->setPredecodedBLPCache(&result.predecodedTextures);
            setOnlinePlayerEquipment(result);
            cr->setPredecodedBLPCache(nullptr);
            result.predecodedTextures.clear();
        }
        const auto end = playerEquipmentEnd(result.parts, result.nextPart, applyBody);
        while (result.nextPart < end) {
            auto& part = result.parts[result.nextPart];
            const auto point = playerEquipmentParts[result.nextPart++].attachment;
            if (!part.model) {
                cr->detachWeapon(result.instance, point);
                continue;
            }
            cr->setPredecodedBLPCache(&part.images);
            cr->attachWeapon(result.instance, point, *part.model, nextWeaponModelId_++, part.texture);
            cr->setPredecodedBLPCache(nullptr);
            part = {};
        }
        if (result.nextPart == result.parts.size()) {
            static const bool profile = envFlagEnabled("WOWEE_FRAME_PROFILE", false);
            if (profile) LOG_INFO("Remote equipment applied instance=", result.instance);
            asyncEquipmentLoads_.erase(it);
        }
        return;
    }
}

void EntitySpawner::processDeferredEquipmentQueue() {
    processAsyncEquipmentResults();
    if (deferredEquipmentQueue_.empty() || asyncEquipmentLoads_.size() >= 2) return;
    auto [guid, equipData] = deferredEquipmentQueue_.front();
    deferredEquipmentQueue_.pop_front();
    if (!assetManager_ || !assetManager_->isInitialized() ||
        (gameHandler_ && guid && gameHandler_->getPlayerGuid() == guid)) return;
    const auto appearance = onlinePlayerAppearance_.find(guid);
    if (appearance == onlinePlayerAppearance_.end() || !playerInstances_.count(guid)) {
        pendingOnlinePlayerEquipment_[guid] = equipData;
        return;
    }
    const auto& state = appearance->second;
    if (!state.instanceId || !state.modelId || state.bodySkinPath.empty()) return;

    AsyncEquipmentLoad load;
    load.guid = guid;
    load.future = std::async(std::launch::async,
        [am = assetManager_, guid, state, equipData]() -> PreparedEquipmentUpdate {
            PreparedEquipmentUpdate result;
            result.guid = guid;
            result.instance = state.instanceId;
            result.displayInfoIds = equipData.first;
            result.inventoryTypes = equipData.second;
            prepareEquipmentTextures(*am, state, result);
            for (size_t i = 0; i < playerEquipmentParts.size(); ++i) {
                const auto& part = playerEquipmentParts[i];
                const NpcEquipmentKey key{part.part, result.displayInfoIds[part.slot],
                                          state.raceId, state.genderId};
                result.parts[i] = prepareEquipmentPart(*am, key, key.held());
            }
            return result;
        });
    asyncEquipmentLoads_.push_back(std::move(load));
}

void EntitySpawner::processAsyncGameObjectResults() {
    for (auto it = asyncGameObjectLoads_.begin(); it != asyncGameObjectLoads_.end(); ) {
        if (!it->future.valid() ||
            it->future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
            ++it;
            continue;
        }

        auto result = it->future.get();
        it = asyncGameObjectLoads_.erase(it);

        if (!result.valid || !result.isWmo || !result.wmoModel) {
            // Fallback: spawn via sync path (likely an M2 or failed WMO)
            spawnOnlineGameObject(result.guid, result.entry, result.displayId,
                                 result.x, result.y, result.z, result.orientation, result.scale);
            continue;
        }

        // WMO parsed on background thread - do GPU upload + instance creation on main thread
        auto* wmoRenderer = renderer_ ? renderer_->getWMORenderer() : nullptr;
        if (!wmoRenderer) continue;

        uint32_t modelId = 0;
        auto itCache = gameObjectDisplayIdWmoCache_.find(result.displayId);
        if (itCache == gameObjectDisplayIdWmoCache_.end()) {
            // Not uploaded yet: hand it to the incremental uploader rather than
            // pushing the whole model through here, which stalled the frame for
            // as long as 40ms on a transport. The spawn finishes in
            // finishWmoSpawn once every texture and group is up.
            PendingWmoUpload pending;
            pending.result = std::move(result);
            pending.modelId = nextGameObjectWmoModelId_++;
            pendingWmoUploads_.push_back(std::move(pending));
            continue;
        }
        modelId = itCache->second;

        finishWmoSpawn(result, modelId);
    }
}

// Creates the render instance and the transport/doodad follow-ups once a model
// is fully uploaded. Split out so both the cached path and the incremental
// uploader end the same way.
void EntitySpawner::finishWmoSpawn(const PreparedGameObjectWMO& result, uint32_t modelId) {
    auto* wmoRenderer = renderer_ ? renderer_->getWMORenderer() : nullptr;
    if (!wmoRenderer) return;

    glm::vec3 renderPos = core::coords::canonicalToRender(
        glm::vec3(result.x, result.y, result.z));
    uint32_t instanceId = wmoRenderer->createInstance(
        modelId, renderPos, glm::vec3(0.0f, 0.0f, result.orientation), result.scale);
    if (instanceId == 0) return;

    gameObjectInstances_[result.guid] = {.modelId = modelId, .instanceId = instanceId, .isWmo = true};

    // The synchronous WMO path notifies TransportManager after creating the
    // render instance. Do the same here: unique/uncached transport WMOs (notably
    // the Kraken icebreaker) otherwise become visible but remain unregistered
    // and stationary forever.
    if (gameHandler_ && gameHandler_->isTransportGuid(result.guid)) {
        gameHandler_->notifyTransportSpawned(
            result.guid, result.entry, result.displayId,
            result.x, result.y, result.z, result.orientation);
    }

    // Queue transport doodad loading if applicable
    std::string lowerPath = result.modelPath;
    std::transform(lowerPath.begin(), lowerPath.end(), lowerPath.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lowerPath.find("transport") != std::string::npos) {
        wmoRenderer->markTransportRooms(modelId);
        const auto* doodadTemplates = wmoRenderer->getDoodadTemplates(modelId);
        if (doodadTemplates && !doodadTemplates->empty()) {
            PendingTransportDoodadBatch batch;
            batch.guid = result.guid;
            batch.modelId = modelId;
            batch.instanceId = instanceId;
            batch.doodadBudget = doodadTemplates->size();
            pendingTransportDoodadBatches_.push_back(batch);
        }
    }
}

// Uploads one pending model per frame under a budget, finishing its spawn when
// the last texture and group are in.
void EntitySpawner::processPendingWmoUploads() {
    if (pendingWmoUploads_.empty()) return;
    auto* wmoRenderer = renderer_ ? renderer_->getWMORenderer() : nullptr;
    if (!wmoRenderer) { pendingWmoUploads_.clear(); return; }

    constexpr float kUploadBudgetMs = 6.0f;
    auto& pending = pendingWmoUploads_.front();

    const auto start = std::chrono::steady_clock::now();
    const auto normalCount = pending.result.normals.size();
    wmoRenderer->setPredecodedNormalMapCache(&pending.result.normals, &pending.result.variances);
    wmoRenderer->setPredecodedBLPCache(&pending.result.predecodedTextures);
    const auto status = wmoRenderer->loadModelIncremental(
        *pending.result.wmoModel, pending.modelId, kUploadBudgetMs, pending.result.groups.get());
    wmoRenderer->setPredecodedBLPCache(nullptr);
    wmoRenderer->setPredecodedNormalMapCache(nullptr, nullptr);

    static const bool profile = envFlagEnabled("WOWEE_FRAME_PROFILE", false);
    if (profile) {
        LOG_INFO("GO WMO display=", pending.result.displayId, " uploadMs=",
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(),
                 " prepareMs=", pending.result.prepareMs,
                 " normalMaps=", normalCount - pending.result.normals.size(),
                 " path=", pending.result.modelPath);
    }
    if (status == rendering::WMORenderer::ModelLoadResult::InProgress) return;

    if (status == rendering::WMORenderer::ModelLoadResult::Complete) {
        gameObjectDisplayIdWmoCache_[pending.result.displayId] = pending.modelId;
        finishWmoSpawn(pending.result, pending.modelId);
    } else {
        LOG_WARNING("Failed to load async gameobject WMO: ", pending.result.modelPath);
    }
    pendingWmoUploads_.erase(pendingWmoUploads_.begin());
}

EntitySpawner::PreparedGameObjectM2 EntitySpawner::prepareGameObjectM2(
        pipeline::AssetManager& assets, const std::string& path, bool transportPart) {
    using Clock = std::chrono::steady_clock;
    PreparedGameObjectM2 result;
    auto last = Clock::now();
    const auto elapsed = [&] {
        const auto now = Clock::now();
        const double ms = std::chrono::duration<double, std::milli>(now - last).count();
        last = now;
        return ms;
    };
    auto bytes = assets.readFile(path);
    result.readMs = elapsed();
    if (bytes.empty()) {
        LOG_WARNING("Failed to read gameobject M2: ", path);
        return result;
    }
    auto model = std::make_shared<pipeline::M2Model>(pipeline::M2Loader::load(bytes));
    // Game object collision classification uses the actual path. Ship parts
    // have no collision and keep their original animation/model identity.
    if (!transportPart || model->name.empty()) model->name = path;
    result.parseMs = elapsed();
    if (model->vertices.empty()) {
        LOG_WARNING("Failed to parse gameobject M2: ", path);
        return result;
    }
    if (model->version >= 264) {
        const auto skinPath = pipeline::skinPathForM2(path);
        const auto skin = assets.readFile(skinPath);
        result.readMs += elapsed();
        if (!skin.empty()) pipeline::M2Loader::loadSkin(skin, *model);
        else LOG_WARNING("GO skin file MISSING for WotLK M2 (no indices/batches): ", skinPath);
        result.parseMs += elapsed();
    }
    for (const auto& texture : model->textures) {
        auto key = texture.filename.substr(0, texture.filename.find('\0'));
        std::replace(key.begin(), key.end(), '/', '\\');
        std::transform(key.begin(), key.end(), key.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (key.empty() || result.textures.count(key)) continue;
        auto image = assets.loadTexture(key, true);
        if (image.isValid()) result.textures.emplace(std::move(key), std::move(image));
    }
    result.textureMs = elapsed();
    result.model = std::move(model);
    return result;
}

void EntitySpawner::processGameObjectSpawnQueue() {
    using Clock = std::chrono::steady_clock;
    static const bool profile = envFlagEnabled("WOWEE_FRAME_PROFILE", false);
    const auto startTime = Clock::now();
    const auto outOfTime = [&] { return Clock::now() - startTime >= std::chrono::milliseconds(2); };
    processAsyncGameObjectResults();
    processPendingWmoUploads();
    if (outOfTime()) return;

    // Publish one cold model together with its first instance and collision.
    // Its other instances can then use the resident model under the same budget.
    gameObjectM2Loads_.publishOne([&](auto targets, PreparedGameObjectM2 result) {
        const auto s = targets.front();
        targets.pop_front();
        const auto start = Clock::now();
        spawnOnlineGameObject(s.guid, s.entry, s.displayId, s.x, s.y, s.z, s.orientation, s.scale, &result);
        if (profile) {
            const auto now = Clock::now();
            LOG_INFO("GO M2 publish display=", s.displayId, " targets=", targets.size() + 1,
                     " mainMs=", std::chrono::duration<double, std::milli>(now - start).count(),
                     " latencyMs=", std::chrono::duration<double, std::milli>(now - s.queued).count(),
                     " spawned=", gameObjectInstances_.count(s.guid));
        }
        pendingGameObjectSpawns_.insert(pendingGameObjectSpawns_.begin(), targets.begin(), targets.end());
    });

    if (pendingGameObjectSpawns_.empty() || !renderer_ || !assetManager_) return;
    if (!gameObjectLookupsBuilt_) buildGameObjectDisplayLookups();
    if (!gameObjectLookupsBuilt_) return;
    static constexpr size_t kMaxAsyncLoads = 2;
    // Defer blocked reads but let cached props and transports pass them.
    size_t remaining = pendingGameObjectSpawns_.size();
    while (remaining-- && !outOfTime()) {
        const auto s = pendingGameObjectSpawns_.front();
        pendingGameObjectSpawns_.pop_front();

        std::string modelPath;
        if (gameHandler_ && gameHandler_->isTransportGuid(s.guid))
            modelPath = transportModelPath(s.entry, s.displayId);
        if (modelPath.empty()) modelPath = getGameObjectModelPathForDisplayId(s.displayId);

        std::string lowerPath = modelPath;
        std::transform(lowerPath.begin(), lowerPath.end(), lowerPath.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        bool isWmo = lowerPath.size() >= 4 && lowerPath.substr(lowerPath.size() - 4) == ".wmo";
        auto* wr = renderer_->getWMORenderer();
        auto wmo = gameObjectDisplayIdWmoCache_.find(s.displayId);
        if (isWmo && wr && wmo != gameObjectDisplayIdWmoCache_.end() && !wr->isModelLoaded(wmo->second))
            gameObjectDisplayIdWmoCache_.erase(wmo);
        const bool isCached = isWmo && gameObjectDisplayIdWmoCache_.count(s.displayId);

        // Leave additional ships in the spawn queue. Each keeps its own
        // transform and registration, and can be cancelled during the upload.
        if (isWmo && !isCached &&
            asyncGameObjectLoads_.size() + pendingWmoUploads_.size() < kMaxAsyncLoads &&
            !wmoDisplayPending(s.displayId, asyncGameObjectLoads_, pendingWmoUploads_)) {
            // Launch async WMO load - file I/O + parse on background thread
            auto* am = assetManager_;
            PendingGameObjectSpawn capture = s;
            std::string capturePath = modelPath;
            AsyncGameObjectLoad load;
            load.displayId = s.displayId;
            load.future = std::async(std::launch::async,
                [am, capture, capturePath, normals = wr && (wr->isNormalMappingEnabled() || wr->isPOMEnabled())]()
                    -> PreparedGameObjectWMO {
                    const auto started = Clock::now();
                    PreparedGameObjectWMO result;
                    result.guid = capture.guid;
                    result.entry = capture.entry;
                    result.displayId = capture.displayId;
                    result.x = capture.x;
                    result.y = capture.y;
                    result.z = capture.z;
                    result.orientation = capture.orientation;
                    result.scale = capture.scale;
                    result.modelPath = capturePath;
                    result.isWmo = true;

                    auto wmoData = am->readFile(capturePath);
                    if (wmoData.empty()) return result;

                    auto wmo = std::make_shared<pipeline::WMOModel>(
                        pipeline::WMOLoader::load(wmoData));

                    // Load groups
                    if (wmo->nGroups > 0) {
                        for (uint32_t gi = 0; gi < wmo->nGroups; gi++) {
                            for (const std::string& groupPath :
                                 pipeline::wmoGroupCandidates(capturePath, gi)) {
                                auto groupData = am->readFile(groupPath);
                                if (groupData.empty()) continue;
                                pipeline::WMOLoader::loadGroup(groupData, *wmo, gi);
                                break;
                            }
                        }
                    }

                    rendering::preloadWmoTextures(*am, *wmo, result.predecodedTextures,
                                                  result.normals, result.variances, normals);
                    result.groups = rendering::WMORenderer::prepareGroups(*wmo);
                    result.prepareMs = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
                    result.wmoModel = wmo;
                    result.valid = true;
                    return result;
                });
            asyncGameObjectLoads_.push_back(std::move(load));
            continue;
        }

        if (isWmo && !isCached) {
            pendingGameObjectSpawns_.push_back(s);
            continue;
        }
        if (!isWmo && !modelPath.empty() && !gameObjectDisplayIdFailedCache_.count(s.displayId)) {
            auto* mr = renderer_->getM2Renderer();
            const auto cached = gameObjectDisplayIdModelCache_.find(s.displayId);
            if (mr && (cached == gameObjectDisplayIdModelCache_.end() || !mr->hasModel(cached->second))) {
                if (!gameObjectM2Loads_.enqueue(s, modelPath, [assets = assetManager_](const auto& path) {
                        return ThreadPool::ioWorkers().submit([assets, path] {
                            return prepareGameObjectM2(*assets, path);
                        });
                    })) pendingGameObjectSpawns_.push_back(s);
                continue;
            }
        }
        spawnOnlineGameObject(s.guid, s.entry, s.displayId, s.x, s.y, s.z, s.orientation, s.scale);
    }
}

void EntitySpawner::processPendingTransportRegistrations() {
    if (pendingTransportRegistrations_.empty()) return;
    if (!gameHandler_ || !renderer_) return;

    auto* transportManager = gameHandler_->getTransportManager();
    if (!transportManager) return;

    auto startTime = std::chrono::steady_clock::now();
    static constexpr int kMaxRegistrationsPerFrame = 2;
    static constexpr float kRegistrationBudgetMs = 2.0f;
    int processed = 0;

    for (auto it = pendingTransportRegistrations_.begin();
         it != pendingTransportRegistrations_.end() && processed < kMaxRegistrationsPerFrame;) {
        float elapsedMs = std::chrono::duration<float, std::milli>(
            std::chrono::steady_clock::now() - startTime).count();
        if (elapsedMs >= kRegistrationBudgetMs) break;

        const PendingTransportRegistration pending = *it;
        auto goIt = gameObjectInstances_.find(pending.guid);
        if (goIt == gameObjectInstances_.end()) {
            // GO model spawns are budgeted per frame and often land AFTER the
            // transport registration is queued. Erasing on the first miss
            // silently raced the spawn queue and left transports (Deeprun
            // Tram cars) permanently unregistered. Retry until the instance
            // exists; give up loudly after ~30s (despawned/failed model).
            if (++it->retryFrames > 1800) {
                LOG_WARNING("Transport registration dropped: GO render instance never "
                            "spawned for GUID 0x", std::hex, pending.guid, std::dec,
                            " entry=", pending.entry, " displayId=", pending.displayId);
                it = pendingTransportRegistrations_.erase(it);
            } else {
                ++it;
            }
            continue;
        }

        if (transportManager->getTransport(pending.guid)) {
            transportManager->rebindTransportInstance(
                pending.guid, goIt->second.instanceId, !goIt->second.isWmo, pending.displayId);
            transportManager->updateServerTransport(
                pending.guid, glm::vec3(pending.x, pending.y, pending.z), pending.orientation);
            it = pendingTransportRegistrations_.erase(it);
            continue;
        }

        const uint32_t wmoInstanceId = goIt->second.instanceId;
        LOG_DEBUG("Registering server transport: GUID=0x", std::hex, pending.guid, std::dec,
                 " entry=", pending.entry, " displayId=", pending.displayId, " wmoInstance=", wmoInstanceId,
                 " pos=(", pending.x, ", ", pending.y, ", ", pending.z, ")");

        // TransportAnimation.dbc is indexed by GameObject entry.
        uint32_t pathId = pending.entry;
        const bool preferServerData = gameHandler_->hasServerTransportUpdate(pending.guid);

        bool clientAnim = transportManager->isClientSideAnimation();
        LOG_DEBUG("Transport spawn callback: clientAnimation=", clientAnim,
                 " guid=0x", std::hex, pending.guid, std::dec,
                 " entry=", pending.entry, " pathId=", pathId,
                 " preferServer=", preferServerData);

        glm::vec3 canonicalSpawnPos(pending.x, pending.y, pending.z);
        // Elevators were in this list too - 807 and 808 are Gnomeregan's
        // lifts, 2454 the Searing Gorge scaffold cars, 1587 a GO named
        // "Elevator" - and being taken for a ship means the stricter
        // "must travel 25 units" check rejects their short vertical path.
        const bool shipOrZeppelinDisplay =
            game::isVehicleTransportDisplay(pending.displayId);
        bool hasUsablePath = transportManager->hasPathForEntry(pending.entry);
        if (shipOrZeppelinDisplay) {
            hasUsablePath = transportManager->hasUsableMovingPathForEntry(pending.entry, 25.0f);
        }

        LOG_DEBUG("Transport path check: entry=", pending.entry, " hasUsablePath=", hasUsablePath,
                 " preferServerData=", preferServerData, " shipOrZepDisplay=", shipOrZeppelinDisplay);

        if (preferServerData) {
            if (!hasUsablePath) {
                std::vector<glm::vec3> path = { canonicalSpawnPos };
                transportManager->loadPathFromNodes(pathId, path, false, 0.0f);
                LOG_DEBUG("Server-first strict registration: stationary fallback for GUID 0x",
                         std::hex, pending.guid, std::dec, " entry=", pending.entry);
            } else {
                LOG_DEBUG("Server-first transport registration: using entry DBC path for entry ", pending.entry);
            }
        } else if (!hasUsablePath) {
            bool allowZOnly = (pending.displayId == 455 || pending.displayId == 462);
            uint32_t inferredPath = transportManager->inferDbcPathForSpawn(
                canonicalSpawnPos, 1200.0f, allowZOnly);
            if (inferredPath != 0) {
                pathId = inferredPath;
                LOG_WARNING("Using inferred transport path ", pathId, " for entry ", pending.entry);
            } else {
                uint32_t remappedPath = transportManager->pickFallbackMovingPath(pending.entry, pending.displayId);
                if (remappedPath != 0) {
                    pathId = remappedPath;
                    LOG_WARNING("Using remapped fallback transport path ", pathId,
                             " for entry ", pending.entry, " displayId=", pending.displayId,
                             " (usableEntryPath=", transportManager->hasPathForEntry(pending.entry), ")");
                } else {
                    // DEBUG, not WARNING: TaxiPath-driven ships (Auberdine/Stormwind boats,
                    // etc.) legitimately have no TransportAnimation.dbc entry and hit this
                    // spawn-time fallback, then receive their real route via
                    // assignTaxiPathToTransport and sail normally - so this fired for boats
                    // that move fine and was misleading noise when scanning the log.
                    LOG_DEBUG("No TransportAnimation.dbc path for entry ", pending.entry,
                              " - transport will be stationary until a route is assigned");
                    std::vector<glm::vec3> path = { canonicalSpawnPos };
                    transportManager->loadPathFromNodes(pathId, path, false, 0.0f);
                }
            }
        } else {
            LOG_DEBUG("Using real transport path from TransportAnimation.dbc for entry ", pending.entry);
        }

        const bool isM2Transport = !goIt->second.isWmo;

        transportManager->registerTransport(pending.guid,
                                            wmoInstanceId,
                                            pathId,
                                            canonicalSpawnPos,
                                            pending.entry,
                                            pending.displayId,
                                            isM2Transport,
                                            pending.orientation);

        transportManager->updateServerTransport(
            pending.guid, glm::vec3(pending.x, pending.y, pending.z), pending.orientation);

        auto moveIt = pendingTransportMoves_.find(pending.guid);
        if (moveIt != pendingTransportMoves_.end()) {
            const PendingTransportMove latestMove = moveIt->second;
            transportManager->updateServerTransport(
                pending.guid, glm::vec3(latestMove.x, latestMove.y, latestMove.z), latestMove.orientation);
            LOG_DEBUG("Replayed queued transport move for GUID=0x", std::hex, pending.guid, std::dec,
                     " pos=(", latestMove.x, ", ", latestMove.y, ", ", latestMove.z,
                     ") orientation=", latestMove.orientation);
            pendingTransportMoves_.erase(moveIt);
        }

        // MO_TRANSPORT (type 15) boats route via their taxi path (data[0] ->
        // TaxiPathNode.dbc), which is a world-coordinate path and thus independent of
        // where the boat spawned. Assign it whenever the GO template is already cached
        // - not only for origin-spawned transports. Boats spawn at their dock (a
        // non-origin position), so the old origin gate here meant the cached path was
        // never applied and the boat fell back to an unrelated route. If the template
        // isn't cached yet, the GO-query response hook assigns it when it arrives.
        {
            auto goData = gameHandler_->getCachedGameObjectInfo(pending.entry);
            if (goData && goData->type == 15 && goData->hasData && goData->data[0] != 0) {
                uint32_t taxiPathId = goData->data[0];
                const uint32_t mapId = gameHandler_->getCurrentMapId();
                if (transportManager->hasTaxiPathForMap(taxiPathId, mapId)) {
                    transportManager->assignTaxiPathToTransport(pending.entry, taxiPathId, mapId,
                                                                goData->data[1], goData->data[2]);
                    LOG_DEBUG("Assigned cached TaxiPathNode path for MO_TRANSPORT entry=", pending.entry,
                             " taxiPathId=", taxiPathId, " map=", mapId);
                }
            } else if (shipOrZeppelinDisplay && !goData) {
                // A zeppelin and a continent ship have no TransportAnimation.dbc
                // route; the GO template's taxiPathId is the only one there is.
                // Spawning before the query answers is normal and the hook picks
                // it up - but if the answer never comes, the transport is left
                // docked with nothing anywhere saying why. Said once per entry.
                static std::set<uint32_t> saidNoTemplate;
                if (saidNoTemplate.insert(pending.entry).second) {
                    LOG_WARNING("Transport entry=", pending.entry, " displayId=", pending.displayId,
                                " spawned before its GameObject template arrived - it stays docked"
                                " until the query answers with a taxiPathId");
                }
            }
        }

        if (auto* tr = transportManager->getTransport(pending.guid); tr) {
            if (pending.displayId == 3831u) {
                LOG_DEBUG("Deeprun tram registration complete: guid=0x", std::hex, pending.guid, std::dec,
                            " entry=", pending.entry,
                            " displayId=", pending.displayId,
                            " pathId=", tr->pathId,
                            " isM2=", tr->isM2,
                            " mode=", (tr->useClientAnimation ? "client" : "server"),
                            " serverUpdates=", tr->serverUpdateCount);
            } else {
                LOG_DEBUG("Transport registered: guid=0x", std::hex, pending.guid, std::dec,
                         " entry=", pending.entry, " displayId=", pending.displayId,
                         " pathId=", tr->pathId,
                         " mode=", (tr->useClientAnimation ? "client" : "server"),
                         " serverUpdates=", tr->serverUpdateCount);
            }

            glm::vec3 restoredWorldPosition(0.0f);
            if (gameHandler_->completePlayerTransportWorldTransfer(
                    pending.guid, restoredWorldPosition)) {
                const glm::vec3 renderPosition =
                    core::coords::canonicalToRender(restoredWorldPosition);
                renderer_->getCharacterPosition() = renderPosition;
                if (auto* camera = renderer_->getCameraController()) {
                    camera->teleportTo(renderPosition);
                    camera->clearMovementInputs();
                    camera->suspendGravityFor(2.0f);
                    if (auto* followTarget = camera->getFollowTargetMutable()) {
                        *followTarget = renderPosition;
                    }
                }
            }
        } else {
            LOG_DEBUG("Transport registered: guid=0x", std::hex, pending.guid, std::dec,
                     " entry=", pending.entry, " displayId=", pending.displayId,
                     " (TransportManager instance missing)");
        }

        ++processed;
        it = pendingTransportRegistrations_.erase(it);
    }
}

void EntitySpawner::processPendingTransportDoodads() {
    if (pendingTransportDoodadBatches_.empty() && transportPartLoads_.empty()) return;
    if (!renderer_ || !assetManager_) return;

    auto* wmoRenderer = renderer_->getWMORenderer();
    auto* m2Renderer = renderer_->getM2Renderer();
    if (!wmoRenderer || !m2Renderer) return;

    auto startTime = std::chrono::steady_clock::now();
    static constexpr float kDoodadBudgetMs = 4.0f;

    // Batch all GPU uploads into a single async command buffer submission so that
    // N doodads with multiple textures each don't each block on vkQueueSubmit +
    // vkWaitForFences. Without batching, 30+ doodads × several textures = hundreds
    // of sync GPU submits → the 490ms stall that preceded the VK_ERROR_DEVICE_LOST.
    auto* vkCtx = renderer_->getVkContext();
    if (vkCtx) vkCtx->beginUploadBatch();

    // Publish at most one cold model per tick, inside the upload batch.
    // The workers only touch assets. Instance placement and Vulkan stay here.
    transportPartLoads_.publishOne([&](auto targets, PreparedGameObjectM2 result) {
        publishTransportPart(pendingTransportDoodadBatches_, targets, [&](const auto& part) {
            if (m2Renderer->hasModel(part.displayId)) return true;
            if (!result.model || !result.model->isValid()) {
                LOG_WARNING("Transport doodad unusable: ", part.path);
                return false;
            }
            static const bool profile = envFlagEnabled("WOWEE_FRAME_PROFILE", false);
            rendering::M2Renderer::LoadTimes times{};
            const auto start = std::chrono::steady_clock::now();
            m2Renderer->setPredecodedBLPCache(&result.textures);
            const bool loaded = m2Renderer->loadModel(*result.model, part.displayId, profile ? &times : nullptr);
            m2Renderer->setPredecodedBLPCache(nullptr);
            if (profile) {
                const double ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - start).count();
                LOG_INFO("Transport M2 readMs=", result.readMs, " parseMs=", result.parseMs,
                         " blpMs=", result.textureMs, " uploadMs=", ms, " geometryMs=", times.geometry,
                         " texturesMs=", times.textures, " buffersMs=", times.buffers,
                         " collisionMs=", times.collision, " path=", part.path);
            }
            if (!loaded) LOG_WARNING("Transport doodad failed to upload: ", part.path);
            return loaded;
        });
    });

    size_t budgetLeft = MAX_TRANSPORT_DOODADS_PER_FRAME;
    for (auto it = pendingTransportDoodadBatches_.begin();
         it != pendingTransportDoodadBatches_.end() && budgetLeft > 0;) {
        // Time budget check
        float elapsedMs = std::chrono::duration<float, std::milli>(
            std::chrono::steady_clock::now() - startTime).count();
        if (elapsedMs >= kDoodadBudgetMs) break;
        auto goIt = gameObjectInstances_.find(it->guid);
        if (goIt == gameObjectInstances_.end() || !goIt->second.isWmo ||
            goIt->second.instanceId != it->instanceId || goIt->second.modelId != it->modelId) {
            it = pendingTransportDoodadBatches_.erase(it);
            continue;
        }

        if (it->waiting) { ++it; continue; }
        const auto* doodadTemplates = wmoRenderer->getDoodadTemplates(it->modelId);
        if (!doodadTemplates || doodadTemplates->empty()) {
            it = pendingTransportDoodadBatches_.erase(it);
            continue;
        }

        const size_t maxIndex = std::min(it->doodadBudget, doodadTemplates->size());
        while (it->nextIndex < maxIndex && budgetLeft > 0) {
            // Include the cost of publishing a ready model in the frame budget.
            float innerMs = std::chrono::duration<float, std::milli>(
                std::chrono::steady_clock::now() - startTime).count();
            if (innerMs >= kDoodadBudgetMs) { budgetLeft = 0; break; }

            const auto& doodadTemplate = (*doodadTemplates)[it->nextIndex];
            const auto& path = doodadTemplate.m2Path;
            const uint32_t doodadModelId = static_cast<uint32_t>(std::hash<std::string>{}(path));
            if (!m2Renderer->hasModel(doodadModelId)) {
                // A full queue leaves the cursor untouched for the next tick.
                it->waiting = transportPartLoads_.enqueue(
                    {it->guid, it->instanceId, doodadModelId, it->nextIndex, path}, path,
                    [assets = assetManager_](const auto& modelPath) {
                        return ThreadPool::ioWorkers().submit([assets, modelPath] {
                            return prepareGameObjectM2(*assets, modelPath, true);
                        });
                    });
                break;
            }
            ++it->nextIndex;
            --budgetLeft;

            // Created at the origin and moved into place by the parent WMO's
            // transform, so its position here is a placeholder and must not be
            // deduplicated against - otherwise the second ship of a class is
            // handed the first ship's sails rather than getting its own, and
            // the thirteen barrels in a hold collapse into one barrel.
            uint32_t m2InstanceId = m2Renderer->createInstance(
                doodadModelId, glm::vec3(0.0f), glm::vec3(0.0f), 1.0f,
                /*allowPositionDedup=*/false);
            if (m2InstanceId == 0) {
                LOG_WARNING("Transport doodad got no instance: ", doodadTemplate.m2Path);
                continue;
            }
            m2Renderer->setSkipCollision(m2InstanceId, true);
            m2Renderer->setInstanceDrawWithHull(m2InstanceId, true);
            // A lamp in a cabin lights the cabin, not the outside of its walls.
            if (doodadTemplate.inRoom) m2Renderer->setInstanceLightStaysInRoom(m2InstanceId, true);
            // Ship WMO children use the dedicated transport animation states:
            // 162=ShipStart, 163=ShipMoving, 164=ShipStop. Leaving them on the
            // first sequence freezes the icebreaker paddle (its sequence 0 is
            // static) and can leave the Bravery's sail rig in its furled pose.
            m2Renderer->setInstanceAnimation(m2InstanceId, rendering::anim::SHIP_MOVING, true);
            std::string doodadPathLower = doodadTemplate.m2Path;
            std::transform(doodadPathLower.begin(), doodadPathLower.end(), doodadPathLower.begin(),
                [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            bool logMachinery = false;
            if (doodadPathLower.find("transportship_sails") != std::string::npos ||
                doodadPathLower.find("icebreaker_paddlewheel") != std::string::npos) {
                logMachinery = true;
            }

            wmoRenderer->addDoodadToInstance(it->instanceId, m2InstanceId, doodadTemplate.localTransform);
            if (logMachinery) {
                // Report where it actually ended up. "Spawned" only ever meant the
                // model parsed; it said nothing about whether the thing landed on
                // the ship or at the world origin.
                glm::vec3 where(0.0f);
                float radius = 0.0f;
                const bool haveBounds = m2Renderer->getInstanceBounds(m2InstanceId, where, radius);
                LOG_WARNING("Transport machinery spawned: ", doodadTemplate.m2Path,
                            " instance=", m2InstanceId,
                            " wmoInstance=", it->instanceId,
                            " hasShipMoving=", m2Renderer->hasAnimation(m2InstanceId, rendering::anim::SHIP_MOVING),
                            " bounds=", haveBounds,
                            " worldPos=(", where.x, ",", where.y, ",", where.z, ")",
                            " radius=", radius);
            }
            it->spawnedDoodads++;
        }

        if (it->nextIndex >= maxIndex) {
            if (it->spawnedDoodads > 0) {
                LOG_DEBUG("Spawned ", it->spawnedDoodads,
                         " transport doodads for WMO instance ", it->instanceId);
                // addDoodadToInstance already applied the current hull transform.
                // Replaying the spawn transform here would rewind a moving ship.
            }
            it = pendingTransportDoodadBatches_.erase(it);
        } else {
            ++it;
        }
    }

    // Finalize the upload batch - submit all GPU copies in one shot (async, no wait).
    if (vkCtx) vkCtx->endUploadBatch();
}

void EntitySpawner::processPendingMount() {
    if (pendingMountDisplayId_ == 0) return;
    uint32_t mountDisplayId = pendingMountDisplayId_;
    pendingMountDisplayId_ = 0;
    LOG_INFO("processPendingMount: loading displayId ", mountDisplayId);

    if (!renderer_ || !renderer_->getCharacterRenderer() || !assetManager_) return;
    auto* charRenderer = renderer_->getCharacterRenderer();

    std::string m2Path = getModelPathForDisplayId(mountDisplayId);
    if (m2Path.empty()) {
        LOG_WARNING("No model path for mount displayId ", mountDisplayId);
        return;
    }

    // Check model cache
    uint32_t modelId = 0;
    auto cacheIt = displayIdModelCache_.find(mountDisplayId);
    if (cacheIt != displayIdModelCache_.end()) {
        modelId = cacheIt->second;
    } else {
        modelId = nextCreatureModelId_++;

        auto m2Data = assetManager_->readFile(m2Path);
        if (m2Data.empty()) {
            LOG_WARNING("Failed to read mount M2: ", m2Path);
            return;
        }

        pipeline::M2Model model = pipeline::M2Loader::load(m2Data);
        if (model.name.empty()) model.name = m2Path;
        if (model.vertices.empty()) {
            LOG_WARNING("Failed to parse mount M2: ", m2Path);
            return;
        }

        // Load skin file (only for WotLK M2s - vanilla has embedded skin)
        if (model.version >= 264) {
            std::string skinPath = pipeline::skinPathForM2(m2Path);
            auto skinData = assetManager_->readFile(skinPath);
            if (!skinData.empty()) {
                pipeline::M2Loader::loadSkin(skinData, model);
            } else {
                LOG_WARNING("Missing skin file for WotLK mount M2: ", skinPath);
            }
        }

        // Load external .anim files (only idle + run needed for mounts)
        // Only what a mount does while standing still; the rest would stall.
        pipeline::loadExternalAnimations(
            *assetManager_, m2Path, m2Data, model,
            {rendering::anim::STAND, rendering::anim::WALK, rendering::anim::RUN});

        if (!charRenderer->loadModel(std::move(model), modelId)) {
            LOG_WARNING("Failed to load mount model: ", m2Path);
            return;
        }

        displayIdModelCache_[mountDisplayId] = modelId;
    }

    // Apply creature skin textures from CreatureDisplayInfo.dbc.
    // Re-apply even for cached models so transient failures can self-heal.
    std::string modelDir;
    size_t lastSlash = m2Path.find_last_of("\\/");
    if (lastSlash != std::string::npos) {
        modelDir = m2Path.substr(0, lastSlash + 1);
    }

    auto itDisplayData = displayDataMap_.find(mountDisplayId);
    bool haveDisplayData = false;
    CreatureDisplayData dispData{};
    if (itDisplayData != displayDataMap_.end()) {
        dispData = itDisplayData->second;
        haveDisplayData = true;
    } else {
        // Some taxi mount display IDs are sparse; recover skins by matching model path.
        std::string lowerMountPath = m2Path;
        std::transform(lowerMountPath.begin(), lowerMountPath.end(), lowerMountPath.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        int bestScore = -1;
        for (const auto& [dispId, data] : displayDataMap_) {
            auto pit = modelIdToPath_.find(data.modelId);
            if (pit == modelIdToPath_.end()) continue;
            std::string p = pit->second;
            std::transform(p.begin(), p.end(), p.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (p != lowerMountPath) continue;
            int score = 0;
            if (!data.skin1.empty()) {
                std::string p1 = modelDir + data.skin1 + ".blp";
                score += assetManager_->fileExists(p1) ? 30 : 3;
            }
            if (!data.skin2.empty()) {
                std::string p2 = modelDir + data.skin2 + ".blp";
                score += assetManager_->fileExists(p2) ? 20 : 2;
            }
            if (!data.skin3.empty()) {
                std::string p3 = modelDir + data.skin3 + ".blp";
                score += assetManager_->fileExists(p3) ? 10 : 1;
            }
            if (score > bestScore) {
                bestScore = score;
                dispData = data;
                haveDisplayData = true;
            }
        }
        if (haveDisplayData) {
            LOG_INFO("Recovered mount display data by model path for displayId=", mountDisplayId,
                     " skin1='", dispData.skin1, "' skin2='", dispData.skin2,
                     "' skin3='", dispData.skin3, "'");
        }
    }
    if (haveDisplayData) {
        // If this displayId has no skins, try to find another displayId for the same model with skins.
        if (dispData.skin1.empty() && dispData.skin2.empty() && dispData.skin3.empty()) {
            uint32_t sourceModelId = dispData.modelId;
            int bestScore = -1;
            for (const auto& [dispId, data] : displayDataMap_) {
                if (data.modelId != sourceModelId) continue;
                int score = 0;
                if (!data.skin1.empty()) {
                    std::string p = modelDir + data.skin1 + ".blp";
                    score += assetManager_->fileExists(p) ? 30 : 3;
                }
                if (!data.skin2.empty()) {
                    std::string p = modelDir + data.skin2 + ".blp";
                    score += assetManager_->fileExists(p) ? 20 : 2;
                }
                if (!data.skin3.empty()) {
                    std::string p = modelDir + data.skin3 + ".blp";
                    score += assetManager_->fileExists(p) ? 10 : 1;
                }
                if (score > bestScore) {
                    bestScore = score;
                    dispData = data;
                }
            }
            LOG_INFO("Mount skin fallback for displayId=", mountDisplayId,
                     " modelId=", sourceModelId, " skin1='", dispData.skin1,
                     "' skin2='", dispData.skin2, "' skin3='", dispData.skin3, "'");
        }
        const auto* md = charRenderer->getModelData(modelId);
        if (md) {
            LOG_INFO("Mount model textures: ", md->textures.size(), " slots, skin1='", dispData.skin1,
                     "' skin2='", dispData.skin2, "' skin3='", dispData.skin3, "'");
            for (size_t ti = 0; ti < md->textures.size(); ti++) {
                LOG_INFO("  tex[", ti, "] type=", md->textures[ti].type,
                         " filename='", md->textures[ti].filename, "'");
            }

            int replaced = 0;
            for (size_t ti = 0; ti < md->textures.size(); ti++) {
                const auto& tex = md->textures[ti];
                std::string texPath;
                if (tex.type == 11 && !dispData.skin1.empty()) {
                    texPath = modelDir + dispData.skin1 + ".blp";
                } else if (tex.type == 12 && !dispData.skin2.empty()) {
                    texPath = modelDir + dispData.skin2 + ".blp";
                } else if (tex.type == 13 && !dispData.skin3.empty()) {
                    texPath = modelDir + dispData.skin3 + ".blp";
                }
                if (!texPath.empty()) {
                    rendering::VkTexture* skinTex = charRenderer->loadTexture(texPath);
                    if (skinTex) {
                        charRenderer->setModelTexture(modelId, static_cast<uint32_t>(ti), skinTex);
                        LOG_INFO("  Applied skin texture slot ", ti, ": ", texPath);
                        replaced++;
                    } else {
                        LOG_WARNING("  Failed to load skin texture slot ", ti, ": ", texPath);
                    }
                }
            }

            // Force skin textures onto type-0 (hardcoded) slots that have no filename
            if (replaced == 0) {
                for (size_t ti = 0; ti < md->textures.size(); ti++) {
                    const auto& tex = md->textures[ti];
                    if (tex.type == 0 && tex.filename.empty()) {
                        // Empty hardcoded slot - try skin1 then skin2
                        std::string texPath;
                        if (!dispData.skin1.empty() && replaced == 0) {
                            texPath = modelDir + dispData.skin1 + ".blp";
                        } else if (!dispData.skin2.empty()) {
                            texPath = modelDir + dispData.skin2 + ".blp";
                        }
                        if (!texPath.empty()) {
                            rendering::VkTexture* skinTex = charRenderer->loadTexture(texPath);
                            if (skinTex) {
                                charRenderer->setModelTexture(modelId, static_cast<uint32_t>(ti), skinTex);
                                LOG_INFO("  Forced skin on empty hardcoded slot ", ti, ": ", texPath);
                                replaced++;
                            }
                        }
                    }
                }
            }

            // If still no textures, try hardcoded model texture filenames
            if (replaced == 0) {
                for (size_t ti = 0; ti < md->textures.size(); ti++) {
                    if (!md->textures[ti].filename.empty()) {
                        rendering::VkTexture* texId = charRenderer->loadTexture(md->textures[ti].filename);
                        if (texId) {
                            charRenderer->setModelTexture(modelId, static_cast<uint32_t>(ti), texId);
                            LOG_INFO("  Used model embedded texture slot ", ti, ": ", md->textures[ti].filename);
                            replaced++;
                        }
                    }
                }
            }

            // Final fallback for gryphon/wyvern: try well-known skin texture names
            if (replaced == 0 && !md->textures.empty()) {
                std::string lowerMountPath = m2Path;
                std::transform(lowerMountPath.begin(), lowerMountPath.end(), lowerMountPath.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (lowerMountPath.find("gryphon") != std::string::npos) {
                    const char* gryphonSkins[] = {
                        "Creature\\Gryphon\\Gryphon_Skin.blp",
                        "Creature\\Gryphon\\Gryphon_Skin01.blp",
                        "Creature\\Gryphon\\GRYPHON_SKIN01.BLP",
                        nullptr
                    };
                    for (const char** p = gryphonSkins; *p; ++p) {
                        rendering::VkTexture* texId = charRenderer->loadTexture(*p);
                        if (texId) {
                            charRenderer->setModelTexture(modelId, 0, texId);
                            LOG_INFO("  Forced gryphon skin fallback: ", *p);
                            replaced++;
                            break;
                        }
                    }
                } else if (lowerMountPath.find("wyvern") != std::string::npos) {
                    const char* wyvernSkins[] = {
                        "Creature\\Wyvern\\Wyvern_Skin.blp",
                        "Creature\\Wyvern\\Wyvern_Skin01.blp",
                        nullptr
                    };
                    for (const char** p = wyvernSkins; *p; ++p) {
                        rendering::VkTexture* texId = charRenderer->loadTexture(*p);
                        if (texId) {
                            charRenderer->setModelTexture(modelId, 0, texId);
                            LOG_INFO("  Forced wyvern skin fallback: ", *p);
                            replaced++;
                            break;
                        }
                    }
                }
            }
            LOG_INFO("Mount texture setup: ", replaced, " textures applied");
        }
    }

    mountModelId_ = modelId;

    // Create mount instance at player position
    glm::vec3 mountPos = renderer_->getCharacterPosition();
    float yawRad = glm::radians(renderer_->getCharacterYaw());
    uint32_t instanceId = charRenderer->createInstance(modelId, mountPos,
        glm::vec3(0.0f, 0.0f, yawRad), 1.0f);

    if (instanceId == 0) {
        LOG_WARNING("Failed to create mount instance");
        return;
    }

    mountInstanceId_ = instanceId;

    // Compute height offset - place player above mount's back.
    //
    // The seat is not something to derive: the artist placed it, as attachment
    // 0 ("MountMain"), and every rideable model carries one. Take it when it is
    // there. This is also what the camera is offset by, so a mount whose seat
    // is nowhere near its silhouette gets a sane camera too.
    const auto* modelData = charRenderer->getModelData(modelId);
    float heightOffset = 1.8f;
    bool haveSeatPoint = false;
    if (modelData) {
        for (const auto& att : modelData->attachments) {
            if (att.id == 0) {
                heightOffset = att.position.z;
                haveSeatPoint = (heightOffset > 0.1f);
                if (haveSeatPoint) {
                    LOG_INFO("Mount seat attachment: z=", heightOffset);
                } else {
                    heightOffset = 1.8f;
                }
                break;
            }
        }
    }

    // No attachment: fall back to a guess from tight bounds of the actual
    // vertices (M2 header bounds can be inaccurate).
    //
    // The guess is a fraction of the tallest vertex, which assumes the tallest
    // part of the model is roughly over the seat - true of a horse, false of
    // anything with a mast, a stack or handlebars. The motorcycle's tallest
    // vertex is 5.11 against a seat at 0.76, so the rider sat four yards over
    // the bike. It is only ever reached now when the model names no seat.
    if (!haveSeatPoint && modelData && !modelData->vertices.empty()) {
        float minZ =  std::numeric_limits<float>::max();
        float maxZ = -std::numeric_limits<float>::max();
        for (const auto& v : modelData->vertices) {
            if (v.position.z < minZ) minZ = v.position.z;
            if (v.position.z > maxZ) maxZ = v.position.z;
        }
        float extentZ = maxZ - minZ;
        LOG_INFO("Mount tight bounds: minZ=", minZ, " maxZ=", maxZ, " extentZ=", extentZ);
        if (extentZ > 0.5f) {
            // Saddle point is roughly 75% up the model, measured from model origin
            heightOffset = maxZ * 0.8f;
            if (heightOffset < 1.0f) heightOffset = extentZ * 0.75f;
            if (heightOffset < 1.0f) heightOffset = 1.8f;
        }
    }

    if (auto* ac = renderer_->getAnimationController()) ac->setMounted(instanceId, mountDisplayId, heightOffset, m2Path);

    // For taxi mounts, start with flying animation; for ground mounts, start with stand
    bool isTaxi = gameHandler_ && gameHandler_->isOnTaxiFlight();
    uint32_t startAnim = rendering::anim::STAND;
    if (isTaxi) {
        // Try WotLK fly anims first, then Vanilla-friendly fallbacks
        using namespace rendering::anim;
        uint32_t taxiCandidates[] = {FLY_FORWARD, FLY_IDLE, FLY_RUN, FLY_SPELL, FLY_RISE, SPELL_KNEEL_LOOP, FLY_CUSTOM_SPELL_10, DEAD, RUN};
        for (uint32_t anim : taxiCandidates) {
            if (charRenderer->hasAnimation(instanceId, anim)) {
                startAnim = anim;
                break;
            }
        }
        // If none found, startAnim stays 0 (Stand/hover) which is fine for flying creatures
    }
    charRenderer->playAnimation(instanceId, startAnim, true);

    LOG_INFO("processPendingMount: DONE displayId=", mountDisplayId, " model=", m2Path, " heightOffset=", heightOffset);
}

EntitySpawner::RemoteMountModel EntitySpawner::prepareRemoteMount(
        pipeline::AssetManager& assets, const std::string& modelPath, CreatureDisplayData skin) {
    auto m2Data = assets.readFile(modelPath);
    if (m2Data.empty()) return {};
    pipeline::M2Model model = pipeline::M2Loader::load(m2Data);
    if (model.name.empty()) model.name = modelPath;
    if (model.vertices.empty()) return {};
    if (model.version >= 264 && modelPath.size() >= 3) {
        std::string skinPath = pipeline::skinPathForM2(modelPath);
        auto skinData = assets.readFile(skinPath);
        if (!skinData.empty()) pipeline::M2Loader::loadSkin(skinData, model);
    }
    if (!model.isValid()) return {};
    pipeline::loadExternalAnimations(
        assets, modelPath, m2Data, model,
        {rendering::anim::STAND, rendering::anim::WALK, rendering::anim::RUN,
         rendering::anim::FLY_IDLE, rendering::anim::FLY_FORWARD});
    RemoteMountModel result;
    const auto slash = modelPath.find_last_of("\\/");
    const auto dir = slash == std::string::npos ? "" : modelPath.substr(0, slash + 1);
    result.skins = {skin.skin1, skin.skin2, skin.skin3};
    for (auto& name : result.skins)
        if (!name.empty()) name = dir + name + ".blp";
    for (const auto& texture : model.textures) {
        if (texture.type == 0) decodePlayerImage(assets, result.images, texture.filename);
        if (texture.type >= 11 && texture.type <= 13)
            decodePlayerImage(assets, result.images, result.skins[texture.type - 11]);
    }
    result.model = std::make_shared<pipeline::M2Model>(std::move(model));
    return result;
}

// nullopt keeps the request queued while the model is decoding.
std::optional<bool> EntitySpawner::loadRemoteMountModel(uint32_t displayId, uint32_t& modelId,
                                         std::string& modelPath, float& riderHeight) {
    modelId = 0;
    riderHeight = 1.8f;
    if (!renderer_ || !renderer_->getCharacterRenderer() || !assetManager_) return false;
    auto* cr = renderer_->getCharacterRenderer();

    modelPath = getModelPathForDisplayId(displayId);
    if (modelPath.empty()) {
        LOG_WARNING("Remote player mount has no model path: displayId=", displayId);
        return false;
    }

    auto cached = displayIdModelCache_.find(displayId);
    if (cached != displayIdModelCache_.end() && cr->getModelData(cached->second)) {
        modelId = cached->second;
    } else {
        auto start = [&] {
            CreatureDisplayData skin{};
            auto displayIt = displayDataMap_.find(displayId);
            if (displayIt != displayDataMap_.end()) {
                skin = displayIt->second;
                if (skin.skin1.empty() && skin.skin2.empty() && skin.skin3.empty()) {
                    for (const auto& [candidateId, candidate] : displayDataMap_) {
                        (void)candidateId;
                        if (candidate.modelId == skin.modelId &&
                            (!candidate.skin1.empty() || !candidate.skin2.empty() || !candidate.skin3.empty())) {
                            skin = candidate;
                            break;
                        }
                    }
                }
            }
            return std::async(std::launch::async, [assets = assetManager_, modelPath, skin] {
                return prepareRemoteMount(*assets, modelPath, skin);
            });
        };
        std::optional<RemoteMountModel> ready;
        try {
            ready = mountLoads_.poll(displayId, start);
        } catch (const std::exception& e) {
            LOG_WARNING("Remote mount preparation failed: ", e.what());
            return false;
        }
        if (!ready) return std::nullopt;
        if (!ready->model) return false;
        modelId = nextCreatureModelId_++;
        cr->setPredecodedBLPCache(&ready->images);
        const bool loaded = cr->loadModel(std::move(*ready->model), modelId);
        if (loaded) {
            displayIdModelCache_[displayId] = modelId;
            if (const auto* md = cr->getModelData(modelId)) {
                for (size_t ti = 0; ti < md->textures.size(); ++ti) {
                    const auto type = md->textures[ti].type;
                    if (type < 11 || type > 13 || ready->skins[type - 11].empty()) continue;
                    if (auto* texture = cr->loadTexture(ready->skins[type - 11]))
                        cr->setModelTexture(modelId, static_cast<uint32_t>(ti), texture);
                }
            }
        }
        cr->setPredecodedBLPCache(nullptr);
        if (!loaded) return false;
    }

    if (const auto* md = cr->getModelData(modelId); md && !md->vertices.empty()) {
        float minZ = std::numeric_limits<float>::max();
        float maxZ = -std::numeric_limits<float>::max();
        for (const auto& vertex : md->vertices) {
            minZ = std::min(minZ, vertex.position.z);
            maxZ = std::max(maxZ, vertex.position.z);
        }
        const float extent = maxZ - minZ;
        if (extent > 0.5f) {
            riderHeight = maxZ * 0.8f;
            if (riderHeight < 1.0f) riderHeight = extent * 0.75f;
            if (riderHeight < 1.0f) riderHeight = 1.8f;
        }
    }
    return modelId != 0;
}

void EntitySpawner::processPendingRemotePlayerMounts() {
    if (pendingRemotePlayerMounts_.empty() || !renderer_) {
        mountLoads_.discardFinished();
        return;
    }
    auto* cr = renderer_->getCharacterRenderer();
    if (!cr) return;

    // Mount model loading can touch disk and upload GPU resources. Process at
    // most one transition per frame, consistent with the other spawn queues.
    for (auto it = pendingRemotePlayerMounts_.begin();
         it != pendingRemotePlayerMounts_.end(); ++it) {
        const uint64_t guid = it->first;
        const uint32_t displayId = it->second;

        if (displayId == 0) {
            removeRemotePlayerMount(guid);
            pendingRemotePlayerMounts_.erase(it);
            return;
        }
        // A player or a creature: both ride.
        uint32_t riderInstance = 0;
        if (auto rider = playerInstances_.find(guid); rider != playerInstances_.end()) {
            riderInstance = rider->second;
        } else if (auto creature = creatureInstances_.find(guid); creature != creatureInstances_.end()) {
            riderInstance = creature->second;
        }
        if (riderInstance == 0) continue; // initial fields can precede rendering

        auto current = remotePlayerMounts_.find(guid);
        if (current != remotePlayerMounts_.end() && current->second.displayId == displayId) {
            pendingRemotePlayerMounts_.erase(it);
            return;
        }
        removeRemotePlayerMount(guid);

        uint32_t modelId = 0;
        float riderHeight = 0.0f;
        std::string modelPath;
        const auto loaded = loadRemoteMountModel(displayId, modelId, modelPath, riderHeight);
        if (!loaded.has_value()) continue;
        if (!*loaded) {
            LOG_WARNING("Failed to load remote player mount: guid=0x", std::hex, guid,
                        std::dec, " displayId=", displayId);
            pendingRemotePlayerMounts_.erase(it);
            return;
        }

        glm::vec3 pos(0.0f);
        cr->getInstancePosition(riderInstance, pos);
        uint32_t mountInstance = cr->createInstance(modelId, pos, glm::vec3(0.0f), 1.0f);
        if (mountInstance != 0) {
            cr->inheritSpawnFade(mountInstance, riderInstance);
            const bool moving = gameHandler_ && [&] {
                auto entity = gameHandler_->getEntityManager().getEntity(guid);
                return entity && entity->isActivelyMoving();
            }();
            const bool flying = creatureFlyingState_.count(guid) > 0;
            const bool walking = creatureWalkingState_.count(guid) > 0;
            uint32_t mountAnim = moving
                ? (flying ? rendering::anim::FLY_FORWARD
                          : (walking ? rendering::anim::WALK : rendering::anim::RUN))
                : (flying ? rendering::anim::FLY_IDLE : rendering::anim::STAND);
            if (!cr->hasAnimation(mountInstance, mountAnim)) {
                mountAnim = moving ? rendering::anim::RUN : rendering::anim::STAND;
            }
            cr->playAnimation(mountInstance, mountAnim, true);
            cr->playAnimation(riderInstance, rendering::anim::MOUNT, true);
            remotePlayerMounts_[guid] = {.displayId = displayId, .modelId = modelId,
                                         .instanceId = mountInstance, .riderHeight = riderHeight};
            LOG_INFO("Remote player mounted: guid=0x", std::hex, guid, std::dec,
                     " displayId=", displayId, " riderHeight=", riderHeight,
                     " model=", modelPath);
        }
        pendingRemotePlayerMounts_.erase(it);
        return;
    }
}

void EntitySpawner::erasePendingGuidIfUnqueued(uint64_t guid) {
    for (const auto& pending : pendingCreatureSpawns_) {
        if (pending.guid == guid) return;
    }
    pendingCreatureSpawnGuids_.erase(guid);
}

void EntitySpawner::beginDeparture(DepartingVisuals::Item item) {
    departing_.add(item);
    static const bool trace = envFlagEnabled("WOWEE_VISIBILITY_TRACE", false);
    if (trace) LOG_INFO("Exit fade start kind=",
                        item.kind == DepartingVisuals::Kind::Sign ? "sign" : "npc",
                        " guid=", item.guid, " instance=", item.id, " alpha=", item.alpha,
                        " mount=", item.mount);
}

void EntitySpawner::removeDeparture(const DepartingVisuals::Item& item, const char* reason) {
    static const bool trace = envFlagEnabled("WOWEE_VISIBILITY_TRACE", false);
    if (trace) LOG_INFO("Exit fade end guid=", item.guid, " instance=", item.id,
                        " reason=", reason, " ms=", std::chrono::duration<double, std::milli>(
                            DepartingVisuals::Clock::now() - item.start).count());
    if (!renderer_) return;
    if (item.kind == DepartingVisuals::Kind::Sign) {
        if (auto* m2 = renderer_->getM2Renderer()) m2->removeInstance(item.id);
    } else if (auto* cr = renderer_->getCharacterRenderer()) {
        cr->removeInstance(item.id);
        if (item.mount) cr->removeInstance(item.mount);
    }
}

void EntitySpawner::cancelDeparture(uint64_t guid) {
    departing_.cancel(guid, [this](const auto& item) { removeDeparture(item, "cancel"); });
}

void EntitySpawner::clearDepartures() {
    departing_.clear([this](const auto& item) { removeDeparture(item, "clear"); });
}

void EntitySpawner::updateDepartures() {
    if (departing_.empty()) return;
    departing_.update([this](const auto& item, float factor) {
        if (!renderer_) return;
        if (item.kind == DepartingVisuals::Kind::Sign) {
            if (auto* m2 = renderer_->getM2Renderer())
                m2->setInstanceFade(item.id, item.alpha * factor);
        } else if (auto* cr = renderer_->getCharacterRenderer()) {
            cr->setInstanceOpacity(item.id, item.alpha * factor);
            if (item.mount) cr->setInstanceOpacity(item.mount, item.mountAlpha * factor);
        }
    }, [this](const auto& item) { removeDeparture(item, "finished"); });
}

void EntitySpawner::despawnCreature(uint64_t guid, game::VisibilityExit exit) {
    cancelDeparture(guid);
    npcEquipment_.cancel(guid);
    // If this guid is a PLAYER, it will be tracked in playerInstances_.
    // Route to the correct despawn path so we don't leak instances.
    if (playerInstances_.count(guid) || pendingPlayerSpawnGuids_.count(guid)) {
        despawnPlayer(guid);
        return;
    }

    pendingCreatureSpawnGuids_.erase(guid);
    requestedCreatureDisplayIds_.erase(guid);
    creatureActiveEmotes_.erase(guid);
    creatureSpawnRetryDeadlines_.erase(guid);
    // Cleared with the rest, so the map does not grow and a creature that
    // comes back into range starts with its full allowance again.
    creatureSpawnRetryWindowsUsed_.erase(guid);
    creaturePermanentFailureGuids_.erase(guid);
    const bool dead = deadCreatureGuids_.erase(guid) != 0;

    auto it = creatureInstances_.find(guid);
    if (it == creatureInstances_.end()) return;

    if (auto* cr = renderer_ ? renderer_->getCharacterRenderer() : nullptr) {
        const auto stealth = creatureWasStealthed_.find(guid);
        const bool fade = exit == game::VisibilityExit::Distant && !dead &&
            (stealth == creatureWasStealthed_.end() || !stealth->second);
        const float alpha = fade ? cr->freezeSpawnOpacity(it->second) : 0.0f;
        if (alpha > 0.0f) {
            DepartingVisuals::Item item{guid, DepartingVisuals::Kind::Creature, it->second, alpha};
            if (auto mount = remotePlayerMounts_.find(guid); mount != remotePlayerMounts_.end()) {
                item.mount = mount->second.instanceId;
                if (item.mount) item.mountAlpha = cr->freezeSpawnOpacity(item.mount);
                remotePlayerMounts_.erase(mount);
            }
            beginDeparture(item);
        } else {
            cr->removeInstance(it->second);
        }
    }

    creatureInstances_.erase(it);
    pendingRemotePlayerMounts_.erase(guid);
    removeRemotePlayerMount(guid);
    creatureModelIds_.erase(guid);
    creatureDisplayIds_.erase(guid);
    creatureRenderPosCache_.erase(guid);
    creatureWeaponsAttached_.erase(guid);
    creatureWeaponAttachAttempts_.erase(guid);
    creatureWeaponSheath_.erase(guid);
    creatureWasMoving_.erase(guid);
    creatureWasSwimming_.erase(guid);
    creatureWasFlying_.erase(guid);
    creatureWasWalking_.erase(guid);
    creatureSwimmingState_.erase(guid);
    creatureWalkingState_.erase(guid);
    creatureFlyingState_.erase(guid);
    creatureWasStealthed_.erase(guid);

    LOG_DEBUG("Despawned creature: guid=0x", std::hex, guid, std::dec);
}

namespace {

// Game object types whose pose is server state rather than a looping idle: they
// hold one frame until the server says otherwise (a door stands open or shut, a
// chest sits closed until it is opened), so playing their sequence on a loop
// would animate them open over and over. Every other type plays its idle
// continuously, which is what retail does - fishing pools circle their fish,
// braziers gutter, banners wave.
bool gameObjectPoseIsStateDriven(uint32_t goType) {
    switch (goType) {
        case 0:   // DOOR
        case 1:   // BUTTON
        case 3:   // CHEST
        case 6:   // TRAP
        case 10:  // GOOBER
        case 33:  // DESTRUCTIBLE_BUILDING
        case 35:  // TRAPDOOR
            return true;
        default:
            return false;
    }
}

} // namespace

void EntitySpawner::applyGameObjectAnimationPolicy(uint64_t guid, uint32_t entry,
                                                   uint32_t instanceId) {
    auto* m2Renderer = renderer_ ? renderer_->getM2Renderer() : nullptr;
    if (!m2Renderer) return;

    const game::GameObjectQueryResponseData* info =
        (gameHandler_ && entry != 0) ? gameHandler_->getCachedGameObjectInfo(entry) : nullptr;
    if (!info) {
        // The type has not arrived yet. Freeze for now - a door caught mid-swing
        // is worse than a pool of still fish - and revisit in
        // onGameObjectInfoReceived once the query response lands.
        m2Renderer->setInstanceAnimationFrozen(instanceId, true);
        if (entry != 0) gameObjectPendingAnimPolicy_[entry].push_back(instanceId);
        return;
    }

    const bool freeze = gameObjectPoseIsStateDriven(info->type);
    m2Renderer->setInstanceAnimationFrozen(instanceId, freeze);
    LOG_DEBUG("GO animation policy: guid=0x", std::hex, guid, std::dec,
              " entry=", entry, " type=", info->type, " frozen=", freeze);
}

void EntitySpawner::applyGameObjectState(uint64_t guid, uint8_t goState) {
    auto it = gameObjectInstances_.find(guid);
    if (it == gameObjectInstances_.end()) {
        // The model is built after the create block is read, and a door that
        // is already open when it comes into view has its state in that block.
        gameObjectPendingState_[guid] = goState;
        return;
    }
    // A WMO has no animation sequences to hold a pose with.
    if (it->second.isWmo) return;
    auto* m2 = renderer_ ? renderer_->getM2Renderer() : nullptr;
    if (!m2) return;

    const uint32_t instanceId = it->second.instanceId;
    // Canonical GOState: 0 ACTIVE (open), 1 READY (closed), 2 ACTIVE_ALTERNATIVE
    // (destroyed). The animation ids are the game's own: OPEN, CLOSE, DESTROY.
    const uint32_t anim = goState == 0 ? 148u : (goState == 2 ? 149u : 146u);
    // Straight to the end when the state arrived before the model: the swing
    // belongs to the moment a door opens, not to the moment it is first seen.
    const bool skipToEnd = gameObjectPendingState_.erase(guid) > 0;

    // Whether an open pose should also stop blocking.
    //
    // An M2's collision is a static list of triangles and does not follow the
    // bones, so a door that swings open keeps its collision in the shut
    // position and the doorway stays as solid as it ever was. That is what
    // "the lift door did not open" was from the player's side: the log has
    // them blocked by UNDEADELEVATORDOOR with nothing else in the way. Only
    // for the types that are actually a way through - a chest with its lid up
    // is still a chest to walk into.
    uint32_t goType = 0xFFFFFFFFu;
    if (gameHandler_) {
        if (auto entity = gameHandler_->getEntityManager().getEntity(guid)) {
            if (entity->getType() == game::ObjectType::GAMEOBJECT) {
                const uint32_t entry =
                    std::static_pointer_cast<game::GameObject>(entity)->getEntry();
                if (const auto* info = gameHandler_->getCachedGameObjectInfo(entry)) {
                    goType = info->type;
                }
            }
        }
    }
    if (goType == 0u || goType == 35u) {   // DOOR, TRAPDOOR
        m2->setSkipCollision(instanceId, goState == 0);
        // Said for the first few, because a door that never opens and a door
        // the server never tells us to open look identical from in front of
        // it. A lift door is meant to cycle at each level; if these lines
        // never appear while the car arrives, nothing is driving them and the
        // client would have to derive it from the car's own route phase.
        static int saidDoor = 0;
        if (saidDoor < 16) {
            ++saidDoor;
            LOG_WARNING("Door state: guid=0x", std::hex, guid, std::dec,
                        " type=", goType, " state=", static_cast<int>(goState),
                        (goState == 0 ? " (open)" : " (shut)"));
        }
    }

    if (m2->hasAnimation(instanceId, anim)) {
        m2->setInstanceAnimationHeld(instanceId, anim, skipToEnd);
        return;
    }
    // No OPEN or CLOSE sequence of its own, but one animation that is the
    // opening: Undercity's lift doors are one bone and one sequence, id 0,
    // 3333ms. Held at its end the door stands open. Simply letting it run -
    // which is what this did - swung it open and shut on a loop forever,
    // and freezing it put it back to shut, so the door never opened at all.
    if (goState == 0) {
        if (const auto only = m2->soleSequenceId(instanceId)) {
            m2->setInstanceAnimationHeld(instanceId, *only, skipToEnd);
            return;
        }
    }
    // No CLOSE to play, but a CLOSED to rest in: what an object that is neither
    // opening nor shutting looks like, and for most of the server's objects the
    // only state they are ever in. It is not always the bind pose - the mage
    // portals are built at a seventh of their size and are full grown only in
    // CLOSED, so held in the bind pose they were a white spot on the wall.
    if (m2->hasAnimation(instanceId, rendering::anim::CLOSED)) {
        if (goState == 1) {
            m2->setInstanceAnimation(instanceId, rendering::anim::CLOSED, true);
            return;
        }
        m2->setInstanceAnimation(instanceId, rendering::anim::STAND, true);
    }
    // The closed pose is the bind pose.
    m2->setInstanceAnimationFrozen(instanceId, goState != 0);
}

void EntitySpawner::onGameObjectInfoReceived(uint32_t entry) {
    auto it = gameObjectPendingAnimPolicy_.find(entry);
    if (it == gameObjectPendingAnimPolicy_.end()) return;
    auto* m2Renderer = renderer_ ? renderer_->getM2Renderer() : nullptr;
    const game::GameObjectQueryResponseData* info =
        (gameHandler_ && m2Renderer) ? gameHandler_->getCachedGameObjectInfo(entry) : nullptr;
    if (info && !gameObjectPoseIsStateDriven(info->type)) {
        for (uint32_t instanceId : it->second) {
            // No-op for instances that despawned while the query was in flight.
            m2Renderer->setInstanceAnimationFrozen(instanceId, false);
        }
        LOG_DEBUG("GO animation policy resolved: entry=", entry,
                  " type=", info->type, " unfroze ", it->second.size(), " instance(s)");
    }
    gameObjectPendingAnimPolicy_.erase(it);
}

void EntitySpawner::despawnGameObject(uint64_t guid, game::VisibilityExit exit) {
    cancelDeparture(guid);
    gameObjectM2Loads_.cancel(guid);
    transportPartLoads_.cancel(guid);
    std::erase_if(pendingGameObjectSpawns_, [guid](const auto& s) { return s.guid == guid; });
    gameObjectPendingState_.erase(guid);
    pendingTransportDoodadBatches_.erase(
        std::remove_if(pendingTransportDoodadBatches_.begin(), pendingTransportDoodadBatches_.end(),
                       [guid](const PendingTransportDoodadBatch& b) { return b.guid == guid; }),
        pendingTransportDoodadBatches_.end());

    auto it = gameObjectInstances_.find(guid);
    if (it == gameObjectInstances_.end()) return;

    if (gameHandler_ && gameHandler_->isTransportGuid(guid)) {
        if (auto* transportManager = gameHandler_->getTransportManager()) {
            if (auto* transport = transportManager->getTransport(guid)) {
                const bool isDeeprunTram =
                    game::TransportManager::isDeeprunTramTransport(*transport);
                if (transport->isM2 && isDeeprunTram && game::isPreWotlk()) {
                    LOG_DEBUG("Keeping Deeprun tram render instance through server despawn: guid=0x",
                                std::hex, guid, std::dec,
                                " entry=", transport->entry,
                                " displayId=", transport->displayId,
                                " pathId=", transport->pathId,
                                " instanceId=", it->second.instanceId);
                    return;
                }
            }
        }
    }

    if (renderer_) {
        if (it->second.isWmo) {
            if (auto* wmoRenderer = renderer_->getWMORenderer()) {
                wmoRenderer->removeInstance(it->second.instanceId);
            }
        } else {
            if (auto* m2Renderer = renderer_->getM2Renderer()) {
                const auto id = it->second.instanceId;
                const bool fade = exit == game::VisibilityExit::Distant &&
                    (!gameHandler_ || !gameHandler_->isTransportGuid(guid));
                const float alpha = fade ? m2Renderer->detachSign(id) : 0.0f;
                if (alpha > 0.0f) {
                    beginDeparture({guid, DepartingVisuals::Kind::Sign, id, alpha});
                } else {
                    m2Renderer->removeInstance(id);
                }
            }
        }
    }

    gameObjectInstances_.erase(it);

    LOG_DEBUG("Despawned gameobject: guid=0x", std::hex, guid, std::dec);
}

bool EntitySpawner::loadWeaponM2(const std::string& m2Path, pipeline::M2Model& outModel) {
    // pipeline/m2_asset_loader.hpp. This copy did not name the model after its
    // path, so a weapon loaded here was a model nothing downstream could
    // identify.
    return pipeline::loadM2WithSkin(*assetManager_, m2Path, outModel);
}


} // namespace core
} // namespace wowee
