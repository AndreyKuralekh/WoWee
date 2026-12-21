#pragma once

#include "core/logger.hpp"
#include "core/thread_pool.hpp"
#include "pipeline/asset_manager.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <exception>
#include <future>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace wowee::xr {

// One outstanding request per player. Only the I/O worker touches the paths.
// The caller owns the asset manager and drains reads before replacing its manifest.
class ErrorVoice {
public:
    ~ErrorVoice() { drain(); }

    void drain() {
        if (read_.valid()) {
            read_.wait();
            read_ = {};
        }
    }

    bool pending() const { return read_.valid(); }
    void cancel() { cancelled_ = true; }
    double elapsedMs() const {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - requested_).count();
    }

    void request(const pipeline::AssetManager& assets, std::string base, uint8_t race,
                 uint8_t gender, std::mt19937& rng) {
        if (pending()) return;
        requested_ = std::chrono::steady_clock::now();
        std::array<char, 8> variants{'1', '2', '3', '4', '5', '6', '7', '8'};
        // Random order makes the first readable variant uniform even for
        // sparse sets. readFile resolves overrides and caches the chosen WAV.
        std::shuffle(variants.begin(), variants.end(), rng);
        race_ = race;
        gender_ = gender;
        cancelled_ = false;
        read_ = core::ThreadPool::ioWorkers().submit([&assets, base = std::move(base), variants] {
            for (char digit : variants) {
                auto data = assets.readFile(base + '0' + digit + ".wav");
                if (!data.empty()) return data;
            }
            return std::vector<uint8_t>{};
        });
    }

    std::vector<uint8_t> poll(uint8_t race, uint8_t gender) {
        if (!pending()) return {};
        if (race != race_ || gender != gender_) cancel();
        if (read_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return {};
        try {
            auto data = read_.get();
            if (!cancelled_) return data;
        } catch (const std::exception& ex) {
            LOG_WARNING("VR error voice read failed: ", ex.what());
        }
        return {};
    }

private:
    std::future<std::vector<uint8_t>> read_;
    std::chrono::steady_clock::time_point requested_{};
    uint8_t race_ = 0, gender_ = 0;
    bool cancelled_ = false;
};

} // namespace wowee::xr
