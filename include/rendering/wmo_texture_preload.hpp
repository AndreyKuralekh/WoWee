#pragma once

#include "pipeline/asset_manager.hpp"
#include "pipeline/wmo_loader.hpp"
#include "rendering/wmo_renderer.hpp"

#include <algorithm>
#include <cctype>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace wowee::rendering {

// CPU-only. Terrain and server transports use identical keys and pixels.
// Preserve compressed blocks for the diffuse upload and decode only the base
// level needed to generate the normal/height map.
inline void preloadWmoTextures(
        pipeline::AssetManager& assets, const pipeline::WMOModel& model,
        std::unordered_map<std::string, pipeline::BLPImage>& diffuse,
        std::unordered_map<std::string, pipeline::BLPImage>& normals,
        std::unordered_map<std::string, float>& variances, bool needNormals = true) {
    for (const auto& path : model.textures) {
        auto key = path.substr(0, path.find('\0'));
        std::replace(key.begin(), key.end(), '/', '\\');
        std::transform(key.begin(), key.end(), key.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (key.ends_with(".tga") || key.ends_with(".dds")) key.replace(key.size() - 4, 4, ".blp");
        if (key.empty() || diffuse.count(key)) continue;
        auto blp = assets.loadTexture(key, true);
        if (!blp.isValid()) continue;
        if (needNormals) {
            float variance = 0.0f;
            const auto decoded = blp.isBlockCompressed() ? pipeline::BLPLoader::decodeBaseLevel(blp)
                                                          : std::vector<uint8_t>{};
            const auto& pixels = blp.isBlockCompressed() ? decoded : blp.data;
            if (!pixels.empty()) {
                auto normal = WMORenderer::generateNormalHeightMapPixels(
                    pixels.data(), static_cast<uint32_t>(blp.width), static_cast<uint32_t>(blp.height), variance);
                if (normal.isValid()) {
                    normals[key] = std::move(normal);
                    variances[key] = variance;
                }
            }
        }
        diffuse.emplace(std::move(key), std::move(blp));
    }
}

} // namespace wowee::rendering
