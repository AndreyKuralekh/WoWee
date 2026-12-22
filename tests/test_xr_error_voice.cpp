// Link in place of main.cpp against the built client. No game, server or
// microphone. Measure the mix in memory and discard it after each callback.
#include "audio/audio_engine.hpp"
#include "audio/player_voice_manager.hpp"
#include "core/logger.hpp"
#include "pipeline/asset_manager.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <thread>

using namespace wowee;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Speech = audio::PlayerErrorSpeech;

static double elapsed(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    const bool deferred = std::string(argv[2]) == "async";
    core::Logger::getInstance().setLogLevel(core::LogLevel::INFO);
    pipeline::AssetManager assets;
    if (!assets.initialize(argv[1])) return 3;
    auto& engine = audio::AudioEngine::instance();
    if (!engine.initialize()) return 4;
    engine.setMasterVolume(0.04f);
    audio::PlayerVoiceManager voice;
    if (!voice.initialize(&assets)) return 5;

    std::vector<float> buffer(2048 * engine.getOutputChannels());
    auto check = [&](const char* label, bool expectAudio, bool changeCharacter, bool disable) {
        if (!engine.beginOutputCapture()) return false;
        auto start = Clock::now();
        voice.playError(Speech::INVALID_ATTACK_TARGET, 1, 1);
        const double request = elapsed(start);
        bool ok = true;
#ifdef WOWEE_VR
        ok &= voice.hasPendingVoice() == deferred;
#endif
        if (disable) {
            voice.setEnabled(false);
            voice.setEnabled(true);
        }
        float peak = 0;
        double first = -1, longestPoll = 0;
        const auto duration = expectAudio ? 2300ms : 450ms;
        while (Clock::now() - start < duration) {
#ifdef WOWEE_VR
            if (voice.hasPendingVoice()) {
                auto poll = Clock::now();
                voice.updateVoice(changeCharacter ? 2 : 1, 1);
                longestPoll = std::max(longestPoll, elapsed(poll));
                if (!voice.hasPendingVoice() && expectAudio) {
                    // A second request immediately after successful playback
                    // must still respect the original one-second cooldown.
                    voice.playError(Speech::NO_MANA, 1, 1);
                    ok &= !voice.hasPendingVoice();
                }
            }
#else
            (void)changeCharacter;
#endif
            engine.update(0.005f);
            const auto n = engine.readCapturedOutput(buffer.data(), 2048) * engine.getOutputChannels();
            for (uint32_t j = 0; j < n; ++j) peak = std::max(peak, std::abs(buffer[j]));
            if (peak > .00001f && first < 0) first = elapsed(start);
            std::this_thread::sleep_for(5ms);
        }
        engine.endOutputCapture();
#ifdef WOWEE_VR
        ok &= !voice.hasPendingVoice();
#endif
        std::printf("%s request_ms=%.4f max_poll_ms=%.4f signal_ms=%.2f peak=%.6f cache_bytes=%zu hits=%zu\n",
                    label, request, longestPoll, first, peak, assets.getFileCacheSize(), assets.getFileCacheHits());
        return ok && (first >= 0) == expectAudio;
    };

    bool ok = check("first", true, false, false);
    ok &= check("repeat", true, false, false);
    if (deferred) {
#ifdef WOWEE_VR
        ok &= check("race-change", false, true, false);
        ok &= check("speech-off", false, false, true);
        auto& pool = core::ThreadPool::ioWorkers();
        for (size_t i = 0; i < pool.threadCount(); ++i)
            pool.submit([] { std::this_thread::sleep_for(250ms); });
        const auto start = Clock::now();
        voice.playError(Speech::INVALID_ATTACK_TARGET, 1, 1);
        voice.updateVoice(1, 1);
        const double queued = elapsed(start);
        ok &= voice.hasPendingVoice() && queued < 100;
        std::printf("busy-pool request_and_poll_ms=%.4f\n", queued);
        voice.drainVoice();
        ok &= !voice.hasPendingVoice();
        voice.playError(Speech::NO_MANA, 9, 0); // unsupported race
        ok &= !voice.hasPendingVoice();
        voice.playError(Speech::NO_MANA, 1, 1);
        ok &= voice.hasPendingVoice();
#else
        ok = false;
#endif
    }
    voice.shutdown();
#ifdef WOWEE_VR
    ok &= !voice.hasPendingVoice();
#endif
    engine.shutdown();
    return ok ? 0 : 6;
}
