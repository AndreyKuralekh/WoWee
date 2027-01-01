#pragma once

#include "rendering/vk_shader.hpp"
#include "rendering/shadow_params.hpp"
#include "rendering/room_light.hpp"
#include "rendering/spawn_fade.hpp"
#ifdef WOWEE_VR
#include "xr/xr_elbow.hpp"
#include "xr/xr_shoulder.hpp"
#include "xr/xr_wrist_twist.hpp"
#endif

#include "pipeline/m2_loader.hpp"
#include "pipeline/blp_loader.hpp"
#include <vulkan/vulkan.h>
#include <vk_mem_alloc.h>
#include <glm/glm.hpp>
#include <memory>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <string>
#include <utility>
#include <future>
#include <deque>
#include <condition_variable>
#include <mutex>
#include <atomic>

namespace wowee {
namespace pipeline { class AssetManager; }
namespace rendering {

// Forward declarations
class Camera;
class VkContext;
class VkTexture;
class M2Renderer;

// Enchant visual (glint, glow) attached to a weapon at one of the weapon model's
// own item-visual attachment points.
struct WeaponEffectAttachment {
    uint32_t effectModelId;
    uint32_t effectInstanceId;
    glm::vec3 offset;          // attachment position on the weapon model
};

// Weapon attached to a character instance at a bone attachment point
struct WeaponAttachment {
    uint32_t weaponModelId;
    uint32_t weaponInstanceId;
    uint32_t attachmentId;     // 1=RightHand, 2=LeftHand
    uint16_t boneIndex;
    glm::vec3 offset;
    glm::mat4 localTransform{1.0f}; // sheath/hand orientation after attachment point
    float sheathPush = 0.0f;   // smoothed outward push when the arm swings into the blade
    std::vector<WeaponEffectAttachment> effects;
    // A held item that is a light - a lantern, a torch - burns in M2Renderer,
    // which has the reflections, particles and lights this renderer lacks.
    uint32_t glowModelId = 0;
    uint32_t glowInstanceId = 0;
};

/**
 * Character renderer for M2 models with skeletal animation
 *
 * Features:
 * - Skeletal animation with bone transformations
 * - Keyframe interpolation (linear position/scale, slerp rotation)
 * - Vertex skinning (GPU-accelerated via bone SSBO)
 * - Texture loading from BLP via AssetManager
 */
class CharacterRenderer {
public:
    CharacterRenderer();
    ~CharacterRenderer();

    [[nodiscard]] bool initialize(VkContext* ctx, VkDescriptorSetLayout perFrameLayout, pipeline::AssetManager* am,
                    VkRenderPass renderPassOverride = VK_NULL_HANDLE,
                    VkSampleCountFlagBits msaaSamples = VK_SAMPLE_COUNT_1_BIT);
    void shutdown();
    void clear();  // Remove all models/instances/textures but keep pipelines/pools

    void setAssetManager(pipeline::AssetManager* am) { assetManager = am; }
    /// Where held items that carry their own light draw their flame and glow.
    /// Unset (the character preview), they are drawn without them.
    void setItemGlowRenderer(M2Renderer* renderer) { itemGlowRenderer_ = renderer; }
    /// Moves held lights to where update() posed them. Call once M2Renderer's
    /// own update, which runs alongside update() on a worker, has finished.
    void applyItemGlows();
    /// Characters standing in a building's room lit by it, as its doodads
    /// are, instead of by the sky: in a lit house at night the people drew
    /// dark and blue. Asked again when one moves half a yard, and every few
    /// seconds while outside any room. Main thread.
    void updateRoomLights(const RoomLightQuery& query, float now);

    bool loadModel(const pipeline::M2Model& model, uint32_t id);
    /** The same, taking the model rather than copying it. The copy is the
     *  dearest part of a load: a character model's animation tracks are
     *  thousands of small vectors, 30-44 ms of the 35-46 a creature's upload
     *  took in the frame. Use it wherever the model is not needed after. */
    bool loadModel(pipeline::M2Model&& model, uint32_t id);

    uint32_t createInstance(uint32_t modelId, const glm::vec3& position,
                           const glm::vec3& rotation = glm::vec3(0.0f),
                           float scale = 1.0f);

    // oneShotReturnAnim: animation to resume (looping) when a non-looping
    // animation finishes; 0 = Stand. Lets NPC one-shot emotes return to their
    // persistent work/state loop instead of idling.
    void playAnimation(uint32_t instanceId, uint32_t animationId, bool loop = true,
                       uint32_t oneShotReturnAnim = 0);
    /// Another variation of the animation just played, where the model has it.
    void setAnimationVariation(uint32_t instanceId, uint32_t variation);
    /// Play other animations on each arm alone, until the next playAnimation.
    void setArmAnimations(uint32_t instanceId, uint32_t leftArmAnim, uint32_t rightArmAnim);

    void update(float deltaTime, const glm::vec3& cameraPos = glm::vec3(0.0f));

