#include "RealtimeAudioEngine.h"

#include <atomic>
#include <utility>

namespace auralis::audio {

struct RealtimeAudioEngine::Impl {
  std::atomic<bool> running{false};
  RealtimeAudioBlockProcessor processor;
};

RealtimeAudioEngine::RealtimeAudioEngine() : impl_(std::make_unique<Impl>()) {}
RealtimeAudioEngine::~RealtimeAudioEngine() = default;
bool RealtimeAudioEngine::SetBlockProcessor(
    RealtimeAudioBlockProcessor processor, size_t inferenceBlockFrames,
    std::string *error) {
  if (impl_->running) {
    if (error) *error = "cannot replace the audio processor while running";
    return false;
  }
  if (!processor || inferenceBlockFrames == 0u) {
    if (error) *error = "realtime audio processor is empty";
    return false;
  }
  impl_->processor = std::move(processor);
  if (error) error->clear();
  return true;
}
bool RealtimeAudioEngine::Start(const std::string &, const std::string &,
                                std::string *error) {
  if (error) *error = "the platform realtime audio HAL is not implemented";
  return false;
}
void RealtimeAudioEngine::Stop() noexcept { impl_->running = false; }
bool RealtimeAudioEngine::IsRunning() const noexcept { return impl_->running; }
float RealtimeAudioEngine::InputPeak() const noexcept { return 0.0f; }
float RealtimeAudioEngine::OutputPeak() const noexcept { return 0.0f; }
float RealtimeAudioEngine::ProcessingLatencyMilliseconds() const noexcept {
  return 0.0f;
}
uint64_t RealtimeAudioEngine::Xruns() const noexcept { return 0; }
uint64_t RealtimeAudioEngine::ProcessedBlocks() const noexcept { return 0; }
uint64_t RealtimeAudioEngine::ProcessingFailures() const noexcept { return 0; }

} // namespace auralis::audio
