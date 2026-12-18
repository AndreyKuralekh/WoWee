#include "rendering/weather.hpp"
#include "rendering/camera.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/vk_shader.hpp"
#include "rendering/vk_pipeline.hpp"
#include "rendering/vk_frame_data.hpp"
#include "rendering/vk_utils.hpp"
#include "core/logger.hpp"
#include <glm/gtc/matrix_transform.hpp>
#include <random>
#include <cmath>
#include <cstring>

namespace wowee {
namespace rendering {

namespace {
// Seeded RNG for weather particle positions and cycle durations.
// Replaces bare rand() which defaults to seed 1 without srand(),
// producing identical weather patterns on every launch.
std::mt19937& weatherRng() {
    static std::mt19937 gen(std::random_device{}());
    return gen;
}
float weatherRandFloat() {
    return std::uniform_real_distribution<float>(0.0f, 1.0f)(weatherRng());
}
} // namespace

Weather::Weather() {
}

Weather::~Weather() {
    shutdown();
}

/// Builds the one pipeline this effect draws with, vertex layout and all.
///
/// initialize() and recreatePipelines() described it identically, which is two
/// statements of what a weather particle vertex is in one file.
void Weather::buildPipelines(VkDevice device,
                             const VkPipelineShaderStageCreateInfo& vertStage,
                             const VkPipelineShaderStageCreateInfo& fragStage) {
    // Vertex input: position only (vec3), stride = 3 * sizeof(float)
    VkVertexInputBindingDescription binding{};
    binding.binding = 0;
    binding.stride = 3 * sizeof(float);
    binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

    VkVertexInputAttributeDescription posAttr{};
    posAttr.location = 0;
    posAttr.binding = 0;
    posAttr.format = VK_FORMAT_R32G32B32_SFLOAT;
    posAttr.offset = 0;

    // Dynamic viewport and scissor
    std::vector<VkDynamicState> dynamicStates = viewportAndScissorDynamic();

    pipeline = PipelineBuilder()
        .setShaders(vertStage, fragStage)
        .setVertexInput({binding}, {posAttr})
        .setTopology(VK_PRIMITIVE_TOPOLOGY_POINT_LIST)
        .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE)
        .setDepthTest(true, false, VK_COMPARE_OP_LESS)  // depth test on, write off (transparent particles)
        .setColorBlendAttachment(PipelineBuilder::blendAlpha())
        .setMultisample(vkCtx->getMsaaSamples())
        .setLayout(pipelineLayout)
        .setRenderPass(vkCtx->getImGuiRenderPass())
        .setDynamicStates(dynamicStates)
        .build(device, vkCtx->getPipelineCache());
}

bool Weather::initialize(VkContext* ctx, VkDescriptorSetLayout perFrameLayout) {
    LOG_INFO("Initializing weather system");

    vkCtx = ctx;
    VkDevice device = vkCtx->getDevice();

    // Load SPIR-V shaders
    auto shaders = loadShaderPair(device, "assets/shaders/weather.vert.spv", "assets/shaders/weather.frag.spv", "weather");
    if (!shaders) return false;
    const auto& vertStage = shaders.vertStage;
    const auto& fragStage = shaders.fragStage;

    // Push constant range: { float particleSize; float pad0; float pad1; float pad2; vec4 particleColor; } = 32 bytes
    VkPushConstantRange pushRange{};
    pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    pushRange.offset = 0;
    pushRange.size = 48;  // 4 floats + vec4 colour + vec4 motion

    // Create pipeline layout with perFrameLayout (set 0) + push constants
    pipelineLayout = createPipelineLayout(device, {perFrameLayout}, {pushRange});
    if (pipelineLayout == VK_NULL_HANDLE) {
        LOG_ERROR("Failed to create weather pipeline layout");
        return false;
    }

    buildPipelines(device, vertStage, fragStage);


    if (pipeline == VK_NULL_HANDLE) {
        LOG_ERROR("Failed to create weather pipeline");
        return false;
    }

    // Create a dynamic mapped vertex buffer large enough for MAX_PARTICLES
    dynamicVBSize = MAX_PARTICLES * sizeof(glm::vec3);
    AllocatedBuffer buf = createBuffer(vkCtx->getAllocator(), dynamicVBSize,
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, VMA_MEMORY_USAGE_CPU_TO_GPU);
    dynamicVB = buf.buffer;
    dynamicVBAlloc = buf.allocation;
    dynamicVBAllocInfo = buf.info;

    if (dynamicVB == VK_NULL_HANDLE) {
        LOG_ERROR("Failed to create weather dynamic vertex buffer");
        return false;
    }

    // Reserve space for particles
    particles.reserve(MAX_PARTICLES);
    particlePositions.reserve(MAX_PARTICLES);

    LOG_INFO("Weather system initialized");
    return true;
}

void Weather::recreatePipelines() {
    if (!vkCtx) return;
    VkDevice device = vkCtx->getDevice();

    destroy(device, pipeline);

    auto shaders = loadShaderPair(device, "assets/shaders/weather.vert.spv", "assets/shaders/weather.frag.spv", "weather");
    if (!shaders) return;
    const auto& vertStage = shaders.vertStage;
    const auto& fragStage = shaders.fragStage;

    buildPipelines(device, vertStage, fragStage);


    if (pipeline == VK_NULL_HANDLE) {
        LOG_ERROR("Weather::recreatePipelines: failed to create pipeline");
    }
}

namespace {
// Snow falls 5 a second from its spawn height and is respawned 20 below
// the camera; a second of slack so the respawn is by height, not by age.
constexpr float kSnowLifetime = (Weather::kSnowSpawnHeight + 20.0f) / 5.0f + 1.0f;
} // namespace

// Rain in a wind is not a uniform shower. Gusts come for seconds and pass
// across as a front, the shower thickens and thins in sheets carried by the
// wind, and big drops fall faster than small ones (up to about 10 m/s, less
// in turbulence). These are cheap stand-ins for each.
glm::vec2 Weather::windDirection() const {
    const float angle = 0.6f + 0.5f * std::sin(windTime_ * 0.031f) + 0.2f * std::sin(windTime_ * 0.11f + 1.7f);
    return {std::cos(angle), std::sin(angle)};
}

float Weather::gustAt(float along) const {
    // A front moving downwind at about 9 a second, its strength swelling
    // and dying over half a minute: 0 calm, 1 the height of a gust.
    const float front = 0.5f + 0.5f * std::sin(windTime_ * 0.8f - along * 0.09f);
    const float swell = 0.55f + 0.45f * std::sin(windTime_ * 0.21f + 0.9f) * std::sin(windTime_ * 0.13f);
    return front * front * swell;
}

float Weather::curtainAt(const glm::vec2& ground) const {
    // Sheets across the wind, drifting with it and wavering along their
    // length, over a shower that comes and goes.
    const glm::vec2 dir = windDirection();
    const float along = glm::dot(ground, dir);
    const float across = glm::dot(ground, glm::vec2(-dir.y, dir.x));
    const float sheets = 0.5f + 0.5f * std::sin(along * 0.12f - windTime_ * 0.9f +
                                                1.8f * std::sin(across * 0.045f + windTime_ * 0.07f));
    const float shower = 0.8f + 0.2f * std::sin(windTime_ * 0.29f) * std::sin(windTime_ * 0.47f + 2.0f);
    return (0.35f + 0.65f * sheets) * shower;
}

void Weather::update(const Camera& camera, float deltaTime) {
    if (!enabled || weatherType == Type::NONE) {
        return;
    }

    // Initialize particles if needed
    if (particles.empty()) {
        resetParticles(camera);
    }

    // Calculate active particle count based on intensity
    int targetParticleCount =
        static_cast<int>(particleBudget() * intensity * densityScale_);

    // Adjust particle count
    while (static_cast<int>(particles.size()) < targetParticleCount) {
        Particle p;
        p.position = getRandomPosition(camera.getPosition());
        p.position.z = camera.getPosition().z + spawnHeight();
        p.lifetime = 0.0f;

        if (weatherType == Type::RAIN) {
            p.velocity = glm::vec3(0.0f, 0.0f, -(40.0f + 20.0f * weatherRandFloat()));  // drop sizes
            p.maxLifetime = 5.0f;
        } else if (weatherType == Type::STORM) {
            // Storm: faster, angled rain with wind
            p.velocity = glm::vec3(0.0f, 0.0f, -(55.0f + 25.0f * weatherRandFloat()));
            p.maxLifetime = 3.5f;
        } else {  // SNOW
            p.velocity = glm::vec3(0.0f, 0.0f, -5.0f);   // Slow downward
            // Long enough to fall from the spawn height to below the
            // camera. Ten seconds at 5 a second took a flake 50 of its
            // 80, so the snow hung 30 above the player and never came down.
            p.maxLifetime = kSnowLifetime;
        }

        particles.push_back(p);
    }

    while (static_cast<int>(particles.size()) > targetParticleCount) {
        particles.pop_back();
    }

    // Combined update + position copy. Hoist camera.getPosition() out of
    // the per-particle call (each was re-reading the camera member) and
    // fold the position-copy pass into the update loop so we only walk
    // the particle vector once.
    const glm::vec3 cameraPos = camera.getPosition();
    particlePositions.clear();
    particlePositions.reserve(particles.size());

    const bool windy = weatherType == Type::RAIN || weatherType == Type::STORM;
    windTime_ += deltaTime;
    const glm::vec2 dir = windDirection();
    const float steady = weatherType == Type::STORM ? 7.0f : 2.0f;
    const float gusts = weatherType == Type::STORM ? 18.0f : 7.0f;
    float meanFall = 0.0f;

    for (size_t i = 0; i < particles.size(); ++i) {
        auto& particle = particles[i];
        if (windy) {
            const glm::vec2 ground(particle.position.x, particle.position.y);
            const glm::vec2 wind = dir * (steady + gusts * gustAt(glm::dot(ground, dir)));
            particle.velocity.x = wind.x;
            particle.velocity.y = wind.y;
            meanFall += particle.velocity.z;
        }
        updateParticle(particle, cameraPos, deltaTime);
        if (windy) {
            // A fixed share of the drops for each, so a drop does not blink
            // as the sheets pass: it is drawn where the shower is thick.
            const uint32_t hash = static_cast<uint32_t>(i) * 2654435761u;
            const float share = static_cast<float>(hash >> 8) / 16777216.0f;
            if (share > curtainAt(glm::vec2(particle.position.x, particle.position.y))) continue;
        }
        particlePositions.push_back(particle.position);
    }

    if (windy && !particles.empty()) {
        const glm::vec2 here(cameraPos.x, cameraPos.y);
        const glm::vec2 wind = dir * (steady + gusts * gustAt(glm::dot(here, dir)));
        windNow_ = glm::vec3(wind, meanFall / static_cast<float>(particles.size()));
    } else {
        windNow_ = glm::vec3(0.0f);
    }
}

void Weather::updateParticle(Particle& particle, const glm::vec3& cameraPos, float deltaTime) {
    // Update lifetime
    particle.lifetime += deltaTime;

    // Kept in a box over the ground, not a sphere: a sphere of 100 round a
    // spawn 80 up called seven drops in ten too far the frame they were
    // born, and they hung there as a sheet over the player.
    // Carried out of a side by the wind (or left behind by the player), a
    // drop comes back in at the other side at the same height. Born again
    // at the top instead, a gust kept a share of the rain hanging up there.
    const float half = spawnHalfSize();
    const glm::vec3 toCamera = particle.position - cameraPos;
    for (int axis = 0; axis < 2; ++axis) {
        if (toCamera[axis] > half)
            particle.position[axis] -= 2.0f * half * std::ceil((toCamera[axis] - half) / (2.0f * half));
        else if (toCamera[axis] < -half)
            particle.position[axis] += 2.0f * half * std::ceil((-half - toCamera[axis]) / (2.0f * half));
    }

    if (particle.lifetime >= particle.maxLifetime ||
        particle.position.z < cameraPos.z - 20.0f) {
        // Respawn at top
        particle.position = getRandomPosition(cameraPos);
        particle.position.z = cameraPos.z + spawnHeight();
        particle.lifetime = 0.0f;
    }

    // Add wind effect for snow
    if (weatherType == Type::SNOW) {
        float windX = std::sin(particle.lifetime * 0.5f) * 2.0f;
        float windZ = std::cos(particle.lifetime * 0.3f) * 2.0f;
        particle.velocity.x = windX;
        particle.velocity.y = windZ;
    }
    // Rain and storm take their wind from update(): gusts in bands.

    // Update position
    particle.position += particle.velocity * deltaTime;
}

void Weather::render(VkCommandBuffer cmd, VkDescriptorSet perFrameSet) {
    if (!enabled || weatherType == Type::NONE || particlePositions.empty() ||
        pipeline == VK_NULL_HANDLE) {
        return;
    }

    // Upload particle positions to mapped buffer
    VkDeviceSize uploadSize = particlePositions.size() * sizeof(glm::vec3);
    if (uploadSize > 0 && dynamicVBAllocInfo.pMappedData) {
        std::memcpy(dynamicVBAllocInfo.pMappedData, particlePositions.data(), uploadSize);
    }

    // Push constant data: { float particleSize; float pad0; float pad1; float pad2; vec4 particleColor; }
    struct WeatherPush {
        float particleSize;
        float pad0;
        float pad1;
        float pad2;
        glm::vec4 particleColor;
        glm::vec4 motion;  // xyz: wind and fall at the camera, for the streaks' slant
    };

    // particleSize is in yards and the shader turns it into pixels by
    // distance (pad1 is the image height), so a near drop is large and a
    // far one small. A fixed 3 pixels read as stars: on a headset's 2688
    // high eye the rain was seen only against the night sky. pad0 = 1 draws
    // a vertical streak instead of a round flake.
    WeatherPush push{};
    push.pad1 = static_cast<float>(renderHeight_);
    push.pad2 = static_cast<float>(renderWidth_);
    push.motion = glm::vec4(windNow_, 0.0f);
    if (weatherType == Type::RAIN) {
        push.particleSize = 1.2f;
        push.pad0 = 1.0f;
        push.particleColor = glm::vec4(0.7f, 0.8f, 0.9f, 0.6f);
    } else if (weatherType == Type::STORM) {
        push.particleSize = 1.5f;
        push.pad0 = 1.0f;
        push.particleColor = glm::vec4(0.6f, 0.65f, 0.75f, 0.55f);  // Darker, more opaque
    } else {  // SNOW
        push.particleSize = 0.25f;
        push.particleColor = glm::vec4(1.0f, 1.0f, 1.0f, 0.9f);
    }

    // Bind pipeline
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);