    /** Pre-allocate GPU resources (bone SSBOs, descriptors) on main thread before parallel render. */
    void prepareRender(uint32_t frameIndex);
    void render(VkCommandBuffer cmd, VkDescriptorSet perFrameSet, const Camera& camera);
    void recreatePipelines();
    /// The five main-pass pipelines, which initialize() and
    /// recreatePipelines() both need and each used to describe.
    void buildMainPassPipelines(VkDevice device, VkRenderPass mainPass,
                                VkSampleCountFlagBits samples,
                                wowee::rendering::VkShaderModule& charVert,
                                wowee::rendering::VkShaderModule& charFrag);
    [[nodiscard]] bool initializeShadow(VkRenderPass shadowRenderPass);
    void renderShadow(VkCommandBuffer cmd, const glm::mat4& lightSpaceMatrix,
                      const glm::vec3& shadowCenter = glm::vec3(0), float shadowRadius = 1e9f);

    void setInstancePosition(uint32_t instanceId, const glm::vec3& position);
    void setInstanceRotation(uint32_t instanceId, const glm::vec3& rotation);
    void setInstanceTorsoYaw(uint32_t instanceId, float deltaYawRad);
    void moveInstanceTo(uint32_t instanceId, const glm::vec3& destination, float durationSeconds);
    void startFadeIn(uint32_t instanceId, float durationSeconds);
    void inheritSpawnFade(uint32_t instanceId, uint32_t parentId);
    void setInstanceOpacity(uint32_t instanceId, float opacity);
    float freezeSpawnOpacity(uint32_t instanceId);
    [[nodiscard]] const pipeline::M2Model* getModelData(uint32_t modelId) const;
    [[nodiscard]] const pipeline::M2Model* getInstanceModelData(uint32_t instanceId) const;
    void setActiveGeosets(uint32_t instanceId, const std::unordered_set<uint16_t>& geosets);
    /// Opt an instance into the Skin Extra head-detail batch. Only a character
    /// whose type 8 slot has been filled from CharSections should ask for it.
    void setDrawSkinExtra(uint32_t instanceId, bool enabled);

    /// Counts the head-batch diagnostic lines so it stops after a few.
    int headBatchCanaryCount_ = 0;
    void setGroupTextureOverride(uint32_t instanceId, uint16_t geosetGroup, VkTexture* texture);
    void setTextureSlotOverride(uint32_t instanceId, uint16_t textureSlot, VkTexture* texture);
    void clearTextureSlotOverride(uint32_t instanceId, uint16_t textureSlot);
    void setInstanceVisible(uint32_t instanceId, bool visible);
#ifdef WOWEE_VR
    /// Has the instance's head bone, and all that hangs from it, drawn into a
    /// point: a headset looks out from where the head is.
    void setInstanceHeadless(uint32_t instanceId, bool headless);
    /// Where a key bone's pivot is in the world, as the instance stands now
    /// and as its bones were last posed. False if it has no such bone.
    bool getInstanceKeyBoneWorld(uint32_t instanceId, int32_t keyBoneId, glm::vec3& out) const;
    /// GLB metres to the settled left forearm, only on the fitted glove and rig.
    bool meridianArm(uint32_t owner, glm::vec3& toElbow, int side = 1) const;
    bool leftCuffTransform(uint32_t instanceId, glm::mat4& out) const;
    /// Has an arm (0 left, 1 right) reach for a wrist in the world, turned as
    /// an OpenXR wrist joint is - -Z to the fingers, +Y the back of the hand -
    /// instead of playing its animation. Taken against where the instance
    /// stands now: set it after the instance is placed for the frame.
    /// `fingerBend`, if given, is how far each finger bends towards the palm,
    /// in radians: thumb, index, middle, ring and little, at the knuckle and
    /// then beyond it - ten in all. The fingers keep their animation without.
    /// `thumbAim`, where there is one, is two directions in the wrist's own
    /// axes - the thumb's metacarpal and proximal phalanx - which the thumb's
    /// two bones are turned to instead of being bent.
    enum class ArmInput { ClearFrame, Lost, Controller, Tracked, Fake };
    struct ArmPlacement {
        glm::vec2 neckTarget{0.0f};  // horizontal world position, same head sample as the wrists
        glm::vec2 bodyOffset{0.0f};  // applied before animation
        static glm::vec2 within(glm::vec2 offset);
    };
    void setInstanceArmReach(uint32_t instanceId, int arm, ArmInput input, const glm::vec3& wrist = glm::vec3(0.0f),
                             const glm::mat3& wristTurn = glm::mat3(1.0f), const float* fingerBend = nullptr,
                             const glm::vec3* thumbAim = nullptr, const ArmPlacement* placement = nullptr);
    /// Draws only the instance's forearms and hands, and of what hangs from
    /// it only what the hands hold; it casts no shadow meanwhile.
    void setInstanceArmsOnly(uint32_t instanceId, bool armsOnly);
    /// Moves the instance and what it holds by `by`, its bones as they are:
    /// a last placement after they are posed, once the head is known.
    // Read-only snapshot during both eye passes. No changes to simulation transforms.
    void prepareAvatar(uint32_t owner, glm::vec3 base, glm::vec2 bodyOffset, glm::vec2 neck,
                       bool local, bool measure);
    void setAvatarProbeEye(uint32_t eye, glm::vec3 offset, const glm::mat4& view,
                           const glm::mat4& projection, glm::vec2 extent);
    void beginAvatarEye(uint32_t eye) { avatarDrawing_ = !avatarParts_.empty(); avatarEye_ = eye; }
    void endAvatarEye() { avatarDrawing_ = false; }
    void clearLateWrist() { lateOwner_ = 0; lateItems_.clear(); }
    bool drawLateWrist(uint32_t owner, int side, const glm::mat3& trackingToWorld,
                       glm::vec3 shift, const glm::mat3& turn);
    void nudgeInstance(uint32_t instanceId, const glm::vec3& by);
#endif
    void removeInstance(uint32_t instanceId);
    bool getAnimationState(uint32_t instanceId, uint32_t& animationId, float& animationTimeMs, float& animationDurationMs) const;
    /// Footfall ($FSD) event times in ms for the sequence the instance is
    /// currently playing; nullptr if the model has none for that sequence.
    [[nodiscard]] const std::vector<uint32_t>* getFootstepEventTimes(uint32_t instanceId) const;
    [[nodiscard]] bool hasAnimation(uint32_t instanceId, uint32_t animationId) const;
    bool getAnimationSequences(uint32_t instanceId, std::vector<pipeline::M2Sequence>& out) const;
    bool getInstanceModelName(uint32_t instanceId, std::string& modelName) const;
    bool getInstanceBounds(uint32_t instanceId, glm::vec3& outCenter, float& outRadius) const;

