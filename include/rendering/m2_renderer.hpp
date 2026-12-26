#pragma once

#include "rendering/collision_geometry.hpp"
#include "rendering/stereo_particle_bounds.hpp"
#include "rendering/m2_view_distance.hpp"
#include "rendering/spawn_fade.hpp"
#include "rendering/spatial_grid.hpp"
#include "rendering/shadow_params.hpp"

#include "pipeline/m2_loader.hpp"
#include "pipeline/blp_loader.hpp"
#include "pipeline/grass_clearing.hpp"
#include "rendering/m2_model_classifier.hpp"
#include "rendering/room_light.hpp"
#include "rendering/vk_frame_data.hpp"
#include <vulkan/vulkan.h>
#include <vk_mem_alloc.h>
#include <glm/glm.hpp>
#include <array>
#include <atomic>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <deque>
#include <string>
#include <functional>
#include <optional>
#include <random>
#include <chrono>
#include <future>
#include <algorithm>

namespace wowee {

namespace pipeline {
    class AssetManager;
}

namespace rendering {

class Camera;
class VkContext;
class VkTexture;
class HiZSystem;
class RtScene;

/// A soft glow that belongs to no model; see M2Renderer::setFreeGlows. Size
/// is half its side, in world units.
struct FreeGlow {
    glm::vec3 position;
    glm::vec4 color;
    float size;
};

// Ceiling on the bone matrices computed and uploaded for one M2 instance.
// WoW models run well past a hundred bones - the largest shipped model has
// 315 - and a vertex weighted to a bone above this ceiling would read outside
// its instance's range in the mega bone buffer, which is what threw stray
// spikes out of water elementals and other high-bone-count creatures.
inline constexpr uint32_t kMaxBonesPerInstance = 512;

/**
 * GPU representation of an M2 model
 */
struct M2ModelGPU {
    struct BatchGPU {
        VkTexture* texture = nullptr;  // from cache, NOT owned
        // A batch's second texture and how it combines with the first (the M2
        // combiner op 0-7, -1 for a one-texture batch): a sky's cloud card is
        // its clouds times a mask that fades the card out at its edges.
        VkTexture* texture2 = nullptr;  // from cache, NOT owned
        int8_t combine2 = -1;
        uint8_t uvSet2 = 0;
        uint16_t textureAnimIndex2 = 0xFFFF;  // its own texture animation, or none
        VkDescriptorSet materialSet = VK_NULL_HANDLE;  // set 1
        ::VkBuffer materialUBO = VK_NULL_HANDLE;
        VmaAllocation materialUBOAlloc = VK_NULL_HANDLE;
        void* materialUBOMapped = nullptr;  // cached mapped pointer (avoids per-frame vmaGetAllocationInfo)
        uint32_t indexStart = 0;   // offset in indices (not bytes)
        uint32_t indexCount = 0;
        int8_t priorityPlane = 0;  ///< draw order within the model
        bool hasAlpha = false;
        /// The alpha is a real silhouette, not an atlas leftover.
        bool alphaIsSilhouette = false;
        bool colorKeyBlack = false;
        glm::vec3 tint{1.0f};  ///< the batch's authored colour
        uint16_t textureAnimIndex = 0xFFFF; // 0xFFFF = no texture animation
        uint16_t blendMode = 0;   // 0=Opaque, 1=AlphaKey, 2=Alpha, 3=Add, etc.
        uint16_t materialFlags = 0; // M2 material flags (0x01=Unlit, 0x04=TwoSided, 0x10=NoDepthWrite)
        uint16_t submeshLevel = 0; // LOD level: 0=base, 1=LOD1, 2=LOD2, 3=LOD3
        uint8_t textureUnit = 0;  // UV set index (0=texCoords[0], 1=texCoords[1])
        uint8_t texFlags = 0;     // M2Texture.flags (bit0=WrapS, bit1=WrapT)
        bool lanternGlowHint = false; // Texture/model hints this batch is a glow-card billboard
        bool glowCardLike = false; // Batch likely is a flat emissive card that should be sprite-replaced
        bool preserveGlowMesh = false; // Keep emissive glass/fixture mesh below its glow sprite
        bool lanternGlass = false;     // A lantern's glass pane: a faint sprite, the pattern shows
        bool skyMoon = false;          // A sky model's moon disc (see skyMoonDirection)
        // Forge fire card: the flame/coals/glow batches of a forge, as opposed
        // to the masonry and ironwork the rest of the model is made of.
        bool forgeFireCard = false;
        // A sky model's star-point layer. Suppressed when the client draws its
        // own stars instead: the authored layer is a 256x256 compressed texture
        // magnified across the whole dome, which is soft at any resolution and
        // softer at a high one.
        bool starLayer = false;
        /// A cone of light drawn as geometry, picked out by its texture.
        ///
        /// Per batch rather than per model, because the model that carries the
        /// zeppelin's searchlight also carries its fins, its engine, a bike
        /// and a goblin pedlar - flagging the whole of HordeZepAnimation
        /// would have softened all of them and cut haze holes in the crew.
        bool volumetricBeam = false;
        uint8_t glowTint = 0; // 0=warm, 1=cool, 2=red
        float batchOpacity = 1.0f; // Resolved texture weight opacity (0=transparent, skip batch)
        // The batch's alpha as it animates, where it does: the colour track's
        // alpha and the texture weight, kept so a spell effect can fade as it
        // was authored to. `restAlpha` is what batchOpacity was given from
        // them at load, which an animated value replaces.
        std::shared_ptr<const pipeline::M2AnimationTrack> alphaTrack;
        std::shared_ptr<const pipeline::M2AnimationTrack> weightTrack;
        // The colour as it animates, where it does - a sky dome's tint over
        // the day. Sampled for an instance on a day clock.
        std::shared_ptr<const pipeline::M2AnimationTrack> rgbTrack;
        float restAlpha = 1.0f;
        glm::vec3 center = glm::vec3(0.0f); // Center of batch geometry (model space)
        float glowSize = 1.0f;              // Approx radius of batch geometry
        // Its geometry is in several places with nothing at its centre: glow
        // cards over four candles. A sprite at the centre would hang in the air.
        bool glowSpread = false;

        struct LightBoneAnchor {
            uint16_t bone = 0;
            // Sum of (vertex position * skin weight, skin weight), divided by
            // sampled vertex count. Transforming and summing these reproduces
            // the animated center of the skinned glow geometry.
            glm::vec4 weightedPoint{0.0f};
        };
        std::vector<LightBoneAnchor> lightBoneAnchors;
        uint16_t lightSuspensionBone = UINT16_MAX;
        glm::vec3 lightSuspensionPoint{0.0f};
    };

    ::VkBuffer vertexBuffer = VK_NULL_HANDLE;
    VmaAllocation vertexAlloc = VK_NULL_HANDLE;
    ::VkBuffer indexBuffer = VK_NULL_HANDLE;
    VmaAllocation indexAlloc = VK_NULL_HANDLE;
    uint32_t indexCount = 0;
    uint32_t vertexCount = 0;
    std::vector<BatchGPU> batches;

    glm::vec3 boundMin;
    glm::vec3 boundMax;
    float boundRadius = 0.0f;
    // The box around a foliage model's leaves (model space); half zero when
    // the model has none. See where it is filled in M2Renderer::loadModel.
    glm::vec3 crownCenter{0.0f};
    glm::vec3 crownHalf{0.0f};
    bool collisionSteppedFountain = false;
    bool collisionSteppedLowPlatform = false;
    bool collisionPlanter = false;
    bool collisionBridge = false;
    bool collisionSmallSolidProp = false;
    bool collisionNarrowVerticalProp = false;
    bool collisionTreeTrunk = false;
    bool collisionNoBlock = false;
    bool collisionStatue = false;
    bool isSmallFoliage = false;    // Small foliage (bushes, grass, plants) - skip during taxi
    bool isInvisibleTrap = false;   // Invisible trap objects (don't render, no collision)
    bool isGroundDetail = false;    // Ground clutter/detail doodads (special fallback render path)
    bool isWaterVegetation = false; // Cattails, reeds, kelp etc. near water (insect spawning)
    bool isFireflyEffect = false;   // Firefly/fireflies M2 (exempt from particle dampeners)
    bool isWaterfall = false;       // Waterfall model (ambient sound + splash particles)
    bool isFountain = false;        // Fountain model (heard as a looping splash)
    bool isBrazierOrFire = false;   // Brazier / campfire / bonfire model
    bool isGroundFire = false;      // Ground fire whose halo follows its lowest flame emitter
    bool isTorch = false;           // Wall-mounted or standing torch
    bool isForge = false;           // Smithy forge (contained fire, lights its surroundings)
    AmbientEmitterType ambientEmitterType = AmbientEmitterType::None;

    // A fire's own light for the headset (TASK_10): hearths, braziers,
    // campfires, torches. From the model's M2Light where it has one, else
    // from assets/fire_lights.cfg, else from its size. Unused unless the
    // renderer turns fire lights on (see M2Renderer::FireLightParams).
    struct FireLight {
        bool valid = false;
        float radius = 8.0f;
        glm::vec3 color{1.0f, 0.5f, 0.18f};
        float intensity = 1.2f;
        bool atLight = false;       // placed at the M2Light, not the flames
        bool lamp = false;          // behind glass: breathes slowly, makes no fire sound
        bool given = false;         // a lamp with no light of its own, lit by its line's numbers
        int16_t bone = -1;
        glm::vec3 position{0.0f};
    } fireLight;

    // Collision mesh with spatial grid (from M2 bounding geometry)
    struct CollisionMesh {
        std::vector<glm::vec3> vertices;
        std::vector<uint16_t> indices;
        uint32_t triCount = 0;

        struct TriBounds { float minZ, maxZ; };
        std::vector<TriBounds> triBounds;
        glm::vec3 boundsMin{0.0f};  // of all the vertices, set by build()
        glm::vec3 boundsMax{0.0f};

        static constexpr float CELL_SIZE = 4.0f;
        glm::vec2 gridOrigin{0.0f};
        int gridCellsX = 0, gridCellsY = 0;
        std::vector<std::vector<uint32_t>> cellFloorTris;
        std::vector<std::vector<uint32_t>> cellWallTris;

        void build();
        /// The triangles of one of the two cell arrays that a query box
        /// reaches. The two queries below differ only in which they pass.
        void gatherTrisInRange(const std::vector<std::vector<uint32_t>>& cells,
                               float minX, float minY, float maxX, float maxY,
                               std::vector<uint32_t>& out) const;

        void getFloorTrisInRange(float minX, float minY, float maxX, float maxY,
                                 std::vector<uint32_t>& out) const;
        void getWallTrisInRange(float minX, float minY, float maxX, float maxY,
                                std::vector<uint32_t>& out) const;
        [[nodiscard]] bool valid() const { return triCount > 0; }
    };
    CollisionMesh collision;

    std::string name;

