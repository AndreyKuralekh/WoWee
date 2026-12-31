// The renderer's half of a stereo frame: the two eye-sized targets, the
// per-frame data of each eye, and the pass that draws the world into them.
//
// These are members of rendering::Renderer, because drawing the world means
// calling Renderer::renderWorld with the renderer's own state pointed
// elsewhere. They live here so that renderer.cpp carries only the calls.

#include "rendering/renderer.hpp"

#include "core/logger.hpp"
#include "core/env_flag.hpp"
#include "game/game_handler.hpp"
#include "game/entity.hpp"
#include "xr/frame_trace.hpp"
#ifdef _WIN32
#include "../rendering/vr_sync_trace.hpp"
#endif
#include "rendering/animation_controller.hpp"
#include "rendering/camera.hpp"
#include "rendering/camera_controller.hpp"
#include "rendering/character_renderer.hpp"
#include "rendering/volumetric_fog.hpp"
#include "rendering/sun_shafts.hpp"
#include "rendering/m2_renderer.hpp"
#include "rendering/overlay_system.hpp"
#include "rendering/swim_effects.hpp"
#include "rendering/terrain_manager.hpp"
#include "rendering/water_renderer.hpp"
#include "rendering/wmo_renderer.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/vk_utils.hpp"
#include "xr/xr_glow.hpp"
#include "xr/xr_hands.hpp"
#include "xr/xr_belt.hpp"
#include "xr/xr_belt_inventory.hpp"
#include "xr/xr_belt_use.hpp"
#include "xr/xr_wrist_capture.hpp"
#include "xr/xr_system.hpp"

