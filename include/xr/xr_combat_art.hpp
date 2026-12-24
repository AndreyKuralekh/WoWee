#pragma once

// The drawn ribbons of combat layout C: one picture with every piece in it and
// a list of where each lies, both written by the project's tools/hud-art.py.

#include <vulkan/vulkan.h>

#include <array>
#include <istream>
#include <sstream>
#include <string>

namespace wowee::rendering {
class VkContext;
}

namespace wowee::xr::combat {

struct Piece {
    float u0 = 0, v0 = 0, u1 = 0, v1 = 0;  // in the picture, 0..1
    float left = 0, top = 0;               // its corner from the ribbon's middle, canvas units
    float width = 0, height = 0;
    [[nodiscard]] bool present() const { return width > 0; }
};

enum class Part { Empty, Full, Frame, Locked, Glow, Wait, Ready, Lock, Up, Down, Count };

struct ArtMap {
    static constexpr float kPixel = 0.8f;  // canvas units
    static constexpr std::array<const char*, 4> kRibbons = {"mana", "spell", "attack", "health"};
    static constexpr std::array<const char*, static_cast<size_t>(Part::Count)> kParts = {
        "empty", "full", "frame", "locked", "glow", "wait", "ready", "lock", "up", "down"};

    std::array<std::array<Piece, static_cast<size_t>(Part::Count)>, 4> pieces{};
    float whiteU = 0, whiteV = 0;  // a spot with no colour of its own
    int width = 0, height = 0;

    [[nodiscard]] const Piece& at(size_t ribbon, Part part) const {
        return pieces[ribbon][static_cast<size_t>(part)];
    }

    /// False when anything the ribbons are drawn from is missing.
    bool read(std::istream& in) {
        *this = {};
        bool white = false;
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty() || line[0] == '#') continue;
            std::istringstream words(line);
            std::string name;
            words >> name;
            if (name == "atlas") {
                if (!(words >> width >> height) || width <= 0 || height <= 0) return false;
                continue;
            }
            float x = 0, y = 0, w = 0, h = 0, left = 0, top = 0;
            if (!(words >> x >> y >> w >> h >> left >> top) || width <= 0) return false;
            const auto across = static_cast<float>(width), down = static_cast<float>(height);
            if (x < 0 || y < 0 || w <= 0 || h <= 0 || x + w > across || y + h > down) return false;
            if (name == "white") {
                whiteU = (x + w * 0.5f) / across;
                whiteV = (y + h * 0.5f) / down;
                white = true;
                continue;
            }
            for (size_t r = 0; r < kRibbons.size(); ++r) {
                for (size_t p = 0; p < kParts.size(); ++p) {
                    if (name != std::string(kRibbons[r]) + "." + kParts[p]) continue;
                    pieces[r][p] = {x / across, y / down, (x + w) / across, (y + h) / down,
                                    left, top, w * kPixel, h * kPixel};
                }
            }
        }
        for (size_t r = 0; r < kRibbons.size(); ++r) {
            const bool action = r == 1 || r == 2;  // these two also have states
            for (size_t p = 0; p < (action ? kParts.size() : 3); ++p) {
                if (!pieces[r][p].present()) return false;
            }
        }
        return white;
    }
};

struct CrescentArt {
    ArtMap map;
    VkDescriptorSet texture = VK_NULL_HANDLE;
};

/// The art once it is loaded, null before that or when there is none: the
/// plain ribbons are drawn then. The picture is decoded on another thread.
/// WOWEE_VR_COMBAT_HUD_ART=0 keeps the plain ribbons.
const CrescentArt* crescentArt(rendering::VkContext* ctx);

}  // namespace wowee::xr::combat