    // Skeletal animation data (kept from M2Model for bone computation)
    std::vector<pipeline::M2Bone> bones;
    std::vector<pipeline::M2Sequence> sequences;
    std::vector<uint32_t> globalSequenceDurations;  // Loop durations for global sequence tracks
    bool hasAnimation = false;  // True if any bone has keyframes
    uint32_t rtMesh = ~0u;      // RtScene mesh, or ~0u when it does not cast
    bool isSmoke = false;       // True for smoke models (UV scroll animation)
    bool isSpellEffect = false;  // True for spell effect models (skip particle dampeners)
    bool followsEmitterEnabled = false; // Spell visual model: emitters obey enabledIn
    // Per emitter, the loaded model each of its particles is drawn as; 0 or
    // absent for a sprite. See setEmitterParticleModel.
    std::vector<uint32_t> emitterParticleModels;
    /// The last key of any batch colour or weight track: the length of the
    /// day for a "full day" sky whose one sequence is given no duration.
    float trackSpanMs = 0.0f;
    bool isInstancePortal = false; // Instance portal model (spin + glow)
    bool isPicturePortal = false;  // Its card is what is seen, not a stand-in for its sparks
    bool disableAnimation = false; // Keep foliage/tree doodads visually stable
    bool shadowWindFoliage = false; // Apply wind sway in shadow pass for foliage/tree cards
    bool isHangingCloth = false;    // Banner/flag/tapestry: sways from the end it is held by
    bool isStandingCloth = false;   // ...and that end is the foot of a planted pole
    bool isFoliageLike = false;     // Model name matches foliage/tree/bush/grass etc (precomputed)
    bool isElvenLike = false;       // Model name matches elf/elven/quel (precomputed)
    bool isLanternLike = false;     // Model name matches lantern/lamp/light (precomputed)
    bool isHeldLight = false;       // The shining part of a held item (M2Model::heldLight)
    float heldLightReach = 0.0f;    // its M2Light: reach in yards, 0 if it has no point light
    int heldLightBone = -1;
    glm::vec3 heldLightPosition{0.0f};
    glm::vec3 heldLightColor{1.0f};
    bool isCandle = false;          // A candle or candelabrum (by name)
    bool hasLanternGlass = false;   // Draws a lantern's glass panes (a batch's lanternGlass)
    bool hasLanternGlowCard = false; // a batch the glow sprites start from
    bool isKoboldFlame = false;     // Model name matches kobold+(candle/torch/mine) (precomputed)
    bool isLavaModel = false;       // Model name contains lava/molten/magma (UV scroll fallback)
    bool isSkyBird = false;         // Flying bird/bat doodad - hide until animation range
    bool isLightBeam = false;       // Lighthouse/light-ray beam - distant bones must keep updating
    bool isVolumetricBeam = false;  // Light drawn as geometry; softened at its silhouette
    /// Play the sequence forward, then backward, rather than looping it.
    ///
    /// A searchlight sweeps one way and then the other. Wrapping its timeline
    /// at the end of the sequence throws the beam back to where it started in
    /// a single frame, which reads as a jump - the light is at one side of the
    /// arc and then, without crossing the middle, at the other. Reversing
    /// instead is what the sweep actually is.
    bool pingPongAnim = false;
    /// Which bones the reversing clock applies to, one byte per bone.
    ///
    /// The searchlight shares HordeZepAnimation with the zeppelin's fins and
    /// propeller, and reversing the whole timeline turned the propeller
    /// backwards for half of every cycle. Only the bones the beam is actually
    /// skinned to run backward; everything else keeps looping forward.
    std::vector<uint8_t> pingPongBones;
    bool isTransportDoodad = false; // Animated ship sail/paddle child
    bool isBoat = false;            // Small boat; bobs if it turns out to be afloat
    bool scrollsTexture = false; // Either UV channel has translation keys.
    uint32_t extraInstanceRecords = 0; // Upper bound across LODs for a non-faded instance.
    bool hasTransparentBatches = false; // True if any batch uses alpha-blend or additive (blendMode >= 2)
    uint8_t availableLODs = 0;  // Bitmask: bit N set if any batch has submeshLevel==N

    // Particle emitter data (kept from M2Model)
    std::vector<pipeline::M2ParticleEmitter> particleEmitters;
    std::vector<VkTexture*> particleTextures;    // Resolved Vulkan textures per emitter
    std::vector<VkDescriptorSet> particleTexSets; // Pre-allocated descriptor sets per emitter (stable, avoids per-frame alloc)

    // Ribbon emitter data (kept from M2Model)
    std::vector<pipeline::M2RibbonEmitter> ribbonEmitters;
    std::vector<VkTexture*> ribbonTextures;       // Resolved texture per ribbon emitter
    std::vector<VkDescriptorSet> ribbonTexSets;   // Descriptor sets per ribbon emitter

    // Texture transform data for UV animation
    std::vector<pipeline::M2TextureTransform> textureTransforms;
    std::vector<uint16_t> textureTransformLookup;
    std::vector<int> idleVariationIndices;  // Sequence indices for idle variations (animId 0)

    [[nodiscard]] bool isValid() const { return vertexBuffer != VK_NULL_HANDLE && indexCount > 0; }
};

/**
 * A single M2 particle emitted from a particle emitter
 */
struct M2Particle {
    glm::vec3 position;
    glm::vec3 velocity;
    float life;        // current age in seconds
    float maxLife;     // total lifespan
    int emitterIndex;  // which emitter spawned this
    float tileIndex = 0.0f; // texture atlas tile index
    uint32_t modelInstance = 0; // the instance drawn for it, for a model particle
    float twinkleSeed = 0.0f;   // 0..1: whether it twinkles, and its phase
};

/**
 * Instance of an M2 model in the world
 */
struct M2Instance {
    uint32_t id = 0;     // Unique instance ID
    uint32_t modelId;
    glm::vec3 position;
    glm::vec3 rotation;  // Euler angles in degrees
    float scale;
    glm::mat4 modelMatrix;
    glm::mat4 invModelMatrix;
    // Its RtScene instance and the matrix last given to it; see syncRtScene.
    uint32_t rtInstance = ~0u;
    glm::mat4 rtMatrix{0.0f};
    glm::vec3 worldBoundsMin;
    glm::vec3 worldBoundsMax;
    // How much of its big flame particles a hearth still draws: less as its
    // fire volume (TASK_10) takes over. Set each frame by gatherLocalLights.
    mutable float flameParticleFade = 1.0f;

    // Animation state
    float animTime = 0.0f;       // Current animation time (ms)
    float globalSequenceTime = 0.0f; // Independent clock for global animation tracks
    float animSpeed = 1.0f;      // Animation playback speed
    int currentSequenceIndex = 0;// Index into sequences array
    float animDuration = 0.0f;   // Duration of current animation (ms)
    std::vector<glm::mat4> boneMatrices;

    // Idle variation state
    int idleSequenceIndex = 0;   // Default idle sequence index
    float variationTimer = 0.0f; // Time until next variation attempt (ms)
    bool playingVariation = false;// Currently playing a one-shot variation

    /// Stop at the end of the sequence and stay there.
    ///
    /// A door is a pose, not a performance: the server says open or closed and
    /// the model holds that. Without this a one-shot ran to its end and went
    /// back to the idle sequence, which for a door is the closed pose - so an
    /// open door swung open and shut itself, over and over.
    bool holdAtEnd = false;
    /// Played by the time of day - see M2Renderer::setInstanceDayClock. Its
    /// batches' colours and alphas follow their tracks, not their first keys.
    bool dayClock = false;

    /// Lit while the player is pressing on this instance: 0 none, 1 full.
    ///
    /// A game object has no selection circle - it is used rather than selected
    /// - so the press is the only thing that can say the click landed on this
    /// one and not the scenery beside it.
    float highlight = 0.0f;
    /// An alpha its owner sets on the whole model - the sky's crossfade
    /// between zones. Below one the instance is drawn in the blended pass
    /// alone, every layer of it, since an opaque layer cannot fade otherwise.
    float fade = 1.0f;

    // Particle emitter state
    std::vector<float> emitterAccumulators;  // fractional particle counter per emitter
    std::vector<M2Particle> particles;

    // Ribbon emitter state
    struct RibbonEdge {
        glm::vec3 worldPos;   // Spine world position when this edge was born
        glm::vec3 color;      // Interpolated color at birth
        float     alpha;      // Interpolated alpha at birth
        float     heightAbove;// Half-width above spine
        float     heightBelow;// Half-width below spine
        float     age;        // Seconds since spawned
    };
    // One deque of edges per ribbon emitter on this instance
    std::vector<std::deque<RibbonEdge>> ribbonEdges;
    std::vector<float> ribbonEdgeAccumulators; // fractional edge counter per emitter

    // Cached model flags (set at creation to avoid per-frame hash lookups)
    bool cachedHasAnimation = false;
    bool cachedDisableAnimation = false;
    bool cachedIsSmoke = false;
    bool cachedHasParticleEmitters = false;
    bool cachedIsGroundDetail = false;
    bool cachedIsInvisibleTrap = false;
    bool cachedIsInstancePortal = false;
    bool cachedIsSkyBird = false;
    bool cachedIsLightBeam = false;
    bool cachedIsTransportDoodad = false;
    bool cachedIsBoat = false;
    // Whether the boat sits on water: -1 not known yet, 0 no, 1 afloat.
    int8_t afloat = -1;
    uint8_t afloatTries = 0;
    float afloatRecheck = 0.0f;
    bool cachedIsValid = false;
    bool skipCollision = false;    // Fully non-collidable visual/effect instance
    bool skipWallCollision = false; // Blocks with its own mesh alone, never with a box made up for it
    // A doodad standing in a building's room: lit from within, not by the sky.
    glm::vec4 roomAmbient{0.0f};
    glm::vec4 roomDirect{0.0f};
    glm::vec4 roomToLight{0.0f};
    float cachedBoundRadius = 0.0f;
    glm::vec3 cachedCullCenter{0.0f};              // transformed visual-bounds center
    float cachedVisualRadius = 0.0f;               // transformed visual-bounds half diagonal
    // Pre-computed per-instance cull factors (depend only on static flags + scale +
    // bound radius), populated by recomputeCachedCullFactors(). The per-frame SSBO
    // upload just multiplies by the smoothed render distance and packs the rest.
    float cachedEffectiveMaxDistSqFactor = 1.0f;  // multiplied by maxRenderDistanceSq each frame
    /// +1 playing forward, -1 playing back. See M2ModelGPU::pingPongAnim.
    float animDir = 1.0f;
    /// The reversing clock, for the bones named in pingPongBones. The ordinary
    /// animTime beside it keeps looping, so the same model can sweep a beam
    /// back and forth while its propeller turns one way.
    float animTimeAlt = 0.0f;
    float cachedPaddedRadius = 0.0f;              // sphere radius used by the cull compute
    float portalSpinAngle = 0.0f;  // Accumulated spin angle for portal rotation
    const M2ModelGPU* cachedModel = nullptr;  // Avoid per-frame hash lookups

    // Consecutive frames this instance has been culled (capped at 3), used for
    // the HiZ `previouslyVisible` hysteresis.  Defaults to 2 ("not recently
    // visible") so a freshly spawned instance skips the HiZ test rather than
    // being judged against depth data that never contained it.
    uint8_t hizPrevCulledFrames = 2;
    uint8_t tracedHalo = 0; // 0 unknown, 1 far, 2 fading, 3 full, 4 multiple flames, 5 card
    bool traceWasVisible = false; // WOWEE_VISIBILITY_TRACE, follows swap-remove
    // Server game object (mailbox, chest, node, door): exempt from the adaptive
    // ambient-doodad distance, which collapses to ~200 units in a city and hid
    // interactable objects long before the server stopped sending them.
    // Set by the spawner; see M2_GAME_OBJECT_MIN_RENDER_DISTANCE.
    bool isGameObject = false;
    bool departingSign = false; // draw only, no collision, picking or placement reuse
    uint8_t signExitBands = 0; // eight opacity intervals seen in recorded blended draws
    // Where updateRoomLights last asked the building round this game object
    // for its room's light, and when (renderer time, seconds).
    glm::vec3 roomCheckedAt{1e9f};
    float roomCheckTime = -1e9f;