#include <SDL3/SDL.h>
#include <imgui.h>

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace wowee::rendering {

// The eyes' near plane: nearer than the flat client's half a yard, since a head
// gets closer to things. The water turns its depth copy into yards with it.
constexpr float kVrNearPlane = 0.1f;

struct Renderer::VrEyes {
    static constexpr uint32_t kEyeCount = 2;

    VkExtent2D extent{};
    AllocatedImage color[kEyeCount];
    AllocatedImage depth[kEyeCount];
    VkFramebuffer framebuffer[kEyeCount] = {};

    // What set 0 is for an eye: the frame's own per-frame data with that eye's
    // matrices. The buffer is read when the draw executes, not when it is
    // recorded, so each eye of each frame slot needs one of its own.
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkBuffer ubo[kEyeCount][MAX_FRAMES] = {};
    VmaAllocation uboAllocation[kEyeCount][MAX_FRAMES] = {};
    void* uboMapped[kEyeCount][MAX_FRAMES] = {};
    VkDescriptorSet set[kEyeCount][MAX_FRAMES] = {};

    // The same, once for both eyes: what the world is recorded against when
    // one recording serves the two of them. It holds the first eye's matrices
    // when the frame is submitted, and the second eye's are copied over them
    // on the GPU between the two passes - see vrRenderEyes.
    VkBuffer sharedUbo[MAX_FRAMES] = {};
    VmaAllocation sharedUboAllocation[MAX_FRAMES] = {};
    void* sharedUboMapped[MAX_FRAMES] = {};
    VkDescriptorSet sharedSet[MAX_FRAMES] = {};

    // The worker threads' command buffers, once more for each eye. The
    // renderer has one set per frame slot, which is enough to record the world
    // once; these are put in their place while an eye is recorded, so the
    // world goes down the same threaded path twice without knowing.
    VkCommandBuffer secondary[kEyeCount][NUM_SECONDARIES][MAX_FRAMES] = {};
    VkCommandPool secondaryPoolSeen = VK_NULL_HANDLE;  // which pools they came from

    // The glow added onto each eye before it goes to the headset.
    xr::EyeGlow glow;
    // The sun's rays across each eye's picture, as across the window's: each
    // eye's own, from where the sun is in it.
    SunShafts shafts[kEyeCount];
    bool shaftsReady[kEyeCount] = {};
    // The player's hands, drawn at the end of each eye's pass.
    xr::HandRenderer hands;
    bool handsThisFrame = false;
    xr::HandRenderer::Cuff cuff;
    bool cuffVisible = false;
    bool beltLogged = false;
    xr::BeltStock beltStock;
    bool beltEligible[2]{};
    std::chrono::steady_clock::time_point stockRefresh{};
    float beltFacing = 0;
    bool cuffReported = false;
    int cuffStep = -1;
    std::chrono::steady_clock::time_point cuffStart{};

    xr::StereoViews views;
    glm::vec3 avatarBase{0};
    bool viewsValid = false;
    bool refusedLogged = false;
    std::chrono::steady_clock::time_point probeStart{};
    xr::GpuMode mode = xr::GpuMode::Normal;
    xr::AtmosphereMode atmosphere{};
};

void Renderer::vrDestroyEyes() {
    if (!vrEyes_) return;
    if (vkCtx) {
        const VkDevice device = vkCtx->getDevice();
        const VmaAllocator allocator = vkCtx->getAllocator();
        vkDeviceWaitIdle(device);
        vrEyes_->glow.destroy();
        vrEyes_->hands.destroy();
        for (uint32_t eye = 0; eye < VrEyes::kEyeCount; ++eye) {
            vrEyes_->shafts[eye].shutdown();
            vrEyes_->shaftsReady[eye] = false;
        }
        for (uint32_t eye = 0; eye < VrEyes::kEyeCount; ++eye) {
            if (vrEyes_->framebuffer[eye]) vkDestroyFramebuffer(device, vrEyes_->framebuffer[eye], nullptr);
            destroyImage(device, allocator, vrEyes_->color[eye]);
            destroyImage(device, allocator, vrEyes_->depth[eye]);
            for (uint32_t i = 0; i < MAX_FRAMES; ++i) {
                if (vrEyes_->ubo[eye][i]) {
                    vmaDestroyBuffer(allocator, vrEyes_->ubo[eye][i], vrEyes_->uboAllocation[eye][i]);
                }
            }
        }
        for (uint32_t i = 0; i < MAX_FRAMES; ++i) {
            if (vrEyes_->sharedUbo[i]) {
                vmaDestroyBuffer(allocator, vrEyes_->sharedUbo[i], vrEyes_->sharedUboAllocation[i]);
            }
        }
        if (vrEyes_->pool) vkDestroyDescriptorPool(device, vrEyes_->pool, nullptr);
    }
    delete vrEyes_;
    vrEyes_ = nullptr;
}

bool Renderer::vrEnsureEyes() {
    const VkExtent2D wanted{xr::system().recommendedEyeWidth(), xr::system().recommendedEyeHeight()};
    if (vrEyes_ && vrEyes_->extent.width == wanted.width && vrEyes_->extent.height == wanted.height) return true;
    vrDestroyEyes();
    if (wanted.width == 0 || wanted.height == 0) return false;

    const VkDevice device = vkCtx->getDevice();
    const VmaAllocator allocator = vkCtx->getAllocator();
    vrEyes_ = new VrEyes();
    vrEyes_->extent = wanted;

    for (uint32_t eye = 0; eye < VrEyes::kEyeCount; ++eye) {
        // The window's own formats on the scene's own pass, which is what
        // every pipeline that draws the world was built against.
        vrEyes_->color[eye] = createImage(device, allocator, wanted.width, wanted.height,
                                          vkCtx->getSwapchainFormat(),
                                          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                              VK_IMAGE_USAGE_SAMPLED_BIT);
        // Copied from too: the water refracts a copy of the eye's scene.
        vrEyes_->depth[eye] = createImage(device, allocator, wanted.width, wanted.height, vkCtx->getDepthFormat(),
                                          VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        if (!vrEyes_->color[eye].imageView || !vrEyes_->depth[eye].imageView) {
            vrDestroyEyes();
            return false;
        }
        const VkImageView attachments[2] = {vrEyes_->color[eye].imageView, vrEyes_->depth[eye].imageView};
        VkFramebufferCreateInfo fbInfo{};
        fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fbInfo.renderPass = vkCtx->getImGuiRenderPass();
        fbInfo.attachmentCount = 2;
        fbInfo.pAttachments = attachments;
        fbInfo.width = wanted.width;
        fbInfo.height = wanted.height;
        fbInfo.layers = 1;
        if (vkCreateFramebuffer(device, &fbInfo, nullptr, &vrEyes_->framebuffer[eye]) != VK_SUCCESS) {
            vrDestroyEyes();
            return false;
        }
    }

    VkDescriptorPoolSize sizes[2]{};
    sizes[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    // One set for each eye and one that both share, for each frame slot.
    constexpr uint32_t kSets = (VrEyes::kEyeCount + 1) * MAX_FRAMES;
    sizes[0].descriptorCount = kSets;
    sizes[1].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    sizes[1].descriptorCount = kSets * 4;
    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.maxSets = kSets;
    poolInfo.poolSizeCount = 2;
    poolInfo.pPoolSizes = sizes;
    if (vkCreateDescriptorPool(device, &poolInfo, nullptr, &vrEyes_->pool) != VK_SUCCESS) {
        vrDestroyEyes();
        return false;
    }

    for (uint32_t eye = 0; eye < VrEyes::kEyeCount; ++eye) {
        for (uint32_t i = 0; i < MAX_FRAMES; ++i) {
            VkBufferCreateInfo bufferInfo{};
            bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
            bufferInfo.size = sizeof(GPUPerFrameData);
            // Copied from as well: the second eye's goes over the shared one.
            bufferInfo.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
            VmaAllocationCreateInfo allocInfo{};
            allocInfo.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
            allocInfo.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
            VmaAllocationInfo mapInfo{};
            if (vmaCreateBuffer(allocator, &bufferInfo, &allocInfo, &vrEyes_->ubo[eye][i],
                                &vrEyes_->uboAllocation[eye][i], &mapInfo) != VK_SUCCESS) {
                vrDestroyEyes();
                return false;
            }
            vrEyes_->uboMapped[eye][i] = mapInfo.pMappedData;

            VkDescriptorSetAllocateInfo setInfo{};
            setInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            setInfo.descriptorPool = vrEyes_->pool;
            setInfo.descriptorSetCount = 1;
            setInfo.pSetLayouts = &perFrameSetLayout;
            if (vkAllocateDescriptorSets(device, &setInfo, &vrEyes_->set[eye][i]) != VK_SUCCESS) {
                vrDestroyEyes();
                return false;
            }
        }
    }
    for (uint32_t i = 0; i < MAX_FRAMES; ++i) {
        VkBufferCreateInfo bufferInfo{};
        bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufferInfo.size = sizeof(GPUPerFrameData);
        bufferInfo.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo allocInfo{};
        allocInfo.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
        allocInfo.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo mapInfo{};
        if (vmaCreateBuffer(allocator, &bufferInfo, &allocInfo, &vrEyes_->sharedUbo[i],
                            &vrEyes_->sharedUboAllocation[i], &mapInfo) != VK_SUCCESS) {
            vrDestroyEyes();
            return false;
        }
        vrEyes_->sharedUboMapped[i] = mapInfo.pMappedData;

        VkDescriptorSetAllocateInfo setInfo{};
        setInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        setInfo.descriptorPool = vrEyes_->pool;
        setInfo.descriptorSetCount = 1;
        setInfo.pSetLayouts = &perFrameSetLayout;
        if (vkAllocateDescriptorSets(device, &setInfo, &vrEyes_->sharedSet[i]) != VK_SUCCESS) {
            vrDestroyEyes();
            return false;
        }
    }
    // Without it the eyes are drawn as before, so a failure is only said.
    const VkImageView eyeViews[VrEyes::kEyeCount] = {vrEyes_->color[0].imageView, vrEyes_->color[1].imageView};
    vrEyes_->glow.create(vkCtx, wanted, vkCtx->getSwapchainFormat(), eyeViews);
    for (uint32_t eye = 0; eye < VrEyes::kEyeCount; ++eye) {
        if (vrEyes_->shaftsReady[eye] || !vrEyes_->glow.ready()) continue;
        vrEyes_->shafts[eye].setCompositeRenderPass(vrEyes_->glow.ontoEyePass());
        vrEyes_->shaftsReady[eye] = vrEyes_->shafts[eye].initialize(vkCtx);
    }
    // Nor without these: the eyes are drawn without hands.
    vrEyes_->hands.create(vkCtx, vkCtx->getImGuiRenderPass());
    LOG_WARNING("VR: eye targets ", wanted.width, "x", wanted.height);
    return true;
}

// A set of secondary command buffers for each eye, from the pools the
// renderer's own come from and in the same arrangement: a pool is recorded
// from one thread at a time, and that is still true, because the eyes are
// recorded one after the other. False leaves the eyes to be recorded inline.
bool Renderer::vrEnsureEyeSecondaries() {
    // The renderer can rebuild its pools; buffers from pools that are gone
    // went with them.
    if (vrEyes_->secondaryPoolSeen == workerCmdPools_[0] && vrEyes_->secondaryPoolSeen != VK_NULL_HANDLE) return true;
    std::memset(vrEyes_->secondary, 0, sizeof(vrEyes_->secondary));
    vrEyes_->secondaryPoolSeen = VK_NULL_HANDLE;
    if (workerCmdPools_[0] == VK_NULL_HANDLE || mainSecondaryCmdPool_ == VK_NULL_HANDLE) return false;

    const VkDevice device = vkCtx->getDevice();
    VkCommandBufferAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocInfo.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
    allocInfo.commandBufferCount = 1;

    // As in Renderer::createSecondaryCommandResources.
    const uint32_t mainSecondaries[] = {SEC_SKY, SEC_SELECTION, SEC_IMGUI};
    for (uint32_t eye = 0; eye < VrEyes::kEyeCount; ++eye) {
        for (uint32_t f = 0; f < MAX_FRAMES; ++f) {
            for (uint32_t w = 0; w < NUM_WORKERS; ++w) {
                allocInfo.commandPool = workerCmdPools_[w];
                if (vkAllocateCommandBuffers(device, &allocInfo, &vrEyes_->secondary[eye][workerSecondaries[w]][f]) !=
                    VK_SUCCESS) {
                    return false;
                }
                // Only shared stereo uses the split buffers. Allocate each
                // from its own recording worker's pool, just for eye zero.
                if (eye == 0 && (workerSecondaries[w] == SEC_M2 || workerSecondaries[w] == SEC_WMO)) {
                    const uint32_t late = workerSecondaries[w] == SEC_M2 ? SEC_M2_BLEND : SEC_WMO_BLEND;
                    if (vkAllocateCommandBuffers(device, &allocInfo,
                            &vrEyes_->secondary[eye][late][f]) != VK_SUCCESS) return false;
                    if (late == SEC_M2_BLEND) {
                        for (uint32_t pass : {SEC_M2_CUTOUT, SEC_M2_FOLIAGE})
                            if (vkAllocateCommandBuffers(device, &allocInfo,
                                    &vrEyes_->secondary[eye][pass][f]) != VK_SUCCESS) return false;
                    }
                }
            }
            for (const uint32_t index : mainSecondaries) {
                allocInfo.commandPool = mainSecondaryCmdPool_;
                if (vkAllocateCommandBuffers(device, &allocInfo, &vrEyes_->secondary[eye][index][f]) != VK_SUCCESS) {
                    return false;
                }
            }
        }
    }
    vrEyes_->secondaryPoolSeen = workerCmdPools_[0];
    LOG_WARNING("VR: the eyes are recorded on the worker threads");
    return true;
}

// Called once the frame's command buffer exists and the headset has said where
// the eyes are. From here until the eyes are drawn the camera is the point
// between them, so the frame's culling and its per-frame data are those of the
// head rather than of where the game left its camera.
void Renderer::vrBeginViews() {
    if (characterRenderer) characterRenderer->clearLateWrist();
    vrWorldInEyes_ = false;
    if (vrEyes_) vrEyes_->viewsValid = false;
    // Until this frame turns out to be seen from the character's eyes.
    if (cameraController) {
        cameraController->setPlayerHidden(false);
        cameraController->setPlayerShown(false);
    }
    if (characterRenderer && characterInstanceId) {
        characterRenderer->setInstanceHeadless(characterInstanceId, false);
        if (vrBodyShown_) {
            characterRenderer->setInstanceArmReach(characterInstanceId, 0, CharacterRenderer::ArmInput::ClearFrame);
            characterRenderer->setInstanceArmReach(characterInstanceId, 1, CharacterRenderer::ArmInput::ClearFrame);
        }
    }
    vrBodyShown_ = false;
    vrInCharacterEyes_ = false;
    if (camera) camera->clearPickRay();
    if (!vrGameHandler_) vrInWorld_ = false;
    // No headset at all, rather than a frame skipped: nothing is seen from the eyes.
    if (!vrGameHandler_ || (!xr::system().sessionRunning() && !xr::system().fakeHeadset())) vrSeenFromEyes_ = false;
    if (!vrGameHandler_ || !camera || currentCmd == VK_NULL_HANDLE || !xr::system().stereoFrame()) return;

    if (vkCtx->getMsaaSamples() != VK_SAMPLE_COUNT_1_BIT) {
        // The eye targets are single sampled, and so must the pass be.
        static bool said = false;
        if (!said) LOG_WARNING("VR: stereo needs antialiasing off - showing the window instead");
        said = true;
        return;
    }
    if (!vrEnsureEyes()) {
        if (!vrEyes_ || !vrEyes_->refusedLogged) LOG_WARNING("VR: could not create the eye targets");
        if (vrEyes_) vrEyes_->refusedLogged = true;
        return;
    }

    // Straight ahead is wherever the head faces as the world first appears,
    // and again whenever Home is pressed - unless it is being typed somewhere.
    const bool homeDown = SDL_GetKeyboardState(nullptr)[SDL_SCANCODE_HOME] &&
                          !(ImGui::GetCurrentContext() && ImGui::GetIO().WantTextInput);
    if (!vrInWorld_ || (homeDown && !vrHomeDown_)) xr::system().recenter();
    vrInWorld_ = true;
    vrHomeDown_ = homeDown;

    // Where the head is stood: at the character's eyes, or where the game put
    // its camera. Either way it faces as that camera does round the vertical,
    // so the mouse and the keys turn the view as they turn the character.
    glm::vec3 reference = camera->getPosition();
    const glm::vec3* followed = cameraController ? cameraController->getFollowTarget() : nullptr;
    // WOWEE_DEBUG_CAMERA holds the camera at a point of the world (see
    // Renderer::update); the head stands there instead of in the character.
    static const bool kDebugCameraHeld = std::getenv("WOWEE_DEBUG_CAMERA") != nullptr;
    if (followed && cameraController->isThirdPerson() && !kDebugCameraHeld) {
        float eyeZ = followed->z + cameraController->followedEyeHeight();
        glm::vec2 eyeShift(0.0f);
        // Sitting or kneeling, the eyes go down with the head of the pose. They
        // stood at the standing height whatever the body did, and the body is
        // put under the eyes only round the vertical: in a chair the view hung
        // forty centimetres over the neck, looking down at the seated body and
        // into the head that is hidden only from inside. Standing, they keep
        // the standing height - the animated head would bob the view with
        // every step. Eased, so the view follows the sit down and back up.
        {
            //
            // On a mount too: its seat is added to the standing height, and the
            // rider sits. There the head goes up and down with the gallop, so
            // past the first second its height is taken slowly, as an average.
            const auto now = std::chrono::steady_clock::now();
            const float dt = std::clamp(std::chrono::duration<float>(now - vrEyeDropAt_).count(), 0.0f, 0.1f);
            vrEyeDropAt_ = now;
            const float seat = cameraController->mountedSeatHeight();
            if (seat != vrSeatHeight_) {
                // The view is where it was the moment the seat is put under it
                // or taken away, and eases from there.
                vrSeatedEyeDrop_ += seat - vrSeatHeight_;
                vrSeatHeight_ = seat;
                vrMountedAt_ = now;
            }
            const bool mounted = seat > 0.0f;
            const float standing = cameraController->followedEyeHeight() - seat;
            float drop = 0.0f;
            glm::vec3 head(0.0f);
            if ((mounted || cameraController->isSitting()) && characterRenderer && characterInstanceId &&
                characterRenderer->getInstanceKeyBoneWorld(characterInstanceId, 6, head)) {
                const float seatedEyes = head.z + standing * (0.06f / 1.06f);
                drop = std::clamp(eyeZ - seatedEyes, 0.0f, standing * 0.8f);
                // Not in the saddle yet: the bones are of the pose on the ground.
                if (mounted && head.z < followed->z + seat) drop = vrSeatedEyeDrop_;
            }
            constexpr float kSettleSeconds = 1.0f;
            constexpr float kFastSeconds = 0.07f;
            constexpr float kSlowSeconds = 3.0f;
            const bool slow = mounted && std::chrono::duration<float>(now - vrMountedAt_).count() > kSettleSeconds;
            const bool rearing = mounted && animationController_ && animationController_->isMountRearing();
            const float ease = 1.0f - std::exp(-dt / (slow ? kSlowSeconds : kFastSeconds));
            if (!rearing) vrSeatedEyeDrop_ += (drop - vrSeatedEyeDrop_) * ease;
            if (std::abs(vrSeatedEyeDrop_) < 0.002f && drop == 0.0f) vrSeatedEyeDrop_ = 0.0f;
            eyeZ -= vrSeatedEyeDrop_;

            // A mount is sat on as the game poses it, and the body is not put
            // under the eyes there: they go in front of its neck instead, as
            // far as they are standing (vrBodyShift), taken as slowly.
            const float yaw = glm::radians(cameraController->getYaw());
            const glm::vec2 ahead(std::cos(yaw), std::sin(yaw));
            const bool inSaddle = mounted && head.z >= followed->z + seat;
            const glm::vec3 riderHead = head - *followed;
            // The neck is where the mount has it, which a turn of the view on a
            // standing one does not move; that turn takes the eyes round it.
            const float mountYaw = glm::radians(characterYaw);
            const glm::vec2 mountAhead(std::cos(mountYaw), std::sin(mountYaw));
            if (!rearing) {
                float forward = 0.0f;
                if (inSaddle) {
                    forward = std::clamp(glm::dot(glm::vec2(riderHead), mountAhead), -0.3f, 0.3f);
                    vrRiderRest_ = riderHead;
                }
                vrRiderForward_ += (forward - vrRiderForward_) * ease;
                vrRiderEyes_ += ((mounted ? 0.09f * standing : 0.0f) - vrRiderEyes_) * ease;
                constexpr float kTurnSeconds = 0.1f;
                vrRiderNeck_ += (mountAhead * vrRiderForward_ - vrRiderNeck_) * (1.0f - std::exp(-dt / kTurnSeconds));
            }
            const glm::vec2 seated = vrRiderNeck_ + ahead * vrRiderEyes_;
            // The rider goes with the head as far as vrSettleBody moves it;
            // further back or aside, it would be seen without a head.
            constexpr float kLeftBehind = 0.30f;
            constexpr float kWithAgain = 0.26f;
            const float away = glm::length(vrHeadOffset_);
            const bool leaningOver = glm::dot(vrHeadOffset_, mountAhead) > 0.7f * away;
            vrRiderLeftBehind_ = mounted && !leaningOver && away > (vrRiderLeftBehind_ ? kWithAgain : kLeftBehind);
            // Rearing up - a jump pressed standing still - the rider is thrown
            // a yard back and up while the character stays where it is, and the
            // mount's neck comes to where the eyes were. They go with the head,
            // turned no way but the player's own, and come back with it.
            constexpr float kRearSeconds = 0.06f;
            constexpr float kReturnSeconds = 0.15f;
            const bool thrown = rearing && head != glm::vec3(0.0f);
            glm::vec3 shift = thrown ? riderHead - vrRiderRest_ : glm::vec3(0.0f);
            // Its head is thrown back too, to within a hand of the rider's: the
            // eyes are kept clear of it and of the neck under it, further back.
            constexpr int32_t kKeyBoneHead = 6;
            constexpr int32_t kKeyBoneNeck = 50;
            constexpr float kClearOfNeck = 0.95f;
            glm::vec3 mountHead(0.0f);
            glm::vec3 mountNeck(0.0f);
            const uint32_t mountId = thrown ? animationController_->getMountInstanceId() : 0;
            if (thrown && characterRenderer->getInstanceKeyBoneWorld(mountId, kKeyBoneHead, mountHead)) {
                if (!characterRenderer->getInstanceKeyBoneWorld(mountId, kKeyBoneNeck, mountNeck)) mountNeck = mountHead;
                const glm::vec3 along = mountHead - mountNeck;
                const float alongSq = std::max(glm::dot(along, along), 1e-4f);
                for (int i = 0; i < 4; ++i) {
                    const glm::vec3 eyes = glm::vec3(followed->x, followed->y, eyeZ) + glm::vec3(seated, 0.0f) + shift;
                    const float t = std::clamp(glm::dot(eyes - mountNeck, along) / alongSq, 0.0f, 1.0f);
                    const float clear = glm::length(eyes - (mountNeck + along * t));
                    if (clear >= kClearOfNeck) break;
                    shift -= glm::vec3(ahead * (kClearOfNeck - clear), 0.0f);
                }
            }
            vrRearShift_ += (shift - vrRearShift_) * (1.0f - std::exp(-dt / (rearing ? kRearSeconds : kReturnSeconds)));
            if (!rearing && glm::dot(vrRearShift_, vrRearShift_) < 1e-6f) vrRearShift_ = glm::vec3(0.0f);
            eyeShift = seated + glm::vec2(vrRearShift_);
            eyeZ += vrRearShift_.z;
        }
        if (xr::system().firstPerson()) {
            reference = glm::vec3(followed->x + eyeShift.x, followed->y + eyeShift.y, eyeZ);
            // CameraController follows characterPosition. Keep the difference
            // before either endpoint has been translated into the world.
            vrEyes_->avatarBase = glm::vec3(-eyeShift,
                -cameraController->followedEyeHeight()+vrSeatedEyeDrop_-vrRearShift_.z);
            vrInCharacterEyes_ = true;
            // The body below the eyes, without the head they are in; vrPlaceBody
            // stands it under them.
            // Behind the rider's head for as long as the mount rears, and the
            // body would be seen from there, without one.
            constexpr float kBehindHeadSq = 0.1f * 0.1f;
            const bool behindHead = vrRiderLeftBehind_ ||
                                    glm::dot(glm::vec2(vrRearShift_), glm::vec2(vrRearShift_)) > kBehindHeadSq;
            if (xr::system().showBody() && characterRenderer && characterInstanceId && !behindHead) {
                cameraController->setPlayerShown(true);
                characterRenderer->setInstanceHeadless(characterInstanceId, true);
                vrBodyShown_ = true;
            } else {
                cameraController->setPlayerHidden(true);
            }
        } else {
            // The game's camera looks down at the character from above it, and
            // a head does not take its tilt: left at that height it looks out
            // level over a character somewhere below. So behind the character
            // where the camera is, but only a little over its eyes.
            constexpr float kLiftOverEyes = 0.5f;
            reference.z = std::min(reference.z, eyeZ + kLiftOverEyes);
        }
        // Left to itself the camera starts circling a character that stands
        // still, and here that would turn the world round the player's head.
        if (cameraController->isIdleOrbitEnabled()) cameraController->setIdleOrbitEnabled(false);
    }
    // Kept through frames the headset skips, which return above with
    // vrInCharacterEyes_ cleared: what asks between frames - an aura ring
    // round the player - jumped to the body on every one of them.
    vrSeenFromEyes_ = vrInCharacterEyes_;
    const glm::vec3 forward = camera->getForward();
    const float yawDegrees = (std::abs(forward.x) + std::abs(forward.y) > 1e-4f)
                                 ? glm::degrees(std::atan2(forward.y, forward.x))
                                 : 0.0f;
    if (!xr::system().stereoViews(reference, yawDegrees, kVrNearPlane, camera->getFarPlane(), vrEyes_->views)) return;
    vrEyes_->viewsValid = true;

    const xr::EyeView& center = vrEyes_->views.center;
    camera->setExternalView(center.view, center.projection, center.position);
    if (xr::trace.id) {
        const glm::vec3 dir = -glm::vec3(glm::inverse(center.view)[2]);
        xr::trace.position = {center.position.x, center.position.y, center.position.z};
        xr::trace.forward = {dir.x, dir.y, dir.z};
    }
    if (vrInCharacterEyes_) vrHeadOffset_ = glm::vec2(center.position - reference);
    if (vrBodyShown_) {
        const glm::vec3 looks = -glm::vec3(glm::inverse(center.view)[2]);
        const float flat = std::sqrt(looks.x * looks.x + looks.y * looks.y);
        if (flat > 1e-3f) vrHeadForward_ = glm::vec2(looks.x, looks.y) / flat;
        vrSettleBody();
        // The wrists, for the arms to reach to. Without a headset they are
        // held in front of the chest, the elbows bent.
        const xr::HandPoses& hands = xr::system().handsInWorld();
        const glm::mat3 trackingTurn(glm::normalize(glm::vec3(hands.trackingToWorld[0])),
                                     glm::normalize(glm::vec3(hands.trackingToWorld[1])),
                                     glm::normalize(glm::vec3(hands.trackingToWorld[2])));
        for (int hand = 0; hand < 2; ++hand) {
            glm::mat4 wrist(1.0f);
            constexpr uint32_t kWristJoint = 1;
            xr::wristCaptureInput(hand, hands.tracked[hand], hands.fake, hands.onController[hand]);
            if (hands.tracked[hand]) {
                wrist = hands.joint[hand][kWristJoint];
            } else if (hands.fake) {
                // Palms facing, as round a controller: the backs of the hands out.
                wrist = glm::rotate(glm::mat4(1.0f), glm::radians(hand == 0 ? 90.0f : -90.0f), glm::vec3(0, 0, 1));
                wrist[3] = glm::vec4(hand == 0 ? -0.2f : 0.2f, -0.3f, -0.2f, 1.0f);
                static const bool stopProbe = core::envFlagEnabled("WOWEE_VR_STOP_PROBE", false);
                if (stopProbe) wrist[3].z = -0.34f;
                static const bool cuffProbe = core::envFlagEnabled("WOWEE_VR_CUFF_PROBE", false);
                if (hand == 0 && xr::meridianMode() && core::envFlagEnabled("WOWEE_VR_UI_PROBE", false))
                    wrist[3] = glm::vec4(-.32f,-.30f,-.18f,1);
                if (hand == 0 && cuffProbe && vrEyes_->hands.cuffReady()) {
                    // Hold out the left wrist and turn the palm up for the eye dumps.
                    const float roll = vrEyes_->cuffStep == 3 ? 135.0f : 180.0f;
                    wrist = glm::rotate(glm::mat4(1), glm::radians(-48.0f), glm::vec3(0, 1, 0));
                    wrist = glm::rotate(wrist, glm::radians(roll), glm::vec3(0, 0, 1));
                    wrist[3] = glm::vec4(-.035f, -.255f, -.285f, 1);
                }
                // Repeatable roll and reach exercise for the offline capture pipeline only.
                static const bool sweep = core::envFlagEnabled("WOWEE_VR_WRIST_SWEEP");
                if (sweep) {
                    static const auto start = std::chrono::steady_clock::now();
                    const float t = std::chrono::duration<float>(std::chrono::steady_clock::now() - start).count();
                    static const bool across = core::envFlagEnabled("WOWEE_VR_MOBILE_ELBOW", true)
                                            && core::envFlagEnabled("WOWEE_VR_STABLE_ELBOW", true);
                    if (across) {
                        // Turn the knuckles towards each other with the backs up.
                        const float side = hand == 0 ? -1.0f : 1.0f;
                        const float yaw = glm::radians(95.0f + 25.0f * std::sin(t * 1.5f));
                        wrist = glm::rotate(glm::mat4(1.0f), side * yaw, glm::vec3(0, 1, 0));
                        // Leave room for elbow swivel instead of stretching to full reach.
                        const float spread = 0.09f - 0.045f * std::sin(t * 1.5f);
                        wrist[3] = glm::vec4(side * spread, -0.295f, -0.21f, 1.0f);
                    } else {
                        const float roll = glm::radians(140.0f) * std::sin(t * 0.8f);
                        wrist = glm::rotate(wrist, hand == 0 ? roll : -roll, glm::vec3(0, 0, 1));
                        wrist[3].z -= 0.22f * (1.0f - std::cos(t * 0.55f));
                    }
                }
            } else {
                if (xr::watchMode() == xr::WatchMode::B4 && hand == (xr::system().rightHandPoints() ? 1 : 0))
                    xr::system().wristState().lateSync = {};
                if (hand == 0 && xr::leftRailsMode()) xr::system().wristState().railSync = {};
                vrWristSeen_[hand] = false;
                continue;
            }
            if (xr::opaqueWatch()) {
                auto& state = xr::system().wristState();
                if (xr::watchMode() == xr::WatchMode::B4 && hand == (xr::system().rightHandPoints() ? 1 : 0)) {
                    static const bool probe = core::envFlagEnabled("WOWEE_VR_UI_PROBE", false);
                    if (hands.fake && probe) {
                        const float t = float(state.sampleNs % 10'000'000'000LL) * 1e-9f;
                        if (xr::meridianMode()) {
                            // Watch gesture across the chest. Turn the face away
                            // twice to exercise closing and reopening in eye dumps.
                            static const auto start = std::chrono::steady_clock::now();
                            const float seconds = std::chrono::duration<float>(
                                std::chrono::steady_clock::now()-start).count();
                            const glm::vec3 z(.8f,-.48f,.36f), y(0,.60f,.80f);
                            wrist = glm::mat4(glm::mat3(glm::cross(y,z),y,z));
                            const float x = core::envFlagEnabled("WOWEE_VR_RAIL_PROBE",false) ? .105f : -.098f;
                            wrist[3] = glm::vec4(x,-.26f,-.32f,1.f);
                            // Leave the face readable for the target/menu trial at 19 s.
                            const float away = xr::directWristMenu() ? 14.f : 18.f;
                            if (seconds < 2.4f || (seconds > away && seconds < away + 4.f))
                                wrist = glm::rotate(wrist,1.50f,glm::vec3(0,0,1));
                        }
                        wrist[3].x += .024f * std::sin(3.14159265f*t);
                        wrist = glm::rotate(wrist, .14f * std::sin(6.2831853f*t), glm::vec3(0,0,1));
                    }
                    const auto source = state.lateSync.select(hand,wrist,true,state.sampleNs,
                                                               xr::watchArms().solvedTime(hand));
                    auto& late = state.late;
                    late.prepare(hand,state.sampleNs,source,wrist);
                    if (late.weight > 0 && (!characterRenderer ||
                        !characterRenderer->drawLateWrist(characterInstanceId,hand,
                            glm::mat3(hands.trackingToWorld),late.shift,late.turn))) {
                        late = {};
                        late.anchor = source;
                        late.displayNs = state.sampleNs;
                        late.side = hand;
                    }
                }
                if (hands.fake && xr::meridianM1() && core::envFlagEnabled("WOWEE_VR_RAIL_PROBE",false)) {
                    if (hand == 0) {
                        const glm::vec3 z(-.8f,-.48f,.36f), y(0,.60f,.80f);
                        wrist = glm::mat4(glm::mat3(glm::cross(y,z),y,z));
                        wrist[3] = glm::vec4(-.105f,-.265f,-.36f,1.f);
                    }
                }
                if (hand == 0 && xr::leftRailsMode())
                    state.railAnchor = state.railSync.select(0,wrist,true,state.sampleNs,
                                                           xr::watchArms().solvedTime(0));
                xr::watchArms().markWrist(hand, state.sampleNs);
                if (hands.fake) state.probeWrist[hand] = wrist;
            }
            // Offline eye dumps only. The same wrist drives the avatar and the held mesh.
            if (hands.fake && xr::beltMode()!=xr::BeltMode::Off &&
                core::envFlagEnabled("WOWEE_VR_BELT_PROBE",false)) {
                auto& fit = xr::beltFit();
                const int side = xr::beltMode()==xr::BeltMode::High ? 1 : 0;
                const float sign = hand ? 1.f : -1.f;
                static const auto start = std::chrono::steady_clock::now();
                const float t = std::chrono::duration<float>(std::chrono::steady_clock::now()-start).count();
                wrist = glm::rotate(glm::mat4(1),-sign*(1.65f+1.16f*std::sin(t)),glm::vec3(0,0,1));
                wrist[3] = glm::vec4(sign*.235f,-.38f,-.22f,1);
                if (hand==side) {
                    wrist[3] = glm::vec4(sign*.105f,-.295f,-.28f,1);
                    fit.owner = fit.slot = side;
                    fit.held = xr::BeltFit::carried(wrist,side);
                }
            }
            vrWristSeen_[hand] = true;
            vrWristOffset_[hand] = glm::vec3(hands.trackingToWorld * wrist[3]) - reference;
            vrWristTurn_[hand] = trackingTurn * glm::mat3(wrist);
            // How far each finger bends towards the palm, as the stock hands
            // are drawn: a hand round a controller at least curled as at rest.
            // Without a headset, about so.
            float* bend = vrFingerBend_[hand];
            vrThumbAimed_[hand] = false;
            if (!hands.tracked[hand]) {
                for (int f = 0; f < 5; ++f) {
                    bend[f * 2] = f == 0 ? 0.3f : 0.6f;
                    bend[f * 2 + 1] = f == 0 ? 0.3f : 0.7f;
                }
                continue;
            }
            std::array<glm::mat4, xr::kHandJointCount> joints = hands.joint[hand];
            if (hands.onController[hand]) xr::relaxHand(joints);
            // The turn of a joint's bone from its parent's, towards the palm:
            // -Z ahead along each bone, -Y the palm side.
            const auto bendAt = [&](uint32_t parent, uint32_t joint) {
                const glm::vec3 ahead = glm::transpose(glm::mat3(joints[parent])) * -glm::vec3(joints[joint][2]);
                return std::clamp(std::atan2(-ahead.y, -ahead.z), 0.0f, 1.8f);
            };
            bend[0] = bendAt(2, 3);  // thumb: metacarpal 2, proximal 3, distal 4
            bend[1] = bendAt(3, 4);
            // The thumb by where it points rather than by how far it bends:
            // it bends and turns at its base at once, towards the fingers it
            // meets, and no one axis of bend follows that - a thumb on the X
            // button was drawn at the little finger. Its bones' directions, in
            // the wrist's axes, which the model's hand is framed in.
            //
            // The model's first thumb bone is the metacarpal, inside the
            // palm, and the second is the thumb that shows: they follow the
            // metacarpal (joint 2 to 3) and the proximal phalanx (3 to 4).
            // Turning the first onto the proximal phalanx swung the whole
            // thumb a right angle off - across to the other hand on X and
            // behind the palm on Y.
            {
                const glm::mat3 toWrist = glm::transpose(glm::mat3(joints[kWristJoint]));
                const auto dirOf = [&](uint32_t from, uint32_t to) {
                    const glm::vec3 d = toWrist * (glm::vec3(joints[to][3]) - glm::vec3(joints[from][3]));
                    return glm::length(d) > 1e-5f ? glm::normalize(d) : glm::vec3(0.0f, 0.0f, -1.0f);
                };
                vrThumbAim_[hand][0] = dirOf(2, 3);
                vrThumbAim_[hand][1] = dirOf(3, 4);
                vrThumbAimed_[hand] = true;
                // What the model's thumb is told, should it point wrong again.
                static std::chrono::steady_clock::time_point thumbSaid[2];
                const auto now = std::chrono::steady_clock::now();
                if (xr::system().debugEnabled() && now - thumbSaid[hand] > std::chrono::seconds(10)) {
                    thumbSaid[hand] = now;
                    const glm::vec3& a = vrThumbAim_[hand][0];
                    const glm::vec3& b = vrThumbAim_[hand][1];
                    LOG_WARNING("VR: ", hand == 0 ? "left" : "right", " thumb in the wrist's axes (x, y back, z wrist): metacarpal ",
                                a.x, " ", a.y, " ", a.z, ", proximal ", b.x, " ", b.y, " ", b.z,
                                hands.onController[hand] ? " (on a controller)" : "");
                }
            }
            constexpr uint32_t kMetacarpal[4] = {6, 11, 16, 21};  // index, middle, ring, little
            for (int f = 0; f < 4; ++f) {
                const uint32_t m = kMetacarpal[f];
                bend[2 + f * 2] = bendAt(m, m + 1);
                bend[3 + f * 2] = bendAt(m + 1, m + 2) + 0.5f * bendAt(m + 2, m + 3);
            }
        }
    }

    // What the controller points at is what a click is about.
    Ray pointer{};
    if (xr::system().pickRay(pointer.origin, pointer.direction)) camera->setPickRay(pointer);
}

bool Renderer::vrHandInWorld(int hand, glm::vec3& position) const {
    if (!vrInCharacterEyes_ || vrBodyShown_ || hand < 0 || hand > 1) return false;
    const xr::HandPoses& hands = xr::system().handsInWorld();
    glm::vec4 palm;
    if (hands.tracked[hand]) {
        constexpr uint32_t kPalmJoint = 0;
        palm = hands.joint[hand][kPalmJoint][3];
    } else if (hands.fake) {
        palm = glm::vec4(hand == 0 ? -0.2f : 0.2f, -0.3f, -0.2f, 1.0f);  // as the body's wrists, above
    } else {
        return false;
    }
    position = glm::vec3(hands.trackingToWorld * palm);
    // In front of the palm, as on the body (SpellVisualSystem::kitPosition):
    // a flame inside the hand is hidden by it.
    glm::vec3 eyes;
    glm::mat4 unused;
    if (vrLastHeadView(eyes, unused)) {
        constexpr float kInFrontOfHand = 0.1f;
        const glm::vec3 toEyes = eyes - position;
        const float distance = glm::length(toEyes);
        if (distance > 2.0f * kInFrontOfHand) position += toEyes * (kInFrontOfHand / distance);
    }
    return true;
}

bool Renderer::vrAllowsMountRear() const {
    return !vrInCharacterEyes() || xr::system().mountRearFollows();
}

// The character's body stood under the eyes the headset last saw from: turned
// as the view is round the vertical - the game turns its model only while it
// walks or a mouse button is down - and moved so its neck is behind those eyes
// wherever the head has gone, a lean or a step in the room, or the run's own
// sway. Its own place is unchanged: this is where it is drawn. Called as the
// model is posed for the frame, before its bones; they are the last frame's.
// Not on a mount or a flight, which pose the rider themselves.
void Renderer::vrPlaceBody(float torsoYawDeg) {
    if (!characterRenderer || !characterInstanceId) return;
    // Set here, as the frame is updated, and kept while it is drawn.
    characterRenderer->setInstanceArmsOnly(characterInstanceId, vrBodyShown_ && xr::system().bodyArmsOnly());
    // Stood on the character for this frame, whoever moves it from there.
    vrBodyOffset_ = glm::vec2(0.0f);
    if (!vrBodyShown_ || !cameraController) return;
    if (animationController_ && (animationController_->isMounted() || animationController_->isTaxiFlight())) return;
    // The belt follows the upper body, not the strafing legs or the walking bob.
    if (vrEyes_) vrEyes_->beltFacing = glm::radians(cameraController->getYaw());
    // Strafing, the legs go the way it walks and the chest is turned back by
    // the torso's own twist: the model takes the view's yaw less that.
    characterRenderer->setInstanceRotation(characterInstanceId,
                                           glm::vec3(0.0f, 0.0f, glm::radians(cameraController->getYaw() - torsoYawDeg)));
    // The instance was stood on the character for this frame just before.
    glm::vec2 by(0.0f), neckTarget(0.0f);
    if (!vrBodyShift(by, &neckTarget)) return;
    vrBodyOffset_ = CharacterRenderer::ArmPlacement::within(by);
    characterRenderer->setInstancePosition(characterInstanceId, characterPosition + glm::vec3(vrBodyOffset_, 0.0f));

    // The arms reach for the player's own hands.
    // Seated, the eyes are lower (vrSeatedEyeDrop_), and the wrists are held from them.
    const glm::vec3 eyes = characterPosition + glm::vec3(0.0f, 0.0f, cameraController->followedEyeHeight() - vrSeatedEyeDrop_);
    static const bool anchor = core::envFlagEnabled("WOWEE_VR_ANCHOR_WRISTS", true);
    const CharacterRenderer::ArmPlacement placement{neckTarget, vrBodyOffset_};
    for (int hand = 0; hand < 2; ++hand) {
        using Input = CharacterRenderer::ArmInput;
        const auto& hands = xr::system().handsInWorld();
        const Input input = !vrWristSeen_[hand] ? Input::Lost :
                            !hands.tracked[hand] ? Input::Fake :
                            hands.onController[hand] ? Input::Controller : Input::Tracked;
        float bent[10];
        glm::vec3 thumb[2]{};
        const float* fingers = vrFingerBend_[hand];
        const glm::vec3* aim = vrThumbAimed_[hand] ? vrThumbAim_[hand] : nullptr;
        if (xr::beltMode()!=xr::BeltMode::Off && xr::beltFit().owner==hand && input!=Input::Lost) {
            std::copy_n(fingers,10,bent);
            if (aim) std::copy_n(aim,2,thumb);
            xr::BeltFit::curl(hand,aim ? xr::beltFit().gripWeight() : 1.f,bent,thumb);
            fingers = bent;
            aim = thumb;
        }
        characterRenderer->setInstanceArmReach(characterInstanceId, hand, input,
                                               eyes + vrWristOffset_[hand], vrWristTurn_[hand], fingers, aim,
                                               anchor ? &placement : nullptr);
    }
}

// How far the body has to move from where it stands now for its neck to be
// behind the eyes.
bool Renderer::vrBodyShift(glm::vec2& by, glm::vec2* neckTarget) const {
    constexpr int32_t kKeyBoneHead = 6;
    glm::vec3 neck(0.0f);
    if (!characterRenderer->getInstanceKeyBoneWorld(characterInstanceId, kKeyBoneHead, neck)) return false;
    // Eyes are in front of the neck the head bone turns on, not over it: left
    // there, a look down saw the chest from inside the collar.
    constexpr float kEyesForward = 0.09f;  // of the eye height
    const glm::vec2 wanted = glm::vec2(characterPosition) + vrHeadOffset_ -
                             vrHeadForward_ * (kEyesForward * cameraController->followedEyeHeight());
    if (neckTarget) *neckTarget = wanted;
    by = wanted - glm::vec2(neck);
    return true;
}

// The body's offset from the character, kept within a yard: a head further
// off has gone through a wall or been recentred badly, and the body stays
// with the character.
glm::vec2 CharacterRenderer::ArmPlacement::within(glm::vec2 offset) {
    constexpr float kFurthest = 1.0f;
    const float away = glm::length(offset);
    return away > kFurthest ? offset * (kFurthest / away) : offset;
}

// Placed as the frame was updated, the body went by the head of the frame
// before and the neck of bones not yet posed: one frame behind both, it shook
// against a view that never is. Placed again once both are this frame's.
void Renderer::vrSettleBody() {
    if (!characterRenderer || !characterInstanceId || !cameraController) return;
    if (animationController_ && (animationController_->isMounted() || animationController_->isTaxiFlight())) {
        // The saddle has placed the rider since the last frame. It goes with
        // the head from there, not so far as to leave the saddle: a head held
        // further back than it was recentred saw the shoulders come and go
        // before it at every stride.
        constexpr float kFurthest = 0.25f;
        const float away = glm::length(vrHeadOffset_);
        const glm::vec2 with = away > kFurthest ? vrHeadOffset_ * (kFurthest / away) : vrHeadOffset_;
        characterRenderer->nudgeInstance(characterInstanceId, glm::vec3(with - vrBodyOffset_, 0.0f));
        vrBodyOffset_ = with;
        return;
    }
    glm::vec2 by(0.0f);
    if (!vrBodyShift(by)) return;
    const glm::vec2 offset = CharacterRenderer::ArmPlacement::within(vrBodyOffset_ + by);
    characterRenderer->nudgeInstance(characterInstanceId, glm::vec3(offset - vrBodyOffset_, 0.0f));
    vrBodyOffset_ = offset;
}

// Where the head looked in the last stereo frame: the point between the eyes
// and its view-projection, as wide as both eyes. The M2 animation update culls
// against this in a headset - against the game's camera, which in the
// character's eyes stands behind them looking its own way, a spell effect the
// player was looking straight at could sit outside it, keep its bones frozen
// at their first pose and never be seen: Blizzard's shards stayed in the sky.
// False when the last frame was not a stereo one.
bool Renderer::vrLastHeadView(glm::vec3& position, glm::mat4& viewProjection) const {
    if (!vrEyes_ || !vrEyes_->viewsValid || !vrWorldInEyes_) return false;
    const xr::EyeView& center = vrEyes_->views.center;
    position = center.position;
    viewProjection = center.projection * center.view;
    return true;
}

void Renderer::vrProfileWorld(uint32_t eye, VkCommandBuffer selection) {
    // Inside a secondary-only pass the primary cannot issue timestamps.
    // Preserve both attachments across compatible LOAD passes. The final
    // post buffer and hands remain in the open pass for the caller to end.
    static constexpr const char* labels[2][NUM_SECONDARIES] = {
        {"eye 0 sky", "eye 0 terrain", "eye 0 wmo", "eye 0 selection", "eye 0 characters",
         "eye 0 m2", nullptr, nullptr, nullptr, "eye 0 blend", "eye 0 wmo_blend",
         "eye 0 cutout", "eye 0 foliage"},
        {"eye 1 sky", "eye 1 terrain", "eye 1 wmo", "eye 1 selection", "eye 1 characters",
         "eye 1 m2", nullptr, nullptr, nullptr, "eye 1 blend", "eye 1 wmo_blend",
         "eye 1 cutout", "eye 1 foliage"}
    };
    VkRenderPassBeginInfo pass{};
    pass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    pass.renderPass = vkCtx->getSceneContinueRenderPass();
    pass.framebuffer = vrEyes_->framebuffer[eye];
    pass.renderArea.extent = vrEyes_->extent;
    // A secondary-only pass cannot record primary queries inside it.
    // Surround each measured pass outside the render pass boundaries.
#ifdef _WIN32
    const auto counter = [&](uint32_t kind) -> int {
        const int base = int(eye) * 4;
        switch (kind) {
            case SEC_WMO: return base;
            case SEC_M2: return base + 1;
            case SEC_M2_CUTOUT: return base + 2;
            case SEC_M2_FOLIAGE: return base + 3;
            default: return -1;
        }
    };
    const unsigned slot = vkCtx->getCurrentFrame();
    int query = -1;
    if (vrFragmentStats_ && vrWorldCmdCount_ && counter(vrWorldKinds_[0]) >= 0) {
        vkCmdEndRenderPass(currentCmd);
        query = counter(vrWorldKinds_[0]);
        vrTrace.beginFragments(currentCmd, slot, query);
        vkCmdBeginRenderPass(currentCmd, &pass, VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS);
    }
#endif
    for (uint32_t i = 0; i < vrWorldCmdCount_; ++i) {
        const auto cmd = (i == vrWorldSelectionAt_ && selection) ? selection : vrWorldCmds_[i];
        vkCmdExecuteCommands(currentCmd, 1, &cmd);
        const char* mark = labels[eye][vrWorldKinds_[i]];
        if (!mark) continue;
        vkCmdEndRenderPass(currentCmd);
#ifdef _WIN32
        if (query >= 0) vrTrace.endFragments(currentCmd, slot, query);
#endif
        vkCtx->gpuMark(currentCmd, mark);
#ifdef _WIN32
        query = vrFragmentStats_ && i + 1 < vrWorldCmdCount_ ? counter(vrWorldKinds_[i + 1]) : -1;
        if (query >= 0) vrTrace.beginFragments(currentCmd, slot, query);
#endif
        vkCmdBeginRenderPass(currentCmd, &pass, VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS);
    }
}

// The second eye of a frame whose world was recorded once: the first eye's
// secondaries again, in its own pass, after its own matrices have been put
// where those secondaries read them.
void Renderer::vrReplayWorldForEye(uint32_t eye) {
    const uint32_t frame = vkCtx->getCurrentFrame();
    const xr::EyeView& view = vrEyes_->views.eye[eye];

    // The buffer was read by the pass before and is read by the one after;
    // the copy is told so on both sides.
    VkBufferMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.buffer = vrEyes_->sharedUbo[frame];
    barrier.size = VK_WHOLE_SIZE;
    constexpr VkPipelineStageFlags kShading =
        VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    barrier.srcAccessMask = VK_ACCESS_UNIFORM_READ_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(currentCmd, kShading, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &barrier, 0,
                         nullptr);
    VkBufferCopy region{};
    region.size = sizeof(GPUPerFrameData);
    vkCmdCopyBuffer(currentCmd, vrEyes_->ubo[eye][frame], vrEyes_->sharedUbo[frame], 1, &region);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_UNIFORM_READ_BIT;
    vkCmdPipelineBarrier(currentCmd, VK_PIPELINE_STAGE_TRANSFER_BIT, kShading, 0, 0, nullptr, 1, &barrier, 0,
                         nullptr);

    activeFramebuffer_ = vrEyes_->framebuffer[eye];

    // The selection circle is the one thing in the world drawn with matrices
    // handed to it rather than read from set 0, so it is recorded again.
    VkCommandBuffer selection = VK_NULL_HANDLE;
    if (vrWorldSelectionAt_ < vrWorldCmdCount_) {
        std::swap(secondaryCmds_[SEC_SELECTION][frame], vrEyes_->secondary[eye][SEC_SELECTION][frame]);
        selection = beginSecondary(SEC_SELECTION);
        setSecondaryViewportScissor(selection);
        if (overlaySystem_) {
            overlaySystem_->renderSelectionCircle(
                view.view, view.projection, selection,
                terrainManager ? OverlaySystem::HeightQuery2D(
                                     [&](float x, float y) { return terrainManager->getHeightAt(x, y); })
                               : OverlaySystem::HeightQuery2D{},
                wmoRenderer ? OverlaySystem::HeightQuery3D(
                                  [&](float x, float y, float z) { return wmoRenderer->getFloorHeight(x, y, z); })
                            : OverlaySystem::HeightQuery3D{},
                m2Renderer ? OverlaySystem::HeightQuery3D(
                                 [&](float x, float y, float z) { return m2Renderer->getFloorHeight(x, y, z); })
                           : OverlaySystem::HeightQuery3D{});
        }
        vkEndCommandBuffer(selection);
        std::swap(secondaryCmds_[SEC_SELECTION][frame], vrEyes_->secondary[eye][SEC_SELECTION][frame]);
    }

    VkRenderPassBeginInfo passInfo{};
    passInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    passInfo.renderPass = vkCtx->getImGuiRenderPass();
    passInfo.framebuffer = vrEyes_->framebuffer[eye];
    passInfo.renderArea.extent = vrEyes_->extent;
    VkClearValue clearValues[2]{};
    clearValues[0].color = {{0.0f, 0.0f, 0.0f, 1.0f}};
    clearValues[1].depthStencil = {.depth = 1.0f, .stencil = 0};
    passInfo.clearValueCount = 2;
    passInfo.pClearValues = clearValues;
    vkCmdBeginRenderPass(currentCmd, &passInfo, VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS);
    if (vrGpuDetail_) {
        vrProfileWorld(eye, selection);
    } else {
        for (uint32_t i = 0; i < vrWorldCmdCount_; ++i) {
            const VkCommandBuffer buffer = (i == vrWorldSelectionAt_ && selection) ? selection : vrWorldCmds_[i];
            vkCmdExecuteCommands(currentCmd, 1, &buffer);
        }
    }
    vrRecordHands(eye, true);
    vkCmdEndRenderPass(currentCmd);
    vkCtx->gpuMark(currentCmd, vrEyeMark(eye, kEyeMarkWorld));
    vrDrawEyeWater(eye, vrEyes_->sharedSet[frame]);
    if (vrEyes_->handsThisFrame) xr::system().recordHandsCopy(currentCmd, eye, vrEyes_->color[eye].image);
    vrFinishEye(eye);
}

// The water goes over an eye's finished scene the way it goes over the
// window's: out of the pass, a copy of the scene so far, then on in a
// continuation of the pass. It refracts that copy and reads the depth under
// it, which is what the bed, the wet shore and the foam are drawn from; drawn
// inside the eye's pass it had none, and was a flat sheet. Without a
// continuation pass (MSAA) it stays where it was, in the scene pass.
bool Renderer::vrEyeWaterAfterPass() const {
    return vkCtx && vkCtx->getSceneContinueRenderPass() != VK_NULL_HANDLE && waterRenderer;
}

void Renderer::vrDrawEyeWater(uint32_t eye, VkDescriptorSet perFrameSet) {
    const bool particles = vrParticlesApart_ && vrParticlesCmd_ != VK_NULL_HANDLE;
    // The view from under the water (TASK_12) reads the same copy.
    const glm::vec3 eyePos = vrEyes_->views.eye[eye].position;
    bool underwater = false;
    if (xr::system().underwaterView() && waterRenderer) {
        const auto water = waterRenderer->waterOverhead(eyePos);
        underwater = water && eyePos.z < water->first + 0.3f;
    }
    if (!vrEyeWaterAfterPass() || !camera || !waterRenderer->hasSurfaces()) {
        if (particles) vrDrawEyeParticles(eye, false);
        if (!particles || !xr::trace.id) vkCtx->gpuMark(currentCmd, vrEyeMark(eye, kEyeMarkWater));
        return;
    }
    const uint32_t frame = vkCtx->getCurrentFrame();

    // One copy for both eyes, in turn: the copy's barrier waits for the first
    // eye's water to have read it before the second eye's scene goes in.
    // Soft particles read the same copy after the water.
    const bool copied = waterRenderer->isRefractionEnabled() || particles || underwater;
    if (copied) {
        waterRenderer->captureSceneHistory(currentCmd, vrEyes_->color[eye].image, vrEyes_->depth[eye].image,
                                           vrEyes_->extent, false, frame, WaterRenderer::SceneTarget::Eyes);
        if (xr::trace.id) vkCtx->gpuMark(currentCmd, vrEyeMark(eye, kEyeMarkHistory));
    }

    VkRenderPassBeginInfo passInfo{};
    passInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    passInfo.renderPass = vkCtx->getSceneContinueRenderPass();
    passInfo.framebuffer = vrEyes_->framebuffer[eye];
    passInfo.renderArea.extent = vrEyes_->extent;
    vkCmdBeginRenderPass(currentCmd, &passInfo, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport viewport{};
    viewport.width = static_cast<float>(vrEyes_->extent.width);
    viewport.height = static_cast<float>(vrEyes_->extent.height);
    viewport.maxDepth = 1.0f;
    vkCmdSetViewport(currentCmd, 0, 1, &viewport);
    VkRect2D scissor{};
    scissor.extent = vrEyes_->extent;
    vkCmdSetScissor(currentCmd, 0, 1, &scissor);

    waterRenderer->setRenderExtent(vrEyes_->extent);
    waterRenderer->setDepthRange(kVrNearPlane, camera->getFarPlane());
    waterRenderer->render(currentCmd, perFrameSet, *camera, globalTime, false, frame,
                          WaterRenderer::SceneTarget::Eyes);
    waterRenderer->clearDepthRange();
    // The splashes go on the surface they are thrown off; set up to be drawn
    // with the water, they were drawn nowhere in the eyes.
    // Under the water, the world beyond the surface wavers and sinks into it.
    if (underwater) {
        waterRenderer->renderUnderwater(currentCmd, perFrameSet, frame, eyePos, globalTime,
                                        xr::system().underwaterSway(),
                                        glm::vec2(kVrNearPlane, camera->getFarPlane()));
    }
    if (swimEffects && swimEffectsDrawWithWater_) swimEffects->render(currentCmd, perFrameSet, static_cast<float>(vrEyes_->extent.height));

    vkCmdEndRenderPass(currentCmd);
    if (xr::trace.id) vkCtx->gpuMark(currentCmd, vrEyeMark(eye, kEyeMarkWater));
    if (particles) vrDrawEyeParticles(eye, copied);
    if (!xr::trace.id) vkCtx->gpuMark(currentCmd, vrEyeMark(eye, kEyeMarkWater));
}

bool Renderer::vrHeadPose(glm::vec3& position, glm::vec3& forward, glm::vec3& up) const {
    if (!vrInWorld_ || !vrEyes_ || !vrEyes_->viewsValid) return false;
    const xr::EyeView& center = vrEyes_->views.center;
    const glm::mat4 world = glm::inverse(center.view);
    position = center.position;
    forward = -glm::normalize(glm::vec3(world[2]));
    up = glm::normalize(glm::vec3(world[1]));
    return true;
}

// The particles recorded apart (soft particles), over the eye's finished
// scene and water, in one more continuation of its pass; they read the copy
// of its depth, taken here unless the water took it already.
void Renderer::vrDrawEyeParticles(uint32_t eye, bool depthCopied) {
    const uint32_t frame = vkCtx->getCurrentFrame();
    if (!depthCopied) {
        waterRenderer->captureSceneHistory(currentCmd, vrEyes_->color[eye].image, vrEyes_->depth[eye].image,
                                           vrEyes_->extent, false, frame, WaterRenderer::SceneTarget::Eyes);
        if (xr::trace.id) vkCtx->gpuMark(currentCmd, vrEyeMark(eye, kEyeMarkHistory));
    }
    VkRenderPassBeginInfo passInfo{};
    passInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    passInfo.renderPass = vkCtx->getSceneContinueRenderPass();
    passInfo.framebuffer = vrEyes_->framebuffer[eye];
    passInfo.renderArea.extent = vrEyes_->extent;
    vkCmdBeginRenderPass(currentCmd, &passInfo, VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS);
    vkCmdExecuteCommands(currentCmd, 1, &vrParticlesCmd_);
    vkCmdEndRenderPass(currentCmd);
    if (xr::trace.id) vkCtx->gpuMark(currentCmd, vrEyeMark(eye, kEyeMarkParticles));
}

// GPU marks of an eye's stages, outside its pass so that they read true: this
// driver resolves a mark inside a render pass to the pass. The window's own
// "post-process" mark otherwise took in the second eye's world.
const char* Renderer::vrEyeMark(uint32_t eye, uint32_t stage) {
    static constexpr const char* kMarks[VrEyes::kEyeCount][kEyeMarkCount] = {
        {"eye 0 fog", "eye 0 world", "eye 0 water", "eye 0 shafts", "eye 0 glow", "eye 0 to headset",
         "eye 0 setup", "eye 0 inject", "eye 0 history", "eye 0 particles"},
        {"eye 1 fog", "eye 1 world", "eye 1 water", "eye 1 shafts", "eye 1 glow", "eye 1 to headset",
         "eye 1 setup", "eye 1 inject", "eye 1 history", "eye 1 particles"},
    };
    return kMarks[eye][stage];
}

// An eye's picture is drawn: the sun's rays are read off it, then laid on with
// the glow, and it goes to the headset.
void Renderer::vrFinishEye(uint32_t eye) {
    const uint32_t frame = vkCtx->getCurrentFrame();
    VkImage image = vrEyes_->color[eye].image;
    bool shafts = false;
    if (vrEyes_->shaftsReady[eye]) {
        const xr::EyeView& view = vrEyes_->views.eye[eye];
        shafts = vrEyes_->shafts[eye].record(currentCmd, frame, image, vrEyes_->extent,
                                             sunShaftInputs(view.view, view.projection));
    }
    vkCtx->gpuMark(currentCmd, vrEyeMark(eye, kEyeMarkShafts));
    SunShafts& eyeShafts = vrEyes_->shafts[eye];
    const auto onto = [&eyeShafts, frame](VkCommandBuffer cmd) { eyeShafts.composite(cmd, frame); };
    vrEyes_->glow.record(currentCmd, eye, image, xr::system().glow(), vrEyes_->handsThisFrame,
                         shafts ? std::function<void(VkCommandBuffer)>(onto) : std::function<void(VkCommandBuffer)>());
    vkCtx->gpuMark(currentCmd, vrEyeMark(eye, kEyeMarkGlow));
    xr::system().recordEyeCopy(currentCmd, eye, image);
    vkCtx->gpuMark(currentCmd, vrEyeMark(eye, kEyeMarkCopy));
}

// Fog uses the main per-frame set. Build its world-space mask before the
// host upload so both compute dispatches and both eye UBOs can reuse it.
void Renderer::vrPrepareFrameLights() {
    auto& data = currentFrameData;
    data.lightSlabs.originStep.w = 0.f;
    if (!vrEyes_ || !vrEyes_->viewsValid) return;
    static const bool fogMask = core::envFlagEnabled("WOWEE_VR_FOG_MASK", true);
    static const bool walls = core::envFlagEnabled("WOWEE_VR_EARLY_WMO", true);
    static const bool compare = core::envFlagEnabled("WOWEE_VR_ATMOSPHERE_COMPARE", false);
    xr::AtmosphereMode options{fogMask, walls, false};
    if (compare && xr::trace.id && vrBodyShown_ && !xr::system().bodyArmsOnly()) {
        auto& start = vrEyes_->probeStart;
        const auto now = std::chrono::steady_clock::now();
        if (start == std::chrono::steady_clock::time_point{}) start = now;
        options = xr::atmosphereProbe(std::chrono::duration<double>(now - start).count());
        const auto prev = vrEyes_->atmosphere;
        if (options.mask != prev.mask || options.walls != prev.walls || options.detail != prev.detail)
            LOG_INFO("VR atmosphere: mask=", options.mask, " walls=", options.walls,
                     " detail=", options.detail, " submitId=", xr::trace.id);
    }
    vrEyes_->atmosphere = options;
    if (options.mask && data.localLightMeta.x >= 8)
        data.lightSlabs.build(vrEyes_->views.center.position, data.localLightPosRadius, data.localLightMeta.x);
}

// The fog volume is a grid over one camera's frustum, and every world shader
// reads it through the matrices of set 0 - an eye's, in its pass. So it is
// built for each eye in turn, into the same volume, just before that eye's
// pass: the first eye's pass has read it by the time the second build
// overwrites it, and the second eye then reads its own. The window draws no
// world meanwhile and builds none. True when the eyes will.
bool Renderer::vrFogForEyes(float density, float layerBase) {
    if (!vrEyes_ || !vrEyes_->viewsValid) return false;
    vrFogWanted_ = true;
    vrFogDensity_ = density;
    vrFogLayerBase_ = layerBase;
    return true;
}

void Renderer::vrBuildFogForEye(uint32_t eye) {
    if (!volumetricFog_) return;
    const xr::EyeView& view = vrEyes_->views.eye[eye];
    VolumetricFog::FrameInputs in;
    if (xr::trace.id) in.injectMark = vrEyeMark(eye, kEyeMarkInject);
    in.view = view.view;
    in.projection = view.projection;
    in.cameraPos = view.position;
    in.time = globalTime;
    in.density = vrFogDensity_;
    in.layerBase = vrFogLayerBase_;
    // More of the frame before: what is left of the jitter shimmers in a
    // headset, and an eye's history is the other eye's air.
    in.historyWeight = 0.95f;
    // Less of the sun's light thrown on toward it. Looked at through four
    // hundred yards of mist, the forward lobe put a blot round the sun
    // eighteen times the brightness beside it, and the headset's glow spread
    // it wider still; the shafts are seen from the side and keep most of it.
    // The moon is far too faint for that blot. Its beams are seen from the
    // side, across the air between the crowns and the ground, so at night the
    // air takes much more of its light, evenly in every direction: any share
    // of it thrown forward piled up over the disc into a blinding white blot.
    const float moonNight = currentFrameData.lightDir.w;
    in.forwardScatter = glm::mix(0.15f, 0.0f, moonNight);
    in.sunScatter *= glm::mix(1.0f, 5.95f, moonNight);
    // The golden hour's haze is a wide lobe and stays: it lights the sky round
    // a low sun, not a blot on it.
    in.lowSunHaze = 0.5f * sunsetHaze_ * lowSun();
    in.windowPanes = windowPanes_;
    in.windowPaneCount = windowPaneCount_;
    in.cameraInRoom = fogCameraInRoom_;
    in.roomHaloMask = roomHaloMask_;
    in.windowColor = glm::vec4(1.0f, 0.74f, 0.42f, 0.85f * kWindowGlowStrength * windowGlow_);
    const uint32_t frame = vkCtx->getCurrentFrame();
    volumetricFog_->record(currentCmd, frame, perFrameDescSets[frame], in);
}

// The hands, last in an eye's pass, against the depth the world left: into a
// buffer of their own where the pass takes only secondaries, or straight in.
void Renderer::vrRecordHands(uint32_t eye, bool secondaryOnly) {
    if (!vrEyes_->handsThisFrame && !vrEyes_->cuffVisible) return;
    const uint32_t frame = vkCtx->getCurrentFrame();
    const xr::EyeView& view = vrEyes_->views.eye[eye];
    const auto* cuff = vrEyes_->cuffVisible ? &vrEyes_->cuff : nullptr;
    const bool direct = cuff && xr::meridianM1();
    const auto& from = cuff && !direct ? view.view : view.fromTracking;
    if (direct && cuff->drawPrimary) {
        auto& vr = xr::system();
        auto reference=cuff->model;
        if (xr::pairedMeridian()) {
            // Measure the centre of the right dial in the paired asset's local basis.
            reference=glm::translate(reference,glm::vec3(.058f,0,0));
            reference=glm::rotate(reference,glm::radians(-25.f),glm::vec3(1,0,0));
        }
        vr.wristState().projections[eye].capture(view.projection,from,reference,view.view,
            vr.handsInWorld().trackingToWorld,glm::vec2(vrEyes_->extent.width,vrEyes_->extent.height),
            xr::pairedMeridian() ? xr::PairPose::height : .059f);
    }
    if (secondaryOnly) {
        const VkCommandBuffer hands =
            vrEyes_->hands.recordSecondary(frame, eye, vkCtx->getImGuiRenderPass(), vrEyes_->framebuffer[eye],
                                           vrEyes_->extent, view.projection, from, cuff);
        if (hands != VK_NULL_HANDLE) vkCmdExecuteCommands(currentCmd, 1, &hands);
        return;
    }
    VkViewport viewport{};
    viewport.width = static_cast<float>(vrEyes_->extent.width);
    viewport.height = static_cast<float>(vrEyes_->extent.height);
    viewport.maxDepth = 1.0f;
    vkCmdSetViewport(currentCmd, 0, 1, &viewport);
    VkRect2D scissor{};
    scissor.extent = vrEyes_->extent;
    vkCmdSetScissor(currentCmd, 0, 1, &scissor);
    vrEyes_->hands.record(currentCmd, frame, view.projection, from, cuff);
}

// The world, once per eye, before the window's own pass opens.
void Renderer::vrRenderEyes() {
    if (!vrEyes_ || !vrEyes_->viewsValid) return;
    const uint32_t frame = vkCtx->getCurrentFrame();
    const VkDevice device = vkCtx->getDevice();

    const bool wasParallel = parallelRecordingEnabled_;
    const VkRenderPass savedPass = activeRenderPass_;
    const VkFramebuffer savedFramebuffer = activeFramebuffer_;
    const VkExtent2D savedExtent = activeRenderExtent_;
    vrEyePass_ = true;

    // Threaded when the renderer is, and the eyes have buffers of their own
    // for it; otherwise straight into the frame's command buffer.
    const bool threaded = wasParallel && vrEnsureEyeSecondaries();
    parallelRecordingEnabled_ = threaded;

    // Both eyes record the same draws and differ only in the matrices of set
    // 0, so the world is recorded once, for the first eye, and the second eye
    // executes the same buffers. They are bound to one set whose buffer holds
    // the first eye's matrices; the second eye's are copied into it between
    // the passes, on the GPU, where the order of the two is kept.
    // WOWEE_VR_EYE_REPLAY=0 records each eye for itself, as before.
    static const bool replayWanted = [] {
        const char* v = std::getenv("WOWEE_VR_EYE_REPLAY");
        return !(v && *v == '0');
    }();
    const bool shared = threaded && replayWanted;
    vrWorldShared_ = shared;
    static const bool probe = core::envFlagEnabled("WOWEE_VR_GPU_PROBE", false);
    static const bool compareLights = core::envFlagEnabled("WOWEE_VR_LIGHT_COMPARE", false);
    static const bool useSlabs = core::envFlagEnabled("WOWEE_VR_LIGHT_MASK", true);
    static const bool detail = core::envFlagEnabled("WOWEE_VR_GPU_DETAIL", false);
    static const bool compareM2 = core::envFlagEnabled("WOWEE_VR_M2_COMPARE", false);
    static const bool m2Mask = core::envFlagEnabled("WOWEE_VR_M2_MASK", false);
    static const bool compareLeaf = core::envFlagEnabled("WOWEE_VR_LEAF_COMPARE", false);
    static const bool useLeaf = core::envFlagEnabled("WOWEE_VR_LEAF", true);
    static const bool surfaces = core::envFlagEnabled("WOWEE_VR_SURFACE_COMPARE", false);
    static const bool overdraw = core::envFlagEnabled("WOWEE_VR_OVERDRAW", false);
    static const bool walls = core::envFlagEnabled("WOWEE_VR_SOLID_WALLS", true);
    static const bool tint = core::envFlagEnabled("WOWEE_VR_VERTEX_TINT", false);
    bool variant = false;
    xr::M2Probe materials{};
    auto mode = xr::GpuMode::Normal;
    if (shared && xr::trace.id && vkCtx->getSceneContinueRenderPass()) {
        if ((surfaces || overdraw) && vrBodyShown_ && !xr::system().bodyArmsOnly()) {
            const auto now = std::chrono::steady_clock::now();
            auto& start = vrEyes_->probeStart;
            if (start == std::chrono::steady_clock::time_point{}) start = now;
            variant = xr::surfaceVariant(std::chrono::duration<double>(now - start).count());
            materials.split = overdraw;
            mode = xr::GpuMode::Detail;
        } else if ((compareM2 || compareLeaf) && vrBodyShown_ && !xr::system().bodyArmsOnly()) {
            const auto now = std::chrono::steady_clock::now();
            auto& start = vrEyes_->probeStart;
            if (start == std::chrono::steady_clock::time_point{}) start = now;
            materials = xr::m2Probe(std::chrono::duration<double>(now - start).count());
            if (materials.detail) mode = xr::GpuMode::Detail;
        } else if (vrEyes_->atmosphere.detail) mode = xr::GpuMode::Detail;
        else if ((probe || compareLights) && vrBodyShown_ && !xr::system().bodyArmsOnly()) {
            const auto now = std::chrono::steady_clock::now();
            auto& start = vrEyes_->probeStart;
            if (start == std::chrono::steady_clock::time_point{}) start = now;
            mode = xr::gpuProbeMode(std::chrono::duration<double>(now - start).count());
            if (compareLights && mode == xr::GpuMode::NoSurfaceLights)
                mode = xr::GpuMode::FullLightLoop;
        } else if (detail) mode = xr::GpuMode::Detail;
    }
    if (vrEyes_->mode != mode) {
        vrEyes_->mode = mode;
        LOG_INFO("VR GPU probe mode=", static_cast<unsigned>(mode), " submitId=", xr::trace.id);
    }
    vrGpuDetail_ = mode != xr::GpuMode::Normal;
    vrSplitM2_ = materials.split;
    // Keep the original material shader for the independent light-mask
    // comparison. Otherwise use the optimized pipeline in ordinary VR.
    vrSpecializeLeaves_ = compareLeaf ? materials.enabled : (useLeaf && !compareM2);
    vrSolidWalls_ = surfaces ? variant : walls;
    vrVertexTint_ = vrSpecializeLeaves_ && (surfaces ? variant : tint);
#ifdef _WIN32
    vrFragmentStats_ = overdraw && vrGpuDetail_ && vrTrace.countingFragments();
#endif
    xr::trace.solidWalls = vrSolidWalls_;
    xr::trace.vertexTint = vrVertexTint_;
    xr::trace.m2Leaf = vrSpecializeLeaves_;
    xr::trace.m2Split = vrSplitM2_;
    xr::trace.gpuMode = static_cast<unsigned>(mode);
    xr::trace.volumeFog = vrFogWanted_;
    xr::trace.fogMask = vrFogWanted_ && currentFrameData.lightSlabs.originStep.w > 0.f;
    vrEarlyWmo_ = shared && vrEyes_->atmosphere.walls;

    // Soft particles: the particles recorded apart and drawn after each eye's
    // pass, over the copy of its depth the water takes too. Only with one
    // recording for both eyes, which is what they are recorded into; the
    // copy is made ready now, before anything is recorded against it.
    vrParticlesApart_ = false;
    vrParticlesCmd_ = VK_NULL_HANDLE;
    if (shared && xr::system().softParticles() && vrEyeWaterAfterPass() && m2Renderer) {
        const VkImageView depth = waterRenderer->prepareEyeSceneDepth(vrEyes_->extent, frame);
        vrParticlesApart_ = depth != VK_NULL_HANDLE;
        m2Renderer->setSoftParticles(vrParticlesApart_, frame, depth, waterRenderer->eyeSceneColor(frame));
        if (swimEffects) swimEffects->setSoftDepth(vrParticlesApart_, frame, depth);
    } else if (m2Renderer) {
        m2Renderer->setSoftParticles(false);
    }
    const auto eyesStart = std::chrono::steady_clock::now();
    const auto& eyes = vrEyes_->views.eye;
    const StereoParticleBounds particleBounds(eyes[0].projection * eyes[0].view,
                                              eyes[1].projection * eyes[1].view,
                                              vrEyes_->extent.width, vrEyes_->extent.height);
    static const bool cullParticles = core::envFlagEnabled("WOWEE_VR_PARTICLE_CULL", true);
    vrParticleBounds_ = shared && cullParticles ? &particleBounds : nullptr;

    // The hands are the same for both eyes; only the matrix they are seen by
    // differs, and that is handed to each eye's draw.
    vrEyes_->handsThisFrame =
        xr::system().showHands() && !vrBodyShown_ &&
        vrEyes_->hands.prepare(frame, xr::system().handsInWorld(), glm::vec3(currentFrameData.lightDir),
                               glm::vec3(currentFrameData.lightColor), glm::vec3(currentFrameData.ambientColor),
                               xr::system().handTone());

    // Avatar and controller hands are mutually exclusive. Read the same unit
    // fields as UnitHealth and UnitPower("player", 0) once for both eyes.
    vrEyes_->cuffVisible = false;
    auto& cuff = vrEyes_->cuff;
    cuff.drawRails = false;
    cuff.drawPrimary = true;
    if (xr::meridianMode()) {
        auto& vr = xr::system();
        auto& state = vr.wristState();
        glm::vec3 arm;
        if (vrEyes_->hands.cuffReady() && vrBodyShown_ && vrWristSeen_[1] &&
            vr.rightHandPoints() && vr.standardWristScale() && state.late.side == 1 &&
            state.late.anchor.synced && state.late.displayNs == state.sampleNs &&
            !(animationController_ && (animationController_->isMounted() || animationController_->isTaxiFlight())) &&
            characterRenderer && characterRenderer->meridianArm(characterInstanceId,arm)) {
            const auto& world = vr.handsInWorld().trackingToWorld;
            const glm::mat3 inv = glm::inverse(glm::mat3(world));
            const auto& center = vrEyes_->views.center;
            const bool direct = xr::meridianM1();
            const auto trackingPose = direct ? glm::inverse(center.fromTracking) : glm::mat4(1);
            const auto eye = direct ? glm::vec3(trackingPose[3]) : inv * (center.position-glm::vec3(world[3]));
            const auto forward = -glm::normalize(direct ? glm::vec3(trackingPose[2])
                                                       : inv * glm::vec3(glm::inverse(center.view)[2]));
            auto axis = glm::normalize(inv*arm);
            if (direct) axis = state.stability.apply(state.late.anchor.joint,axis,state.sampleNs);
            state.mount.place(state.late.anchor.joint,axis,eye,forward,
                              state.active && state.shown.meridian && state.shown.open);
            if (state.mount.valid) {
                cuff.model = direct ? state.mount.model : world * state.mount.model;
                if (xr::pairedMeridian() && vr.leftRailsWanted() && vrEyes_->hands.railsReady()) {
                    state.pair[1].place(cuff.model,false,eye,forward,state.shown.hand[1].open);
                    state.mount.open=state.pair[1].open;
                    state.mount.sheet=state.pair[1].deck;
                }
                cuff.levels = {};
                vrEyes_->cuffVisible = !xr::pairedMeridian() || state.pair[1].deck.derived;
            }
        }
        if (!state.mount.valid) state.stability = {};
        if (xr::leftRailsMode()) {
            cuff.drawPrimary = vrEyes_->cuffVisible;
            if (vr.leftRailsWanted() && vrEyes_->hands.railsReady() && vrBodyShown_ && vrWristSeen_[0] &&
                state.railAnchor.synced && state.railAnchor.ns == xr::watchArms().solvedTime(0) &&
                !(animationController_ && (animationController_->isMounted() || animationController_->isTaxiFlight())) &&
                characterRenderer && characterRenderer->meridianArm(characterInstanceId,arm,0)) {
                const auto& world = vr.handsInWorld().trackingToWorld;
                const auto axis = glm::inverse(glm::mat3(world))*arm;
                if (state.rails.place(state.railAnchor,axis)) {
                    cuff.rails = state.rails.model;
                    if (xr::pairedMeridian()) {
                        const auto camera=glm::inverse(vrEyes_->views.center.fromTracking);
                        cuff.rails[0] *= -1.f;
                        cuff.rails[2] *= -1.f;
                        state.pair[0].place(cuff.rails,true,glm::vec3(camera[3]),-glm::normalize(glm::vec3(camera[2])),
                                            state.shown.hand[0].open);
                        state.rails.sheet=state.pair[0].deck;
                    }
                    cuff.drawRails = vrEyes_->cuffVisible = true;
                }
            }
        }
    } else if (vrEyes_->hands.cuffReady() && vrBodyShown_ && vrWristSeen_[0] && vrGameHandler_ &&
        characterRenderer && !(animationController_ && (animationController_->isMounted() ||
                                                        animationController_->isTaxiFlight())) &&
        characterRenderer->leftCuffTransform(characterInstanceId, cuff.model)) {
        const auto player = std::dynamic_pointer_cast<game::Unit>(
            vrGameHandler_->getEntityManager().getEntity(vrGameHandler_->getPlayerGuid()));
        if (player && player->getMaxHealth()) {
            const auto fraction = [](uint32_t current, uint32_t maximum) {
                return maximum ? glm::clamp(float(current) / float(maximum), 0.f, 1.f) : 0.f;
            };
            cuff.levels = {fraction(player->getHealth(), player->getMaxHealth()),
                           fraction(player->getPowerByType(0), player->getMaxPowerByType(0))};
            vrEyes_->cuffVisible = true;
            if (!vrEyes_->cuffReported) {
                LOG_INFO("VR cuff: active, left 401, health=", cuff.levels.x, " mana=", cuff.levels.y);
                vrEyes_->cuffReported = true;
                vrEyes_->cuffStart = std::chrono::steady_clock::now();
            }
            static const bool probe = core::envFlagEnabled("WOWEE_VR_CUFF_PROBE", false);
            if (probe && xr::system().fakeHeadset()) {
                const float elapsed = std::chrono::duration<float>(
                    std::chrono::steady_clock::now() - vrEyes_->cuffStart).count();
                const int step = elapsed < 10 ? int(elapsed / 2.f) : 5;
                if (step == 1) cuff.levels = {.60f, .40f};
                if (step == 2) cuff.levels = {.17f, .83f};
                if (step == 3) cuff.levels = {1.f, 0.f};
                if (step == 4) cuff.levels = {0.f, 1.f};
                if (step != vrEyes_->cuffStep) {
                    vrEyes_->cuffStep = step;
                    LOG_INFO("VR cuff probe: ", step, " health=", cuff.levels.x, " mana=", cuff.levels.y);
                }
            }
        }
    }

    cuff.drawBelt = false;
    if (xr::beltMode() != xr::BeltMode::Off) {
        auto& belt = xr::beltFit();
        const bool ready = vrEyes_->hands.beltReady() && vrBodyShown_ && vrInCharacterEyes_ &&
            !xr::system().bodyArmsOnly() && vrGameHandler_ && !vrGameHandler_->isPlayerDead() &&
            !vrGameHandler_->isOnTransport() && !vrGameHandler_->isInVehicle() &&
            !vrGameHandler_->isMounted() && !vrGameHandler_->isOnTaxiFlight();
        if (ready) {
            const auto head = glm::inverse(vrEyes_->views.center.fromTracking);
            const float yaw = vrEyes_->beltFacing;
            const glm::vec3 worldAhead(std::cos(yaw),std::sin(yaw),0);
            const auto world = glm::mat3(xr::system().handsInWorld().trackingToWorld);
            const bool high = xr::beltMode() == xr::BeltMode::High;
            static const int height = core::envIntClamped("WOWEE_VR_BELT_DROP_MM",555,380,740);
            static const int reach = core::envIntClamped("WOWEE_VR_BELT_FORWARD_MM",0,-60,130);
            belt.place(glm::vec3(head[3]),glm::transpose(world)*worldAhead,high,height*.001f,reach*.001f);
            cuff.drawPrimary = vrEyes_->cuffVisible && cuff.drawPrimary;
            cuff.drawBelt = vrEyes_->cuffVisible = true;
            cuff.belt[0] = belt.base;
            // Refresh the held model at the same display time as the hands.
            const auto& tracked = xr::system().handsInWorld();
            if (belt.owner>=0 && tracked.tracked[belt.owner]) {
                belt.held = xr::BeltFit::carried(tracked.joint[belt.owner][XR_HAND_JOINT_WRIST_EXT],belt.owner);
            }
            for (int i=0;i<2;++i) {
                cuff.beltGlow[i] = belt.slot==i ? belt.glow() : 0.f;
                const bool highlight = belt.nearSlot[0]==i || belt.nearSlot[1]==i;
                cuff.belt[i+1] = belt.slot==i ? belt.held : belt.resting[i];
                if (highlight) cuff.belt[i+1][3].y += .009f;
            }
            cuff.uncorked = belt.slot;
            cuff.remaining = belt.remaining();
            static const bool stockEnabled=core::envFlagEnabled("WOWEE_VR_BELT_STOCK",false);
            const bool realUse=xr::beltUseEnabled() && !tracked.fake && !xr::system().fakeHeadset();
            const bool preview=tracked.fake && core::envFlagEnabled("WOWEE_VR_BELT_USE_PREVIEW",false);
            cuff.liveStock=realUse || preview;
            cuff.showStock = stockEnabled;
            if (stockEnabled) {
                static const int percent=core::envIntClamped("WOWEE_VR_BELT_STOCK_PERCENT",80,80,100);
                const float scale=percent*.01f;
                // Keep the inner edges 5 mm either side of the buckle. The
                // plaque quad is 66 x 46 mm at 100%. Never move a grip target.
                const float inset=.062f+.033f*(1.f-scale);
                if (!vrEyes_->beltLogged)
                    LOG_INFO("VR belt: stock_percent=",percent," width_mm=",66.f*scale,
                             " height_mm=",46.f*scale," gap_mm=10");
                // One read-only snapshot for both eyes, independent of the practice sip.
                const auto now=std::chrono::steady_clock::now();
                auto& stock=vrEyes_->beltStock;
                if (now>=vrEyes_->stockRefresh) {
                    const auto next=xr::beltInventory(*vrGameHandler_);
                    const bool changed=vrEyes_->stockRefresh.time_since_epoch().count()==0 || next!=stock;
                    if (changed || cuff.liveStock) {
                        stock=next;
                        for (int i=0;i<2;++i) {
                            const auto& p=stock.slots[i];
                            const auto stack=cuff.liveStock ? xr::findBeltStack(*vrGameHandler_,p) : xr::BeltStack{};
                            if (!changed && vrEyes_->beltEligible[i]==bool(stack.guid)) continue;
                            vrEyes_->beltEligible[i]=bool(stack.guid);
                            LOG_INFO("VR belt: inventory slot=",i," item=",p.item," spell=",p.spell,
                                     " count=",p.count," seconds=",p.seconds," category=",p.category," pending=",stock.pending,
                                     " practice=",int(!realUse));
                            if (cuff.liveStock) {
                                LOG_INFO("VR belt: eligibility slot=",i," bound=",int(stack.guid!=0),
                                         " category_ms=",stack.durationMs," preview=",int(preview));
                            }
                        }
                    }
                    vrEyes_->stockRefresh=now+std::chrono::milliseconds(100);
                }
                const int shared=realUse ? xr::beltUse().display(now) : 0;
                for (int i=0;i<2;++i) {
                    const auto& p=stock.slots[i];
                    const bool blocked=realUse && p.count && !vrEyes_->beltEligible[i];
                    const float seconds=shared<0 || blocked ? -1.f : std::max(float(shared),float(p.seconds));
                    cuff.stock[i]={!p.item && stock.pending ? -1.f : float(p.count), seconds};
                    const auto plate=glm::translate(belt.resting[i],glm::vec3(i ? -inset : inset,.065f,.008f));
                    const auto tilted=glm::rotate(plate,glm::radians(-65.f),glm::vec3(1,0,0));
                    cuff.labels[i]=glm::scale(tilted,glm::vec3(scale,scale,1.f));
                }
            }
            if (tracked.fake && core::envFlagEnabled("WOWEE_VR_BELT_PROBE",false) &&
                core::envFlagEnabled("WOWEE_VR_BELT_GLASS",false)) {
                // Hold each phase for several eye dumps; use the real drain curve.
                static const auto start=std::chrono::steady_clock::now();
                const float t=std::chrono::duration<float>(std::chrono::steady_clock::now()-start).count();
                auto sample=belt;
                sample.confirmed = t>=4.f;
                sample.drankAt = sample.last - (t>=8.f ? 450000000 : 225000000);
                cuff.remaining=sample.remaining();
                static float previous=-1;
                if (previous!=cuff.remaining) {
                    previous=cuff.remaining;
                    LOG_INFO("VR belt: glass probe remaining=",previous);
                }
                if (stockEnabled && preview) {
                    // Only the display changes. Real stacks are read for diagnostics.
                    const float state=t<4 ? -1.f : std::max(0.f,std::ceil(9.f-t));
                    for (auto& label : cuff.stock) label.y=state;
                    if (!vrEyes_->beltLogged) LOG_INFO("VR belt: use preview, no dispatch");
                } else if (stockEnabled && core::envFlagEnabled("WOWEE_VR_BELT_STOCK_DEMO",false)) {
                    // Fake eyes only. Do not touch bag data, cooldowns or the cached snapshot.
                    cuff.stock[0]={12.f,t<7 ? std::ceil(7.f-t) : 0.f};
                    cuff.stock[1]=t<4 ? glm::vec2(0) : glm::vec2(5.f,std::ceil(std::max(0.f,15.f-t)));
                    if (!vrEyes_->beltLogged) LOG_INFO("VR belt: synthetic stock probe, fake eyes only");
                }
            }
            vrEyes_->hands.prepareFlasks(frame,cuff);
            if (!vrEyes_->beltLogged) {
                LOG_INFO("VR belt: fitting=",high ? "high" : "buckle"," drop_mm=",height,
                         " forward_mm=",reach," draw=3 practice=",int(!realUse),
                         " grip_mm=",belt.entryRadius()*1000.f," leave_mm=",belt.leave*1000.f);
                if (tracked.fake && belt.owner>=0) LOG_INFO("VR belt: grip probe hand=",belt.owner);
                vrEyes_->beltLogged = true;
            }
        } else {
            vrEyes_->stockRefresh={};
            belt.suspend();
        }
    }

    cuff.hideBracers = false;
    if (xr::delayBracers()) {
        auto& state = xr::system().wristState();
        auto& probe = state.atlasProbe;
        const bool both = state.pair[0].deck.derived && state.pair[1].deck.derived;
        const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            eyesStart.time_since_epoch()).count();
        probe.delay.update(probe.frame, nowMs, both);
        cuff.hideBracers = !probe.delay.visible();
    }

    // Surface and volume controls are independent. A disabled fog mask
    // still permits masked surfaces. Preserve the original halo indices.
    GPUPerFrameData data = currentFrameData;
    if (mode == xr::GpuMode::NoSurfaceLights) data.localLightMeta.x = 0;
    if (!useSlabs || mode == xr::GpuMode::FullLightLoop || data.localLightMeta.x < 8)
        data.lightSlabs.originStep.w = 0.f;
    else if (data.lightSlabs.originStep.w == 0.f)
        data.lightSlabs.build(vrEyes_->views.center.position, data.localLightPosRadius, data.localLightMeta.x);
    xr::trace.surfaceLights = data.localLightMeta.x;
    xr::trace.lightMask = data.lightSlabs.originStep.w > 0.f;
    static const bool localAvatar = core::envFlagEnabled("WOWEE_VR_LOCAL_AVATAR",true);
    static const bool sampleAvatar = core::envFlagEnabled("WOWEE_VR_AVATAR_PROBE",false);
    const bool avatarPass = (localAvatar || sampleAvatar) && vrBodyShown_ && vrInCharacterEyes_ &&
        characterRenderer && characterInstanceId && cameraController && vrGameHandler_ &&
        cameraController->getFollowTarget() == &characterPosition &&
        !vrGameHandler_->isOnTransport() && !vrGameHandler_->isInVehicle() &&
        !(animationController_ && (animationController_->isMounted() || animationController_->isTaxiFlight()));
    if (avatarPass) {
        const auto neck = glm::vec2(vrEyes_->views.center.eyeOffset) -
                          vrHeadForward_ * (.09f * cameraController->followedEyeHeight());
        characterRenderer->prepareAvatar(characterInstanceId,vrEyes_->avatarBase,vrBodyOffset_,
                                         neck,localAvatar,sampleAvatar);
        if (sampleAvatar) for (uint32_t eye = 0; eye < VrEyes::kEyeCount; ++eye) {
            const auto& v = eyes[eye];
            characterRenderer->setAvatarProbeEye(eye,v.eyeOffset,v.view,v.projection,
                glm::vec2(vrEyes_->extent.width,vrEyes_->extent.height));
        }
    }
    const bool filterM2 = compareM2 && !compareLeaf ? materials.enabled : m2Mask;
    data.m2Options.x = filterM2 && xr::trace.lightMask ? 6u : 0u;
    xr::trace.m2Mask = data.m2Options.x != 0;
    for (uint32_t eye = 0; eye < VrEyes::kEyeCount; ++eye) {
        const xr::EyeView& view = vrEyes_->views.eye[eye];
        // The camera stays the point between the eyes for both of them. The
        // renderers fill buffers as they record - instances, bones, particles -
        // and those are read when the frame executes, after both eyes have been
        // recorded: an eye that culled for itself left the other drawing from
        // lists that were no longer its own. So both record the same thing, and
        // what differs is only the matrices in set 0.
        vrEyeView_ = &view.view;
        vrEyeProjection_ = &view.projection;

        data.view = view.view;
        data.projection = view.projection;
        data.viewPos = glm::vec4(view.position, 1.0f);
        data.avatarEyeOffset = glm::vec4(view.eyeOffset,0.0f);
        // The fog is built for this eye just before its pass; the ray traced
        // light is built for one camera, the window's.
        data.volumetricParams = vrFogWanted_ ? volumetricFog_->frameParams() : glm::vec4(0.0f);
        data.rtParams = glm::vec4(0.0f);
        std::memcpy(vrEyes_->uboMapped[eye][frame], &data, sizeof(GPUPerFrameData));
        if (shared && eye == 0) std::memcpy(vrEyes_->sharedUboMapped[frame], &data, sizeof(GPUPerFrameData));

        if (xr::trace.id) vkCtx->gpuMark(currentCmd, vrEyeMark(eye, kEyeMarkSetup));
        if (vrFogWanted_) vrBuildFogForEye(eye);
        vkCtx->gpuMark(currentCmd, vrEyeMark(eye, kEyeMarkFog));
        if (shared && eye == 1) {
            vrReplayWorldForEye(eye);
            continue;
        }

        // Everything but the buffer is the frame's own, copied each frame: the
        // renderer rewrites those bindings when a setting changes them.
        const VkDescriptorSet set = shared ? vrEyes_->sharedSet[frame] : vrEyes_->set[eye][frame];
        VkDescriptorBufferInfo bufferInfo{};
        bufferInfo.buffer = shared ? vrEyes_->sharedUbo[frame] : vrEyes_->ubo[eye][frame];
        bufferInfo.range = sizeof(GPUPerFrameData);
        VkWriteDescriptorSet write{};
        write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstSet = set;
        write.dstBinding = 0;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        write.pBufferInfo = &bufferInfo;
        VkCopyDescriptorSet copies[4]{};
        for (uint32_t binding = 1; binding <= 4; ++binding) {
            VkCopyDescriptorSet& copy = copies[binding - 1];
            copy.sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET;
            copy.srcSet = perFrameDescSets[frame];
            copy.srcBinding = binding;
            copy.dstSet = set;
            copy.dstBinding = binding;
            copy.descriptorCount = 1;
        }
        vkUpdateDescriptorSets(device, 1, &write, 4, copies);

        VkRenderPassBeginInfo passInfo{};
        passInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        passInfo.renderPass = vkCtx->getImGuiRenderPass();
        passInfo.framebuffer = vrEyes_->framebuffer[eye];
        passInfo.renderArea.extent = vrEyes_->extent;
        VkClearValue clearValues[2]{};
        clearValues[0].color = {{0.0f, 0.0f, 0.0f, 1.0f}};
        clearValues[1].depthStencil = {.depth = 1.0f, .stencil = 0};
        passInfo.clearValueCount = 2;
        passInfo.pClearValues = clearValues;

        activeRenderPass_ = passInfo.renderPass;
        activeFramebuffer_ = passInfo.framebuffer;
        activeRenderExtent_ = vrEyes_->extent;
        vrPerFrameSet_ = set;

        const auto swapSecondaries = [&] {
            for (uint32_t i = 0; i < NUM_SECONDARIES; ++i) {
                std::swap(secondaryCmds_[i][frame], vrEyes_->secondary[eye][i][frame]);
            }
        };
        if (threaded) {
            swapSecondaries();
            vkCmdBeginRenderPass(currentCmd, &passInfo, VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS);
        } else {
            vkCmdBeginRenderPass(currentCmd, &passInfo, VK_SUBPASS_CONTENTS_INLINE);
            VkViewport viewport{};
            viewport.width = static_cast<float>(vrEyes_->extent.width);
            viewport.height = static_cast<float>(vrEyes_->extent.height);
            viewport.maxDepth = 1.0f;
            vkCmdSetViewport(currentCmd, 0, 1, &viewport);
            VkRect2D scissor{};
            scissor.extent = vrEyes_->extent;
            vkCmdSetScissor(currentCmd, 0, 1, &scissor);
        }

        if (avatarPass) characterRenderer->beginAvatarEye(eye);
        renderWorld(nullptr, vrGameHandler_);
        if (avatarPass) characterRenderer->endAvatarEye();
        vrRecordHands(eye, threaded);

        vkCmdEndRenderPass(currentCmd);
        if (threaded) swapSecondaries();
        vkCtx->gpuMark(currentCmd, vrEyeMark(eye, kEyeMarkWorld));
        vrDrawEyeWater(eye, set);
        if (vrEyes_->handsThisFrame) xr::system().recordHandsCopy(currentCmd, eye, vrEyes_->color[eye].image);
        vrFinishEye(eye);
    }

    if (xr::skipClosedAtlas()) {
        auto& probe = xr::system().wristState().atlasProbe;
        // The avatar includes both hands. Mark tracked wrists on its eye pass,
        // not visibility of individual pixels after clipping and depth tests.
        if (vrBodyShown_) probe.hands = (vrWristSeen_[0] ? 1u : 0u) | (vrWristSeen_[1] ? 2u : 0u);
        if (vrEyes_->cuffVisible && !cuff.hideBracers)
            probe.cuffs = (cuff.drawRails ? 1u : 0u) | (cuff.drawPrimary ? 2u : 0u);
    }
    // WOWEE_FRAME_PROFILE: what the two eyes cost the main thread together.
    static const bool profile = [] {
        const char* v = std::getenv("WOWEE_FRAME_PROFILE");
        return v && *v && *v != '0';
    }();
    if (profile) {
        static auto lastSaid = std::chrono::steady_clock::now();
        static double total = 0.0;
        static uint32_t frames = 0, fullBodyFrames = 0;
        const auto now = std::chrono::steady_clock::now();
        const double eyeMs = std::chrono::duration<double, std::milli>(now - eyesStart).count();
        if (xr::trace.id) xr::trace.eyeMs = eyeMs;
        total += eyeMs;
        if (vrBodyShown_ && !xr::system().bodyArmsOnly()) ++fullBodyFrames;
        ++frames;
        if (now - lastSaid > std::chrono::seconds(10)) {
            LOG_WARNING("  VR eyes: ", total / frames, "ms a frame over ", frames, " frames, ",
                        shared ? "one recording for both" : "each recorded for itself",
                        ", full avatar frames ", fullBodyFrames);
            fullBodyFrames = 0;
            lastSaid = now;
            total = 0.0;
            frames = 0;
        }
    }

    vrWorldShared_ = false;
    vrGpuDetail_ = false;
    vrFragmentStats_ = vrSolidWalls_ = vrVertexTint_ = false;
    vrSplitM2_ = false;
    vrSpecializeLeaves_ = false;
    vrEarlyWmo_ = false;
    vrParticleBounds_ = nullptr;
    vrParticlesApart_ = false;
    vrParticlesCmd_ = VK_NULL_HANDLE;
    if (m2Renderer) m2Renderer->setSoftParticles(false);
    if (swimEffects) swimEffects->setSoftDepth(false);
    vrFogWanted_ = false;
    vrPerFrameSet_ = VK_NULL_HANDLE;
    vrEyeView_ = nullptr;
    vrEyeProjection_ = nullptr;
    vrEyePass_ = false;
    parallelRecordingEnabled_ = wasParallel;
    activeRenderPass_ = savedPass;
    activeFramebuffer_ = savedFramebuffer;
    activeRenderExtent_ = savedExtent;

    // The game's own camera again, for everything that follows: the window's
    // pass, the interface that projects into it, and the next update.
    camera->clearExternalView();
    vrWorldInEyes_ = true;
}

}  // namespace wowee::rendering

namespace wowee::rendering {

// The window's pass in a frame whose world went to the eyes: of everything
// renderWorld records, only the minimap is the interface's, and so the
// window's. It is drawn where renderWorld draws it - in the continuation of
// the scene pass when there is one, which is the pass its pipeline was built
// against - and that pass is left open, as renderWorld leaves it.
void Renderer::vrRenderWindowMinimap(game::GameHandler* gameHandler) {
    if (minimapDrawsWithWater_ && vkCtx->getSceneContinueRenderPass() != VK_NULL_HANDLE) {
        vkCmdEndRenderPass(currentCmd);

        VkRenderPassBeginInfo passInfo{};
        passInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        passInfo.renderPass = vkCtx->getSceneContinueRenderPass();
        passInfo.framebuffer = activeFramebuffer_;
        passInfo.renderArea.extent = activeRenderExtent_;
        vkCmdBeginRenderPass(currentCmd, &passInfo, VK_SUBPASS_CONTENTS_INLINE);

        VkViewport viewport{};
        viewport.width = static_cast<float>(activeRenderExtent_.width);
        viewport.height = static_cast<float>(activeRenderExtent_.height);
        viewport.maxDepth = 1.0f;
        vkCmdSetViewport(currentCmd, 0, 1, &viewport);
        VkRect2D scissor{};
        scissor.extent = activeRenderExtent_;
        vkCmdSetScissor(currentCmd, 0, 1, &scissor);
    }
    renderMinimapOverlay(currentCmd, gameHandler);
}

}  // namespace wowee::rendering
