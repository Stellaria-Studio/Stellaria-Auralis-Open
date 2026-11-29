#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace auralis {

class CoreAudioEngine {
public:
    struct Impl;
    using InputCallback = void (*)(void*, const float*, uint32_t);
    using OutputCallback = void (*)(void*, float*, uint32_t);

    struct OutputClockStatus {
        // Adaptive asynchronous-SRC correction relative to the internal
        // 48 kHz producer clock. This is not a nominal device-rate change.
        double correctionPpm = 0.0;
        uint64_t bufferFillFrames = 0;
        uint64_t targetFillFrames = 0;
        uint64_t correctionFrames = 0;
        uint64_t underflowEvents = 0;
        uint64_t underflowFrames = 0;
        uint64_t overflowEvents = 0;
        uint64_t overflowFrames = 0;
        uint64_t resetEvents = 0;
        bool prefilling = true;
    };

    // This is intentionally a polling-only snapshot: it is safe for the UI or
    // diagnostics worker to query, but it is never consulted from an audio
    // callback.  A requested start may stay true while a device is temporarily
    // unavailable; in that case IsRunning() is false and deviceLost is true.
    struct RecoveryStatus {
        bool recoveryPending = false;
        bool retryPending = false;
        bool deviceLost = false;
        uint64_t recoveryRequests = 0;
        uint64_t recoveryAttempts = 0;
        uint64_t deviceLosses = 0;
        uint64_t inputNominalRateChanges = 0;
        uint64_t outputNominalRateChanges = 0;
        double inputNominalRate = 0.0;
        double outputNominalRate = 0.0;
        double monitorNominalRate = 0.0;
        OutputClockStatus primaryOutputClock;
        OutputClockStatus monitorOutputClock;
    };

    CoreAudioEngine();
    ~CoreAudioEngine();
    bool ConfigureDevices(const std::string& inputUID,
                          const std::string& outputUID,
                          const std::string& monitorOutputUID,
                          std::string* error);
    bool Start(InputCallback input,
               OutputCallback output,
               OutputCallback monitorOutput,
               void* userData, std::string* error);
    void Stop();
    bool IsRunning() const;
    RecoveryStatus GetRecoveryStatus() const;

    // These three methods are callback-safe atomic publication/reset-epoch
    // operations. They never touch Core Audio properties or the control queue.
    void PublishOutputClockStatus(
        bool monitor, const OutputClockStatus& status) noexcept;
    uint64_t OutputClockResetEpoch(bool monitor) const noexcept;
    void RequestOutputClockReset(
        bool primary, bool monitor) noexcept;

private:
    std::unique_ptr<Impl> m_impl;
};

} // namespace auralis
