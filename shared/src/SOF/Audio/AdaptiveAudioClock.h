// Audio routines contributed from Stellaria-Auralis acff15d. See SOF Audio provenance.
#pragma once

#include "LockFreeRingBuffer.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace Stellaria::SOF::Audio {

// A device-independent occupancy controller.  Positive correction consumes
// source audio faster; negative correction consumes it more slowly.  The
// correction is an asynchronous sample-rate ratio adjustment, not a change to
// the device's nominal sample rate.
struct AudioClockDriftConfiguration {
    double sampleRateHz = 48000.0;
    size_t targetFillFrames = 2048u;
    size_t prefillFrames = 960u;
    double maximumCorrectionPpm = 200.0;
    double proportionalGainPpm = 700.0;
    double integralGainPpmPerSecond = 1800.0;
    double occupancySmoothingSeconds = 2.0;
    double smoothingSeconds = 0.20;
    // Output-clock frames held as bounded startup silence after one complete
    // producer quantum is available. This establishes phase headroom for the
    // largest supported callback without accumulating a second producer block.
    uint32_t startupGuardFrames = 960u;
    uint32_t fadeFrames = 240u;
};

struct AudioClockDriftSnapshot {
    double correctionPpm = 0.0;
    uint64_t bufferFillFrames = 0u;
    uint64_t targetFillFrames = 0u;
    uint64_t correctionFrames = 0u;
    uint64_t underflowEvents = 0u;
    uint64_t underflowFrames = 0u;
    uint64_t overflowEvents = 0u;
    uint64_t overflowFrames = 0u;
    uint64_t resetEvents = 0u;
    bool prefilling = true;
};

// Produces a two-quantum startup high-water mark, then holds bounded silence
// for maximumOutputCallbackFrames before consumption starts. The extra quantum
// absorbs neural scheduling jitter; the steady target is the resulting
// one-and-a-half-quantum sawtooth midpoint plus that phase guard.
bool ResolveBlockProducerAudioClockConfiguration(
    size_t producerQuantumFrames,
    size_t maximumOutputCallbackFrames,
    size_t ringCapacityFrames,
    AudioClockDriftConfiguration* configuration) noexcept;

// Conservative compatibility overload for call sites that have not yet
// published their current device callback quantum.
bool ResolveBlockProducerAudioClockConfiguration(
    size_t producerQuantumFrames,
    size_t ringCapacityFrames,
    AudioClockDriftConfiguration* configuration) noexcept;

class AudioClockOccupancyController {
public:
    bool Configure(const AudioClockDriftConfiguration& configuration) noexcept;
    void ResetSession() noexcept;
    void ResetForDiscontinuity() noexcept;

    // Called once per output callback.  fillFrames is measured immediately
    // before rendering and outputFrames is the device callback demand.
    double Update(double fillFrames, size_t outputFrames) noexcept;
    void ObserveFill(size_t fillFrames) noexcept;
    void SetPrefilling(bool prefilling) noexcept;
    void RecordCorrection(double equivalentFrames) noexcept;
    void NotifyUnderflow(size_t missingFrames) noexcept;
    void NotifyOverflow(size_t droppedFrames) noexcept;

    double SourceFramesPerOutputFrame() const noexcept;
    AudioClockDriftSnapshot Snapshot() const noexcept;
    const AudioClockDriftConfiguration& Configuration() const noexcept {
        return m_configuration;
    }

private:
    void ResetRuntimeState() noexcept;

    AudioClockDriftConfiguration m_configuration{};
    double m_integralPpm = 0.0;
    double m_smoothedNormalizedError = 0.0;
    double m_correctionPpm = 0.0;
    double m_fractionalCorrectionFrames = 0.0;
    std::atomic<double> m_publishedCorrectionPpm{0.0};
    std::atomic<uint64_t> m_bufferFillFrames{0u};
    std::atomic<uint64_t> m_targetFillFrames{0u};
    std::atomic<uint64_t> m_correctionFrames{0u};
    std::atomic<uint64_t> m_underflowEvents{0u};
    std::atomic<uint64_t> m_underflowFrames{0u};
    std::atomic<uint64_t> m_overflowEvents{0u};
    std::atomic<uint64_t> m_overflowFrames{0u};
    std::atomic<uint64_t> m_resetEvents{0u};
    std::atomic<bool> m_prefilling{true};
};

struct AdaptiveAudioClockRenderResult {
    size_t outputFrames = 0u;
    size_t sourceFramesConsumed = 0u;
    bool prefilling = false;
    bool underflow = false;
};

// Fixed-storage, callback-safe asynchronous SRC.  Configure/ResetSession are
// control-thread operations. Render, NotifyOverflow and Snapshot are lock-free,
// allocation-free and do not perform property queries or other system calls.
class AdaptiveAudioClockOutput {
public:
    static constexpr size_t kMaximumCallbackFrames = 8192u;
    static constexpr size_t kFilterTaps = 8u;
    static constexpr size_t kFilterPhases = 1024u;

    AdaptiveAudioClockOutput() noexcept;

    bool Configure(const AudioClockDriftConfiguration& configuration) noexcept;
    void ResetSession() noexcept;
    void NotifyOverflow(size_t droppedFrames) noexcept {
        m_controller.NotifyOverflow(droppedFrames);
    }

    AdaptiveAudioClockRenderResult Render(
        LockFreeRingBuffer<float>& source,
        float* output,
        size_t outputFrames,
        uint64_t resetEpoch,
        bool active = true) noexcept;

    AudioClockDriftSnapshot Snapshot() const noexcept {
        return m_controller.Snapshot();
    }

private:
    void BuildFilterTable() noexcept;
    void ResetForEpoch(uint64_t epoch) noexcept;
    float SourceSample(int64_t relativeIndex, size_t copiedFrames) const noexcept;
    void RetainConsumedHistory(size_t consumedFrames) noexcept;
    float ApplyGain(float sample, bool audible) noexcept;

    AudioClockOccupancyController m_controller;
    std::array<float, kMaximumCallbackFrames + kFilterTaps + 8u> m_sourceScratch{};
    std::array<float, kFilterTaps> m_history{};
    std::array<float, kFilterPhases * kFilterTaps> m_filterTable{};
    size_t m_historyCount = 0u;
    double m_sourcePosition = 0.0;
    float m_gain = 0.0f;
    float m_lastRawSample = 0.0f;
    uint64_t m_resetEpoch = UINT64_MAX;
    size_t m_startupGuardRemainingFrames = 0u;
    bool m_primed = false;
};

} // namespace Stellaria::SOF::Audio
