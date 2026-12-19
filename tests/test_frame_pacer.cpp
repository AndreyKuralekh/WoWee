/// Frame timing at high refresh rates.
///
/// At 60Hz a frame is 16.7ms and a millisecond of error anywhere is noise.
/// At 144Hz the budget is 6.94ms and the same millisecond is fourteen per
/// cent of it, which is what these check for.

#include <catch_amalgamated.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <thread>

#include "core/frame_pacer.hpp"
#include "xr/frame_trace.hpp"
#include "xr/trace_writer.hpp"
#include <future>

using wowee::core::FramePacer;

TEST_CASE("the clock moves forward and only forward", "[pacing]") {
    const std::int64_t a = FramePacer::nowNs();
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    const std::int64_t b = FramePacer::nowNs();
    CHECK(b > a);
    // Two milliseconds of sleep cannot read as less than one of elapsed
    // time on any clock worth using.
    CHECK(b - a > 1'000'000);
}

TEST_CASE("the first tick has no previous frame to measure from", "[pacing]") {
    FramePacer pacer;
    CHECK(pacer.tickNs() == 0);
}

TEST_CASE("a tick measures the gap since the last one", "[pacing]") {
    FramePacer pacer;
    (void)pacer.tickNs();   // the baseline
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const std::int64_t delta = pacer.tickNs();
    CHECK(delta > 4'000'000);    // at least 4ms
    CHECK(delta < 100'000'000);  // and not absurd
}

TEST_CASE("the frame start is the reading the delta was taken against", "[pacing]") {
    FramePacer pacer;
    (void)pacer.tickNs();
    const std::int64_t first = pacer.lastTickNs();
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    (void)pacer.tickNs();
    const std::int64_t second = pacer.lastTickNs();
    // Not a fresh clock reading: it is the one the delta was measured from,
    // so the cap and the delta cannot disagree about where the frame began.
    CHECK(second > first);
    CHECK(FramePacer::nowNs() >= second);
}

