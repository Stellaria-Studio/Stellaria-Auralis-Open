#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace auralis::audio {

inline constexpr size_t kRealtimeAudioInferenceBlockFrames = 2880u;

struct RealtimeAudioBlockContext {
  uint64_t sequence = 0;
  uint64_t enqueueMonotonicNs = 0;
  uint32_t observedXrunDelta = 0;
};

struct RealtimeAudioBlockResult {
  float processingMilliseconds = 0.0f;
};

// Runs only on the engine's dedicated inference worker. It is never invoked
// by the WASAPI/CoreAudio event callback. A false return publishes silence,
// increments the processing-failure/xrun counters, and never falls back to
// passing the microphone signal through as if conversion had succeeded.
using RealtimeAudioBlockProcessor = std::function<bool(
    const float *input48kMono, size_t inputFrames,
    float *output48kMono, size_t outputCapacity,
    const RealtimeAudioBlockContext &context,
    RealtimeAudioBlockResult *result, std::string *error)>;

// Platform audio HAL used by the shared Qt product.  Audio callbacks never
// touch Qt, allocate, or call into a model provider.  The current Windows
// implementation establishes an event-driven 48 kHz float stream and a
// bounded SPSC capture/output rings. Model work runs on the dedicated inference
// worker through RealtimeAudioBlockProcessor, never on the device event loop.
class RealtimeAudioEngine final {
public:
  RealtimeAudioEngine();
  ~RealtimeAudioEngine();
  RealtimeAudioEngine(const RealtimeAudioEngine &) = delete;
  RealtimeAudioEngine &operator=(const RealtimeAudioEngine &) = delete;

  // Control-plane only. Replacing a processor while audio is running is
  // rejected so the two worker threads never contend on a callback mutex.
  bool SetBlockProcessor(RealtimeAudioBlockProcessor processor,
                         size_t inferenceBlockFrames,
                         std::string *error = nullptr);
  bool Start(const std::string &inputDeviceId,
             const std::string &outputDeviceId, std::string *error);
  void Stop() noexcept;
  bool IsRunning() const noexcept;
  float InputPeak() const noexcept;
  float OutputPeak() const noexcept;
  float ProcessingLatencyMilliseconds() const noexcept;
  uint64_t Xruns() const noexcept;
  uint64_t ProcessedBlocks() const noexcept;
  uint64_t ProcessingFailures() const noexcept;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace auralis::audio
