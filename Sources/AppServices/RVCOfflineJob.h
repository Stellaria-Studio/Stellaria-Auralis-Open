#pragma once

#include "RVCNativeRuntime.h"

#include "BasicX/BasicXJobRuntime.h"

#include <filesystem>
#include <memory>
#include <string>

namespace auralis {

struct RVCOfflineJobRequest {
  std::string identifier;
  std::filesystem::path inputAudio;
  std::filesystem::path outputAudio;
  RVCNativeRuntimeConfiguration runtime;
  RealtimeConversionProcessParameters parameters;
};

struct RVCOfflineJobSnapshot {
  Stellaria::BasicX::JobState state = Stellaria::BasicX::JobState::Queued;
  uint32_t completedTasks = 0u;
  uint32_t totalTasks = 0u;
  float inferenceProgress = 0.0f;
  std::string diagnostic;
};

// Auralis-owned raw-audio adapter around the product-neutral BasicX
// JobRuntime. The job is a three-node DAG (decode -> native RVC -> commit).
// The RVC node owns a strict RVCNativeRuntime; cancellation never publishes
// its output handle, and the writer commits through QSaveFile only after the
// complete converted stream has been produced.
class RVCOfflineJob final {
public:
  RVCOfflineJob();
  ~RVCOfflineJob();
  RVCOfflineJob(const RVCOfflineJob &) = delete;
  RVCOfflineJob &operator=(const RVCOfflineJob &) = delete;

  bool Start(RVCOfflineJobRequest request, std::string *error);
  RVCOfflineJobSnapshot Snapshot() const;
  bool Cancel();
  void Wait();
  bool Release();
  bool IsActive() const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace auralis