    // Bind per-frame descriptor set (set 0 - camera UBO)
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout,
        0, 1, &perFrameSet, 0, nullptr);

    // Push constants
    vkCmdPushConstants(cmd, pipelineLayout,
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
        0, sizeof(push), &push);

    // Bind vertex buffer
    VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &dynamicVB, &offset);

    // Draw particles as points
    vkCmdDraw(cmd, static_cast<uint32_t>(particlePositions.size()), 1, 0, 0);
}

void Weather::resetParticles(const Camera& camera) {
    particles.clear();

    int particleCount = static_cast<int>(particleBudget() * intensity * densityScale_);
    glm::vec3 cameraPos = camera.getPosition();

    for (int i = 0; i < particleCount; ++i) {
        Particle p;
        p.position = getRandomPosition(cameraPos);
        p.position.z = cameraPos.z + spawnHeight() * (weatherRandFloat());
        p.lifetime = 0.0f;

        if (weatherType == Type::RAIN) {
            p.velocity = glm::vec3(0.0f, 0.0f, -(40.0f + 20.0f * weatherRandFloat()));
            p.maxLifetime = 5.0f;
        } else if (weatherType == Type::STORM) {
            // As in update(). Without it a storm's drops fell at the snow's
            // 5 a second, the wind carried them out of the box first, and
            // they were born again at the top for ever.
            p.velocity = glm::vec3(0.0f, 0.0f, -(55.0f + 25.0f * weatherRandFloat()));
            p.maxLifetime = 3.5f;
        } else {  // SNOW
            p.velocity = glm::vec3(0.0f, 0.0f, -5.0f);
            p.maxLifetime = kSnowLifetime;
        }

        particles.push_back(p);
    }
}

