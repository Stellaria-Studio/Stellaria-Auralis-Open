#include "RealtimeAudioEngine.h"

#include <SOF/Audio/LockFreeRingBuffer.h>

#include "CoreAudioEngine.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace auralis::audio {

struct RealtimeAudioEngine::Impl {
  static constexpr uint64_t kCapacity = 48000u * 2u;
  CoreAudioEngine engine;
  RealtimeAudioBlockProcessor processor;
  size_t inferenceBlockFrames = kRealtimeAudioInferenceBlockFrames;
  std::thread inferenceWorker;
  std::atomic<bool> stop{false};
  Stellaria::SOF::Audio::LockFreeRingBuffer<float> captureRing{kCapacity};
  Stellaria::SOF::Audio::LockFreeRingBuffer<float> outputRing{kCapacity};
  std::atomic<float> inputPeak{0.0f};
  std::atomic<float> outputPeak{0.0f};
  std::atomic<float> processingLatencyMilliseconds{0.0f};
  std::atomic<uint64_t> xruns{0};
  std::atomic<uint64_t> processedBlocks{0};
  std::atomic<uint64_t> processingFailures{0};

  static uint64_t MonotonicNanoseconds() noexcept {
    return static_cast<uint64_t>(std::chrono::duration_cast<
        std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
  }

  bool PopCaptureBlock(float *destination) noexcept {
    return captureRing.PopExact(destination, inferenceBlockFrames);
  }

  bool PushOutputBlock(const float *source) noexcept {
    return outputRing.PushExact(source, inferenceBlockFrames);
  }

  void RunInference() noexcept {
    std::vector<float> input(inferenceBlockFrames, 0.0f);
    std::vector<float> output(inferenceBlockFrames, 0.0f);
    uint64_t sequence = 0u;
    uint64_t observedXruns = xruns.load(std::memory_order_relaxed);
    while (!stop.load(std::memory_order_acquire)) {
      if (!PopCaptureBlock(input.data())) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        continue;
      }
      std::fill(output.begin(), output.end(), 0.0f);
      const uint64_t currentXruns = xruns.load(std::memory_order_relaxed);
      RealtimeAudioBlockContext context;
      context.sequence = ++sequence;
      context.enqueueMonotonicNs = MonotonicNanoseconds();
      context.observedXrunDelta = static_cast<uint32_t>(std::min<uint64_t>(
          currentXruns - observedXruns, UINT32_MAX));
      observedXruns = currentXruns;
      RealtimeAudioBlockResult result;
      std::string error;
      const auto begin = std::chrono::steady_clock::now();
      const bool processed = processor && processor(
          input.data(), input.size(), output.data(), output.size(), context,
          &result, &error);
      const float measured = std::chrono::duration<float, std::milli>(
          std::chrono::steady_clock::now() - begin).count();
      processingLatencyMilliseconds.store(
          result.processingMilliseconds > 0.0f
              ? result.processingMilliseconds : measured,
          std::memory_order_relaxed);
      bool finite = processed;
      for (const float sample : output)
        finite = finite && std::isfinite(sample);
      if (!finite || !PushOutputBlock(output.data())) {
        processingFailures.fetch_add(1u, std::memory_order_relaxed);
        xruns.fetch_add(1u, std::memory_order_relaxed);
        continue;
      }
      processedBlocks.fetch_add(1u, std::memory_order_release);
    }
  }

  static void Input(void *context, const float *samples, uint32_t count) {
    auto &self = *static_cast<Impl *>(context);
    const auto accepted = self.captureRing.Push(samples, count);
    float peak = 0.0f;
    for (size_t index = 0; index < accepted; ++index)
      peak = std::max(peak, std::fabs(samples[index]));
    if (accepted != count) self.xruns.fetch_add(1, std::memory_order_relaxed);
    self.inputPeak.store(peak, std::memory_order_relaxed);
  }

  static void Output(void *context, float *samples, uint32_t count) {
    auto &self = *static_cast<Impl *>(context);
    const auto received = self.outputRing.Pop(samples, count);
    std::fill(samples + received, samples + count, 0.0f);
    float peak = 0.0f;
    for (size_t index = 0; index < received; ++index)
      peak = std::max(peak, std::fabs(samples[index]));
    if (received != count && self.processedBlocks.load(std::memory_order_acquire) != 0u)
      self.xruns.fetch_add(1, std::memory_order_relaxed);
    self.outputPeak.store(peak, std::memory_order_relaxed);
  }
};

RealtimeAudioEngine::RealtimeAudioEngine() : impl_(std::make_unique<Impl>()) {}
RealtimeAudioEngine::~RealtimeAudioEngine() { Stop(); }
bool RealtimeAudioEngine::SetBlockProcessor(
    RealtimeAudioBlockProcessor processor, size_t inferenceBlockFrames,
    std::string *error) {
  if (impl_->engine.IsRunning()) {
    if (error) *error = "cannot replace the audio processor while running";
    return false;
  }
  if (!processor) {
    if (error) *error = "realtime audio processor is empty";
    return false;
  }
  if (inferenceBlockFrames == 0u || inferenceBlockFrames >
          RealtimeAudioEngine::Impl::kCapacity / 2u) {
    if (error) *error = "realtime inference block size is out of bounds";
    return false;
  }
  impl_->processor = std::move(processor);
  impl_->inferenceBlockFrames = inferenceBlockFrames;
  if (error) error->clear();
  return true;
}
bool RealtimeAudioEngine::Start(const std::string &inputDeviceId,
                                const std::string &outputDeviceId,
                                std::string *error) {
  Stop();
  if (!impl_->processor) {
    if (error) *error = "a prepared realtime inference processor is required";
    return false;
  }
  impl_->captureRing.Clear();
  impl_->outputRing.Clear();
  impl_->processedBlocks = 0;
  impl_->processingFailures = 0;
  impl_->processingLatencyMilliseconds = 0.0f;
  impl_->stop = false;
  if (!impl_->engine.ConfigureDevices(inputDeviceId, outputDeviceId, {}, error))
    return false;
  impl_->inferenceWorker = std::thread(&Impl::RunInference, impl_.get());
  if (!impl_->engine.Start(&Impl::Input, &Impl::Output, nullptr,
                           impl_.get(), error)) {
    impl_->stop = true;
    impl_->inferenceWorker.join();
    return false;
  }
  return true;
}
void RealtimeAudioEngine::Stop() noexcept {
  impl_->stop = true;
  impl_->engine.Stop();
  if (impl_->inferenceWorker.joinable()) impl_->inferenceWorker.join();
}
bool RealtimeAudioEngine::IsRunning() const noexcept {
  return impl_->engine.IsRunning();
}
float RealtimeAudioEngine::InputPeak() const noexcept { return impl_->inputPeak; }
float RealtimeAudioEngine::OutputPeak() const noexcept { return impl_->outputPeak; }
float RealtimeAudioEngine::ProcessingLatencyMilliseconds() const noexcept {
  return impl_->processingLatencyMilliseconds.load(std::memory_order_relaxed);
}
uint64_t RealtimeAudioEngine::Xruns() const noexcept { return impl_->xruns; }
uint64_t RealtimeAudioEngine::ProcessedBlocks() const noexcept {
  return impl_->processedBlocks.load(std::memory_order_relaxed);
}
uint64_t RealtimeAudioEngine::ProcessingFailures() const noexcept {
  return impl_->processingFailures.load(std::memory_order_relaxed);
}

} // namespace auralis::audio
