// Tests for indoor shadow disable logic (WMO interior groups)
//
// WMO interior groups (flag 0x2000) should NOT receive directional sun shadows
// because they rely on pre-baked vertex color lighting (MOCV) and the shadow map
// only makes them darker.  The fix is in the fragment shader: interior groups
// skip the shadow map sample entirely.
//
// These tests verify the data contract between the renderer and the shader:
//   - GPUPerFrameData.shadowParams.x controls global shadow enable
//   - WMOMaterial.isInterior controls per-group interior flag
//   - Interior groups ignore shadows regardless of global shadow state

#include <catch_amalgamated.hpp>
#include "rendering/vk_frame_data.hpp"
#include "rendering/enclosure_visibility.hpp"
#include <array>
#include <vector>

#include <glm/glm.hpp>
#include <limits>

using wowee::rendering::GPUPerFrameData;

// Replicates the shadow params logic from Renderer::updatePerFrameUBO()
// This should NOT be affected by indoor state - shadows remain globally enabled
static void applyShadowParams(GPUPerFrameData& fd,
                              bool shadowsEnabled,
                              float shadowDistance = 300.0f) {
    float shadowBias = glm::clamp(0.8f * (shadowDistance / 300.0f), 0.0f, 1.0f);
    fd.shadowParams = glm::vec4(shadowsEnabled ? 1.0f : 0.0f, shadowBias, 0.0f, 0.0f);
}

// Replicates the WMO interior shader logic:
// interior groups skip shadow sampling entirely (shadow factor = 1.0 = fully lit).
// This covers both lit and unlit interior materials - isInterior takes priority.
static float computeWmoShadowFactor(bool isInterior, float globalShadowEnabled, float rawShadow) {
    if (isInterior) {
        // Interior groups always get shadow factor 1.0 (no shadow darkening)
        // regardless of unlit flag - isInterior is checked first in shader
        return 1.0f;
    }
    if (globalShadowEnabled > 0.5f) {
        return rawShadow;  // exterior: use shadow map result
    }
    return 1.0f;  // shadows globally disabled
}

TEST_CASE("Global shadow params are not affected by indoor state", "[indoor_shadows]") {
    GPUPerFrameData fd{};

    // Shadows enabled - should stay 1.0 regardless of any indoor logic
    applyShadowParams(fd, /*shadowsEnabled=*/true);
    REQUIRE(fd.shadowParams.x == Catch::Approx(1.0f));

    // Shadows disabled - should be 0.0
    applyShadowParams(fd, /*shadowsEnabled=*/false);
    REQUIRE(fd.shadowParams.x == Catch::Approx(0.0f));
}

TEST_CASE("Interior WMO groups skip shadow sampling", "[indoor_shadows]") {
    // Even when shadows are globally on and the shadow map says 0.2 (dark shadow),
    // interior groups should get 1.0 (no shadow)
    float factor = computeWmoShadowFactor(/*isInterior=*/true, /*globalShadowEnabled=*/1.0f, /*rawShadow=*/0.2f);
    REQUIRE(factor == Catch::Approx(1.0f));
}

TEST_CASE("Exterior WMO groups receive shadows normally", "[indoor_shadows]") {
    float factor = computeWmoShadowFactor(/*isInterior=*/false, /*globalShadowEnabled=*/1.0f, /*rawShadow=*/0.3f);
    REQUIRE(factor == Catch::Approx(0.3f));
}

TEST_CASE("Exterior WMO groups skip shadows when globally disabled", "[indoor_shadows]") {
    float factor = computeWmoShadowFactor(/*isInterior=*/false, /*globalShadowEnabled=*/0.0f, /*rawShadow=*/0.3f);
    REQUIRE(factor == Catch::Approx(1.0f));
}

TEST_CASE("Interior WMO groups skip shadows even when globally disabled", "[indoor_shadows]") {
    float factor = computeWmoShadowFactor(/*isInterior=*/true, /*globalShadowEnabled=*/0.0f, /*rawShadow=*/0.5f);
    REQUIRE(factor == Catch::Approx(1.0f));
}

TEST_CASE("Unlit interior surfaces skip shadows (isInterior takes priority over unlit)", "[indoor_shadows]") {
    // Many interior walls use F_UNLIT material flag (0x01). The shader must check
    // isInterior BEFORE unlit so these surfaces don't receive shadow darkening.
    // Even though the surface is unlit, it's interior → shadow factor = 1.0
    float factor = computeWmoShadowFactor(/*isInterior=*/true, /*globalShadowEnabled=*/1.0f, /*rawShadow=*/0.1f);
    REQUIRE(factor == Catch::Approx(1.0f));
}