glm::vec3 Weather::getRandomPosition(const glm::vec3& center) const {
    // Reuse the shared weather RNG to avoid duplicate generator state
    static std::uniform_real_distribution<float> dist(-1.0f, 1.0f);

    // Z is up in this world: the box is spread over the ground plane, x and
    // y. It was written for a y-up one, so the rain fell sideways along y and
    // was spawned in a wall beside the camera rather than a sheet above it.
    float x = center.x + dist(weatherRng()) * spawnHalfSize();
    float y = center.y + dist(weatherRng()) * spawnHalfSize();
    float z = center.z;

    return glm::vec3(x, y, z);
}

void Weather::setIntensity(float intensity) {
    this->intensity = glm::clamp(intensity, 0.0f, 1.0f);
}

int Weather::getParticleCount() const {
    return static_cast<int>(particles.size());
}

void Weather::shutdown() {
    if (vkCtx) {
        destroyParticleResources(vkCtx->getDevice(), vkCtx->getAllocator(),
                                 pipeline, pipelineLayout, dynamicVB,
                                 dynamicVBAlloc);
    }

    vkCtx = nullptr;
    particles.clear();
    particlePositions.clear();
}

// ---------------------------------------------------------------------------
// Zone-based weather configuration
// ---------------------------------------------------------------------------