    /// How tall this character stands, from its feet to the top of its head,
    /// with its scale applied. The model origin is at the feet.
    bool getInstanceHeight(uint32_t instanceId, float& outHeight) const;

    /// Where one of the skeleton's named bones sits, in model Z with the
    /// instance's scale applied. The key bone ids are WoW's own: 4 is the
    /// lower spine, 6 the head, 7 the jaw.
    ///
    /// A bone is where a thing actually is. A fraction of the bounding box is
    /// where it usually is, which is not the same for a race whose hair is
    /// half the distance from its chin to the top of the box.
    bool getInstanceKeyBonePivotZ(uint32_t instanceId, int32_t keyBoneId, float& outZ) const;
    bool getInstanceFootZ(uint32_t instanceId, float& outFootZ) const;
    bool getInstancePosition(uint32_t instanceId, glm::vec3& outPos) const;

    /** Debug: Log all available animations for an instance */
    void dumpAnimations(uint32_t instanceId) const;

    /** Attach a weapon model to a character instance at the given attachment point. */
    bool attachWeapon(uint32_t charInstanceId, uint32_t attachmentId,
                      const pipeline::M2Model& weaponModel, uint32_t weaponModelId,
                      const std::string& texturePath,
                      const glm::mat4& localTransform = glm::mat4(1.0f));

    /** Detach a weapon from the given attachment point (drops its enchant effects too). */
    void detachWeapon(uint32_t charInstanceId, uint32_t attachmentId);

    // Free a model's GPU buffers and map entry once no instance references it.
    // For per-instance model ids (weapons/effects/player composites, which get
    // a fresh id per attach or spawn) - without this every reload or despawn
    // leaked the model. Do NOT call for displayId-keyed NPC models; those are
    // cached across despawn/respawn on purpose. Buffers are destroyed via the
    // frame-fence deferral path; shared textures stay in the cache.
    void unloadModelIfUnused(uint32_t modelId);

    // Model id an instance renders with (0 if the instance doesn't exist).
    [[nodiscard]] uint32_t getInstanceModelId(uint32_t instanceId) const {
        auto it = instances.find(instanceId);
        return it != instances.end() ? it->second.modelId : 0;
    }

    /**
     * Attach an enchant visual to the weapon at the given attachment point.
     * visualSlot is the ItemVisuals.dbc slot (0-4), which selects the attachment
     * point on the weapon model the effect hangs from.
     */
    bool attachWeaponEffect(uint32_t charInstanceId, uint32_t attachmentId, uint32_t visualSlot,
                            const pipeline::M2Model& effectModel, uint32_t effectModelId);

    /** Remove all enchant visuals from the weapon at the given attachment point. */
    void detachWeaponEffects(uint32_t charInstanceId, uint32_t attachmentId);

    /** Mark an instance as a scene backdrop: no culling, no character material heuristics. */
    void setInstanceSceneModel(uint32_t instanceId, bool isScene);