    // Part of a transport's hull as far as the eye goes: sails and rigging are
    // small models on a big ship, and at a small model's distance a departing
    // ship lost them and sailed on with bare masts.
    bool drawWithHull = false;
    glm::vec3 hullOrigin{0.0f};  // the carrying hull's position, when drawWithHull
    // Its live particles move with it: a flame in a lantern someone is carrying.
    bool carriesParticles = false;
    // Stands in a room of a moving hull: its light is kept off the hull's outside.
    bool lightStaysInRoom = false;
    // A building's doodad standing indoors: the building's placement and its
    // groups the doodad belongs to. Drawn only while one of them is.
    uint32_t buildingId = 0;
    std::vector<uint16_t> indoorGroups;
    // A game object drawn elsewhere than the server has it (updateObjectFixups):
    // where that is, and when it was last asked about.
    glm::vec3 fixedTo{1e9f};
    float fixupAskedAt = -1e9f;

    void recomputeCachedCullFactors();

    // Frame-skip optimization (update distant animations less frequently)
    uint8_t frameSkipCounter = 0;
    bool bonesDirty[2] = {false, false};  // Per-frame-index: set when bones recomputed, cleared after upload
    // Mega-bone slot this instance's bones were last uploaded to, per frame
    // index (0 = never uploaded; valid slots start at 1). Lets prepareRender
    // skip the memcpy when the bones are unchanged and still at the same slot.
    uint32_t megaBoneUploadedSlot[2] = {0, 0};

    // Per-instance bone SSBO (double-buffered) - legacy; see mega bone SSBO in M2Renderer
    ::VkBuffer boneBuffer[2] = {};
    VmaAllocation boneAlloc[2] = {};
    void* boneMapped[2] = {};
    VkDescriptorSet boneSet[2] = {};

    // Mega bone SSBO offset - base bone index for this instance (set per-frame in prepareRender)
    uint32_t megaBoneOffset = 0;

    void updateModelMatrix();
};

/**
 * A single smoke particle emitted from a chimney or similar M2 model
 */
struct SmokeParticle {
    glm::vec3 position;
    glm::vec3 velocity;
    float life = 0.0f;
    float maxLife = 3.0f;
    float size = 1.0f;
    float isSpark = 0.0f;  // 0 = smoke, 1 = ember/spark
    uint32_t instanceId = 0;
};

// The particle vertex shader's push constants, after the fragment shader's
// tile count and alpha key - matches Push in m2_particle.vert.glsl.
struct ParticleSizePush {
    float viewHeight = 0.0f;     // pixels in the image drawn into
    float legacyScale = 500.0f;  // pixels per unit for a negative size
};
inline constexpr uint32_t kParticleSizePushOffset = 16;

// M2 material UBO - matches M2Material in m2.frag.glsl (set 1, binding 2)
struct M2MaterialUBO {
    int32_t hasTexture;
    int32_t alphaTest;
    int32_t colorKeyBlack;
    float colorKeyThreshold;
    int32_t unlit;
    int32_t blendMode;
    float fadeAlpha;
    float interiorDarken;
    float specularIntensity;
    float emissiveBoost;
    // The batch's authored colour, from the M2's colour track, with any
    // flicker already folded in. Three scalars rather than a vec3 so the
    // std140 rules stay trivial.
    float tintR;
    float tintG;
    float tintB;
    /// Light drawn as geometry - a searchlight cone, a god ray, a shaft
    /// through a window. The fragment shader fades it out where the surface
    /// turns away from the eye, so the mesh's silhouette stops being an edge.
    int32_t volumetricBeam;
    /// A flame card. Fades out over the top of its own model, so the card's
    /// upper edge is not where the fire stops.
    int32_t fireCard;
    /// The second texture's combiner op (BatchGPU::combine2) and UV set.
    int32_t combine2;
    int32_t uvSet2;
    /// Foliage cut-outs: how far a leaf's normal leans to its crown's, and
    /// the wrap of the light; a negative wrap is the old per-card lighting.
    float foliageNormalBlend;
    float foliageWrap;
    /// Without a shadow map, how much light a tree's crown takes from what
    /// lies behind it.
    float foliageCrownShadow;
};

/// How foliage cut-outs are lit (TASK_09): the lean of a leaf's normal toward
/// its crown's, and the wrap of the light. WOWEE_FOLIAGE_NORMAL_BLEND (0-1)
/// and WOWEE_FOLIAGE_WRAP; WOWEE_FOLIAGE_LIGHT=0 is the old per-card lighting.
/// WOWEE_FOLIAGE_CROWN_SHADOW (0-1): in a frame without a shadow map, how much
/// of the light a crown takes from its own trunk and far side.
struct M2FoliageLighting {
    float normalBlend = 0.7f;
    float wrap = 0.5f;
    float crownShadow = 0.75f;
};
const M2FoliageLighting& m2FoliageLighting();

// M2 params UBO - matches M2Params in m2.vert.glsl (set 1, binding 1)
struct M2ParamsUBO {
    float uvOffsetX;
    float uvOffsetY;
    int32_t texCoordSet;
    int32_t useBones;
};

/**
 * M2 Model Renderer (Vulkan)
 *
 * Handles rendering of M2 models (doodads like trees, rocks, bushes)
 */
class WMORenderer;

class M2Renderer {
public:
    M2Renderer();
    ~M2Renderer();

    [[nodiscard]] bool initialize(VkContext* ctx, VkDescriptorSetLayout perFrameLayout,
                    pipeline::AssetManager* assets);
    /** Configure this renderer for camera-centered sky M2s before initialize(). */
    void setSkyMode(bool enabled) { skyMode_ = enabled; }
    void shutdown();

    [[nodiscard]] bool hasModel(uint32_t modelId) const;
    struct LoadTimes {
        double setup = 0, collision = 0, geometry = 0, buffers = 0, textures = 0;
        double materials = 0, submit = 0, descriptors = 0;
    };
    bool loadModel(const pipeline::M2Model& model, uint32_t modelId, LoadTimes* times = nullptr);
    /** Force-remove a model and all its GPU resources. Caller must ensure no instances reference it. */
    void unloadModel(uint32_t modelId);
    /** Mark a loaded model as a spell effect (full-brightness particles, no collision). */
    void markModelAsSpellEffect(uint32_t modelId, bool followsEmitterEnabled = false);
    /// Draw each particle of one of the model's emitters as an instance of
    /// another loaded model rather than as a sprite - the disease's skulls.
    void setEmitterParticleModel(uint32_t modelId, size_t emitterIndex, uint32_t particleModelId);

    /// Instances of the same model at the same spot are treated as one placement,
    /// which is right for the static world and wrong for anything whose position
    /// arrives later from a parent. Pass allowPositionDedup=false for a child
    /// instance created at a placeholder position - see the note in
    /// setInstanceTransform on why the placeholder key outlives the placement.
    uint32_t createInstance(uint32_t modelId, const glm::vec3& position,
                            const glm::vec3& rotation = glm::vec3(0.0f),
                            float scale = 1.0f,
                            bool allowPositionDedup = true);
    uint32_t createInstanceWithMatrix(uint32_t modelId, const glm::mat4& modelMatrix,
                                       const glm::vec3& position);

    void update(float deltaTime, const glm::vec3& cameraPos, const glm::mat4& viewProjection);

    /**
     * Render all visible instances (Vulkan)
     */
    /** Pre-allocate GPU resources (bone SSBOs, descriptors) on main thread before parallel render. */
    void prepareRender(uint32_t frameIndex, const Camera& camera);
    /** Dispatch GPU frustum culling compute shader on primary cmd before render pass. */
    void dispatchCullCompute(VkCommandBuffer cmd, uint32_t frameIndex, const Camera& camera);
    void render(VkCommandBuffer cmd, VkDescriptorSet perFrameSet, const Camera& camera,
                VkCommandBuffer blendCmd = VK_NULL_HANDLE,
                VkCommandBuffer cutoutCmd = VK_NULL_HANDLE, VkCommandBuffer foliageCmd = VK_NULL_HANDLE,
                bool specializeLeaves = false, bool vertexTint = false);

    /** Gather the nearest authored glow cards as inexpensive scene point lights. */
    uint32_t gatherLocalLights(const glm::vec3& cameraPos,
                               glm::vec4* outPosRadius,
                               glm::vec4* outColorIntensity,
                               uint32_t maxLights) const;

    /** Fire lights (TASK_10, the headset's): when on, the nearest fires -
     *  hearths, braziers, campfires, torches - light the scene from the
     *  flames with their own colour and reach and a livelier flicker, and
     *  come first in what gatherLocalLights returns. Off, fires light as
     *  they always have. `seconds` is the game's clock for the flicker. */
    struct FireLightParams {
        bool enabled = false;
        uint32_t maxLights = 8;
        float flicker = 0.15f;
        float seconds = 0.0f;
    };
    void setFireLightParams(const FireLightParams& p) { fireParams_ = p; }
    /** How many of the lights the last gatherLocalLights returned are fires
     *  (they are the first ones). */
    [[nodiscard]] uint32_t lastFireLightCount() const { return lastFireLightCount_; }
    /** Of the lights the last gatherLocalLights returned, bit i for light i:
     *  kept to its rooms for surfaces, glowing in the air all the same. */
    [[nodiscard]] uint64_t lastRoomHaloMask() const { return lastRoomHaloMask_; }
    /** How many lights the last gatherLocalLights chose from, and the distance
     *  by which the ones it took had faded out (light_budget.hpp). */
    [[nodiscard]] size_t lastLightCandidates() const { return lastLightCandidates_; }
    [[nodiscard]] float lastLightCutoff() const { return lastLightCutoff_; }
    /** Share of a fire light an interior WMO group takes on top of its baked
     *  light (fire_lights.cfg `interior_mix`). */
    [[nodiscard]] static float fireInteriorMix();

    /** The fires within `radius` of `center` to be heard: where their flames
     *  are and what kind (0 small fire or hearth, 1 large, 2 torch), the fires
     *  of one grate as one. From the fire registry, in the flat frame too. */
    struct FireSound {
        glm::vec3 position{0.0f};
        int kind = 0;
    };
    void gatherFireSounds(const glm::vec3& center, float radius, std::vector<FireSound>& out) const;
    /** The falling water within `radius` of `center` to be heard (TASK_13):
     *  waterfalls and fountains. A fall is heard at the point of its sheet
     *  nearest the listener, from the pool it falls into up to its top;
     *  kind 0 a small fall, 1 a tall one, 2 a fountain. */
    struct WaterSound {
        glm::vec3 position{0.0f};
        int kind = 0;
    };
    void gatherWaterSounds(const glm::vec3& center, float radius, std::vector<WaterSound>& out) const;
    /** The point lights this frame's shaders read, in their order. Each
     *  instance drawn is then given the bits of the ones that reach it. */
    void setLocalLights(const glm::vec4* posRadius, uint32_t count);

    /** Set the HiZ system for occlusion culling (Phase 6.3). nullptr disables HiZ. */
    void setHiZSystem(HiZSystem* hiz) { hizSystem_ = hiz; }

