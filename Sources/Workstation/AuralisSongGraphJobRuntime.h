#pragma once

#include "BasicX/BasicXBufferFabric.h"
#include "BasicX/BasicXJobRuntime.h"
#include "BasicX/BasicXProviderRuntime.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace auralis::workstation {

enum class SongGraphJobState : uint8_t {
  Missing = 0,
  Queued = 1,
  Preparing = 2,
  Running = 3,
  Paused = 4,
  Succeeded = 5,
  Failed = 6,
  Cancelled = 7,
};

struct SongGraphJobRequest {
  std::string jobId;
  std::string specificationPath;
  std::string jobRoot;
  std::string runnerPath;
  std::string pythonPath = "/usr/bin/python3";
};

struct SongGraphJobSnapshot {
  SongGraphJobState state = SongGraphJobState::Missing;
  float progress = 0.0f;
  uint32_t attempt = 0;
  uint32_t completedTasks = 0;
  uint32_t totalTasks = 0;
  bool compatibilityProvider = true;
  bool transactionalOutputReady = false;
  std::string checkpointToken;
  std::string stage;
  std::string diagnostic;
};

// BasicX owns the per-stage attempt DAG, dependencies, admission, cancellation
// and BufferFabric output publication.  Independent branches may run in the
// same BasicX wave.  Each compatibility stage is intentionally isolated and
// can be replaced by a native SPX runtime without changing the product C ABI.
class SongGraphJobRuntime {
public:
  SongGraphJobRuntime();
  ~SongGraphJobRuntime();

  bool Start(const SongGraphJobRequest &request, std::string *error = nullptr);
  SongGraphJobSnapshot Poll(std::string_view jobId) const;
  bool Cancel(std::string_view jobId, std::string *error = nullptr);
  bool Checkpoint(std::string_view jobId, std::string *token,
                  std::string *error = nullptr);
  bool Resume(std::string_view jobId, std::string *error = nullptr);
  void Wait(std::string_view jobId);
  bool Release(std::string_view jobId);

private:
  class IsolatedProvider;
  struct JobRecord;

  bool StartAttempt(JobRecord &record, bool resume, std::string *error);
  std::shared_ptr<JobRecord> Find(std::string_view jobId) const;

  Stellaria::BasicX::BufferFabric buffers_;
  Stellaria::BasicX::ProviderRuntimeRegistry providers_;
  std::shared_ptr<IsolatedProvider> provider_;
  std::unique_ptr<Stellaria::BasicX::JobRuntime> jobs_;
  mutable std::mutex mutex_;
  std::unordered_map<std::string, std::shared_ptr<JobRecord>> records_;
};

const char *ToString(SongGraphJobState state);

} // namespace auralis::workstation