void Weather::setZoneWeather(uint32_t zoneId, Type type, float minIntensity, float maxIntensity, float probability) {
    zoneWeatherTable_[zoneId] = {.type = type, .minIntensity = minIntensity, .maxIntensity = maxIntensity, .probability = probability};
}

void Weather::initializeZoneWeatherDefaults() {
    if (zoneWeatherInitialized_) return;
    zoneWeatherInitialized_ = true;

    // Eastern Kingdoms zones
    // Duskwood's persistent atmosphere is supplied by its lighting fog profile.
    // Do not synthesize rain here: the streak particles read as wind-blown fog.
    // Renderer also suppresses server rain in Duskwood so its fog stays legible.
    setZoneWeather(11,   Type::RAIN, 0.1f, 0.4f, 0.15f);  // Wetlands - moderate rain
    setZoneWeather(8,    Type::RAIN, 0.1f, 0.5f, 0.2f);   // Swamp of Sorrows
    setZoneWeather(33,   Type::RAIN, 0.2f, 0.7f, 0.25f);  // Stranglethorn Vale
    setZoneWeather(44,   Type::RAIN, 0.1f, 0.3f, 0.1f);   // Redridge Mountains - light rain
    setZoneWeather(36,   Type::RAIN, 0.1f, 0.4f, 0.15f);  // Alterac Mountains
    setZoneWeather(45,   Type::RAIN, 0.1f, 0.3f, 0.1f);   // Arathi Highlands
    setZoneWeather(267,  Type::RAIN, 0.2f, 0.5f, 0.2f);   // Hillsbrad Foothills
    setZoneWeather(28,   Type::RAIN, 0.1f, 0.3f, 0.1f);   // Western Plaguelands - occasional rain
    setZoneWeather(139,  Type::RAIN, 0.1f, 0.3f, 0.1f);   // Eastern Plaguelands

    // Snowy zones
    setZoneWeather(1,    Type::SNOW, 0.2f, 0.6f, 0.3f);   // Dun Morogh
    setZoneWeather(51,   Type::SNOW, 0.1f, 0.5f, 0.2f);   // Searing Gorge (occasional)
    setZoneWeather(41,   Type::SNOW, 0.1f, 0.4f, 0.15f);  // Deadwind Pass
    setZoneWeather(2817, Type::SNOW, 0.3f, 0.7f, 0.4f);   // Crystalsong Forest
    setZoneWeather(67,   Type::SNOW, 0.2f, 0.6f, 0.35f);  // Storm Peaks
    setZoneWeather(65,   Type::SNOW, 0.2f, 0.5f, 0.3f);   // Dragonblight
    setZoneWeather(394,  Type::SNOW, 0.1f, 0.4f, 0.2f);   // Grizzly Hills
    setZoneWeather(495,  Type::SNOW, 0.3f, 0.8f, 0.5f);   // Howling Fjord
    setZoneWeather(210,  Type::SNOW, 0.2f, 0.5f, 0.25f);  // Icecrown
    setZoneWeather(3537, Type::SNOW, 0.2f, 0.6f, 0.3f);   // Borean Tundra
    setZoneWeather(4742, Type::SNOW, 0.2f, 0.5f, 0.3f);   // Hrothgar's Landing

    // Kalimdor zones
    setZoneWeather(15,   Type::RAIN, 0.1f, 0.4f, 0.15f);  // Dustwallow Marsh
    setZoneWeather(16,   Type::RAIN, 0.1f, 0.3f, 0.1f);   // Azshara
    setZoneWeather(148,  Type::RAIN, 0.1f, 0.4f, 0.15f);  // Darkshore
    setZoneWeather(331,  Type::RAIN, 0.1f, 0.3f, 0.1f);   // Ashenvale
    setZoneWeather(405,  Type::RAIN, 0.1f, 0.3f, 0.1f);   // Desolace
    setZoneWeather(490,  Type::RAIN, 0.1f, 0.4f, 0.15f);  // Un'Goro Crater
    setZoneWeather(493,  Type::RAIN, 0.1f, 0.3f, 0.1f);   // Moonglade

    // Winterspring is snowy
    setZoneWeather(618,  Type::SNOW, 0.2f, 0.6f, 0.3f);   // Winterspring

    // Outland
    setZoneWeather(3483, Type::RAIN, 0.1f, 0.3f, 0.1f);   // Hellfire Peninsula (occasional)
    setZoneWeather(3521, Type::RAIN, 0.1f, 0.4f, 0.15f);  // Zangarmarsh
    setZoneWeather(3519, Type::RAIN, 0.1f, 0.3f, 0.1f);   // Terokkar Forest
}