    /** Get the world-space transform of an attachment point on an instance. */
    bool getAttachmentTransform(uint32_t instanceId, uint32_t attachmentId, glm::mat4& outTransform);

    [[nodiscard]] size_t getInstanceCount() const { return instances.size(); }

    // Normal mapping / POM settings
    void setNormalMappingEnabled(bool enabled) { normalMappingEnabled_ = enabled; }
    void setNormalMapStrength(float strength) { normalMapStrength_ = strength; }
    void setPOMEnabled(bool enabled) { pomEnabled_ = enabled; }
    void setPOMQuality(int quality) { pomQuality_ = quality; }

    // Fog/lighting/shadow are now in per-frame UBO - keep stubs for callers that haven't been updated
    void setFog(const glm::vec3&, float, float) {}
    void setLighting(const float[3], const float[3], const float[3]) {}
    void setShadowMap(VkTexture*, const glm::mat4&) {}
    void clearShadowMap() {}

    // Pre-decoded BLP cache: set before calling loadModel() to skip main-thread BLP decode
    /// A skin put together in memory: the half of compositeTextures and
    /// compositeWithRegions that needs no GPU, and so no main thread.
    struct ComposedImage {
        std::vector<uint8_t> pixels;  // empty: the base could not be read
        int width = 0, height = 0;
        bool hasAlpha = false;
    };
    static ComposedImage composeLayers(pipeline::AssetManager& assets,
                                       const std::vector<std::string>& layerPaths,
                                       std::unordered_map<std::string, pipeline::BLPImage>* predecoded);
    static ComposedImage composeRegions(pipeline::AssetManager& assets, const std::string& basePath,
                                        const std::vector<std::string>& baseLayers,
                                        const std::vector<std::pair<int, std::string>>& regionLayers,
                                        std::unordered_map<std::string, pipeline::BLPImage>* predecoded);
    static std::string layersKey(const std::vector<std::string>& layerPaths);
    static std::string regionsKey(const std::string& basePath, const std::vector<std::string>& baseLayers,
                                  const std::vector<std::pair<int, std::string>>& regionLayers);
    /// Images composed ahead, by those keys; taken as they are used.
    void setComposedImages(std::unordered_map<std::string, ComposedImage>* images) { composedImages_ = images; }

    void setPredecodedBLPCache(std::unordered_map<std::string, pipeline::BLPImage>* cache) { predecodedBLPCache_ = cache; }

private:
    std::unordered_map<std::string, pipeline::BLPImage>* predecodedBLPCache_ = nullptr;
    std::unordered_map<std::string, ComposedImage>* composedImages_ = nullptr;
    /// The image composed ahead for this key, or `compose` run now.
    ComposedImage takeComposed(const std::string& key, const std::function<ComposedImage()>& compose);
    // GPU representation of M2 model
    struct M2ModelGPU {
        VkBuffer vertexBuffer = VK_NULL_HANDLE;
        VmaAllocation vertexAlloc = VK_NULL_HANDLE;
        VkBuffer indexBuffer = VK_NULL_HANDLE;
        VmaAllocation indexAlloc = VK_NULL_HANDLE;
        uint32_t indexCount = 0;
        uint32_t vertexCount = 0;

        pipeline::M2Model data;  // Original model data
        std::vector<glm::mat4> bindPose;  // Inverse bind pose matrices

        // Tight bind-pose bounds from rendered vertices. M2 header
        // boundingBox/boundingRadius describe collision geometry on many
        // creatures and can cover little more than their feet.
        glm::vec3 visualBoundMin{0.0f};
        glm::vec3 visualBoundMax{0.0f};
        float visualBoundRadius = 0.0f;

        // Textures loaded from BLP (indexed by texture array position)
        std::vector<VkTexture*> textureIds;

        // Cached batch render order sorted by (priorityPlane, materialLayer).
        // Built once at load time - the sort only depends on the model's static
        // batch metadata, so doing it per-instance per-frame in render() was
        // pure overhead.
        std::vector<size_t> sortedBatchIndices;
#ifdef WOWEE_VR
        // The triangles of the forearms and hands alone, for an instance
        // drawn arms only: x the first index of each batch's share, y how
        // many. Built the first time one is asked for.
        VkBuffer armIndexBuffer = VK_NULL_HANDLE;
        VmaAllocation armIndexAlloc = VK_NULL_HANDLE;
        std::vector<glm::uvec2> armBatchRange;
        bool armIndicesBuilt = false;
#endif

