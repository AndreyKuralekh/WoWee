#pragma once

#include <cstdint>
#include <string>

namespace wowee::game {
class GameHandler;
}

namespace wowee::xr {

/// The server's VR module (mod-wowvr), if the server has one: the handshake
/// of docs-vr/vr-protocol.md, as addon messages the player whispers to itself.
///
/// A server without the module answers nothing of it, and the client plays
/// there as a flat one does.
class VrServer {
public:
    static constexpr uint32_t kProtocol = 1;

    enum class State {
        Off,      ///< Not in the world, or not in VR.
        Waiting,  ///< HELLO sent.
        Ready,    ///< WELCOME received.
        Absent,   ///< No answer, or refused: not asked again until the next login.
    };

    /// Once a frame. vrOn: whether the player is in the headset now.
    void update(game::GameHandler& game, float deltaTime, bool vrOn);

    /// An addon message the server sent in the player's own name.
    void onMessage(const std::string& body);

    [[nodiscard]] State state() const { return state_; }
    [[nodiscard]] bool ready() const { return state_ == State::Ready; }
    [[nodiscard]] float poseRate() const { return poseRate_; }
    [[nodiscard]] float poseRange() const { return poseRange_; }

private:
    void send(game::GameHandler& game, const std::string& body);

    State state_ = State::Off;
    uint64_t playerGuid_ = 0;
    float waited_ = 0.0f;
    int tries_ = 0;
    float poseRate_ = 20.0f;
    float poseRange_ = 40.0f;
};

VrServer& server();

/// The prefix of every message, and its separator.
inline constexpr const char* kVrPrefix = "WVR1";

}  // namespace wowee::xr
