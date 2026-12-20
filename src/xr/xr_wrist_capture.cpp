#include "xr/xr_wrist_capture.hpp"

#include "core/logger.hpp"
#include "pipeline/m2_loader.hpp"
#include <nlohmann/json.hpp>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>

namespace wowee::xr {
namespace {
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;

Json point(glm::vec3 v) { return {v.x, v.y, v.z}; }

// Row-major affine matrices, without the constant last row.
template<int N>
Json rows(const glm::mat<N, N, float>& m) {
    Json a = Json::array();
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < N; ++c) a.push_back(m[c][r]);
    return a;
}

struct Capture {
    std::mutex mutex;
    std::FILE* file = nullptr;
    bool stopped = false;
    Clock::time_point start{}, next[2]{};
    std::string source[2];
    int records = 0;
    int64_t displayTime = 0;

    ~Capture() { if (file) std::fclose(file); }

    void stop() {
        if (file) std::fclose(file);
        file = nullptr;
        stopped = true;
        LOG_INFO("VR wrist capture: stopped after ", records, " records");
    }

    void write(Json row, Clock::time_point now) {
        row["version"] = 1;
        if (displayTime) row["displayTime"] = displayTime;
        row["ms"] = std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count();
        const auto line = row.dump(-1, ' ', false, Json::error_handler_t::replace) + "\n";
        if (std::fwrite(line.data(), 1, line.size(), file) != line.size() || std::fflush(file) != 0) {
            LOG_WARNING("VR wrist capture: write failed");
            stop();
        } else if (++records >= 4096) {
            stop();
        }
    }
};

Capture* capture() {
    static const bool enabled = [] {
        const char* path = std::getenv("WOWEE_VR_WRIST_CAPTURE");
        return path && *path;
    }();
    if (!enabled) return nullptr;
    static Capture data;
    return &data;
}
} // namespace

int64_t wristCaptureFrame(int64_t displayTime) {
    auto* c = capture();
    if (!c) return -1;
    std::lock_guard lock(c->mutex);
    if (c->stopped) return 120'000'000;
    c->displayTime = displayTime;
    if (!c->file) return -1;
    return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - c->start).count();
}

void wristCaptureInput(int side, bool tracked, bool fake, bool controller) {
    auto* c = capture();
    if (!c) return;
    std::lock_guard lock(c->mutex);
    if (c->stopped) return;
    const char* source = tracked ? (controller ? "controller" : "tracked") : fake ? "fake" : "lost";
    if (c->source[side] == source) return;
    c->source[side] = source;
    c->next[side] = {};
    if (c->file) {
        const auto now = Clock::now();
        if (now - c->start >= std::chrono::seconds(120)) return c->stop();
        c->write({{"event","source"}, {"side",side}, {"source",source}}, now);
    }
}

void captureWristPose(const WristSample& s) {
    auto* c = capture();
    if (!c) return;
    std::lock_guard lock(c->mutex);
    const int side = s.side;
    if (c->stopped || c->source[side].empty() || c->source[side] == "lost") return;
    const auto now = Clock::now();
    if (now < c->next[side]) return;
    if (!c->file) {
        const char* path = std::getenv("WOWEE_VR_WRIST_CAPTURE");
        c->file = path ? std::fopen(path, "wbx") : nullptr; // never replace a previous session
        if (!c->file) {
            LOG_WARNING("VR wrist capture: cannot create a new file");
            return c->stop();
        }
        c->start = now;
        LOG_INFO("VR wrist capture: start, up to 120 s, model coordinates only");
    }
    if (now - c->start >= std::chrono::seconds(120)) return c->stop();
    c->next[side] = now + std::chrono::milliseconds(66);
    Json skin = Json::object(), locals = Json::object();
    skin[std::to_string(s.upper)] = rows(s.skin[s.upper]);
    if (s.clavicle >= 0) skin[std::to_string(s.clavicle)] = rows(s.skin[s.clavicle]);
    for (int i : s.descendants) {
        skin[std::to_string(i)] = rows(s.skin[i]);
        if (s.model.bones[i].parentBone == s.fore) locals[std::to_string(i)] = rows(s.locals[i]);
    }
    c->write({{"event","pose"}, {"side",side}, {"source",c->source[side]},
              {"vertices",s.model.vertices.size()}, {"bones",s.model.bones.size()},
              {"chain",{s.upper,s.fore,s.hand}}, {"geosets",s.geosets},
              {"baseShoulder",point(s.baseShoulder)}, {"collarVector",point(s.collarVector)},
              {"clavicle",s.clavicle},
              {"shoulder",point(s.shoulder)}, {"elbow",point(s.elbow)},
              {"wrist",point(s.wrist)}, {"target",point(s.target)}, {"stretch",s.stretch},
              {"foreTurn",rows(s.foreTurn)}, {"handTurn",rows(s.handTurn)},
              {"targetTurn",rows(s.targetTurn)}, {"skin",std::move(skin)}, {"locals",std::move(locals)}}, now);
}
} // namespace wowee::xr