        // Pre-classified at load time to avoid per-batch string ops in render loop
        bool isKoboldFlame = false;
        bool isSkyBird = false;
    };

#ifdef WOWEE_VR
    // One display-frame snapshot shared by both eyes and shadow passes.
    struct AvatarPart {
        uint32_t id;
        glm::vec3 origin;
        int slot; // -1 body, -2 item visual, otherwise attachment ID
        bool inOccupiedHand = false;
    };
    std::vector<AvatarPart> avatarParts_;
    struct AvatarProbeEye {
        glm::mat4 view{1}, projection{1};
        glm::vec3 offset{};
    } avatarProbeEyes_[2];
    glm::vec2 avatarExtent_{};
    uint32_t avatarEye_ = 0, avatarFrame_ = 0;
    bool avatarDrawing_ = false, avatarLocal_ = false, avatarSample_ = false;
    glm::vec4 avatarOrigin(uint32_t id, const glm::mat4& model) const;
    uint32_t lateOwner_ = 0;
    int lateSide_ = 0;
    std::vector<glm::mat4> lateBones_;
    xr::TwistPalette lateTwist_;
    std::vector<std::pair<uint32_t,glm::mat4>> lateItems_;
    void uploadLateWrist(uint32_t owner, void* mapped) const;
    void lateItem(uint32_t id, glm::mat4& model) const;

    // Only the tracked avatar needs the arm hierarchy. Its model is fixed
    // for the lifetime of the instance, while the wrist targets change.
    struct ReachRig {
        explicit ReachRig(const pipeline::M2Model& model);
        int head = -1;
        bool uploadTwist(void* mapped) const;
        bool twistEnabled = false;
        xr::TwistPalette twist[2];
        struct Arm {
            int upper = -1, fore = -1, hand = -1;
            int first[5] = {-1, -1, -1, -1, -1};
            int second[5] = {-1, -1, -1, -1, -1};
            int thumbTip = -1;
            int fingerCount = 0;
            glm::mat3 wristBasis{1.0f};
            xr::ElbowState swivel;
            int clavicle = -1;
            xr::ShoulderState shoulder;
            xr::TwistHistory roll;
            std::vector<int> descendants;
        } arms[2];
        std::vector<uint8_t> posed;
    };
#endif

    // Character instance
    struct CharacterInstance {
        uint32_t id;
        uint32_t modelId;

        glm::vec3 position;
        glm::vec3 rotation;
        float scale;
        bool visible = true;  // For first-person camera hiding
        bool litItem = false;  // A held light: its faded pane is not drawn over the flame
        float torsoYawOverrideRad = 0.0f;
        // The room it stands in (updateRoomLights): ambient rgb with w 1 in a
        // room, its light's colour, the way to it. Pushed with the model matrix.
        glm::vec4 roomAmbient{0.0f};
        glm::vec4 roomDirect{0.0f};
        glm::vec4 roomToLight{0.0f, 0.0f, 1.0f, 0.0f};
        glm::vec3 roomCheckedAt{1e9f};
        float roomCheckTime = -1e9f;
#ifdef WOWEE_VR
        bool headless = false;  // see setInstanceHeadless
        // See setInstanceArmReach; the wrist in the model's own space.
        bool armReach[2] = {false, false};
        ArmInput armInput[2] = {ArmInput::Lost, ArmInput::Lost};
        std::unique_ptr<ReachRig> reachRig;
        bool armsOnly = false;  // see setInstanceArmsOnly
        unsigned stopProbeFrame = 0;  // fake wrists only, zero outside the probe
        bool anchorWrists = false;
        ArmPlacement armPlacement;
        glm::vec3 armReachAt[2] = {glm::vec3(0.0f), glm::vec3(0.0f)};
        glm::mat3 armReachTurn[2] = {glm::mat3(1.0f), glm::mat3(1.0f)};
        bool armFingers[2] = {false, false};
        float armFingerBend[2][10] = {};
        bool armThumbAimed[2] = {false, false};
        glm::vec3 armThumbAim[2][2] = {};
        std::vector<glm::mat4> boneLocals;  // each bone's own transform, while an arm reaches
#endif

        // Animation state
        uint32_t currentAnimationId = 0;
        int currentSequenceIndex = -1;  // Index into M2Model::sequences
        int armSequenceIndex[2] = {-1, -1};  // Left, right arm on their own sequences; -1 follows the body
        bool armSequenceLoops[2] = {false, false};  // Idle arm loops; a reaching arm holds its last frame
        std::vector<int8_t> boneArm;  // Per bone: 0 left arm, 1 right arm, -1 neither; built by setArmAnimations
        float animationTime = 0.0f;
        float globalSequenceTime = 0.0f; // Separate timer for global sequences (accumulates without wrapping at sequence duration)
        bool animationLoop = true;
        uint32_t oneShotReturnAnim = 0; // Anim to resume when a one-shot ends (0 = Stand)
        bool isDead = false;  // Prevents movement while in death state
        std::vector<glm::mat4> boneMatrices;  // Current bone transforms

        // Geoset visibility - which submesh IDs to render
        // Empty = render all (for non-character models)
        std::unordered_set<uint16_t> activeGeosets;
        /// Draw the Skin Extra (texture type 8) head-detail batch. True only
        /// where the instance has been set up to composite it - the player.
        bool drawSkinExtra = false;