    /// Where loaded models register their geometry for the ray traced
    /// lighting. Static doodads only - animated models would cast their
    /// bind pose. Not given to the sky's renderer.
    void setRtScene(RtScene* scene) { rtScene_ = scene; }
    /// Water surface height near a point, for telling a moored boat from a beached one.
    void setWaterHeightQuery(std::function<std::optional<float>(float, float, float)> q) { waterHeightAt_ = std::move(q); }
    /// Bring the scene's instances in line with this renderer's, once a frame
    /// while the lighting is on.
    void syncRtScene();
    void setForceNoCull(bool v) { forceNoCull_ = v; }

    /** Ensure GPU→CPU cull output is visible to the host after a fence wait.
     *  Call after the early compute submission finishes (endSingleTimeCommands). */
    void invalidateCullOutput(uint32_t frameIndex);

    /**
     * Initialize shadow pipeline (Phase 7)
     */
    [[nodiscard]] bool initializeShadow(VkRenderPass shadowRenderPass);
    [[nodiscard]] bool hasShadowPipeline() const { return shadowPipeline_ != VK_NULL_HANDLE; }

    /**
     * Render depth-only pass for shadow casting
     */
    void renderShadow(VkCommandBuffer cmd, const glm::mat4& lightSpaceMatrix, float globalTime = 0.0f,
                      const glm::vec3& shadowCenter = glm::vec3(0), float shadowRadius = 1e9f);
    /// The shadow in two steps, for recording it on several threads: the
    /// casters gathered on one, then each slice of them recorded on its own.
    /// renderShadow is the two in a row. False when there is nothing to cast.
    bool prepareShadowCasters(const glm::mat4& lightSpaceMatrix, float shadowRadius);
    void recordShadowCasters(VkCommandBuffer cmd, const glm::mat4& lightSpaceMatrix, float globalTime,
                             uint32_t slice, uint32_t sliceCount) const;

    /**
     * Render M2 particle emitters (point sprites)
     */
    void renderM2Particles(VkCommandBuffer cmd, VkDescriptorSet perFrameSet,
                           const StereoParticleBounds* bounds = nullptr, ParticleRecordStats* stats = nullptr);
    // The model worker also binds the fallback depth set for glow sprites.
    // Only record concurrently after the main thread has allocated the pool.
    bool particleDepthReady() const { return particleDepthPool_ != VK_NULL_HANDLE; }

    /** Soft particles (TASK_10, the headset's): the particles fade where they
     *  meet the scene, by the depth under them - a copy of the eye's depth
     *  taken before they are drawn - and a flame's atlas frames blend into the
     *  next instead of stepping. `depthView` is that copy for frame-in-flight
     *  `frame`; set before the particles are recorded. Off, they draw as ever. */
    void setSoftParticles(bool on, uint32_t frame = 0, VkImageView depthView = VK_NULL_HANDLE,
                          VkImageView colorView = VK_NULL_HANDLE);

    /** Fire volumes (TASK_10, step 3, the headset's): the hearths, braziers and
     *  campfires within `maxDistance` burn as a ray-marched volume in a box
     *  round their flames, their big flame particles fading out as it fades
     *  in. Needs the soft particles' depth (setSoftParticles) and is drawn by
     *  renderFireVolumes, before the particles. */
    struct FireVolumeParams {
        bool enabled = false;
        float maxDistance = 15.0f;
        int steps = 20;
        bool heatHaze = false;   // the air over the flames wavers (needs the scene's colour copy)
        bool waterfallMist = false;  // the air at a waterfall's foot wavers in its spray (TASK_12)
        bool volumes = true;         // the fire volumes themselves (off: only the mist, say)
    };
    void setFireVolumeParams(const FireVolumeParams& p) { fireVolumeParams_ = p; }
    /// The water's level over a point, searched up to `reach` above it - for
    /// where a waterfall meets its pool. Unset: the foot of its model.
    void setWaterLevelQuery(std::function<std::optional<float>(const glm::vec3&, float)> q) {
        waterLevelQuery_ = std::move(q);
    }
    void renderFireVolumes(VkCommandBuffer cmd, VkDescriptorSet perFrameSet);
    [[nodiscard]] uint32_t fireVolumeCount() const { return static_cast<uint32_t>(fireVolumes_.size()); }
    /// The feet of the waterfalls given mist this frame: xyz where the fall
    /// meets its pool, w its width (TASK_12) - for the spray.
    [[nodiscard]] const std::vector<glm::vec4>& waterfallFeet() const { return waterfallFeet_; }

    /**
     * Render smoke particles from chimneys etc.
     */
    void renderSmokeParticles(VkCommandBuffer cmd, VkDescriptorSet perFrameSet);

    /**
     * Render M2 ribbon emitters (spell trails / wing effects)
     */
    void renderM2Ribbons(VkCommandBuffer cmd, VkDescriptorSet perFrameSet);

    void setInstancePosition(uint32_t instanceId, const glm::vec3& position);
    /// WOWEE_M2_CENSUS: what a model is actually drawn at, said once each.
    void censusInstance(const M2Instance& instance);

    void setInstanceTransform(uint32_t instanceId, const glm::mat4& transform);
    void setInstanceAnimationFrozen(uint32_t instanceId, bool frozen);
    /// Hold the first sequence at the frame for this point in the day, 0..1
    /// from midnight: a "full day" sky model plays its sequence over the day,
    /// stars at night and blue at noon, rather than looping in real time.
    void setInstanceDayClock(uint32_t instanceId, float dayFraction);
    /// Unit vector from a sky model to the moon disc it draws at this hour;
    /// false when the model has no moon.
    bool skyMoonDirection(uint32_t instanceId, glm::vec3& out) const;
    /// Play from the first frame, with bones to match.
    ///
    /// New instances start at a random point so placed doodads don't animate
    /// in lockstep, and take their first bones from a sibling that is already
    /// mid-animation. A spell cast has to start at its beginning instead.
    void restartInstanceAnimation(uint32_t instanceId);
    /// Play an animation once and stay on its last frame.
    ///
    /// skipToEnd puts the model there immediately, which is what a door that
    /// was already open when it came into view wants - the swing belongs to
    /// the moment it opens, not to the moment it is first seen.
    void setInstanceAnimationHeld(uint32_t instanceId, uint32_t animationId,
                                  bool skipToEnd);

    /// Light an instance while it is being pressed on. 0 clears it.
    void setInstanceHighlight(uint32_t instanceId, float amount);
    /// See M2Instance::fade.
    void setInstanceFade(uint32_t instanceId, float alpha);
    float detachSign(uint32_t instanceId);
    /// Take the light off whatever has it, whichever instance that was.
    void clearInstanceHighlights();
    /// Set the animation sequence by animation ID (e.g. anim::OPEN, anim::CLOSE).
    /// Finds the first sequence with matching ID. Unfreezes the instance and resets time.
    void setInstanceAnimation(uint32_t instanceId, uint32_t animationId, bool loop = true);
    /// Put an instance at this point of the sequence with this animation ID,
    /// for a caller that runs the clock itself. False if it has none.
    bool setInstanceAnimationTime(uint32_t instanceId, uint32_t animationId, float timeMs);
    /// The length of the sequence with this animation ID; 0 if there is none.
    [[nodiscard]] float getInstanceSequenceDuration(uint32_t instanceId, uint32_t animationId) const;
    /// Check if a model instance has a specific animation ID in its sequence table.
    [[nodiscard]] bool hasAnimation(uint32_t instanceId, uint32_t animationId) const;
    [[nodiscard]] float getInstanceAnimDuration(uint32_t instanceId) const;
    /// World-space visual bounding sphere of an instance (center + radius),
    /// used for cursor picking and selection circles. Returns false for an
    /// unknown instance or a degenerate (zero-radius) model.
    bool getInstanceBounds(uint32_t instanceId, glm::vec3& outCenter, float& outRadius) const;

    /// The world-space box of an instance's collision geometry.
    ///
    /// What a lift's deck actually covers, as opposed to how far its origin is
    /// from you. Boarding a generic M2 transport is decided on a radius around
    /// that origin, which is why standing beside an Undercity lift shaft
    /// attaches you to the car.
    bool getInstanceWorldBounds(uint32_t instanceId, glm::vec3& outMin, glm::vec3& outMax) const;
    /// The box of an instance's model in the model's own space, unscaled and
    /// unturned: where a model's shape sits round its origin.
    bool getInstanceModelBounds(uint32_t instanceId, glm::vec3& outMin, glm::vec3& outMax) const;

    /// The floor one named instance offers under a point, ignoring every other.
    ///
    /// Asked of a lift car, this is "is its deck under your feet" - which a box
    /// around the car cannot answer, because an axis-aligned box covers the
    /// doorway and the ground just outside it.
    std::optional<float> getInstanceFloorHeight(uint32_t instanceId,
                                                float glX, float glY, float glZ) const;

    /// The id of an instance's only animation, where it has exactly one.
    ///
    /// A door with no OPEN or CLOSE sequence of its own carries one animation
    /// and that animation is the opening. Undercity's lift doors are the case:
    /// one bone, one sequence, id 0, 3333ms.
    [[nodiscard]] std::optional<uint32_t> soleSequenceId(uint32_t instanceId) const;
    /// True while the instance is still live in the renderer. Owners that cache
    /// instance IDs (game objects, transports) use this to notice an instance
    /// that was dropped underneath them - e.g. by a renderer-wide clear - and
    /// respawn it instead of silently addressing a dead handle forever.
    [[nodiscard]] bool hasInstance(uint32_t instanceId) const {
        return instanceIndexById.find(instanceId) != instanceIndexById.end();
    }
    void removeInstance(uint32_t instanceId);
    void removeInstances(const std::vector<uint32_t>& instanceIds);
    /// Mark an instance as a server game object so the adaptive doodad render
    /// distance can't cull it while the server still considers it visible.
    void setInstanceIsGameObject(uint32_t instanceId, bool isGameObject);
    /// Draw this doodad as far as the WMO hull that carries it is drawn.
    void setInstanceDrawWithHull(uint32_t instanceId, bool drawWithHull);
    void setInstanceHullOrigin(uint32_t instanceId, const glm::vec3& origin);
    /// Move this instance's live particles with it when it moves.
    void setInstanceCarriesParticles(uint32_t instanceId, bool carries);
    /// Its light reaches a building's rooms and not the outside of its walls.
    void setInstanceLightStaysInRoom(uint32_t instanceId, bool stays);
    void setSkipCollision(uint32_t instanceId, bool skip);
    void setSkipWallCollision(uint32_t instanceId, bool skip);
    /// A WMO doodad standing in a room (pipeline::doodadRoomLights): drawn
    /// with the room's ambient and its own colour as a light from toLight,
    /// as the client lights it, instead of by the sun.
    void setInstanceRoomLight(uint32_t instanceId, const glm::vec3& ambient, const glm::vec3& direct,
                              const glm::vec3& toLight);
    using ObjectFixupQuery = std::function<bool(const glm::vec3& worldPos, const std::string& modelFile, glm::vec3& move)>;
    /// Game objects drawn aside of where the server has them, in a building of
    /// another model: each asked about until its building is there.
    void updateObjectFixups(const ObjectFixupQuery& query, float now);

