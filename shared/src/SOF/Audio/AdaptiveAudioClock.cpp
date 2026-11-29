// Audio routines contributed from Stellaria-Auralis acff15d. See SOF Audio provenance.
#include "AdaptiveAudioClock.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>

namespace Stellaria::SOF::Audio {

namespace {

constexpr double kMinimumCorrectionPpm = 200.0;
// Converted audio is published in comparatively large inference quanta. On
// macOS 27 beta, AUHAL can expose a 48 kHz client stream backed by a 96 kHz
// physical monitor whose effective callback clock differs by more than the
// usual hardware-only ±200 ppm envelope. Keep bypass at the conservative
// default, but allow the block-producer controller enough elastic range to
// prevent converted audio from accumulating unbounded latency.
constexpr double kMaximumSupportedCorrectionPpm = 5000.0;
constexpr double kBlockProducerMaximumCorrectionPpm = 5000.0;

template <typename T>
T ClampFinite(T value, T minimum, T maximum, T fallback) noexcept {
    return std::clamp(std::isfinite(value) ? value : fallback,
                      minimum, maximum);
}

} // namespace

static_assert(std::atomic<double>::is_always_lock_free,
              "audio-clock telemetry requires lock-free double atomics");
static_assert(std::atomic<uint64_t>::is_always_lock_free,
              "audio-clock telemetry requires lock-free 64-bit atomics");

bool ResolveBlockProducerAudioClockConfiguration(
    size_t producerQuantumFrames,
    size_t maximumOutputCallbackFrames,
    size_t ringCapacityFrames,
    AudioClockDriftConfiguration* configuration) noexcept {
    if (!configuration || producerQuantumFrames < 32u ||
        maximumOutputCallbackFrames == 0u ||
        maximumOutputCallbackFrames >
            AdaptiveAudioClockOutput::kMaximumCallbackFrames ||
        producerQuantumFrames > ringCapacityFrames / 2u ||
        ringCapacityFrames < 64u) {
        return false;
    }
    const size_t safePrefillFrames = producerQuantumFrames * 2u;
    const size_t startupGuardFrames =
        std::min(producerQuantumFrames, maximumOutputCallbackFrames);
    if (startupGuardFrames >
        ringCapacityFrames - safePrefillFrames) {
        return false;
    }
    AudioClockDriftConfiguration resolved;
    // Neural conversion can occasionally take slightly longer than one input
    // quantum even when its p95 is healthy. Retaining two completed converted
    // quanta provides one full block of scheduling/GPU jitter headroom. This
    // intentionally trades about one extra block of latency for an honest,
    // stable first release; the low-latency bypass clock remains independent.
    resolved.prefillFrames = safePrefillFrames;
    resolved.targetFillFrames = std::max<size_t>(
        32u,
        producerQuantumFrames + producerQuantumFrames / 2u +
            startupGuardFrames);
    resolved.startupGuardFrames =
        static_cast<uint32_t>(startupGuardFrames);
    resolved.maximumCorrectionPpm =
        kBlockProducerMaximumCorrectionPpm;
    // A large correction envelope needs a slower integrator than the
    // hardware-only 200 ppm path. This avoids winding up on the natural
    // one-block occupancy sawtooth while still converging within a few tens of
    // seconds when an AUHAL client/physical-clock pair differs by ~0.3%.
    resolved.proportionalGainPpm = 2500.0;
    resolved.integralGainPpmPerSecond = 20.0;
    resolved.occupancySmoothingSeconds = 0.25;
    resolved.smoothingSeconds = 0.10;
    *configuration = resolved;
    return true;
}

bool ResolveBlockProducerAudioClockConfiguration(
    size_t producerQuantumFrames,
    size_t ringCapacityFrames,
    AudioClockDriftConfiguration* configuration) noexcept {
    return ResolveBlockProducerAudioClockConfiguration(
        producerQuantumFrames,
        std::min<size_t>(producerQuantumFrames, 2048u),
        ringCapacityFrames,
        configuration);
}

bool AudioClockOccupancyController::Configure(
    const AudioClockDriftConfiguration& configuration) noexcept {
    if (!std::isfinite(configuration.sampleRateHz) ||
        configuration.sampleRateHz < 8000.0 ||
        configuration.sampleRateHz > 384000.0 ||
        configuration.targetFillFrames < 32u ||
        configuration.prefillFrames < 16u ||
        !std::isfinite(configuration.maximumCorrectionPpm) ||
        configuration.maximumCorrectionPpm < kMinimumCorrectionPpm ||
        configuration.maximumCorrectionPpm >
            kMaximumSupportedCorrectionPpm ||
        !std::isfinite(configuration.proportionalGainPpm) ||
        configuration.proportionalGainPpm < 0.0 ||
        !std::isfinite(configuration.integralGainPpmPerSecond) ||
        configuration.integralGainPpmPerSecond < 0.0 ||
        !std::isfinite(configuration.occupancySmoothingSeconds) ||
        configuration.occupancySmoothingSeconds <= 0.0 ||
        !std::isfinite(configuration.smoothingSeconds) ||
        configuration.smoothingSeconds <= 0.0 ||
        configuration.startupGuardFrames == 0u ||
        configuration.startupGuardFrames >
            AdaptiveAudioClockOutput::kMaximumCallbackFrames ||
        configuration.fadeFrames == 0u) {
        return false;
    }
    m_configuration = configuration;
    ResetSession();
    return true;
}

void AudioClockOccupancyController::ResetRuntimeState() noexcept {
    m_integralPpm = 0.0;
    m_smoothedNormalizedError = 0.0;
    m_correctionPpm = 0.0;
    m_fractionalCorrectionFrames = 0.0;
    m_publishedCorrectionPpm.store(0.0, std::memory_order_relaxed);
    m_bufferFillFrames.store(0u, std::memory_order_relaxed);
    m_targetFillFrames.store(
        static_cast<uint64_t>(m_configuration.targetFillFrames),
        std::memory_order_relaxed);
    m_prefilling.store(true, std::memory_order_relaxed);
}

void AudioClockOccupancyController::ResetSession() noexcept {
    ResetRuntimeState();
    m_correctionFrames.store(0u, std::memory_order_relaxed);
    m_underflowEvents.store(0u, std::memory_order_relaxed);
    m_underflowFrames.store(0u, std::memory_order_relaxed);
    m_overflowEvents.store(0u, std::memory_order_relaxed);
    m_overflowFrames.store(0u, std::memory_order_relaxed);
    m_resetEvents.store(0u, std::memory_order_relaxed);
}

void AudioClockOccupancyController::ResetForDiscontinuity() noexcept {
    ResetRuntimeState();
    m_resetEvents.fetch_add(1u, std::memory_order_relaxed);
}

double AudioClockOccupancyController::Update(
    double fillFrames, size_t outputFrames) noexcept {
    const double target =
        static_cast<double>(m_configuration.targetFillFrames);
    const double finiteFill =
        ClampFinite(fillFrames, 0.0, target * 8.0, target);
    // The ring is sampled at callback entry. Use its predicted midpoint so
    // variable callback sizes do not bias a block-producer sawtooth upward.
    const double midpointFill = std::max(
        0.0,
        finiteFill - static_cast<double>(outputFrames) * 0.5);
    const double normalizedError =
        std::clamp((midpointFill - target) / target, -2.0, 2.0);
    const double seconds =
        static_cast<double>(outputFrames) / m_configuration.sampleRateHz;
    const double occupancyBlend =
        seconds /
        (m_configuration.occupancySmoothingSeconds + seconds);
    m_smoothedNormalizedError +=
        (normalizedError - m_smoothedNormalizedError) *
        std::clamp(occupancyBlend, 0.0, 1.0);
    m_integralPpm += m_smoothedNormalizedError *
                     m_configuration.integralGainPpmPerSecond * seconds;
    m_integralPpm = std::clamp(
        m_integralPpm,
        -m_configuration.maximumCorrectionPpm,
        m_configuration.maximumCorrectionPpm);
    const double desired = std::clamp(
        m_integralPpm +
            m_smoothedNormalizedError *
                m_configuration.proportionalGainPpm,
        -m_configuration.maximumCorrectionPpm,
        m_configuration.maximumCorrectionPpm);
    // One-pole smoothing written without exp() so the callback path remains
    // a bounded sequence of arithmetic operations.
    const double blend =
        seconds / (m_configuration.smoothingSeconds + seconds);
    m_correctionPpm += (desired - m_correctionPpm) *
                       std::clamp(blend, 0.0, 1.0);
    m_correctionPpm = std::clamp(
        m_correctionPpm,
        -m_configuration.maximumCorrectionPpm,
        m_configuration.maximumCorrectionPpm);
    m_publishedCorrectionPpm.store(
        m_correctionPpm, std::memory_order_relaxed);
    ObserveFill(static_cast<size_t>(finiteFill));
    return m_correctionPpm;
}

void AudioClockOccupancyController::ObserveFill(
    size_t fillFrames) noexcept {
    m_bufferFillFrames.store(
        static_cast<uint64_t>(fillFrames), std::memory_order_relaxed);
}

void AudioClockOccupancyController::SetPrefilling(
    bool prefilling) noexcept {
    m_prefilling.store(prefilling, std::memory_order_relaxed);
}

void AudioClockOccupancyController::RecordCorrection(
    double equivalentFrames) noexcept {
    if (!std::isfinite(equivalentFrames) || equivalentFrames <= 0.0)
        return;
    m_fractionalCorrectionFrames += equivalentFrames;
    const uint64_t complete = static_cast<uint64_t>(
        std::floor(m_fractionalCorrectionFrames));
    if (complete != 0u) {
        m_correctionFrames.fetch_add(complete, std::memory_order_relaxed);
        m_fractionalCorrectionFrames -= static_cast<double>(complete);
    }
}

void AudioClockOccupancyController::NotifyUnderflow(
    size_t missingFrames) noexcept {
    m_underflowEvents.fetch_add(1u, std::memory_order_relaxed);
    m_underflowFrames.fetch_add(
        static_cast<uint64_t>(missingFrames), std::memory_order_relaxed);
}

void AudioClockOccupancyController::NotifyOverflow(
    size_t droppedFrames) noexcept {
    if (droppedFrames == 0u) return;
    m_overflowEvents.fetch_add(1u, std::memory_order_relaxed);
    m_overflowFrames.fetch_add(
        static_cast<uint64_t>(droppedFrames), std::memory_order_relaxed);
}

double AudioClockOccupancyController::SourceFramesPerOutputFrame()
    const noexcept {
    return 1.0 + m_correctionPpm * 1.0e-6;
}

AudioClockDriftSnapshot AudioClockOccupancyController::Snapshot()
    const noexcept {
    AudioClockDriftSnapshot result;
    result.correctionPpm =
        m_publishedCorrectionPpm.load(std::memory_order_relaxed);
    result.bufferFillFrames =
        m_bufferFillFrames.load(std::memory_order_relaxed);
    result.targetFillFrames =
        m_targetFillFrames.load(std::memory_order_relaxed);
    result.correctionFrames =
        m_correctionFrames.load(std::memory_order_relaxed);
    result.underflowEvents =
        m_underflowEvents.load(std::memory_order_relaxed);
    result.underflowFrames =
        m_underflowFrames.load(std::memory_order_relaxed);
    result.overflowEvents =
        m_overflowEvents.load(std::memory_order_relaxed);
    result.overflowFrames =
        m_overflowFrames.load(std::memory_order_relaxed);
    result.resetEvents =
        m_resetEvents.load(std::memory_order_relaxed);
    result.prefilling =
        m_prefilling.load(std::memory_order_relaxed);
    return result;
}

AdaptiveAudioClockOutput::AdaptiveAudioClockOutput() noexcept {
    (void)Configure(AudioClockDriftConfiguration{});
}

bool AdaptiveAudioClockOutput::Configure(
    const AudioClockDriftConfiguration& configuration) noexcept {
    if (!m_controller.Configure(configuration))
        return false;
    BuildFilterTable();
    ResetSession();
    return true;
}

void AdaptiveAudioClockOutput::BuildFilterTable() noexcept {
    constexpr double pi = std::numbers::pi_v<double>;
    for (size_t phase = 0u; phase < kFilterPhases; ++phase) {
        const double fraction =
            static_cast<double>(phase) /
            static_cast<double>(kFilterPhases);
        double sum = 0.0;
        for (size_t tap = 0u; tap < kFilterTaps; ++tap) {
            const double offset =
                static_cast<double>(static_cast<int64_t>(tap) - 3) -
                fraction;
            const double absolute = std::fabs(offset);
            const double sinc =
                absolute < 1.0e-12
                    ? 1.0
                    : std::sin(pi * offset) / (pi * offset);
            const double window =
                absolute < 4.0
                    ? 0.5 + 0.5 * std::cos(pi * offset / 4.0)
                    : 0.0;
            const float coefficient =
                static_cast<float>(sinc * window);
            m_filterTable[phase * kFilterTaps + tap] = coefficient;
            sum += coefficient;
        }
        if (std::fabs(sum) < 1.0e-12)
            continue;
        for (size_t tap = 0u; tap < kFilterTaps; ++tap) {
            m_filterTable[phase * kFilterTaps + tap] =
                static_cast<float>(
                    static_cast<double>(
                        m_filterTable[phase * kFilterTaps + tap]) /
                    sum);
        }
    }
}

void AdaptiveAudioClockOutput::ResetSession() noexcept {
    m_controller.ResetSession();
    m_history.fill(0.0f);
    m_historyCount = 0u;
    m_sourcePosition = 0.0;
    m_gain = 0.0f;
    m_lastRawSample = 0.0f;
    m_resetEpoch = UINT64_MAX;
    m_startupGuardRemainingFrames =
        m_controller.Configuration().startupGuardFrames;
    m_primed = false;
}

void AdaptiveAudioClockOutput::ResetForEpoch(uint64_t epoch) noexcept {
    m_controller.ResetForDiscontinuity();
    m_history.fill(0.0f);
    m_historyCount = 0u;
    m_sourcePosition = 0.0;
    m_gain = 0.0f;
    m_lastRawSample = 0.0f;
    m_resetEpoch = epoch;
    m_startupGuardRemainingFrames =
        m_controller.Configuration().startupGuardFrames;
    m_primed = false;
}

float AdaptiveAudioClockOutput::SourceSample(
    int64_t relativeIndex, size_t copiedFrames) const noexcept {
    if (relativeIndex >= 0) {
        const size_t index = static_cast<size_t>(relativeIndex);
        return index < copiedFrames
                   ? m_sourceScratch[index]
                   : (copiedFrames == 0u
                          ? m_lastRawSample
                          : m_sourceScratch[copiedFrames - 1u]);
    }
    const uint64_t distance =
        static_cast<uint64_t>(-(relativeIndex + 1)) + 1u;
    if (distance <= m_historyCount)
        return m_history[m_historyCount - static_cast<size_t>(distance)];
    return copiedFrames == 0u ? m_lastRawSample : m_sourceScratch[0];
}

void AdaptiveAudioClockOutput::RetainConsumedHistory(
    size_t consumedFrames) noexcept {
    if (consumedFrames == 0u) return;
    if (consumedFrames >= kFilterTaps) {
        const size_t begin = consumedFrames - kFilterTaps;
        std::copy_n(
            m_sourceScratch.data() + begin, kFilterTaps,
            m_history.data());
        m_historyCount = kFilterTaps;
        return;
    }
    const size_t retained =
        std::min(m_historyCount, kFilterTaps - consumedFrames);
    if (retained != 0u) {
        std::move(
            m_history.begin() +
                static_cast<std::ptrdiff_t>(m_historyCount - retained),
            m_history.begin() +
                static_cast<std::ptrdiff_t>(m_historyCount),
            m_history.begin());
    }
    std::copy_n(
        m_sourceScratch.data(), consumedFrames,
        m_history.data() + retained);
    m_historyCount = retained + consumedFrames;
}

float AdaptiveAudioClockOutput::ApplyGain(
    float sample, bool audible) noexcept {
    const float step =
        1.0f / static_cast<float>(
                   std::max(1u, m_controller.Configuration().fadeFrames));
    m_gain = audible
                 ? std::min(1.0f, m_gain + step)
                 : std::max(0.0f, m_gain - step);
    return sample * m_gain;
}

AdaptiveAudioClockRenderResult AdaptiveAudioClockOutput::Render(
    LockFreeRingBuffer<float>& source,
    float* output,
    size_t outputFrames,
    uint64_t resetEpoch,
    bool active) noexcept {
    AdaptiveAudioClockRenderResult result;
    result.outputFrames = outputFrames;
    if (!output || outputFrames == 0u)
        return result;
    const bool discontinuity =
        m_resetEpoch != UINT64_MAX && resetEpoch != m_resetEpoch;
    if (resetEpoch != m_resetEpoch)
        ResetForEpoch(resetEpoch);
    if (discontinuity) {
        // A rebuilt device or route switch must not replay an arbitrarily old
        // backlog. Discard the bounded snapshot and wait for one fresh producer
        // quantum; concurrent producer writes beyond the snapshot are retained.
        (void)source.Discard(source.Available());
    }
    if (outputFrames > kMaximumCallbackFrames) {
        std::fill_n(output, outputFrames, 0.0f);
        m_controller.NotifyUnderflow(outputFrames);
        m_controller.SetPrefilling(true);
        result.underflow = true;
        result.prefilling = true;
        return result;
    }

    const size_t initialFill = source.Available();
    m_controller.ObserveFill(initialFill);
    if (!active) {
        std::fill_n(output, outputFrames, 0.0f);
        m_historyCount = 0u;
        m_sourcePosition = 0.0;
        m_gain = 0.0f;
        m_lastRawSample = 0.0f;
        m_startupGuardRemainingFrames =
            m_controller.Configuration().startupGuardFrames;
        m_primed = false;
        m_controller.SetPrefilling(false);
        return result;
    }

    const auto& configuration = m_controller.Configuration();
    if (!m_primed) {
        if (initialFill < configuration.prefillFrames) {
            std::fill_n(output, outputFrames, 0.0f);
            m_controller.SetPrefilling(true);
            result.prefilling = true;
            return result;
        }
        if (m_startupGuardRemainingFrames != 0u) {
            const size_t silenceFrames = std::min(
                outputFrames, m_startupGuardRemainingFrames);
            std::fill_n(output, silenceFrames, 0.0f);
            m_startupGuardRemainingFrames -= silenceFrames;
            if (silenceFrames == outputFrames) {
                m_controller.SetPrefilling(true);
                result.prefilling = true;
                return result;
            }
            // Finish the bounded guard and begin the normal fade-in within the
            // same callback. No ring data is consumed for the silent prefix.
            output += silenceFrames;
            outputFrames -= silenceFrames;
        }
        m_primed = true;
        m_gain = 0.0f;
    }
    m_controller.SetPrefilling(false);
    const double correctionPpm =
        m_controller.Update(
            static_cast<double>(initialFill), outputFrames);
    const double ratio =
        std::clamp(
            1.0 + correctionPpm * 1.0e-6,
            1.0 - configuration.maximumCorrectionPpm * 1.0e-6,
            1.0 + configuration.maximumCorrectionPpm * 1.0e-6);
    const size_t wanted = std::min(
        m_sourceScratch.size(),
        static_cast<size_t>(std::ceil(
            m_sourcePosition +
            static_cast<double>(outputFrames) * ratio)) +
            kFilterTaps);
    const size_t copied =
        source.Peek(m_sourceScratch.data(), wanted);

    size_t rendered = 0u;
    for (; rendered < outputFrames; ++rendered) {
        const int64_t base =
            static_cast<int64_t>(std::floor(m_sourcePosition));
        if (base + 4 >= static_cast<int64_t>(copied))
            break;
        const double fraction =
            m_sourcePosition - static_cast<double>(base);
        const size_t phase = std::min(
            kFilterPhases - 1u,
            static_cast<size_t>(
                fraction * static_cast<double>(kFilterPhases)));
        const float* coefficients =
            m_filterTable.data() + phase * kFilterTaps;
        float sample = 0.0f;
        for (size_t tap = 0u; tap < kFilterTaps; ++tap) {
            sample += coefficients[tap] *
                      SourceSample(
                          base + static_cast<int64_t>(tap) - 3,
                          copied);
        }
        if (!std::isfinite(sample))
            sample = 0.0f;
        m_lastRawSample = sample;
        output[rendered] = ApplyGain(sample, true);
        m_sourcePosition += ratio;
    }

    size_t consumed =
        static_cast<size_t>(std::floor(m_sourcePosition));
    consumed = std::min(consumed, copied);
    RetainConsumedHistory(consumed);
    result.sourceFramesConsumed = source.Discard(consumed);
    m_sourcePosition -=
        static_cast<double>(result.sourceFramesConsumed);
    m_sourcePosition = std::clamp(m_sourcePosition, 0.0, 1.0);
    m_controller.RecordCorrection(
        std::fabs(ratio - 1.0) * static_cast<double>(rendered));

    if (rendered != outputFrames) {
        for (size_t frame = rendered; frame < outputFrames; ++frame)
            output[frame] = ApplyGain(m_lastRawSample, false);
        m_controller.NotifyUnderflow(outputFrames - rendered);
        const size_t residualFromSnapshot =
            copied > result.sourceFramesConsumed
                ? copied - result.sourceFramesConsumed
                : 0u;
        (void)source.Discard(
            std::min(source.Available(), residualFromSnapshot));
        m_historyCount = 0u;
        m_sourcePosition = 0.0;
        m_startupGuardRemainingFrames =
            configuration.startupGuardFrames;
        m_primed = false;
        m_controller.SetPrefilling(true);
        result.underflow = true;
        result.prefilling = true;
    }
    m_controller.ObserveFill(source.Available());
    return result;
}

} // namespace Stellaria::SOF::Audio