        // Per-geoset-group texture overrides (group → VkTexture*)
        std::unordered_map<uint16_t, VkTexture*> groupTextureOverrides;

        // Per-texture-slot overrides (slot → VkTexture*)
        std::unordered_map<uint16_t, VkTexture*> textureSlotOverrides;

        // Weapon attachments (weapons parented to this instance's bones)
        std::vector<WeaponAttachment> weaponAttachments;

        float opacity = 1.0f; // set by stealth/ghost state
        SpawnFade spawnFade;

        // Movement interpolation
        bool isMoving = false;
        glm::vec3 moveStart{0.0f};
        glm::vec3 moveEnd{0.0f};
        float moveDuration = 0.0f;   // seconds
        float moveElapsed = 0.0f;

        // Override model matrix (used for weapon instances positioned by parent bone)
        bool hasOverrideModelMatrix = false;
        glm::mat4 overrideModelMatrix{1.0f};

        // Enchant visual attached to a weapon. Such a model is nothing but the
        // additive FX batches that attached weapons otherwise drop, and it still
        // needs its animation advanced even though its transform comes from the parent.
        bool isEffectModel = false;

        // An attached item whose bones move: its transform still comes from the
        // parent, and its own animation is played on top. Item models converted
        // from later clients sit by their root bone's animation - a helm's
        // stand sequence lowers it onto the head - and without it they hang
        // where the attachment point is, a hand's width above.
        bool animatesWhileAttached = false;

        // A scene rather than a character: the glue-screen backdrops. Two things
        // follow. Their origin can sit hundreds of units from their geometry, so
        // culling on it would drop them. And the material heuristics below exist to
        // rescue character textures - applied to a scene they erase it, because
        // Stormwind's walls are DXT5 with an unused alpha channel that the opaque
        // batches must ignore, exactly as the blend mode says.
        bool isSceneModel = false;


        // Bone update throttling for characters outside normal gameplay range.
        uint32_t boneUpdateCounter = 0;
        const M2ModelGPU* cachedModel = nullptr;  // Avoid per-frame hash lookups

        // Per-instance bone SSBO (double-buffered per frame)
        VkBuffer boneBuffer[2] = {};
        VmaAllocation boneAlloc[2] = {};
        void* boneMapped[2] = {};
        VkDescriptorSet boneSet[2] = {};
    };

    void setupModelBuffers(M2ModelGPU& gpuModel);
    void calculateBindPose(M2ModelGPU& gpuModel);
    void calculateBoneMatrices(CharacterInstance& instance);
#ifdef WOWEE_VR
    void reachArms(CharacterInstance& instance) const;
    void buildArmIndices(M2ModelGPU& gpuModel);
#endif
    glm::mat4 getBoneTransform(const pipeline::M2Bone& bone, float animTime, float globalSeqTime,
                               int sequenceIndex, const std::vector<uint32_t>& globalSeqDurations);
    [[nodiscard]] glm::mat4 getModelMatrix(const CharacterInstance& instance) const;
    void destroyModelGPU(M2ModelGPU& gpuModel, bool defer = false);
    /// Take a model whose GPU side is gone out of the map, its animation keys
    /// freed on another thread: an HD human has 143 thousand arrays of them.
    void dropModel(std::unordered_map<uint32_t, M2ModelGPU>::iterator it);
    void destroyInstanceBones(CharacterInstance& inst, bool defer = false);

    // Attachment point lookup helper - shared by attachWeapon() and getAttachmentTransform()
    bool findAttachmentBone(uint32_t modelId, uint32_t attachmentId,
                           uint16_t& outBoneIndex, glm::vec3& outOffset) const;

public:
    /**
     * Build a composited character skin texture by alpha-blending overlay
     * layers onto a base skin BLP. Returns the resulting VkTexture*.
     */
    VkTexture* compositeTextures(const std::vector<std::string>& layerPaths);

    /**
     * Build a composited character skin with explicit region-based equipment overlays.
     */
    VkTexture* compositeWithRegions(const std::string& basePath,
                                const std::vector<std::string>& baseLayers,
                                const std::vector<std::pair<int, std::string>>& regionLayers);

    /** Clear the composite texture cache (forces re-compositing on next call). */
    void clearCompositeCache();

    /** Load a BLP texture from MPQ and return VkTexture* (cached). */
    VkTexture* loadTexture(const std::string& path);
    [[nodiscard]] VkTexture* getTransparentTexture() const { return transparentTexture_.get(); }

    /** Replace a loaded model's texture at the given slot. */
    void setModelTexture(uint32_t modelId, uint32_t textureSlot, VkTexture* texture);
    /** The texture in each of a model's slots, as setModelTexture last left them. */
    [[nodiscard]] std::vector<VkTexture*> getModelTextures(uint32_t modelId) const;



private:
    // Create 1×1 fallback textures used when real textures are missing or still loading.
    // Called during both init and clear to ensure valid descriptor bindings at all times.
    void createFallbackTextures(VkDevice device);