    /// Game objects (setInstanceIsGameObject) lit as the doodads of the room
    /// they stand in: the server's chairs at a table drew by the night sky in
    /// a lit room. Asked again when one moves, and every few seconds until
    /// its building has streamed in. Main thread, with update() finished.
    void updateRoomLights(const RoomLightQuery& query, float now);
    void clear();
    /** Drop all instances but keep models in GPU memory. Cheap path for the
     *  editor's rebuild loop where the same model is re-instanced repeatedly. */
    void clearInstances();
    void cleanupUnusedModels();
    /// Keep a model resident even while it has no instances. Game object models
    /// are a small, bounded set (one per display ID actually encountered) that
    /// goes instance-free every time the player leaves an area and comes back -
    /// exactly the reap/reload churn seen in the field. Pinning them keeps that
    /// cycle out of the picture entirely; ambient doodads still get reaped.
    void setModelPinned(uint32_t modelId, bool pinned);
    /** Return and clear the model IDs evicted by cleanupUnusedModels() since the
     *  last call. Lets callers that track uploaded models drop stale entries. */
    std::vector<uint32_t> drainReapedModelIds();

    bool checkCollision(const glm::vec3& from, const glm::vec3& to,
                        glm::vec3& adjustedPos, float playerRadius = 0.5f) const;
    std::optional<float> getFloorHeight(float glX, float glY, float glZ, float* outNormalZ = nullptr,
                                        FloorReach reach = FloorReach::NearPlayer) const;

    /// Every doodad the floor query would consider here, and what each one
    /// contributes. The WMO side has had debugDumpGroupsAtPosition for this
    /// since the Undercity pull was first chased; the M2 side had nothing, so
    /// a floor that should have come from a lift deck and did not left no
    /// trace at all beyond "m2=-99999".
    void debugDumpFloorCandidatesAt(float glX, float glY, float glZ) const;
    [[nodiscard]] float raycastBoundingBoxes(const glm::vec3& origin, const glm::vec3& direction, float maxDistance) const;
    void setCollisionFocus(const glm::vec3& worldPos, float radius);

    void resetQueryStats();
    [[nodiscard]] double getQueryTimeMs() const { return queryTimeMs; }
    [[nodiscard]] uint32_t getQueryCallCount() const { return queryCallCount; }

    void recreatePipelines();

    /// Build the nine main-pass pipelines. Called by initialize() and again by
    /// recreatePipelines() after a device loss, which is the reason it exists:
    /// the two used to be separate copies of the same 190 lines.
    bool buildMainPassPipelines(VkDescriptorSetLayout perFrameLayout);

    // Stats
    [[nodiscard]] bool isInitialized() const { return initialized_; }
    [[nodiscard]] uint32_t getModelCount() const { return static_cast<uint32_t>(models.size()); }
    [[nodiscard]] uint32_t getInstanceCount() const { return static_cast<uint32_t>(instances.size()); }
    [[nodiscard]] uint32_t getTotalTriangleCount() const;
    [[nodiscard]] uint32_t leafDraws() const { return lastLeafDraws_; }
    [[nodiscard]] uint32_t specializedDraws() const { return lastSpecializedDraws_; }
    [[nodiscard]] uint32_t getDrawCallCount() const { return lastDrawCallCount; }

    /**
     * Append the 2D footprints of placed props touching the given window,
     * for the grass generator's clearings. Ground detail is skipped - it is
     * the clutter itself - and the footprint radius is capped so a tree
     * clears the ground at its trunk, not under its whole crown.
     */
    void collectGrassClearings(float minX, float minY, float maxX, float maxY,
                               std::vector<pipeline::GrassClearingSource>& out) const;

    // Lighting/fog/shadow are now in per-frame UBO; these are no-ops for API compat
    void setFog(const glm::vec3& /*color*/, float /*start*/, float /*end*/) {}
    void setLighting(const float /*lightDirIn*/[3], const float /*lightColorIn*/[3],
                     const float /*ambientColorIn*/[3]) {}
    void setShadowMap(uint32_t /*depthTex*/, const glm::mat4& /*lightSpace*/) {}
    void clearShadowMap() {}

    /// How far the furthest doodad drawn this frame was. See
    /// Renderer::logViewDistanceDiag.
    [[nodiscard]] float getFurthestDrawnDistance() const { return std::sqrt(furthestDrawnSq_); }
    /// How many particles to emit, as a fraction of what a model asks for -
    /// the game's Particle Density.
    ///
    /// Applied to the authored rate before the floor that holds flames
    /// together, so turning it down thins smoke, dust and spell effects while
    /// a candle keeps enough particles alive to still read as a flame. See the
    /// note in m2_renderer_particles.cpp: below that floor a fire does not get
    /// smaller, it disappears.
    void setParticleDensity(float density) {
        particleDensity_ = std::clamp(density, 0.05f, 1.0f);
    }
    [[nodiscard]] float particleDensity() const { return particleDensity_; }
    /// How far into the night it is, 0 by day to 1 once the sun is down: lamp
    /// halos and the light they throw are stronger for it.
    void setNightGlow(float night) { nightGlow_ = std::clamp(night, 0.0f, 1.0f); }
    /// Soft glows that belong to no model - a spell made ready in the hands -
    /// drawn with the lamps' sprites until set again.
    using FreeGlow = rendering::FreeGlow;
    void setFreeGlows(std::vector<FreeGlow> glows) { freeGlows_ = std::move(glows); }

    void setSuppressBakedStars(bool suppress) { suppressBakedStars_ = suppress; }
    void setInsideInterior(bool inside) { insideInterior = inside; }
    /// The camera shut in a building (WMORenderer::updateEnclosure): a model
    /// is drawn only if it stands in one of the building's groups the portals
    /// show, or is a game object; null draws everything.
    void setEnclosure(const WMORenderer* wmo) { enclosure_ = wmo; }
    /// The buildings whose rooms this frame's portal walk has judged, seen
    /// from outdoors (WMORenderer::roomsHidden).
    void setBuildings(const WMORenderer* wmo) { buildings_ = wmo; }
    void setInstanceIndoorGroups(uint32_t instanceId, uint32_t buildingId, std::vector<uint16_t> groups);
    struct RoomStats {
        unsigned tested = 0, shown = 0, floors = 0;
        double cullMs = 0;
    };
    const RoomStats& roomStats() const { return roomStats_; }
    void verifyEnclosure();
    /// The height of the image the next pass draws into - the window's, or
    /// an eye's - which sizes the particles.
    void setViewHeight(float height) { viewHeight_ = height; }

    /// Drop the ground clutter from this pass, for the ablation's clutter
    /// phase. Clutter is drawn by the thousand and shares this renderer with
    /// the world's doodads, so switching the whole pass off says what the two
    /// cost together and nothing about which of them it was.
    void setSkipGroundDetail(bool skip) { skipGroundDetail_ = skip; }

    /// Hold the doodads to this many yards, on top of whatever the density
    /// rule and the instance's own size allow. Zero lifts it.
    ///
    /// The ablation's far-doodad phase: these models have no LOD skins, so a
    /// tree a thousand yards off is drawn with every triangle it has to cover
    /// a few pixels. Whether that is where the time goes is a question about
    /// distance alone, and switching the whole pass off cannot answer it.
    void setDoodadDistanceCap(float yards) { doodadDistanceCapYards_ = yards; }

    /// The doodad view distance with that cap applied.
    float cappedViewDistance() const {
        return doodadDistanceCapYards_ > 0.0f
                   ? std::min(viewDistanceAbsolute_, doodadDistanceCapYards_)
                   : viewDistanceAbsolute_;
    }
    /// The furthest a doodad of a drawn hull can be from the camera, squared.
    float hullDoodadDistSq() const {
        const float reach = viewDistanceAbsolute_ + kTransportDrawMargin + kTransportDoodadSpan;
        return reach * reach;
    }
    /// This doodad's limit for this camera: all of it while its hull is in
    /// range and none once it is not, so the two go in the same frame. See
    /// WMORenderer's cull, which makes the same test on the same point.
    float hullDoodadMaxDistSq(const M2Instance& instance, const glm::vec3& camPos) const {
        const glm::vec3 toHull = instance.hullOrigin - camPos;
        const float reach = viewDistanceAbsolute_ + kTransportDrawMargin;
        return glm::dot(toHull, toHull) <= reach * reach ? hullDoodadDistSq() : 0.0f;
    }
    void setViewDistance(float distance) {
        viewDistanceRaw_ = std::clamp(distance, 400.0f, 2400.0f);
        // And the distance itself, as a ceiling. The scale multiplies a
        // constant tuned for scene density - 2800 yards where models are
        // sparse - so at 2400 it put doodads 5600 yards out while the terrain
        // and the WMOs both stop at the 2400 the player asked for. Distant
        // trees and buildings then stood on nothing.
        viewDistanceAbsolute_ = viewDistanceRaw_;
        recomputeViewDistanceScale();
    }

    /// How far the world's clutter is drawn, against how far the world is -
    /// the game's Environment Detail.
    ///
    /// View distance is how far there is anything to see; this is how much of
    /// the scenery inside that is worth drawing, and it only ever takes away.
    /// Above 1 it changes nothing: the ceiling above is the terrain's own, and
    /// a doodad past that is a tree standing on nothing, which is the fault
    /// that ceiling was added for.
    /// How far the ground cover is drawn - the game's Ground Clutter Radius.
    ///
    /// Its own distance rather than a share of the doodad one: grass stops
    /// between 70 and 140 yards in the original client while doodads run to
    /// the horizon, and the setting names those yards outright.
    void setGroundDetailDistance(float yards) {
        groundDetailMaxDistance_ = std::clamp(yards, 0.0f, 500.0f);
    }
    [[nodiscard]] float groundDetailDistance() const { return groundDetailMaxDistance_; }

    void setEnvironmentDetail(float detail) {
        environmentDetail_ = std::clamp(detail, 0.25f, 1.5f);
        recomputeViewDistanceScale();
    }
    [[nodiscard]] float environmentDetail() const { return environmentDetail_; }

    [[nodiscard]] std::vector<glm::vec3> getWaterVegetationPositions(const glm::vec3& camPos, float maxDist) const;

    // Pre-decoded BLP cache: set by terrain manager before calling loadModel()
    // so loadTexture() can skip the expensive assetManager->loadTexture() call.
    void setPredecodedBLPCache(std::unordered_map<std::string, pipeline::BLPImage>* cache) { predecodedBLPCache_ = cache; }

private:
    bool initialized_ = false;
    bool insideInterior = false;
    const WMORenderer* enclosure_ = nullptr;
    const WMORenderer* buildings_ = nullptr;
    [[nodiscard]] bool roomHidden(const M2Instance& instance) const;
    RoomStats roomStats_{};
    uint32_t verifyBuilding_ = 0;
    size_t verifyCursor_ = 0;
    unsigned verifyCount_ = 0, verifyMismatch_ = 0;
    float viewHeight_ = 1080.0f;
    pipeline::AssetManager* assetManager = nullptr;

    // Vulkan context
    VkContext* vkCtx_ = nullptr;