TEST_CASE("Outdoor unlit surfaces still receive shadows", "[indoor_shadows]") {
    // Exterior unlit surfaces (isInterior=false, unlit=true in shader) should
    // still receive shadow darkening from the shadow map
    float factor = computeWmoShadowFactor(/*isInterior=*/false, /*globalShadowEnabled=*/1.0f, /*rawShadow=*/0.25f);
    REQUIRE(factor == Catch::Approx(0.25f));
}

TEST_CASE("Shadow bias scales with shadow distance", "[indoor_shadows]") {
    GPUPerFrameData fd{};

    // At default 300.0f, bias = 0.8
    applyShadowParams(fd, true, 300.0f);
    REQUIRE(fd.shadowParams.y == Catch::Approx(0.8f));

    // At 150.0f, bias = 0.4
    applyShadowParams(fd, true, 150.0f);
    REQUIRE(fd.shadowParams.y == Catch::Approx(0.4f));

    // Bias is clamped to [0, 1]
    applyShadowParams(fd, true, 600.0f);
    REQUIRE(fd.shadowParams.y == Catch::Approx(1.0f));
}

TEST_CASE("Ambient color is NOT modified globally for indoor state", "[indoor_shadows]") {
    // The global UBO ambient color should never be modified based on indoor state.
    // Indoor lighting is handled per-group in the WMO shader via MOCV vertex colors
    // and MOHD ambient color.
    GPUPerFrameData fd{};
    fd.ambientColor = glm::vec4(0.3f, 0.3f, 0.3f, 1.0f);

    applyShadowParams(fd, true);

    // Ambient should be untouched
    REQUIRE(fd.ambientColor.x == Catch::Approx(0.3f));
    REQUIRE(fd.ambientColor.y == Catch::Approx(0.3f));
    REQUIRE(fd.ambientColor.z == Catch::Approx(0.3f));
}

namespace {
// Repeat the std140 word selection made by local_lights.glsli.
bool candidate(const wowee::rendering::LightSlabs& grid, glm::vec3 p, unsigned light) {
    for (int axis = 0; axis < 3; ++axis) {
        const float cell = (p[axis] - grid.originStep[axis]) * grid.originStep.w + 16.f;
        const int index = axis * 32 + static_cast<int>(std::clamp(cell, 0.f, 31.f));
        const glm::uvec4 pair = grid.bits[index >> 1];
        if (!(pair[(index % 2) * 2 + light / 32] & (1u << (light % 32)))) return false;
    }
    return true;
}
}

TEST_CASE("Surface light slabs match shader layout and preserve room lights", "[light-slabs]") {
    GPUPerFrameData fd{};
    CHECK(offsetof(GPUPerFrameData, lightSlabs) == 2512);
    CHECK(offsetof(GPUPerFrameData, m2Options) == 3296);
    CHECK(fd.m2Options.x == 0u);
    CHECK(offsetof(wowee::rendering::LightSlabs, bits) == 16);
    CHECK(fd.lightSlabs.originStep.w == 0.f);
    const glm::vec3 eye(-8798.34f, 766.53f, 98.15f);
    for (unsigned i = 0; i < 64; ++i) {
        const glm::vec3 center = eye + glm::vec3((int(i) - 32) * 8.f, float(i % 5) * -12.f, float(i % 9) * 7.f);
        fd.localLightPosRadius[i] = glm::vec4(center, (i % 2) ? -10.f : 12.f);
    }
    auto& grid = fd.lightSlabs;
    for (float offset : {-8.01f, -0.01f, 0.f, 0.01f, 8.01f}) {
        grid.build(eye + offset, fd.localLightPosRadius, 64);
        REQUIRE(grid.originStep.w > 0.f);
        unsigned missed = 0;
        for (unsigned i = 0; i < 64; ++i) {
            const auto& source = fd.localLightPosRadius[i];
            for (int x = -6; x <= 6; ++x) for (int y = -6; y <= 6; ++y) for (int z = -6; z <= 6; ++z) {
                const glm::vec3 delta(2*x, 2*y, 2*z);
                if (glm::dot(delta, delta) > source.w * source.w) continue;
                if (!candidate(grid, glm::vec3(source) + delta, i)) ++missed;
            }
        }
        CHECK(missed == 0);
        CHECK_FALSE(candidate(grid, eye, 63));
        CHECK_FALSE(candidate(grid, eye, 0));
    }
    grid.build(eye, fd.localLightPosRadius, 1);
    CHECK_FALSE(candidate(grid, glm::vec3(fd.localLightPosRadius[32]), 32));
    CHECK(candidate(grid, glm::vec3(fd.localLightPosRadius[0]), 0));
    fd.localLightPosRadius[0].w = std::numeric_limits<float>::infinity();
    grid.build(eye, fd.localLightPosRadius, 1);
    CHECK(grid.originStep.w == 0.f);
}

