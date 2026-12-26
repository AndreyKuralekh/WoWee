#pragma once

#include <cstdint>
#include <string>

namespace wowee::game {

/// The conversation last asked for, until the server answers it.
///
/// A server that refuses one says nothing - out of reach, a creature that
/// regards the player as Unfriendly, one that is busy - and a refusal looks
/// exactly like a click that never happened. Most of them are clicks made while
/// walking up: refused from seven yards, and the player standing beside the NPC
/// a second later with nothing on the screen. Such a click is asked again, once,
/// on getting there.
struct NpcHello {
    /// Within this the NPC is taken to be in the server's reach, in yards. The
    /// server's own is 5.5 and the size of the two; a little less, because its
    /// idea of where the player is may be a little behind.
    static constexpr float kNear = 5.0f;
    /// How long a click made from too far away is remembered.
    static constexpr int64_t kRememberMs = 5000;
    /// The answer to the first asking may still be on its way: asked again
    /// before it is here, the conversation would open twice.
    static constexpr int64_t kAnswerMs = 500;
    /// No answer by now is a refusal.
    static constexpr int64_t kSilenceMs = 1500;

    /// What the client sees at the moment of deciding.
    struct Sight {
        int64_t sinceClickMs = 0;
        int64_t sinceAskedMs = 0;
        float distance = 0.0f;   ///< to the NPC, 3D, as the server measures it
        bool npcThere = true;
        bool stillTarget = true;
        bool alive = true;
        bool inCombat = false;
    };

    enum class Step : uint8_t {
        Wait,
        AskAgain,  ///< the player has come up to it: ask once more
        TooFar,    ///< never came up: say so
        Silent,    ///< asked from beside it and refused all the same
        Drop,      ///< the player has turned to something else
    };

    uint64_t guid = 0;
    std::string name;
    float distance = -1.0f;        ///< at the click, as the client has it
    float serverDistance = -1.0f;  ///< at the click, from the last position sent
    int reaction = 0;
    uint32_t npcFlags = 0;
    bool wasAlive = true;
    bool wasInCombat = false;
    bool askedAgain = false;

    [[nodiscard]] Step next(const Sight& now) const {
        if (!now.npcThere || !now.stillTarget || now.alive != wasAlive || (now.inCombat && !wasInCombat)) {
            return Step::Drop;
        }
        if (askedAgain || distance <= kNear) {
            return now.sinceAskedMs > kSilenceMs ? Step::Silent : Step::Wait;
        }
        if (now.sinceClickMs > kRememberMs) return Step::TooFar;
        return now.distance <= kNear && now.sinceAskedMs >= kAnswerMs ? Step::AskAgain : Step::Wait;
    }
};

} // namespace wowee::game