    // Vulkan pipelines (one per blend mode)
    VkPipeline opaquePipeline_ = VK_NULL_HANDLE;       // blend mode 0
    /// Cutout: leaves, ground clutter, anything the fragment shader alpha-tests.
    /// Blend disabled with alpha-to-coverage on, which is what turns the
    /// shader's sharpened alpha into per-sample coverage.
    VkPipeline cutoutPipeline_ = VK_NULL_HANDLE;
    VkPipeline leafPipeline_ = VK_NULL_HANDLE;
    VkPipeline tintedLeafPipeline_ = VK_NULL_HANDLE;
    /// The ablation's clutter phase; see setSkipGroundDetail.
    bool skipGroundDetail_ = false;
    /// The ablation's far-doodad phase; see setDoodadDistanceCap.
    float doodadDistanceCapYards_ = 0.0f;
    /// Said once: a foliage batch reached the shadow pass with no texture.
    mutable std::atomic<bool> warnedShadowNoTexture_{false};  // said once, from whichever thread
    /// Foliage casters drawn into the shadow map last frame, for spotting a
    /// caster count that swings while nothing is moving.
    uint32_t lastFoliageCasters_ = 0;
    VkPipeline alphaTestPipeline_ = VK_NULL_HANDLE;     // blend mode 1
    VkPipeline alphaPipeline_ = VK_NULL_HANDLE;         // blend mode 2
    VkPipeline alphaDepthPipeline_ = VK_NULL_HANDLE;    // blend mode 2 that writes depth (no 0x10 flag)
    VkPipeline additivePipeline_ = VK_NULL_HANDLE;      // blend mode 3+
    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;

    // Shadow rendering (Phase 7)
    VkPipeline shadowPipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout shadowPipelineLayout_ = VK_NULL_HANDLE;
    /// The set the shadow pass binds. Five separate members before,
    /// built and torn down here and in three other renderers.
    ShadowParamsSet shadowParams_;
    // Per-frame pools for foliage shadow texture descriptor sets (one per frame-in-flight)
    static constexpr uint32_t kShadowTexPoolFrames = 2;
    VkDescriptorPool shadowTexPool_[kShadowTexPoolFrames] = {};

    // Particle pipelines
    VkPipeline particlePipeline_ = VK_NULL_HANDLE;       // M2 emitter particles
    VkPipeline particleAdditivePipeline_ = VK_NULL_HANDLE; // Additive particle blend
    VkPipelineLayout particlePipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline smokePipeline_ = VK_NULL_HANDLE;           // Smoke particles
    VkPipelineLayout smokePipelineLayout_ = VK_NULL_HANDLE;

    // Ribbon pipelines (additive + alpha-blend)
    VkPipeline ribbonPipeline_ = VK_NULL_HANDLE;          // Alpha-blend ribbons
    VkPipeline ribbonAdditivePipeline_ = VK_NULL_HANDLE;  // Additive ribbons
    VkPipelineLayout ribbonPipelineLayout_ = VK_NULL_HANDLE;
    /// The per-frame set layout initialize() was given. recreatePipelines()
    /// runs long after that call and needs the same one.
    VkDescriptorSetLayout perFrameLayout_ = VK_NULL_HANDLE;

    // Descriptor set layouts
    VkDescriptorSetLayout materialSetLayout_ = VK_NULL_HANDLE;  // set 1
    VkDescriptorSetLayout boneSetLayout_ = VK_NULL_HANDLE;      // set 2
    VkDescriptorSetLayout particleTexLayout_ = VK_NULL_HANDLE;  // particle set 1 (texture only)
    // Particle set 2: the scene depth for soft particles - one per frame in
    // flight, and a stand-in (the white texture) when they are off.
    static constexpr uint32_t kSoftDepthFrames = 2;
    VkDescriptorPool particleDepthPool_ = VK_NULL_HANDLE;
    VkDescriptorSet particleDepthSets_[kSoftDepthFrames + 1] = {};
    VkImageView particleDepthViews_[kSoftDepthFrames] = {};
    // The scene's colour copy beside it, for the heat haze.
    VkDescriptorSet sceneColorSets_[kSoftDepthFrames] = {};
    VkImageView sceneColorViews_[kSoftDepthFrames] = {};
    bool softParticles_ = false;
    uint32_t softParticleFrame_ = 0;
    bool ensureParticleDepthSets();
    void bindParticleDepthSet(VkCommandBuffer cmd, bool soft) const;

    // Descriptor pools
    VkDescriptorPool materialDescPool_ = VK_NULL_HANDLE;
    VkDescriptorPool boneDescPool_ = VK_NULL_HANDLE;
    std::shared_ptr<std::atomic<uint64_t>> boneDescPoolGeneration_ =
        std::make_shared<std::atomic<uint64_t>>(0);
    static constexpr uint32_t MAX_MATERIAL_SETS = 16384;
    static constexpr uint32_t MAX_BONE_SETS = 16384;

    // Dummy identity bone buffer + descriptor set for non-animated models.
    // The pipeline layout declares set 2 (bones) and some drivers (Intel ANV)
    // require all declared sets to be bound even when the shader doesn't access them.
    ::VkBuffer dummyBoneBuffer_ = VK_NULL_HANDLE;
    VmaAllocation dummyBoneAlloc_ = VK_NULL_HANDLE;
    VkDescriptorSet dummyBoneSet_ = VK_NULL_HANDLE;

    // Mega bone SSBO - consolidates all per-instance bone matrices into a single buffer per frame.
    // Replaces per-instance bone SSBOs for fewer descriptor binds and enables GPU instancing.
    static constexpr uint32_t MEGA_BONE_MAX_INSTANCES = 4096;
    // Per-instance bone ranges are packed at their model's true bone count
    // rather than at a fixed stride, so the buffer is sized in matrices. The
    // budget matches the old 4096 x 128 slots; models under the old stride
    // now leave room for the ones above it.
    static constexpr uint32_t MEGA_BONE_MATRIX_CAPACITY = MEGA_BONE_MAX_INSTANCES * 128;
    ::VkBuffer megaBoneBuffer_[2] = {};
    VmaAllocation megaBoneAlloc_[2] = {};
    void* megaBoneMapped_[2] = {};
    VkDescriptorSet megaBoneSet_[2] = {};

    // GPU instance data SSBO - per-instance transforms, fade, bones for instanced draws.
    // Shader reads instanceData[push.instanceDataOffset + gl_InstanceIndex].
    struct M2InstanceGPU {
        glm::mat4 model;           // 64 bytes @ offset 0
        glm::vec2 uvOffset;        //  8 bytes @ offset 64
        float fadeAlpha;           //  4 bytes @ offset 72
        int32_t useBones;          //  4 bytes @ offset 76
        int32_t boneBase;          //  4 bytes @ offset 80
        int32_t boneCount;         //  4 bytes @ offset 84 - clamps skinning reads
        float highlight = 0.0f;    //  4 bytes @ offset 88 - pressed-on lift
        int32_t flags = {};        //  4 bytes @ offset 92 - bit 0: afloat (bobs on the water)
        uint32_t lightMask[2] = {};//  8 bytes @ offset 96 - local lights that reach it
        glm::vec2 uvOffset2{0.0f}; //  8 bytes @ offset 104 - the second texture's scroll
        // Lit from within a building's room (setInstanceRoomLight): ambient
        // rgb, w 1 in a room and 0 under the sky; its own light colour; the
        // way to that light (world, unit).
        glm::vec4 roomAmbient{0.0f};  // 16 bytes @ offset 112
        glm::vec4 roomDirect{0.0f};   // 16 bytes @ offset 128
        glm::vec4 roomToLight{0.0f};  // 16 bytes @ offset 144
    };
    // 5 MiB per slot initially. Only grow a retired slot, before its first
    // descriptor bind. Keep an upper bound of 20 MiB per slot.
    static constexpr uint32_t INITIAL_INSTANCE_DATA = 32768;
    static constexpr uint32_t MAX_INSTANCE_DATA = INITIAL_INSTANCE_DATA * 4;
    bool allocateInstanceBuffer(uint32_t slot, uint32_t capacity);
    uint32_t instanceCapacity_[2] = {};
    bool instanceCanGrow_[2] = {};
    uint32_t peakInstanceRecords_ = 0;
    std::chrono::steady_clock::time_point lastInstanceWarning_{};
    VkDescriptorSetLayout instanceSetLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool instanceDescPool_ = VK_NULL_HANDLE;
    ::VkBuffer instanceBuffer_[2] = {};
    VmaAllocation instanceAlloc_[2] = {};
    void* instanceMapped_[2] = {};
    VkDescriptorSet instanceSet_[2] = {};
    uint32_t instanceDataCount_ = 0; // reset each frame in render()

    // Every pixel used to test every local light, sixty-three of them in
    // Northshire, though a torch reaches eight yards and most pixels are lit
    // by none: that loop was most of what models cost the GPU. So each
    // instance carries a mask of the lights whose sphere touches its own, and
    // the shader walks only those. Set once a frame before recording, read
    // by the worker that records the models.
    std::array<glm::vec4, MAX_LOCAL_LIGHTS> localLights_{};
    uint32_t localLightCount_ = 0;
    std::array<uint32_t, 2> localLightMask(const M2Instance& instance) const;

    // GPU Frustum Culling via Compute Shader
    // Compute shader tests each M2 instance against frustum planes + distance, writes visibility[].
    // CPU reads back visibility to build sortedVisible_ without per-instance frustum/distance tests.
    struct CullInstanceGPU {        // matches CullInstance in m2_cull.comp.glsl (32 bytes, std430)
        glm::vec4 sphere;           // xyz = world position, w = padded radius
        float effectiveMaxDistSq;   // adaptive distance cull threshold
        uint32_t flags;             // bit 0 = valid, bit 1 = smoke, bit 2 = invisibleTrap
        float _pad[2] = {};
    };
    struct CullUniformsGPU {        // matches CullUniforms in m2_cull_hiz.comp.glsl (std140)
        glm::vec4 frustumPlanes[6]; // xyz = normal, w = distance         (96 bytes)
        glm::vec4 cameraPos;        // xyz = camera position, w = maxPossibleDistSq (16 bytes)
        uint32_t instanceCount;     //                                    (4 bytes)
        uint32_t hizEnabled;        // 1 = HiZ occlusion active           (4 bytes)
        uint32_t hizMipLevels;      // mip levels in HiZ pyramid          (4 bytes)
        uint32_t _pad2 = {};        //                                    (4 bytes)
        glm::vec4 hizParams;        // x=pyramidW, y=pyramidH, z=nearPlane, w=unused (16 bytes)
        glm::mat4 viewProj;         // current frame view-projection                 (64 bytes)
        glm::mat4 prevViewProj;     // previous frame VP for HiZ reprojection        (64 bytes)
    };                              // Total: 272 bytes
    static constexpr uint32_t MAX_CULL_INSTANCES = 24576;
    VkPipeline cullPipeline_ = VK_NULL_HANDLE;           // frustum-only (fallback)
    VkPipeline cullHiZPipeline_ = VK_NULL_HANDLE;        // frustum + HiZ occlusion
    VkPipelineLayout cullPipelineLayout_ = VK_NULL_HANDLE;  // frustum-only layout (set 0)
    VkPipelineLayout cullHiZPipelineLayout_ = VK_NULL_HANDLE; // HiZ layout (set 0 + set 1)
    VkDescriptorSetLayout cullSetLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool cullDescPool_ = VK_NULL_HANDLE;
    VkDescriptorSet cullSet_[2] = {};               // double-buffered
    ::VkBuffer cullUniformBuffer_[2] = {};           // frustum planes + camera + HiZ params (UBO)
    VmaAllocation cullUniformAlloc_[2] = {};
    void* cullUniformMapped_[2] = {};
    ::VkBuffer cullInputBuffer_[2] = {};             // per-instance bounding sphere + flags (SSBO)
    VmaAllocation cullInputAlloc_[2] = {};
    void* cullInputMapped_[2] = {};
    ::VkBuffer cullOutputBuffer_[2] = {};            // uint visibility[] (SSBO, host-readable)
    VmaAllocation cullOutputAlloc_[2] = {};
    void* cullOutputMapped_[2] = {};

