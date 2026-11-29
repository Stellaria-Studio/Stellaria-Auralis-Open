#include <SOF/Audio/AdaptiveAudioClock.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <new>
#include <numbers>
#include <string_view>

namespace {

std::atomic<bool> g_countAllocations{false};
std::atomic<uint64_t> g_allocationCount{0u};

void CountAllocation() noexcept {
    if (g_countAllocations.load(std::memory_order_relaxed))
        g_allocationCount.fetch_add(1u, std::memory_order_relaxed);
}

bool Require(bool condition, std::string_view message) {
    if (!condition)
        std::cerr << "[AudioClockDriftTests] " << message << '\n';
    return condition;
}

struct SimulatedBlockOutput {
    Stellaria::SOF::Audio::AudioClockOccupancyController controller;
    double deviceDriftPpm = 0.0;
    double fillFrames = 0.0;
    double sourceTimelineFrames = 0.0;
    double sourcePhase = 0.0;
    double previousLastSample = 0.0;
    double minimumFill = std::numeric_limits<double>::max();
    double maximumFill = 0.0;
    uint64_t underflows = 0u;
    uint64_t callbacks = 0u;
    long double weightedMidpointError = 0.0;
    uint64_t weightedFrames = 0u;
    bool hasPreviousSample = false;
    bool skipContinuity = false;
    size_t startupGuardRemainingFrames = 0u;
    bool primed = false;
};

bool AdvanceBlockSimulation(
    SimulatedBlockOutput* output,
    size_t callbackFrames,
    size_t producerQuantum,
    bool observeBounds) {
    constexpr double sampleRate = 48000.0;
    constexpr double frequency = 440.0;
    constexpr double pi = std::numbers::pi_v<double>;
    const double deviceRatio = 1.0 + output->deviceDriftPpm * 1.0e-6;
    output->sourceTimelineFrames +=
        static_cast<double>(callbackFrames) / deviceRatio;
    while (output->sourceTimelineFrames >=
           static_cast<double>(producerQuantum)) {
        output->fillFrames += static_cast<double>(producerQuantum);
        output->sourceTimelineFrames -=
            static_cast<double>(producerQuantum);
    }

    size_t renderFrames = callbackFrames;
    if (!output->primed) {
        output->controller.ObserveFill(
            static_cast<size_t>(std::max(0.0, output->fillFrames)));
        output->controller.SetPrefilling(true);
        if (output->fillFrames <
            static_cast<double>(
                output->controller.Configuration().prefillFrames)) {
            output->skipContinuity = true;
            ++output->callbacks;
            return true;
        }
        if (output->startupGuardRemainingFrames != 0u) {
            const size_t silenceFrames = std::min(
                renderFrames, output->startupGuardRemainingFrames);
            output->startupGuardRemainingFrames -= silenceFrames;
            renderFrames -= silenceFrames;
            output->skipContinuity = true;
            if (renderFrames == 0u) {
                ++output->callbacks;
                return true;
            }
        }
        output->primed = true;
        output->controller.SetPrefilling(false);
    }
    output->weightedMidpointError +=
        (output->fillFrames -
         static_cast<double>(renderFrames) * 0.5 -
         static_cast<double>(
             output->controller.Configuration().targetFillFrames)) *
        static_cast<long double>(renderFrames);
    output->weightedFrames += renderFrames;
    const double correction =
        output->controller.Update(output->fillFrames, renderFrames);
    const double sourcePerOutput =
        1.0 + correction * 1.0e-6;
    const double consumed =
        static_cast<double>(renderFrames) * sourcePerOutput;
    if (consumed > output->fillFrames) {
        ++output->underflows;
        output->controller.NotifyUnderflow(
            static_cast<size_t>(
                std::ceil(consumed - output->fillFrames)));
        output->fillFrames = 0.0;
        output->primed = false;
        output->startupGuardRemainingFrames =
            output->controller.Configuration().startupGuardFrames;
        output->skipContinuity = true;
    } else {
        output->fillFrames -= consumed;
    }
    output->controller.RecordCorrection(
        std::fabs(sourcePerOutput - 1.0) *
        static_cast<double>(renderFrames));

    const double phaseStep =
        2.0 * pi * frequency / sampleRate * sourcePerOutput;
    const double first = std::sin(output->sourcePhase);
    const double last = std::sin(
        output->sourcePhase +
        static_cast<double>(renderFrames - 1u) * phaseStep);
    if (!std::isfinite(first) || !std::isfinite(last))
        return false;
    if (output->hasPreviousSample && !output->skipContinuity &&
        std::fabs(first - output->previousLastSample) > 0.08) {
        return false;
    }
    output->sourcePhase +=
        static_cast<double>(renderFrames) * phaseStep;
    output->sourcePhase = std::remainder(output->sourcePhase, 2.0 * pi);
    output->previousLastSample = last;
    output->hasPreviousSample = true;
    output->skipContinuity = false;
    if (observeBounds) {
        output->minimumFill =
            std::min(output->minimumFill,
                     std::max(0.0, output->fillFrames));
        output->maximumFill =
            std::max(output->maximumFill, output->fillFrames);
    }
    ++output->callbacks;
    return true;
}

bool TestEightHourEquivalentSimulation() {
    constexpr size_t quantum = 10080u; // Windows 210 ms producer block.
    constexpr size_t ringCapacity = 48000u * 4u;
    Stellaria::SOF::Audio::AudioClockDriftConfiguration configuration;
    if (!Require(
            Stellaria::SOF::Audio::ResolveBlockProducerAudioClockConfiguration(
                quantum, 2048u, ringCapacity, &configuration),
            "210 ms block-producer configuration was rejected") ||
        !Require(
            configuration.prefillFrames == quantum * 2u &&
                configuration.targetFillFrames ==
                    quantum + quantum / 2u + 2048u &&
                configuration.startupGuardFrames == 2048u &&
                configuration.maximumCorrectionPpm == 5000.0,
            "210 ms high-water/midpoint configuration is wrong")) {
        return false;
    }

    SimulatedBlockOutput primary;
    SimulatedBlockOutput monitor;
    primary.deviceDriftPpm = 200.0;
    monitor.deviceDriftPpm = -200.0;
    if (!Require(primary.controller.Configure(configuration) &&
                     monitor.controller.Configure(configuration),
                 "parallel drift controllers failed to configure")) {
        return false;
    }
    primary.fillFrames = static_cast<double>(configuration.prefillFrames);
    monitor.fillFrames = static_cast<double>(configuration.prefillFrames);
    primary.startupGuardRemainingFrames =
        configuration.startupGuardFrames;
    monitor.startupGuardRemainingFrames =
        configuration.startupGuardFrames;

    constexpr uint64_t eightHours =
        8ull * 60ull * 60ull * 48000ull;
    constexpr std::array<size_t, 9> callbackPattern{
        64u, 127u, 256u, 480u, 511u, 960u, 1024u, 1536u, 2048u};
    const uint64_t resetOne = eightHours * 3u / 8u;
    const uint64_t resetTwo = eightHours * 6u / 8u;
    uint64_t elapsed = 0u;
    uint64_t segmentStart = 0u;
    size_t resetIndex = 0u;
    while (elapsed < eightHours) {
        size_t callback =
            callbackPattern[
                static_cast<size_t>(
                    (elapsed / 64u + resetIndex) %
                    callbackPattern.size())];
        callback = static_cast<size_t>(
            std::min<uint64_t>(callback, eightHours - elapsed));
        const bool pastWarmup =
            elapsed - segmentStart > 10ull * 60ull * 48000ull;
        if (!AdvanceBlockSimulation(
                &primary, callback, quantum, pastWarmup) ||
            !AdvanceBlockSimulation(
                &monitor, callback, quantum, pastWarmup)) {
            return Require(
                false,
                "equivalent output became non-finite or discontinuous");
        }
        elapsed += callback;
        const uint64_t nextReset =
            resetIndex == 0u ? resetOne
                             : (resetIndex == 1u ? resetTwo : UINT64_MAX);
        if (elapsed >= nextReset && resetIndex < 2u) {
            primary.controller.ResetForDiscontinuity();
            monitor.controller.ResetForDiscontinuity();
            primary.fillFrames =
                static_cast<double>(configuration.prefillFrames);
            monitor.fillFrames =
                static_cast<double>(configuration.prefillFrames);
            primary.sourceTimelineFrames = 0.0;
            monitor.sourceTimelineFrames = 0.0;
            primary.primed = false;
            monitor.primed = false;
            primary.startupGuardRemainingFrames =
                configuration.startupGuardFrames;
            monitor.startupGuardRemainingFrames =
                configuration.startupGuardFrames;
            primary.skipContinuity = true;
            monitor.skipContinuity = true;
            segmentStart = elapsed;
            ++resetIndex;
        }
    }

    const auto primaryStatus = primary.controller.Snapshot();
    const auto monitorStatus = monitor.controller.Snapshot();
    if (std::fabs(primaryStatus.correctionPpm + 200.0) >= 60.0 ||
        std::fabs(monitorStatus.correctionPpm - 200.0) >= 60.0) {
        std::cerr
            << "[AudioClockDriftTests] convergence primary="
            << primaryStatus.correctionPpm
            << " monitor=" << monitorStatus.correctionPpm
            << " fill=" << primary.fillFrames << "/"
            << monitor.fillFrames
            << " underflow=" << primary.underflows << "/"
            << monitor.underflows
            << " range=" << primary.minimumFill << ".."
            << primary.maximumFill << "/"
            << monitor.minimumFill << ".."
            << monitor.maximumFill << '\n';
        std::cerr
            << "[AudioClockDriftTests] mean midpoint error="
            << static_cast<double>(
                   primary.weightedMidpointError /
                   static_cast<long double>(primary.weightedFrames))
            << "/"
            << static_cast<double>(
                   monitor.weightedMidpointError /
                   static_cast<long double>(monitor.weightedFrames))
            << '\n';
    }
    if (primary.underflows != 0u || monitor.underflows != 0u) {
        std::cerr
            << "[AudioClockDriftTests] simulated underflows primary="
            << primary.underflows << " monitor=" << monitor.underflows
            << " finalCorrection=" << primaryStatus.correctionPpm
            << "/" << monitorStatus.correctionPpm << '\n';
    }
    return Require(
               std::fabs(primaryStatus.correctionPpm + 200.0) < 60.0,
               "+200 ppm output clock did not converge to -200 ppm") &&
           Require(
               std::fabs(monitorStatus.correctionPpm - 200.0) < 60.0,
               "-200 ppm output clock did not converge to +200 ppm") &&
           Require(
               primary.maximumFill < quantum * 2.6 &&
                   monitor.maximumFill < quantum * 2.6 &&
                   primary.minimumFill >= 0.0 &&
                   monitor.minimumFill >= 0.0,
               "block-producer occupancy escaped its bounded window") &&
           Require(
               primary.underflows == 0u && monitor.underflows == 0u,
               "startup guard failed to prevent runtime underflow") &&
           Require(
               primaryStatus.resetEvents == 2u &&
                   monitorStatus.resetEvents == 2u,
               "hot-plug reset telemetry is incomplete") &&
           Require(
               primaryStatus.correctionFrames > 1000u &&
                   monitorStatus.correctionFrames > 1000u,
               "fractional correction was not accumulated separately");
}

bool TestBlockProducerWideDriftCorrection() {
    constexpr size_t quantum = 10080u;
    constexpr size_t ringCapacity = 48000u * 4u;
    Stellaria::SOF::Audio::AudioClockDriftConfiguration configuration;
    if (!Require(
            Stellaria::SOF::Audio::ResolveBlockProducerAudioClockConfiguration(
                quantum, 2048u, ringCapacity, &configuration),
            "wide-drift block-producer configuration was rejected")) {
        return false;
    }

    SimulatedBlockOutput output;
    // Mirrors the larger effective mismatch observed between the converted
    // block producer and a 96 kHz physical monitor exposed through a 48 kHz
    // AUHAL client stream on macOS 27 beta.
    output.deviceDriftPpm = -3000.0;
    if (!Require(
            output.controller.Configure(configuration),
            "wide-drift controller failed to configure")) {
        return false;
    }
    output.fillFrames =
        static_cast<double>(configuration.prefillFrames);
    output.startupGuardRemainingFrames =
        configuration.startupGuardFrames;

    constexpr uint64_t duration =
        30ull * 60ull * 48000ull;
    constexpr std::array<size_t, 6> callbackPattern{
        127u, 256u, 480u, 511u, 960u, 2048u};
    uint64_t elapsed = 0u;
    while (elapsed < duration) {
        size_t callback =
            callbackPattern[
                static_cast<size_t>(
                    (elapsed / 64u) % callbackPattern.size())];
        callback = static_cast<size_t>(
            std::min<uint64_t>(callback, duration - elapsed));
        if (!AdvanceBlockSimulation(
                &output, callback, quantum,
                elapsed > 60ull * 48000ull)) {
            return Require(
                false,
                "wide-drift output became non-finite or discontinuous");
        }
        elapsed += callback;
    }

    const auto status = output.controller.Snapshot();
    // Snapshot correction contains the bounded proportional response to the
    // current block-sawtooth phase; occupancy and underflow bounds are the
    // stronger long-run assertions.
    if (std::fabs(status.correctionPpm - 3000.0) >= 200.0 ||
        output.underflows != 0u ||
        output.maximumFill >= quantum * 3.4) {
        std::cerr
            << "[AudioClockDriftTests] wide-drift correction="
            << status.correctionPpm
            << " fill=" << output.fillFrames
            << " range=" << output.minimumFill << ".."
            << output.maximumFill
            << " underflows=" << output.underflows << '\n';
    }
    return Require(
               std::fabs(status.correctionPpm - 3000.0) < 200.0,
               "wide-drift controller did not converge near +3000 ppm") &&
           Require(
               output.underflows == 0u,
               "wide-drift controller underflowed after startup") &&
           Require(
               output.maximumFill < quantum * 3.4 &&
                   output.minimumFill >= 0.0,
               "wide-drift occupancy escaped its bounded window");
}

void FillSine(
    std::array<float, 2048>* block,
    size_t frames,
    uint64_t* sourceFrame) {
    constexpr double pi = std::numbers::pi_v<double>;
    for (size_t frame = 0u; frame < frames; ++frame) {
        (*block)[frame] = static_cast<float>(
            0.25 * std::sin(
                       2.0 * pi * 997.0 *
                       static_cast<double>((*sourceFrame)++) /
                       48000.0));
    }
}

bool TestRealtimeDataPlaneAndAllocationBoundary() {
    constexpr size_t quantum = 960u;
    Stellaria::SOF::Audio::AudioClockDriftConfiguration configuration;
    if (!Stellaria::SOF::Audio::ResolveBlockProducerAudioClockConfiguration(
            quantum, 48000u, &configuration)) {
        return Require(false, "short block configuration failed");
    }
    Stellaria::SOF::Audio::AdaptiveAudioClockOutput outputClock;
    if (!Require(
            outputClock.Configure(configuration),
            "adaptive SRC configuration failed")) {
        return false;
    }
    Stellaria::SOF::Audio::LockFreeRingBuffer<float> ring(48000u);
    std::array<float, 2048> producer{};
    std::array<float, 2048> rendered{};
    uint64_t sourceFrame = 0u;
    FillSine(&producer, quantum, &sourceFrame);
    if (!Require(
            ring.Push(producer.data(), quantum) == quantum,
            "first initial block prefill failed")) {
        return false;
    }
    FillSine(&producer, quantum, &sourceFrame);
    if (!Require(
            ring.Push(producer.data(), quantum) == quantum,
            "second initial block prefill failed")) {
        return false;
    }

    constexpr std::array<size_t, 6> callbacks{
        64u, 127u, 256u, 480u, 511u, 192u};
    double producerTimeline = 0.0;
    bool observedAudible = false;
    bool hasLast = false;
    float last = 0.0f;
    size_t discontinuities = 0u;
    uint64_t renderedFrames = 0u;
    for (size_t iteration = 0u; iteration < 6000u; ++iteration) {
        const size_t frames = callbacks[iteration % callbacks.size()];
        producerTimeline +=
            static_cast<double>(frames) / (1.0 + 200.0e-6);
        while (producerTimeline >= static_cast<double>(quantum)) {
            FillSine(&producer, quantum, &sourceFrame);
            if (ring.Push(producer.data(), quantum) != quantum)
                return Require(false, "short simulation ring overflowed");
            producerTimeline -= static_cast<double>(quantum);
        }
        rendered.fill(9.0f);
        const auto result = outputClock.Render(
            ring, rendered.data(), frames, 1u, true);
        for (size_t frame = 0u; frame < frames; ++frame) {
            const float sample = rendered[frame];
            if (!std::isfinite(sample) || sample == 9.0f)
                return Require(
                    false,
                    "adaptive SRC left non-finite/unwritten output");
            if (std::fabs(sample) > 1.0e-4f)
                observedAudible = true;
            if (hasLast && !result.prefilling &&
                std::fabs(sample - last) > 0.20f) {
                ++discontinuities;
            }
            last = sample;
            hasLast = true;
        }
        renderedFrames += frames;
    }
    const auto beforeReset = outputClock.Snapshot();
    if (!(observedAudible && discontinuities == 0u &&
          beforeReset.overflowEvents == 0u &&
          beforeReset.underflowEvents < 8u &&
          std::fabs(beforeReset.correctionPpm + 200.0) < 80.0)) {
        std::cerr
            << "[AudioClockDriftTests] data-plane audible="
            << observedAudible
            << " discontinuities=" << discontinuities
            << " underflows=" << beforeReset.underflowEvents
            << " overflows=" << beforeReset.overflowEvents
            << " correction=" << beforeReset.correctionPpm
            << " fill=" << beforeReset.bufferFillFrames << '\n';
    }
    if (!Require(
            observedAudible && discontinuities == 0u &&
                beforeReset.overflowEvents == 0u &&
                beforeReset.underflowEvents < 8u &&
                std::fabs(beforeReset.correctionPpm + 200.0) < 80.0,
            "adaptive data plane did not remain finite/continuous/bounded")) {
        return false;
    }

    // A recovery epoch must discard stale converted data and return silence;
    // it must never fall back to a direct/bypass source.
    ring.Clear();
    producer.fill(-0.75f);
    (void)ring.Push(producer.data(), quantum);
    rendered.fill(0.91f);
    const auto resetRender = outputClock.Render(
        ring, rendered.data(), 256u, 2u, true);
    if (!Require(
            resetRender.prefilling && !resetRender.underflow &&
                std::all_of(
                    rendered.begin(), rendered.begin() + 256,
                    [](float sample) { return sample == 0.0f; }),
            "recovery replayed stale audio instead of bounded prefill silence")) {
        return false;
    }

    producer.fill(0.25f);
    if (!Require(
            ring.Push(producer.data(), quantum) == quantum,
            "first fresh post-reset block was not accepted") ||
        !Require(
            ring.Push(producer.data(), quantum) == quantum,
            "second fresh post-reset block was not accepted")) {
        return false;
    }
    size_t guardedFrames = 0u;
    while (guardedFrames < configuration.startupGuardFrames) {
        const size_t guardCallback = std::min<size_t>(
            256u,
            configuration.startupGuardFrames - guardedFrames);
        rendered.fill(0.91f);
        const auto guardRender = outputClock.Render(
            ring, rendered.data(), guardCallback, 2u, true);
        if (!Require(
                guardRender.prefilling &&
                    std::all_of(
                        rendered.begin(),
                        rendered.begin() +
                            static_cast<std::ptrdiff_t>(guardCallback),
                        [](float sample) { return sample == 0.0f; }),
                "post-reset phase guard leaked stale/direct audio")) {
            return false;
        }
        guardedFrames += guardCallback;
    }
    rendered.fill(0.91f);
    const auto freshRender = outputClock.Render(
        ring, rendered.data(), 256u, 2u, true);
    if (!Require(
            !freshRender.prefilling &&
                std::all_of(
                    rendered.begin(), rendered.begin() + 256,
                    [](float sample) {
                        return std::isfinite(sample) &&
                               sample >= 0.0f && sample < 0.3f;
                    }),
            "post-reset fade-in leaked stale/direct audio")) {
        return false;
    }

    // Count ordinary C++ allocations only around the exact callback method.
    // Construction, filter-table generation, rings and test buffers are all
    // intentionally outside this window.
    g_allocationCount.store(0u, std::memory_order_relaxed);
    g_countAllocations.store(true, std::memory_order_release);
    for (size_t iteration = 0u; iteration < 64u; ++iteration) {
        producer.fill(0.125f);
        (void)ring.Push(producer.data(), 512u);
        (void)outputClock.Render(
            ring, rendered.data(), 256u, 2u, true);
    }
    g_countAllocations.store(false, std::memory_order_release);
    outputClock.NotifyOverflow(17u);
    const auto finalStatus = outputClock.Snapshot();
    return Require(
               g_allocationCount.load(std::memory_order_relaxed) == 0u,
               "Render performed a C++ heap allocation") &&
           Require(
               finalStatus.overflowEvents == 1u &&
                   finalStatus.overflowFrames == 17u &&
                   finalStatus.resetEvents == 2u,
               "separate overflow/reset telemetry is wrong") &&
           Require(
               renderedFrames > 1000000u,
               "short data-plane simulation was not substantial");
}

} // namespace

void* operator new(std::size_t size) {
    CountAllocation();
    if (void* memory = std::malloc(size == 0u ? 1u : size))
        return memory;
    throw std::bad_alloc();
}

void* operator new[](std::size_t size) {
    CountAllocation();
    if (void* memory = std::malloc(size == 0u ? 1u : size))
        return memory;
    throw std::bad_alloc();
}

void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept {
    std::free(memory);
}
void operator delete[](void* memory, std::size_t) noexcept {
    std::free(memory);
}

int main() {
    if (!TestEightHourEquivalentSimulation() ||
        !TestBlockProducerWideDriftCorrection() ||
        !TestRealtimeDataPlaneAndAllocationBoundary()) {
        return 1;
    }
    std::cout
        << "[AudioClockDriftTests] OK: 8h equivalent primary +200ppm / "
           "monitor -200ppm, +3000ppm block-producer mismatch, block jitter "
           "+ epoch reset, finite bandlimited "
           "ASRC, callback C++ allocations=0\n";
    return 0;
}