void Weather::updateZoneWeather(uint32_t zoneId, float deltaTime) {
    if (!zoneWeatherInitialized_) {
        initializeZoneWeatherDefaults();
    }

    // Zone changed - reset weather cycle
    if (zoneId != currentWeatherZone_) {
        currentWeatherZone_ = zoneId;
        zoneWeatherTimer_ = 0.0f;

        auto it = zoneWeatherTable_.find(zoneId);
        if (it == zoneWeatherTable_.end()) {
            // Zone has no configured weather - clear gradually
            targetIntensity_ = 0.0f;
        } else {
            // Roll whether weather is active based on probability
            float roll = weatherRandFloat();
            zoneWeatherActive_ = (roll < it->second.probability);

            if (zoneWeatherActive_) {
                weatherType = it->second.type;
                // Random intensity within configured range
                float t = weatherRandFloat();
                targetIntensity_ = glm::mix(it->second.minIntensity, it->second.maxIntensity, t);
                // Random cycle duration: 3-8 minutes
                zoneWeatherCycleDuration_ = 180.0f + weatherRandFloat() * 300.0f;
            } else {
                targetIntensity_ = 0.0f;
                zoneWeatherCycleDuration_ = 120.0f + weatherRandFloat() * 180.0f;
            }
        }
    }

    // Smooth intensity transitions
    float transitionSpeed = 0.15f * deltaTime; // ~7 seconds to full transition
    if (intensity < targetIntensity_) {
        intensity = std::min(intensity + transitionSpeed, targetIntensity_);
    } else if (intensity > targetIntensity_) {
        intensity = std::max(intensity - transitionSpeed, targetIntensity_);
    }

    // If intensity reached zero and target is zero, clear weather type
    if (intensity <= 0.01f && targetIntensity_ <= 0.01f) {
        if (weatherType != Type::NONE) {
            weatherType = Type::NONE;
            particles.clear();
        }
    }

    // Weather cycling - periodically re-roll weather
    zoneWeatherTimer_ += deltaTime;
    if (zoneWeatherTimer_ >= zoneWeatherCycleDuration_ && zoneWeatherCycleDuration_ > 0.0f) {
        zoneWeatherTimer_ = 0.0f;

        auto it = zoneWeatherTable_.find(zoneId);
        if (it != zoneWeatherTable_.end()) {
            float roll = weatherRandFloat();
            zoneWeatherActive_ = (roll < it->second.probability);

            if (zoneWeatherActive_) {
                weatherType = it->second.type;
                float t = weatherRandFloat();
                targetIntensity_ = glm::mix(it->second.minIntensity, it->second.maxIntensity, t);
            } else {
                targetIntensity_ = 0.0f;
            }

            // New cycle duration
            zoneWeatherCycleDuration_ = 180.0f + weatherRandFloat() * 300.0f;
        }
    }
}

} // namespace rendering
} // namespace wowee