    // HiZ occlusion culling (Phase 6.3) - optional, driven by Renderer
    HiZSystem* hizSystem_ = nullptr;

    RtScene* rtScene_ = nullptr;
    // RtScene instances this renderer owns, and per RtScene instance id the
    // sync generation that last saw it and the mesh it places.
    std::vector<uint32_t> rtOwned_;
    std::vector<uint64_t> rtSeen_;
    std::vector<uint32_t> rtMeshOf_;
    uint64_t rtSyncGeneration_ = 0;
    void registerRtModel(M2ModelGPU& gpuModel, const pipeline::M2Model& model);
    void releaseRtModel(M2ModelGPU& gpuModel);

    // Previous frame's view-projection for temporal reprojection in HiZ culling.
    // Stored each frame so the cull shader can project into the same screen space
    // as the depth buffer the HiZ pyramid was built from.
    glm::mat4 prevVP_{1.0f};

    // Instance IDs, in dispatch order, for the cull results a frame slot holds.
    //
    // The visibility SSBO is read back one full slot cycle after it is written:
    // dispatchCullCompute() records a dispatch into this frame's command buffer,
    // and render() reads the mapped output of the dispatch recorded on the SAME
    // slot ~2 frames earlier.  Array indices are not stable across that gap -
    // createInstance() appends and removeInstance() swap-removes, so slot i can
    // easily describe a different object by the time it is read.  Recording the
    // IDs lets render() match each result back to the instance it was computed
    // for.  cullSubmittedIds_ is the dispatch just recorded (results not ready);
    // cullReadableIds_ is the previous one, matching the mapped data now.
    std::vector<uint32_t> cullSubmittedIds_[2];
    std::vector<uint32_t> cullReadableIds_[2];

    // One per frame in flight (MAX_FRAMES_IN_FLIGHT): these are rewritten while
    // recording, and with a single buffer the next frame overwrote what the
    // GPU was still drawing. A headset's second eye, drawn last, showed it as
    // flames flickering in that eye alone.
    static constexpr uint32_t kFlameBufferFrames = 2;
    static constexpr size_t MAX_RIBBON_VERTS = 2048;  // 9 floats each
    ::VkBuffer ribbonVB_[kFlameBufferFrames] = {};
    VmaAllocation ribbonVBAlloc_[kFlameBufferFrames] = {};
    void* ribbonVBMapped_[kFlameBufferFrames] = {};
    ::VkBuffer smokeVB_[kFlameBufferFrames] = {};
    VmaAllocation smokeVBAlloc_[kFlameBufferFrames] = {};
    void* smokeVBMapped_[kFlameBufferFrames] = {};
    ::VkBuffer m2ParticleVB_[kFlameBufferFrames] = {};
    VmaAllocation m2ParticleVBAlloc_[kFlameBufferFrames] = {};
    void* m2ParticleVBMapped_[kFlameBufferFrames] = {};
    // Dedicated glow sprite vertex buffer (separate from particle VB to avoid data race)
    static constexpr size_t MAX_GLOW_SPRITES = 8000;
    ::VkBuffer glowVB_[kFlameBufferFrames] = {};
    VmaAllocation glowVBAlloc_[kFlameBufferFrames] = {};
    void* glowVBMapped_[kFlameBufferFrames] = {};

    std::unordered_map<uint32_t, M2ModelGPU> models;
    // Grace period for model cleanup: track when a model first became instanceless.
    // Models are only evicted after 60 seconds with no instances.
    std::unordered_map<uint32_t, std::chrono::steady_clock::time_point> modelUnusedSince_;
    std::unordered_set<uint32_t> pinnedModelIds_;
    // Model IDs evicted by cleanupUnusedModels() since the last drain. Owners that
    // cache "already uploaded" model IDs (e.g. TerrainManager) reconcile against
    // this so a reaped model is re-loaded instead of skipped as a stale hit.
    std::vector<uint32_t> reapedModelIds_;
    std::vector<M2Instance> instances;
    struct SignFade { uint32_t id; SpawnFade clock; };
    std::vector<SignFade> signFades_; // only newly spawned signs, independent of instance indices

    // O(1) dedup: key = (modelId, quantized x, quantized y, quantized z) → instanceId
    struct DedupKey {
        uint32_t modelId;
        int32_t qx, qy, qz; // position quantized to 0.1 units
        bool operator==(const DedupKey& o) const {
            return modelId == o.modelId && qx == o.qx && qy == o.qy && qz == o.qz;
        }
    };
    struct DedupHash {
        size_t operator()(const DedupKey& k) const {
            size_t h = std::hash<uint32_t>()(k.modelId);
            h ^= std::hash<int32_t>()(k.qx) * 2654435761u;
            h ^= std::hash<int32_t>()(k.qy) * 40503u;
            h ^= std::hash<int32_t>()(k.qz) * 12289u;
            return h;
        }
    };
    std::unordered_map<DedupKey, uint32_t, DedupHash> instanceDedupMap_;
    /// The instance of that model standing there already, 0 for none. An entry
    /// whose instance is gone or has moved on says nothing, and goes.
    uint32_t instanceAlreadyAt(const DedupKey& key);

    uint32_t nextInstanceId = 1;
    uint32_t lastDrawCallCount = 0, lastLeafDraws_ = 0, lastSpecializedDraws_ = 0;
    size_t modelCacheLimit_ = 6000;
    uint32_t modelLimitRejectWarnings_ = 0;

    VkTexture* loadTexture(const std::string& path, uint32_t texFlags = 0);
    std::unordered_map<std::string, pipeline::BLPImage>* predecodedBLPCache_ = nullptr;

    struct TextureCacheEntry {
        std::unique_ptr<VkTexture> texture;
        size_t approxBytes = 0;
        uint64_t lastUse = 0;
    };
    std::unordered_map<std::string, TextureCacheEntry> textureCache;
    struct TextureProperties {
        bool hasAlpha = false;
        bool alphaIsSilhouette = false;
        bool colorKeyBlack = false;
    };
    std::unordered_map<VkTexture*, TextureProperties> texturePropsByPtr_;
    size_t textureCacheBytes_ = 0;
    uint64_t textureCacheCounter_ = 0;
    size_t textureCacheBudgetBytes_ = 2048ull * 1024 * 1024;
    /// Make room for `bytesNeeded` by dropping textures nothing is looking at,
    /// oldest first. Returns what it actually freed.
    ///
    /// The cache hands out raw VkTexture* and a model's batches, particle
    /// emitters and ribbons all keep one, so age alone cannot decide: a
    /// referenced texture would leave those pointers dangling whatever
    /// lastUse says about it. What model unloading leaves behind is exactly
    /// what this collects.
    size_t evictUnreferencedTextures(size_t bytesNeeded);

    std::unordered_set<std::string> failedTextureCache_;
    /// Keys refused for want of budget rather than because the file is bad.
    /// Cleared when eviction frees something, so they are retried at once
    /// instead of waiting out a timer set when the cache was full.
    std::unordered_set<std::string> budgetRejected_;
    std::unordered_map<std::string, uint64_t> failedTextureRetryAt_;
    std::unordered_set<std::string> loggedTextureLoadFails_;
    uint64_t textureLookupSerial_ = 0;
    uint32_t textureBudgetRejectWarnings_ = 0;
    std::unique_ptr<VkTexture> whiteTexture_;
    std::unique_ptr<VkTexture> glowTexture_;
    VkDescriptorSet glowTexDescSet_ = VK_NULL_HANDLE;  // cached glow texture descriptor (allocated once)

    // Optional query-space culling for collision/raycast hot paths.
    CollisionFocus collisionFocus;

    void rebuildSpatialIndex();
    // The per-kind index lists only (smoke, portals, animated, ...), after
    // instances were swap-removed; leaves the grid and the id map alone.
    void clearAuxIndices();
    void appendAuxIndices(size_t index);
    void rebuildAuxIndices();
    void gatherCandidates(const glm::vec3& queryMin, const glm::vec3& queryMax, std::vector<size_t>& outIndices,
                          bool repeatsHarmless = false) const;

    SpatialGrid spatialGrid;
    std::unordered_map<uint32_t, size_t> instanceIndexById;
    std::vector<uint32_t> gameObjectIds_;  // for updateRoomLights; stale ids are dropped there
    size_t roomLitGameObjects_ = 0;        // last count logged by updateRoomLights
    // Instance to copy bone matrices from when spawning another of the same
    // model. Finding one by scanning every instance is O(n) per spawn, which
    // became 18ms for a single createInstance once a zone held tens of
    // thousands of them.
    std::unordered_map<uint32_t, uint32_t> boneSeedInstanceByModel_;
    // Collision scratch buffers are thread_local (see m2_renderer.cpp) for thread-safety.

    // Collision query profiling - atomic because getFloorHeight is dispatched
    // on async threads from camera_controller while the main thread reads these.
    mutable std::atomic<double> queryTimeMs{0.0};
    mutable std::atomic<uint32_t> queryCallCount{0};

    // Persistent render buffers (avoid per-frame allocation/deallocation)
    struct VisibleEntry {
        uint32_t index;
        uint32_t modelId;
        float distSq;
        float effectiveMaxDistSq;
        std::array<uint32_t, 2> lightMask;
    };
    // Each worker owns one slot until the render thread joins it. Reuse
    // capacity across frames and only merge slots used by the current pass.
    struct alignas(64) VisibleChunk {
        RoomStats rooms;
        std::vector<VisibleEntry> opaque;
        std::vector<VisibleEntry> transparent;
        size_t records = 0;
        float furthestSq = 0;
    };
    static constexpr uint32_t maxVisibilityChunks = 4;
    std::array<VisibleChunk, maxVisibilityChunks> visibilityChunks_;
    std::vector<VisibleEntry> sortedVisible_;  // Reused each frame
    std::vector<VisibleEntry> transparentVisible_; // Only models needing pass 2
    struct GlowSprite {
        glm::vec3 worldPos;
        glm::vec4 color;
        float size;
        // Half its side in world units; otherwise in the fixed scale the
        // sprites were tuned against.
        bool trueSize = false;
    };
    std::vector<GlowSprite> glowSprites_;  // Reused each frame
    std::vector<FreeGlow> freeGlows_;

    // Shadow-pass texture descriptor cache (reused each frame, cleared via pool reset)
    std::unordered_map<VkImageView, VkDescriptorSet> shadowTexSetCache_;
    /// The casters this frame, grouped by model: [0] solid, [1] foliage.
    ///
    /// The shadow pass used to walk every instance in the world twice - once
    /// per pass - and draw them in whatever order they happened to sit in,
    /// rebinding the vertex and index buffers whenever consecutive instances
    /// came from different models, and rebinding a batch's texture once per
    /// instance rather than once per batch. Culling once into these and
    /// sorting them by model turns both into once per model.
    ///
    /// Kept as members so a frame's worth of casters costs no allocation.
    std::vector<std::pair<uint32_t, uint32_t>> shadowCasters_[2];
    // What each part of the shadow cull found, on its own thread; see
    // prepareShadowCasters.
    static constexpr uint32_t kShadowCullParts = 5;
    std::vector<std::pair<uint32_t, uint32_t>> shadowCullParts_[kShadowCullParts][2];