TEST_CASE("Portal boxes keep wall hangings and defer a raised threshold to the floor", "[enclosure]") {
    using namespace wowee::rendering;
    const glm::mat4 identity(1.f);
    const std::array rooms{EnclosureBox{{0, 0, 0}, {5, 5, 5}},
                           EnclosureBox{{6, 0, 1}, {8, 5, 4}}};
    CHECK(classifyRoom({}, identity, {2, 1, 3}) == RoomVisibility::Hidden);
    CHECK(classifyRoom(rooms, identity, {5.5f, 0, 5.5f}) == RoomVisibility::Visible);
    CHECK(classifyRoom(rooms, identity, {7, 1, 3}) == RoomVisibility::Visible);
    CHECK(classifyRoom(rooms, identity, {7, 1, 0.3f}) == RoomVisibility::CheckFloor);
    CHECK(classifyRoom(rooms, identity, {7, 1, 0.1f}) == RoomVisibility::Hidden);
    CHECK(classifyRoom(rooms, identity, {-0.501f, 0, 0}) == RoomVisibility::Hidden);
    CHECK(classifyRoom(rooms, identity, {-0.5f, 0, -0.5f}) == RoomVisibility::Visible);
}

TEST_CASE("A floor probe rises in world space before transforming into the building", "[enclosure]") {
    using namespace wowee::rendering;
    glm::mat4 inverse(1.f);
    inverse[0] = glm::vec4(0, 0, -1, 0);
    inverse[2] = glm::vec4(1, 0, 0, 0);
    inverse[3] = glm::vec4(-10, 0, 0, 1);
    const std::array rooms{EnclosureBox{{0, 0, 0}, {2, 2, 2}}};
    CHECK(classifyRoom(rooms, inverse, {-1, 0, 9.3f}) == RoomVisibility::CheckFloor);
    CHECK(classifyRoom(rooms, inverse, {-1, 0, 9.5f}) == RoomVisibility::Visible);
    CHECK(classifyRoom(rooms, inverse, {-1, 0, 9.1f}) == RoomVisibility::Hidden);
}

TEST_CASE("Skipping floor queries preserves the union of floor and portal boxes", "[enclosure]") {
    using namespace wowee::rendering;
    const std::array groups{EnclosureBox{{-2, -2, -2}, {0, 0, 0}},
                            EnclosureBox{{0, -1, -1}, {1, 1, 2}},
                            EnclosureBox{{-1, 0, 0}, {2, 2, 2}}};
    // Any overlapping group may win the triangle test, including a hidden
    // neighbour. Also cover no supporting floor and every subset of portals.
    unsigned mismatches = 0, deferred = 0, skipped = 0;
    for (unsigned mask = 0; mask < 8; ++mask) {
        std::vector<EnclosureBox> visible;
        for (size_t i = 0; i < groups.size(); ++i)
            if (mask & (1u << i)) visible.push_back(groups[i]);
        for (int x = -10; x <= 10; ++x) for (int y = -10; y <= 10; ++y)
        for (int z = -12; z <= 12; ++z) {
            const glm::vec3 p(x * .25f, y * .25f, z * .25f);
            const auto decision = classifyRoom(visible, glm::mat4(1.f), p);
            if (decision == RoomVisibility::CheckFloor) ++deferred;
            else ++skipped;
            bool inBox = false;
            for (const auto& box : visible) inBox |= box.contains(p);
            for (int floor = -1; floor < 3; ++floor) {
                if (floor >= 0 && !groups[floor].contains(p + glm::vec3(0, 0, .3f))) continue;
                const bool seenFloor = floor >= 0 && (mask & (1u << floor));
                const bool show = decision == RoomVisibility::Visible ||
                    (decision == RoomVisibility::CheckFloor && seenFloor);
                if (show != (inBox || seenFloor)) ++mismatches;
            }
        }
    }
    CHECK(mismatches == 0);
    CHECK(deferred > 0);
    CHECK(skipped > deferred);
}