TEST_CASE("seconds come out of nanoseconds, and a stall is capped", "[pacing]") {
    // 144Hz, to the nanosecond.
    CHECK(FramePacer::toSeconds(6'944'444) == Catch::Approx(0.006944444f).epsilon(0.0001));
    CHECK(FramePacer::toSeconds(16'666'667) == Catch::Approx(0.016666667f).epsilon(0.0001));
    CHECK(FramePacer::toSeconds(0) == Catch::Approx(0.0f));

    // A machine back from sleep hands over an enormous delta, and everything
    // that integrates over it would teleport.
    CHECK(FramePacer::toSeconds(5'000'000'000) == Catch::Approx(0.1f));
    CHECK(FramePacer::toSeconds(5'000'000'000, 0.25f) == Catch::Approx(0.25f));
}

TEST_CASE("no cap means no wait", "[pacing]") {
    FramePacer pacer;
    (void)pacer.tickNs();
    const std::int64_t start = FramePacer::nowNs();
    pacer.waitForCap(0);
    pacer.waitForCap(-1);
    // Returning at all is the check; a wait here would be an unbounded one.
    CHECK(FramePacer::nowNs() - start < 50'000'000);
}

TEST_CASE("a pacer that has never ticked has no frame to pace", "[pacing]") {
    FramePacer pacer;
    const std::int64_t start = FramePacer::nowNs();
    pacer.waitForCap(144);   // no baseline yet: must not wait on lastNs_ of 0
    CHECK(FramePacer::nowNs() - start < 2'000'000);
}

TEST_CASE("a frame already over budget is not delayed further", "[pacing]") {
    // A frame that took 50ms has blown a 144Hz budget seven times over.
    // Waiting any longer would turn one slow frame into two.
    // The loop's order: tick ends a frame, the next frame's work runs, then
    // the cap is asked to hold. No second tick - that is what would move the
    // frame start forward and hide the overrun.
    FramePacer pacer;
    (void)pacer.tickNs();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));   // slow frame
    const std::int64_t before = FramePacer::nowNs();
    pacer.waitForCap(144);
    CHECK(FramePacer::nowNs() - before < 2'000'000);
}

/// The best a plain sleep to this deadline manages on the machine running the
/// test.
///
/// The overshoot bound below is measured against this rather than written
/// down. A desktop returns from a sleep about a millisecond late; a shared CI
/// runner was seen three milliseconds late on every attempt, which is the
/// scheduler's quantum and nothing the pacer can undercut. A constant either
/// fails there or proves nothing here. Best of several, because the worst of
/// several on a loaded machine is unbounded.
std::int64_t plainSleepOvershootNs(std::int64_t budgetNs) {
    std::int64_t best = budgetNs;
    for (int i = 0; i < 5; ++i) {
        const std::int64_t start = FramePacer::nowNs();
        std::this_thread::sleep_for(std::chrono::nanoseconds(budgetNs));
        best = std::min(best, FramePacer::nowNs() - start - budgetNs);
    }
    return std::max<std::int64_t>(best, 0);
}

TEST_CASE("the cap holds a 144Hz frame to its budget", "[pacing]") {
    constexpr std::int64_t kFrameNs = 1'000'000'000LL / 144;   // 6'944'444
    // How late a plain sleep has to land before the tight bound stops meaning
    // anything: past this the scheduler's quantum is wider than the margin
    // being measured.
    constexpr std::int64_t kUntestable = 1'500'000;

    // Up to three attempts, because both halves of the comparison are
    // measured on a machine shared with whatever else is running. A CI run
    // read a plain sleep at 1.37ms - just inside the bound that decides the
    // tight check is worth making - and then overshot 4.4ms under pacing,
    // which is the load moving between the two measurements rather than the
    // cap failing. A cap that returns early, or that sleeps the whole budget
    // and takes the overshoot on top, misses on every attempt.
    constexpr int kAttempts = 3;
    std::int64_t bestOvershoot = kFrameNs;
    std::int64_t plain = 0;
    bool held = false;
    for (int attempt = 0; attempt < kAttempts && !held; ++attempt) {
        // Several frames first: the spin margin is learned, so the first one
        // or two may still be adjusting to what this machine's sleep does.
        FramePacer pacer;
        (void)pacer.tickNs();
        for (int i = 0; i < 3; ++i) { pacer.waitForCap(144); (void)pacer.tickNs(); }

        bestOvershoot = kFrameNs;
        for (int i = 0; i < 5; ++i) {
            const std::int64_t start = pacer.lastTickNs();
            pacer.waitForCap(144);
            (void)pacer.tickNs();
            const std::int64_t took = pacer.lastTickNs() - start;

            // Never short, every time: returning early is the cap failing to
            // cap, and it is also what dropping the spin at the end of the
            // wait would do - so this is the check that holds the spin in
            // place.
            CHECK(took >= kFrameNs);
            bestOvershoot = std::min(bestOvershoot, took - kFrameNs);
        }

        // And not long. Sleeping the whole budget and taking the overshoot on
        // top is the mistake the learned margin and the spin exist to avoid,
        // so the bar is a fraction of what that mistake costs on this machine.
        plain = plainSleepOvershootNs(kFrameNs);
        held = plain < kUntestable
                   ? bestOvershoot < std::max<std::int64_t>(plain / 4, 200'000)
                   : bestOvershoot < 2 * plain;
    }

    INFO("best overshoot " << bestOvershoot << "ns, plain sleep " << plain << "ns");
    if (plain < kUntestable) {
        CHECK(bestOvershoot < std::max<std::int64_t>(plain / 4, 200'000));
    } else {
        // A shared runner whose scheduler quantum is wider than the margin
        // being measured - three milliseconds on every attempt, on the macOS
        // CI machine. Nothing about the spin is provable against a clock that
        // coarse, and a fixed bound here only fails the run. What is left to
        // ask is that the cap is not worse than the sleep it is built on.
        WARN("sleeps land " << plain << "ns late here; the tight bound is not testable");
        CHECK(bestOvershoot < 2 * plain);
    }
}

TEST_CASE("GPU results belong to the earlier submission in the same slot", "[xr-trace]") {
    wowee::xr::FrameHistory<2> history;
    CHECK(history.take(0).id == 0);
    wowee::xr::FrameTrace sample;
    sample.id = ++history.next;
    sample.end = 100.25;
    history.save(0, sample);
    sample.id = ++history.next;
    sample.end = 133.0;
    history.save(1, sample);
    const auto first = history.take(0);
    CHECK(first.id == 1);
    CHECK(first.end == 100.25);
    CHECK(history.take(0).id == 0);
    sample.id = ++history.next;
    history.save(0, sample);
    CHECK(history.take(1).id == 2);
    CHECK(history.take(0).id == 3);
}

TEST_CASE("GPU clock conversion keeps signed fractional milliseconds through wrap", "[xr-trace]") {
    using wowee::xr::gpuOffsetMs;
    CHECK(gpuOffsetMs(1000000, 2000000, 64, 1.0).value() == -1.0);
    CHECK(gpuOffsetMs(0xffffffffULL, 0, 32, 1.0).value() == -0.000001);
    CHECK(gpuOffsetMs(0, 0xffffffffULL, 32, 1.0).value() == 0.000001);
    CHECK(gpuOffsetMs(0, UINT64_MAX, 64, 2.0).value() == 0.000002);
    CHECK(gpuOffsetMs(UINT64_MAX, UINT64_MAX - 5, 64, 100.0).value() == 0.0005);
    CHECK_FALSE(gpuOffsetMs(1, 0, 0, 1));
    CHECK_FALSE(gpuOffsetMs(1, 0, 65, 1));
    CHECK_FALSE(gpuOffsetMs(1, 0, 32, 0));
    CHECK_FALSE(gpuOffsetMs(0x80000000, 0, 32, 1));
}

TEST_CASE("Eye stage timing follows the slot labels and handles omitted passes", "[xr-trace]") {
    using wowee::xr::eyeDurations;
    const char* labels[] = {"frame start", "shadows", "eye 0 terrain", "eye 0 fog", "eye 1 terrain",
                            "eye 1 blend", "eye 1 to headset", "VR submission tail"};
    const uint64_t stamps[] = {250, 253, 1, 1, 3, 11, 14, 17};
    auto result = eyeDurations(stamps, labels, 8, 8, 1000000);
    CHECK(result[0][3].value() == 4.0);
    CHECK(result[1][3].value() == 2.0);
    CHECK(result[0][2].value() == 0.0);
    CHECK_FALSE(result[0][9].has_value());
    CHECK(result[1][9].value() == 8.0);
    CHECK(result[1].back().value() == 3.0);
    CHECK_FALSE(eyeDurations(nullptr, labels, 8, 8, 1)[0][3].has_value());
    CHECK_FALSE(eyeDurations(stamps, labels, 8, 64, 1)[1][9].has_value());
}

TEST_CASE("The surface lighting probe is bracketed and returns to normal", "[xr-trace]") {
    using namespace wowee::xr;
    CHECK(gpuProbeMode(0) == GpuMode::Normal);
    CHECK(gpuProbeMode(15) == GpuMode::Detail);
    CHECK(gpuProbeMode(22) == GpuMode::NoSurfaceLights);
    CHECK(gpuProbeMode(29) == GpuMode::Detail);
    CHECK(gpuProbeMode(36) == GpuMode::Normal);
    CHECK(gpuProbeMode(1200) == GpuMode::Normal);
}

TEST_CASE("Atmosphere controls change one variable at a time and restore the default", "[xr-trace]") {
    using wowee::xr::atmosphereProbe;
    const auto start = atmosphereProbe(10.999);
    CHECK_FALSE(start.detail);
    CHECK(start.mask);
    CHECK(start.walls);
    const unsigned modes[] = {3, 1, 0, 2, 0, 1, 3};
    for (unsigned block = 0; block < 7; ++block) {
        const auto m = atmosphereProbe(11.0 + block * 4.0);
        CHECK(m.detail);
        CHECK((unsigned(m.mask) + 2u * unsigned(m.walls)) == modes[block]);
    }
    const auto end = atmosphereProbe(39.0);
    CHECK_FALSE(end.detail);
    CHECK(end.mask);
    CHECK(end.walls);
}

TEST_CASE("Late WMO glass keeps its own timing in each eye", "[xr-trace]") {
    const char* labels[] = {"frame start", "eye 0 wmo", "eye 0 sky", "eye 0 wmo_blend",
                            "eye 1 wmo", "eye 1 sky", "eye 1 wmo_blend"};
    const uint64_t stamps[] = {0, 10, 14, 16, 29, 32, 33};
    const auto result = wowee::xr::eyeDurations(stamps, labels, 7, 64, 1000000);
    for (size_t k = 0; k < std::size(wowee::xr::gpuEyeStages); ++k) {
        if (wowee::xr::gpuEyeStages[k] == "wmo_blend") {
            CHECK(result[0][k].value() == 2.0);
            CHECK(result[1][k].value() == 1.0);
            return;
        }
    }
    FAIL("Missing late WMO trace field");
}

TEST_CASE("M2 comparison separates draw order from the shader variant", "[xr-trace]") {
    using namespace wowee::xr;
    CHECK_FALSE(m2Probe(30.99).detail);
    for (int i = 0; i < 7; ++i) {
        auto probe = m2Probe(31 + 4 * i);
        CHECK(probe.detail);
        CHECK(probe.split == (i >= 2 && i <= 4));
        CHECK(probe.enabled == (i == 1 || i == 2 || i == 4 || i == 5));
    }
    CHECK_FALSE(m2Probe(59).detail);
    CHECK_FALSE(m2Probe(59).split);
    CHECK_FALSE(m2Probe(59).enabled);
}

TEST_CASE("M2 cutout and leaf GPU marks remain separate per eye", "[xr-trace]") {
    using namespace wowee::xr;
    const char* labels[] = {"frame start", "eye 0 m2", "eye 0 cutout", "eye 0 foliage",
                            "eye 1 m2", "eye 1 cutout", "eye 1 foliage"};
    const uint64_t ticks[] = {0, 1, 3, 6, 10, 15, 21};
    auto eyes = eyeDurations(ticks, labels, 7, 64, 1e6);
    unsigned matched = 0;
    for (size_t i = 0; i < std::size(gpuEyeStages); ++i) {
        if (gpuEyeStages[i] != "cutout" && gpuEyeStages[i] != "foliage") continue;
        const double t = gpuEyeStages[i] == "cutout" ? 2 : 3;
        CHECK(eyes[0][i] == t);
        CHECK(eyes[1][i] == t + 3);
        ++matched;
    }
    CHECK(matched == 2);
}

TEST_CASE("begin segments survive slot reuse and reset on the next frame", "[pacing][begin]") {
    using namespace wowee::xr;
    FrameHistory<2> history;
    BeginTimeline spans;
    spans.start(100, 1000);
    spans.mark(BeginPart::Resources, 101, 1400);
    spans.mark(BeginPart::Slot, 103, 1500);
    spans.mark(BeginPart::Locate, 150, 1900);
    spans.mark(BeginPart::Hands, 151, 2300);
    FrameTrace frame;
    frame.beginParts = spans;
    frame.endCycles = 925;
    frame.layers = 3;
    history.save(0, frame);
    spans.start(155, 2500);
    spans.mark(BeginPart::Slot, 157, 0);
    CHECK(spans.peakCycles == 0);
    CHECK(spans.ms[static_cast<unsigned>(BeginPart::Locate)] == 0);
    auto recorded = history.take(0);
    CHECK(recorded.beginParts.peak == 47);
    CHECK(recorded.beginParts.peakCycles == 400);
    CHECK(recorded.beginParts.ms[static_cast<unsigned>(BeginPart::Slot)] == 2);
    CHECK(recorded.endCycles == 925);
    CHECK(recorded.layers == 3);
    CHECK(history.take(0).beginParts.peak == 0);
}

TEST_CASE("profile writer preserves order, drains at close and bounds stalled output", "[pacing][begin]") {
    std::vector<int> rows;
    std::promise<void> entered, resume;
    auto gate = resume.get_future();
    wowee::xr::TraceWriter<int, 2> writer;
    CHECK_FALSE(writer.push(0));
    writer.start([&](int n) {
        if (n == 1) {
            entered.set_value();
            gate.wait();
        }
        rows.push_back(n);
    });
    CHECK(writer.push(1));
    entered.get_future().wait();
    CHECK(writer.push(2));
    CHECK(writer.push(3));
    CHECK_FALSE(writer.push(4));
    resume.set_value();
    writer.stop();
    CHECK_FALSE(writer.push(5));
    writer.start([&](int n) { rows.push_back(n); });
    CHECK(writer.push(6));
    writer.stop();
    CHECK(rows == std::vector<int>{1, 2, 3, 6});
}

TEST_CASE("VR surface comparison balances both variants in eight seconds") {
    using wowee::xr::surfaceVariant;
    CHECK_FALSE(surfaceVariant(0));
    CHECK_FALSE(surfaceVariant(1.999));
    CHECK(surfaceVariant(2));
    CHECK(surfaceVariant(5.999));
    CHECK_FALSE(surfaceVariant(6));
    CHECK_FALSE(surfaceVariant(8));
    CHECK(surfaceVariant(10));
    int variantFrames = 0;
    for (int i = 0; i < 720; ++i) variantFrames += surfaceVariant(i / 90.0);
    CHECK(variantFrames == 360);
}