    // Ribbon draw-call list (reused each frame)
    struct RibbonDrawCall {
        VkDescriptorSet texSet;
        VkPipeline      pipeline;
        uint32_t        firstVertex;
        uint32_t        vertexCount;
    };
    std::vector<RibbonDrawCall> ribbonDraws_;

    // Particle group structures (reused each frame)
    struct ParticleGroupKey {
        VkTexture* texture;
        uint8_t blendType;
        uint16_t tilesX;
        uint16_t tilesY;
        bool operator==(const ParticleGroupKey& other) const {
            return texture == other.texture &&
                   blendType == other.blendType &&
                   tilesX == other.tilesX &&
                   tilesY == other.tilesY;
        }
    };
    struct ParticleGroupKeyHash {
        size_t operator()(const ParticleGroupKey& key) const {
            size_t h1 = std::hash<uintptr_t>{}(reinterpret_cast<uintptr_t>(key.texture));
            size_t h2 = std::hash<uint32_t>{}((static_cast<uint32_t>(key.tilesX) << 16) | key.tilesY);
            size_t h3 = std::hash<uint8_t>{}(key.blendType);
            return h1 ^ (h2 * 0x9e3779b9u) ^ (h3 * 0x85ebca6bu);
        }
    };
    struct ParticleGroup {
        VkTexture* texture;
        uint8_t blendType;
        uint16_t tilesX;
        uint16_t tilesY;
        VkDescriptorSet preAllocSet = VK_NULL_HANDLE;
    };
    std::unordered_map<ParticleGroupKey, ParticleGroup, ParticleGroupKeyHash> particleGroups_;

    /// One run of particles written to the vertex buffer that share a group.
    ///
    /// The vertices used to be accumulated into a std::vector<float> per
    /// group - nine push_backs a particle - and then memcpy'd into the mapped
    /// buffer. They are written straight into it now, in the order they are
    /// walked, and a run is closed whenever the group changes. Particles from
    /// one emitter cluster together, so a run is roughly an emitter.
    ///
    /// That also fixes the upload: every group used to memcpy to offset zero
    /// and draw from vertex zero, so with more than one group on screen they
    /// all drew whichever group was copied last.
    struct ParticleRun {
        ParticleGroup* group = nullptr;
        uint32_t first = 0;
        uint32_t count = 0;
    };
    std::vector<ParticleRun> particleRuns_;
    /// Vertices the particle buffer holds. Not MAX_M2_PARTICLES, which is the
    /// cap on one instance's particles: this has to hold a whole frame's.
    static constexpr size_t MAX_M2_PARTICLE_VERTS = 32768;

    // Animation update buffers (avoid per-frame allocation)
    std::vector<size_t> boneWorkIndices_;        // Reused each frame
    std::vector<std::future<void>> animFutures_; // Reused each frame
    bool spatialIndexDirty_ = false;

    // Fast-path instance index lists (rebuilt in rebuildSpatialIndex / on create)
    std::vector<size_t> animatedInstanceIndices_;   // hasAnimation && !disableAnimation
    std::vector<size_t> particleOnlyInstanceIndices_; // !hasAnimation && hasParticleEmitters
    std::vector<size_t> particleInstanceIndices_;
    // A model can have a trail or attract insects without emitting any particles.
    std::vector<size_t> ribbonInstanceIndices_;
    std::vector<size_t> waterVegetationIndices_;
    // Instances whose animation clock anything reads: bones, particles,
    // ribbons, texture scrolling, a spell effect's fade, a boat. Advancing
    // the clock of every instance took two milliseconds a frame in a forest
    // of sixty thousand, nearly all of it trees and rocks whose clock nothing
    // reads, and each step a cache miss on a large struct.
    std::vector<size_t> timedInstanceIndices_;
    static bool clockMatters(const M2Instance& instance);
    // Instances of models that can light their surroundings - lanterns,
    // torches, fires, forges, lava. gatherLocalLights is asked every frame and
    // walked all ninety thousand instances to find the few hundred of these.
    std::vector<size_t> lightInstanceIndices_;
    /// A spell effect whose mesh is only what its particles are emitted
    /// from: a card or two, a few triangles. Such a mesh is not drawn. One
    /// or two batches used to be the whole test, and a Blizzard shard - one
    /// batch, 276 triangles of falling ice - was never drawn either.
    [[nodiscard]] static bool isEmissionOnlyMesh(const M2ModelGPU& model) {
        if (model.batches.size() > 2 || model.isPicturePortal) return false;
        uint32_t indices = 0;
        for (const auto& batch : model.batches) indices += batch.indexCount;
        return indices <= 36;
    }
    [[nodiscard]] static bool givesLight(const M2ModelGPU& model) {
        return model.isLanternLike || model.isTorch || model.isBrazierOrFire || model.isForge ||
               model.isLavaModel || model.fireLight.valid || model.isHeldLight;
    }
    FireLightParams fireParams_;
    /// Outdoor lamps at night in a headset (the fire light is on only there):
    /// their pool and glow, a little below a monitor's.
    [[nodiscard]] float headsetNightLamp() const {
        return fireParams_.enabled ? 1.0f - 0.15f * nightGlow_ : 1.0f;
    }
    mutable uint32_t lastFireLightCount_ = 0;
    mutable std::vector<uint32_t> tracedLampLights_; // last selection when tracing
    mutable uint64_t lastRoomHaloMask_ = 0;
    mutable size_t lastLightCandidates_ = 0;
    mutable float lastLightCutoff_ = 0.0f;
    FireVolumeParams fireVolumeParams_;
    struct FireVolume {
        glm::vec3 boxMin{0.0f};
        glm::vec3 boxMax{0.0f};
        float brightness = 1.0f;
        float seed = 0.0f;
        float pool = -1.0e6f;   // a waterfall mist's pool level: nothing wavers below it
    };
    mutable std::vector<FireVolume> fireVolumes_;
    mutable std::vector<FireVolume> waterfallMists_;  // boxes at the feet of near waterfalls (brightness = strength)
    mutable std::vector<glm::vec4> waterfallFeet_;
    std::function<std::optional<float>(const glm::vec3&, float)> waterLevelQuery_;
    mutable std::vector<size_t> fireVolumeInstances_;   // whose flame particles were faded
    VkPipeline fireVolumePipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout fireVolumeLayout_ = VK_NULL_HANDLE;
    VkPipeline fireHazePipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout fireHazeLayout_ = VK_NULL_HANDLE;

    // Smoke particle system
    std::vector<SmokeParticle> smokeParticles;
    std::vector<size_t> smokeInstanceIndices_;  // Indices into instances[] for smoke emitters
    std::vector<size_t> portalInstanceIndices_; // Indices into instances[] for spinning portals
    static constexpr int MAX_SMOKE_PARTICLES = 1000;
    float smokeEmitAccum = 0.0f;
    std::mt19937 smokeRng{42};

    // M2 particle emitter system
    static constexpr size_t MAX_M2_PARTICLES = 4000;
    std::mt19937 particleRng_{123};
    bool skyMode_ = false;
    std::function<std::optional<float>(float, float, float)> waterHeightAt_;
    // What the sky-model clock diagnostic last reported, so it prints on a
    // restart or once a second rather than every frame. See M2Renderer::update.
    uint32_t skyDiagInstanceId_ = 0;
    float skyDiagAnimTime_ = 0.0f;
    /// Whether the sky model was drawn last frame, so the cull
    /// diagnostic prints on a change rather than every frame.
    bool skyDiagWasDrawn_ = false;
    /// Sky batches that reached a draw call this frame, and the last counts
    /// reported, so the line prints on a change rather than every frame.
    uint32_t skyDiagDrawsOpaque_ = 0;
    uint32_t skyDiagDrawsTransparent_ = 0;
    uint32_t skyDiagLastOpaque_ = 0xFFFFFFFFu;
    uint32_t skyDiagLastTransparent_ = 0xFFFFFFFFu;

    // Cached camera state from update() for frustum-culling bones
    glm::vec3 cachedCamPos_ = glm::vec3(0.0f);
    float cachedMaxRenderDistSq_ = 0.0f;
    float smoothedRenderDist_ = 1000.0f;  // Smoothed render distance to prevent flickering
    /// The distance as asked for, kept so the scale can be rebuilt when the
    /// detail setting changes without the caller having to say it again.
    float viewDistanceRaw_ = 1200.0f;
    float environmentDetail_ = 1.0f;
    float groundDetailMaxDistance_ = 0.0f;   // 0 = no cap of its own
    void recomputeViewDistanceScale() {
        viewDistanceScale_ = (viewDistanceRaw_ / 1200.0f) * environmentDetail_;
    }
    float viewDistanceScale_ = 1.0f;
    float viewDistanceAbsolute_ = 1200.0f;
    /// Drop the sky model's baked star layer, because something else is
    /// drawing stars. See BatchGPU::starLayer.
    bool suppressBakedStars_ = false;
    float particleDensity_ = 1.0f;
    float nightGlow_ = 0.0f;
    float furthestDrawnSq_ = 0.0f;
    bool forceNoCull_ = false;

    // Thread count for parallel bone animation
    uint32_t numAnimThreads_ = 1;

    float interpFloat(const pipeline::M2AnimationTrack& track, float animTime,
                      float globalTime, int seqIdx,
                      const std::vector<uint32_t>& globalSeqDurations,
                      bool firstSequenceFallback = false);
    float interpFBlockFloat(const pipeline::M2FBlock& fb, float lifeRatio);
    /// The emitter's twinkle multiplier on this particle's size: 1 for a
    /// particle outside its twinkling share.
    static float twinkleScale(const pipeline::M2ParticleEmitter& em, const M2Particle& p);
    glm::vec3 interpFBlockVec3(const pipeline::M2FBlock& fb, float lifeRatio);
    void emitParticles(M2Instance& inst, const M2ModelGPU& gpu, float dt);
    void updateParticles(M2Instance& inst, float dt);
    /// Places an instance on every live model particle, and removes those
    /// whose particle or emitting instance is gone. After the particle pass:
    /// it creates instances, so no reference into instances survives it.
    void updateModelParticles();
    std::unordered_map<uint32_t, uint32_t> modelParticleOwner_;  // particle instance -> emitting instance
    std::vector<uint32_t> deadModelParticles_;
    // Spare particle instances by model, hidden at fade 0. Removing an
    // instance walks every instance to rebuild the index lists, and the
    // wolves' skulls die by the hundred a second.
    std::unordered_map<uint32_t, std::vector<uint32_t>> modelParticlePool_;
    void updateRibbons(M2Instance& inst, const M2ModelGPU& gpu, float dt);

    // Helper to allocate descriptor sets
    VkDescriptorSet allocateMaterialSet();
    VkDescriptorSet allocateBoneSet();

    // Helper to destroy model GPU resources
    void destroyModelGPU(M2ModelGPU& model);
    // Helper to destroy instance bone buffers.
    // When defer=true, destruction is scheduled via deferAfterFrameFence so
    // in-flight command buffers are not invalidated (use for streaming unload).
    /// Starts a new instance's animation and seeds its bones from a
    /// sibling of the same model, so it draws on the frame it spawns.
    /// Both spawn paths need it and each used to have its own copy.
    void seedInstanceAnimation(const M2ModelGPU& model, uint32_t modelId,
                               M2Instance& instance);
    void seedUnanimatedSequence(const M2ModelGPU& model, M2Instance& instance);

    void destroyInstanceBones(M2Instance& inst, bool defer = false);
};

} // namespace rendering
} // namespace wowee