    VkContext* vkCtx_ = nullptr;
    VkRenderPass renderPassOverride_ = VK_NULL_HANDLE;
    VkSampleCountFlagBits msaaSamplesOverride_ = VK_SAMPLE_COUNT_1_BIT;
    pipeline::AssetManager* assetManager = nullptr;

    // Vulkan pipelines (one per blend mode)
    VkPipeline opaquePipeline_ = VK_NULL_HANDLE;
    VkPipeline alphaTestPipeline_ = VK_NULL_HANDLE;
    VkPipeline alphaPipeline_ = VK_NULL_HANDLE;
    VkPipeline additivePipeline_ = VK_NULL_HANDLE;
    // Whole-instance fades (ghost form, spawn fade-in): alpha blend with depth
    // write kept on, so the faded model still self-occludes instead of showing
    // backfaces and under-armor skin through the body.
    VkPipeline translucentPipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;

    // Descriptor set layouts
    VkDescriptorSetLayout perFrameLayout_ = VK_NULL_HANDLE;  // set 0 (owned by Renderer)
    VkDescriptorSetLayout materialSetLayout_ = VK_NULL_HANDLE;  // set 1
    VkDescriptorSetLayout boneSetLayout_ = VK_NULL_HANDLE;  // set 2

    // Descriptor pool
    VkDescriptorPool materialDescPools_[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    struct MaterialDescriptorKey {
        VkImageView diffuse = VK_NULL_HANDLE;
        VkImageView normal = VK_NULL_HANDLE;
        VkSampler diffuseSampler = VK_NULL_HANDLE;
        VkSampler normalSampler = VK_NULL_HANDLE;
        bool operator==(const MaterialDescriptorKey&) const = default;
    };
    struct MaterialDescriptorKeyHash {
        size_t operator()(const MaterialDescriptorKey& key) const {
            const size_t a = std::hash<VkImageView>{}(key.diffuse);
            const size_t b = std::hash<VkImageView>{}(key.normal);
            const size_t c = std::hash<VkSampler>{}(key.diffuseSampler);
            const size_t d = std::hash<VkSampler>{}(key.normalSampler);
            return a ^ (b << 1) ^ (c << 2) ^ (d << 3);
        }
    };
    std::unordered_map<MaterialDescriptorKey, VkDescriptorSet, MaterialDescriptorKeyHash>
        materialDescriptorCache_[2];
    VkDescriptorPool boneDescPool_ = VK_NULL_HANDLE;
    std::shared_ptr<std::atomic<uint64_t>> boneDescPoolGeneration_ =
        std::make_shared<std::atomic<uint64_t>>(0);
    uint32_t lastMaterialPoolResetFrame_ = 0xFFFFFFFFu;

    // Material UBO ring buffer - pre-allocated per frame slot, sub-allocated each draw
    VkBuffer materialRingBuffer_[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VmaAllocation materialRingAlloc_[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    void* materialRingMapped_[2] = {nullptr, nullptr};
    uint32_t materialRingOffset_[2] = {0, 0};
    uint32_t materialUboAlignment_ = 256;  // minUniformBufferOffsetAlignment
    static constexpr uint32_t MATERIAL_RING_CAPACITY = 4096;

    // Texture cache
    struct TextureCacheEntry {
        std::unique_ptr<VkTexture> texture;
        std::unique_ptr<VkTexture> normalHeightMap;
        float heightMapVariance = 0.0f;
        size_t approxBytes = 0;
        uint64_t lastUse = 0;
        bool hasAlpha = false;
        bool colorKeyBlack = false;
        bool normalMapPending = false;  // deferred normal map generation
    };
    std::unordered_map<std::string, TextureCacheEntry> textureCache;
    struct NormalMapInfo {
        VkTexture* normalMap = nullptr;
        float heightMapVariance = 0.0f;
    };
    std::unordered_map<VkTexture*, NormalMapInfo> normalMapByTexPtr_;
    struct TextureProperties {
        bool hasAlpha = false;
        bool colorKeyBlack = false;
        // Whether that alpha is a silhouette or a mask for something else (a
        // specular mask, in art ported from later clients). BLPImage decides.
        bool alphaIsSilhouette = true;
    };
    std::unordered_map<VkTexture*, TextureProperties> texturePropsByPtr_;
    std::unordered_map<std::string, VkTexture*> compositeCache_;  // key → texture for reuse
    std::unordered_set<std::string> failedTextureCache_;  // negative cache for budget exhaustion
    std::unordered_map<std::string, uint64_t> failedTextureRetryAt_;
    std::unordered_set<std::string> loggedTextureLoadFails_;  // dedup warning logs
    uint64_t textureLookupSerial_ = 0;
    size_t textureCacheBytes_ = 0;
    uint64_t textureCacheCounter_ = 0;
    size_t textureCacheBudgetBytes_ = 1024ull * 1024 * 1024;
    uint32_t textureBudgetRejectWarnings_ = 0;
    std::unique_ptr<VkTexture> whiteTexture_;
    std::unique_ptr<VkTexture> transparentTexture_;
    std::unique_ptr<VkTexture> flatNormalTexture_;

    std::unordered_map<uint32_t, M2ModelGPU> models;
    std::unordered_map<uint32_t, CharacterInstance> instances;
    size_t roomLitCharacters_ = 0;  // last count logged by updateRoomLights

    uint32_t nextInstanceId = 1;

    // Normal map generation (same algorithm as WMO renderer)
    std::unique_ptr<VkTexture> generateNormalHeightMap(
        const uint8_t* pixels, uint32_t width, uint32_t height, float& outVariance);

    // Background normal map generation - CPU work on thread pool, GPU upload on main thread
    struct NormalMapResult {
        std::string cacheKey;
        std::vector<uint8_t> pixels;  // RGBA normal map output
        uint32_t width, height;
        float variance;
        uint32_t epoch = 0;  // normalMapEpoch_ when queued; older ones are dropped
    };
    // Completed results ready for GPU upload (populated by background threads)
    std::mutex normalMapResultsMutex_;
    std::condition_variable normalMapDoneCV_;  // signaled when pendingNormalMapCount_ reaches 0
    std::deque<NormalMapResult> completedNormalMaps_;
    std::atomic<int> pendingNormalMapCount_{0};  // in-flight background tasks
    // Bumped by clear(): results queued before it belong to the old map and are
    // dropped rather than waited for (only shutdown() waits for the threads).
    std::atomic<uint32_t> normalMapEpoch_{0};

    // Pure CPU normal map generation (thread-safe, no GPU access)
    /// Start deriving a normal/height map for a texture already in the cache.
    /// Called for every surface this renderer draws, whether it came from a
    /// file or was composited in memory.
    bool queueNormalMapGeneration(const std::string& cacheKey,
                                  std::vector<uint8_t> pixels,
                                  uint32_t width, uint32_t height);

    static NormalMapResult generateNormalHeightMapCPU(
        std::string cacheKey, std::vector<uint8_t> pixels, uint32_t width, uint32_t height);
public:
    void processPendingNormalMaps(int budget = 4);
private:

    // Normal mapping / POM settings
    bool normalMappingEnabled_ = true;
    float normalMapStrength_ = 0.8f;
    bool pomEnabled_ = true;
    int pomQuality_ = 1;  // 0=Low(16), 1=Medium(32), 2=High(64)

    // Maximum bones supported
    static constexpr int MAX_BONES = 240;
    uint32_t numAnimThreads_ = 1;
    std::vector<std::future<void>> animFutures_;
    std::vector<std::reference_wrapper<CharacterInstance>> toUpdate_;  // reused across frames

    // Held lights; see WeaponAttachment::glowModelId.
    uint32_t itemGlowModelFor(const pipeline::M2Model& item);
    void syncItemGlow(WeaponAttachment& attachment, bool show, const glm::mat4& matrix);
    void removeItemGlow(WeaponAttachment& attachment);
    M2Renderer* itemGlowRenderer_ = nullptr;
    struct PendingItemGlow {
        uint32_t instanceId;
        uint32_t attachmentId;
        bool show;
        glm::mat4 matrix;
    };
    std::vector<PendingItemGlow> pendingItemGlows_;
    std::unordered_map<std::string, uint32_t> itemGlowIds_;       // by the item's model name
    std::unordered_map<uint32_t, pipeline::M2Model> itemGlowModels_;  // to load again after a map change
    uint32_t nextItemGlowModelId_ = 998000;  // below the spell visuals' 999000

    // Shadow pipeline resources
    VkPipeline shadowPipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout shadowPipelineLayout_ = VK_NULL_HANDLE;
    /// The set the shadow pass binds. Five separate members before,
    /// built and torn down here and in three other renderers.
    ShadowParamsSet shadowParams_;

    /// Which texture a batch draws with. Shared by the main pass and the shadow
    /// pass, which needs it to cut a silhouette rather than a rectangle.
    [[nodiscard]] VkTexture* resolveBatchTexture(const CharacterInstance& inst,
                                   const M2ModelGPU& gm,
                                   const pipeline::M2Batch& b) const;

    /// Per-batch texture sets for alpha-keyed shadow casters, one pool per
    /// frame in flight and reset at the top of each frame's shadow pass. Same
    /// arrangement M2Renderer uses for its foliage shadows.
    static constexpr uint32_t kShadowTexPoolFrames = 2;
    VkDescriptorPool shadowTexPool_[kShadowTexPoolFrames] = {};
    std::unordered_map<VkImageView, VkDescriptorSet> shadowTexSetCache_;
    VkDescriptorSet shadowTexDescSet(VkTexture* tex, uint32_t frameIndex);
};

} // namespace rendering
} // namespace wowee
