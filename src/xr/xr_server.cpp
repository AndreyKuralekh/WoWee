#include "xr/xr_server.hpp"

#include "core/logger.hpp"
#include "game/game_handler.hpp"

#include <cstdlib>
#include <sstream>

namespace wowee::xr {

namespace {

// How long a server with the module may take to answer.
constexpr float kAnswerSeconds = 5.0f;
// The first HELLO can be lost if the character is not in the world yet there.
constexpr int kTries = 2;

const std::string kHello = "HELLO " + std::to_string(VrServer::kProtocol) + " pose,swing";

}  // namespace

VrServer& server() {
    static VrServer instance;
    return instance;
}

void VrServer::send(game::GameHandler& game, const std::string& body) {
    const game::Character* self = game.getActiveCharacter();
    if (!self) return;
    game.sendAddonMessage(game::ChatType::WHISPER, std::string(kVrPrefix) + "\t" + body, self->name);
}

void VrServer::update(game::GameHandler& game, float deltaTime, bool vrOn) {
    const uint64_t guid = game.isInWorld() && game.getActiveCharacter() ? game.getPlayerGuid() : 0;
    // Another login: the server forgot this client when the character left.
    if (guid != playerGuid_) {
        playerGuid_ = guid;
        state_ = State::Off;
    }
    if (guid == 0) return;

    switch (state_) {
        case State::Off:
            if (!vrOn) return;
            send(game, kHello);
            waited_ = 0.0f;
            tries_ = 1;
            state_ = State::Waiting;
            return;
        case State::Waiting:
            waited_ += deltaTime;
            if (waited_ < kAnswerSeconds) return;
            if (tries_ < kTries) {
                send(game, kHello);
                waited_ = 0.0f;
                ++tries_;
                return;
            }
            LOG_WARNING("VR server: no answer, playing as a flat client");
            state_ = State::Absent;
            return;
        case State::Ready:
            if (vrOn) return;
            send(game, "BYE");
            state_ = State::Off;
            return;
        case State::Absent:
            return;
    }
}

void VrServer::onMessage(const std::string& body) {
    std::istringstream words(body);
    std::string verb;
    uint32_t version = 0;
    // Only an answer to a HELLO counts. A server without the module sends the
    // HELLO itself back, which is not one.
    if (state_ != State::Waiting || !(words >> verb >> version)) return;

    if (verb == "REFUSE") {
        std::string reason;
        words >> reason;
        LOG_WARNING("VR server: refused (", reason, "), protocol ", version, " there and ", kProtocol,
                    " here; playing as a flat client");
        state_ = State::Absent;
        return;
    }
    if (verb != "WELCOME" || version != kProtocol) return;

    std::string word;
    while (words >> word) {
        const size_t equals = word.find('=');
        if (equals == std::string::npos) continue;
        const float value = std::strtof(word.c_str() + equals + 1, nullptr);
        if (!(value > 0.0f)) continue;
        const std::string key = word.substr(0, equals);
        if (key == "rate") poseRate_ = value;
        if (key == "range") poseRange_ = value;
    }
    LOG_WARNING("VR server: ready, protocol ", version, ", poses ", poseRate_, " Hz within ", poseRange_, " yd");
    state_ = State::Ready;
}

}  // namespace wowee::xr
