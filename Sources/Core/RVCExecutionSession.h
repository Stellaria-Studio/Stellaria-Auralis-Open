#pragma once

#include "BasicX/BasicXTensorSession.h"
#include "RVCCompositeLowerer.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace auralis {

// Product-facing backend choices. Auto and SP12 both use the native SPX Metal
// FP16 implementation for ordinary FP16 nodes; SP12 additionally preserves
// the logical SP12 compatibility request in the SPX executable plan.
enum class RVCExecutionBackendPreference : uint32_t {
  Auto = 0,
  SP12 = 1,
  SP4 = 2,
  MPSGraph = 3,
};

struct RVCExecutionSessionPrepareOptions {
  RVCExecutionBackendPreference backend = RVCExecutionBackendPreference::Auto;
  float frameBudgetMs = 60.0f;
  uint64_t schedulerWorkingSetLimitBytes = 0;
  uint64_t maximumAllocatedBufferBytes = 4ull * 1024ull * 1024ull * 1024ull;
  uint32_t preferGraphCapture = 1;
  // Runtime samples are stored in BasicX's fixed-size overwrite window. The
  // first completed asynchronous execution refreshes the schedule; later
  // refreshes are rate-limited to keep graph analysis off the audio callback
  // and out of the per-wave dispatch path.
  uint32_t runtimeFeedbackWindowCapacity = 8192;
  uint32_t runtimeFeedbackRefreshInterval = 8;
  uint32_t runtimeAdmissionMaximumTrackedKeys = 4096;
  // Control-plane device qualification is enabled in products. Tests and
  // diagnostics may disable it to obtain the exact untiled Conv1D baseline.
  uint32_t enableDeviceConvQualification = 1;
  // A session pool may share one controller so semantic state/concurrency keys
  // are enforced across mutable tensor sets. A null value creates a
  // session-local controller.
  std::shared_ptr<spx::RuntimeAdmissionController> runtimeAdmissionController;

  // Auralis does not manufacture a placeholder SP4 runtime. SP4 preparation
  // is accepted only when the caller supplies a live BasicX ExecutionBackend,
  // a non-empty audited asset profile, and the lowered tasks themselves carry
  // SP4 precision. The shared ownership must cover the whole session.
  std::shared_ptr<spx::ExecutionBackend> sp4ExecutionBackend;
  std::string sp4AssetProfile;

  // Verified device realization supplied by the installed BasicX Runtime
  // Capability Pack. A non-empty set opts into ABI 6 strict-native admission:
  // no CPU/framework fallback and complete artifact identity are mandatory.
  std::vector<Stellaria::BasicX::TensorKernelArtifact> kernelArtifacts;
};

// Optional timing facts supplied by the inference worker. All timestamps use
// std::chrono::steady_clock's nanosecond epoch, matching BasicX/SPX. A zero
// enqueue timestamp is captured by SubmitSerialWorkerExecution itself; a zero
// deadline lets RuntimeAdmissionController derive each wave's deadline from
// the graph timing contract. xrunDelta must be an observed audio-layer delta,
// never a predicted value.
struct RVCExecutionSessionSubmissionTiming {
  uint64_t enqueueMonotonicNs = 0;
  uint64_t deadlineMonotonicNs = 0;
  uint32_t xrunDelta = 0;
};

struct RVCExecutionNodeRoute {
  uint32_t nodeIndex = UINT32_MAX;
  uint32_t opIndex = UINT32_MAX;
  std::string name;
  std::string opFamily;
  spx::QuantBackendKind requestedBackend = spx::QuantBackendKind::CpuReference;
  spx::QuantBackendKind executionBackend = spx::QuantBackendKind::CpuReference;
  spx::QuantBackendKind fallbackBackend = spx::QuantBackendKind::CpuReference;
  std::string backendProfile;
  uint32_t correctnessForced = 0;
  std::string routingDiagnostic;
};

struct RVCExecutionBackendPrepareDiagnostic {
  spx::QuantBackendKind backend = spx::QuantBackendKind::CpuReference;
  uint32_t primaryNodeCount = 0;
  uint32_t fallbackNodeCount = 0;
  uint32_t runtimeAvailable = 0;
  uint32_t prepareAttempted = 0;
  uint32_t prepared = 0;
  std::string summary;
};

struct RVCExecutionSessionCoverage {
  uint32_t resourceCount = 0;
  uint32_t allocatedBufferCount = 0;
  uint32_t tensorBindingCount = 0;
  uint32_t persistentWeightCount = 0;
  uint64_t allocatedBufferBytes = 0;
  uint64_t uploadedPersistentWeightBytes = 0;

  uint32_t totalNodeCount = 0;
  uint32_t requestedSP12NodeCount = 0;
  uint32_t nativePrimaryNodeCount = 0;
  uint32_t mpsGraphPrimaryNodeCount = 0;
  uint32_t sp4PrimaryNodeCount = 0;
  uint32_t nativeFallbackNodeCount = 0;
  uint32_t mpsGraphFallbackNodeCount = 0;
  uint32_t attentionMPSGraphNodeCount = 0;
  uint32_t nsfNativeNodeCount = 0;
  uint32_t nativeCapabilityProbeAttempted = 0;
  uint32_t nativeCapabilityProbeRejectedNodeCount = 0;
  uint32_t fusedAddTanhSigmoidNodeCount = 0;
  uint32_t normalizedPadNodeCount = 0;
  uint32_t normalizedFlipNodeCount = 0;
  uint32_t convQualificationShapeCount = 0;
  uint32_t convDirectNodeCount = 0;
  uint32_t convOutputChannel2NodeCount = 0;
  uint32_t convOutputChannel4NodeCount = 0;

  uint32_t metalDeviceReady = 0;
  uint32_t resourcesValidated = 0;
  uint32_t graphCompiled = 0;
  uint32_t schedulerPlanBuilt = 0;
  uint32_t buffersAllocated = 0;
  uint32_t persistentWeightsUploaded = 0;
  uint32_t allTensorBindingsCreated = 0;
  uint32_t allPrimaryBackendsRegistered = 0;
  uint32_t backendPrepareAttempted = 0;
  uint32_t backendPrepared = 0;

  // This is the only product readiness bit. A compiled graph or a valid
  // schedule does not set it. It becomes true only after every required
  // concrete backend has passed Executor::Prepare.
  uint32_t executionReady = 0;

  std::string compilerDiagnostic;
  std::string schedulerDiagnostic;
  std::string executorDiagnostic;
  std::vector<RVCExecutionBackendPrepareDiagnostic> backendDiagnostics;
};

// Result of one dependency-safe dispatch. Apple sequence-capable routes encode
// the complete DAG into one ordered command-buffer stream; compatibility
// backends retain the per-wave path. Neither runs on the Core Audio callback.
struct RVCExecutionSessionExecuteReport {
  spx::ExecutionStatus status = spx::ExecutionStatus::Pending;
  uint32_t totalNodeCount = 0;
  uint32_t completedNodeCount = 0;
  uint32_t scheduledNodeCount = 0;
  uint32_t fallbackNodeCount = 0;
  uint32_t totalWaveCount = 0;
  uint32_t completedWaveCount = 0;
  uint32_t maximumConcurrentWidth = 0;
  uint32_t failedNodeIndex = UINT32_MAX;
  uint32_t failedOpIndex = UINT32_MAX;
  uint32_t waitedForCompletion = 0;
  uint64_t streamId = 0;
  uint64_t sequence = 0;
  uint64_t enqueueMonotonicNs = 0;
  uint64_t workerStartMonotonicNs = 0;
  uint64_t executionEndMonotonicNs = 0;
  float queueWaitMs = 0.0f;
  float executionMs = 0.0f;
  float endToEndMs = 0.0f;
  spx::AdmissionDisposition admissionDisposition =
      spx::AdmissionDisposition::Admit;
  uint32_t admissionRetryCount = 0;
  uint32_t admittedPlanCount = 0;
  uint32_t deadlineMissPlanCount = 0;
  uint32_t admittedWaveCount = 0;
  uint32_t deadlineMissWaveCount = 0;
  uint32_t xrunDelta = 0;
  // Risk is true when observed timing missed a deadline, admission selected a
  // late fallback, or the feedback-refreshed Scheduler marks critical nodes.
  // It is deliberately separate from the observed xrunDelta above.
  uint32_t xrunRisk = 0;
  uint32_t feedbackSampleCount = 0;
  uint64_t feedbackDroppedSampleCount = 0;
  uint32_t schedulerFeedbackApplied = 0;
  uint32_t schedulerDeadlineRiskNodeCount = 0;
  float schedulerPredictedCriticalPathMs = 0.0f;
  uint32_t usedUnifiedCommandBuffer = 0;
  uint32_t aggregateTimingOnly = 0;
  uint32_t encodedBackendSegmentCount = 0;
  uint32_t callerPlanCommitCount = 0;
  uint32_t commandBufferRolloverObserved = 0;
  uint32_t gpuTimestampValid = 0;
  uint32_t recoveryBarrierCommitCount = 0;
  uint32_t recoveryBarrierWaitCount = 0;
  uint32_t recoveryQuiescenceConfirmed = 0;
  float cpuEncodeMs = 0.0f;
  float gpuExecutionMs = 0.0f;
  std::string failedNodeName;
  std::string failedOpFamily;
  std::string diagnosticSummary;
};

struct RVCExecutionSessionRuntimeFeedbackSnapshot {
  uint32_t sampleCount = 0;
  uint64_t droppedSampleCount = 0;
  uint64_t completedExecutionCount = 0;
  uint64_t schedulerRefreshCount = 0;
  uint32_t schedulerDeadlineRiskNodeCount = 0;
  float schedulerPredictedCriticalPathMs = 0.0f;
  std::vector<spx::TaskRuntimeFeedback> tasks;
};

// Called exactly once for every execution accepted by
// SubmitSerialWorkerExecution. The callback runs on the session's private
// serial worker, never on the Core Audio realtime callback. It may read output
// resources, but must not re-enter Prepare, WriteResource, Execute, or another
// submission while it is running.
using RVCExecutionSessionCompletion =
    std::function<void(RVCExecutionSessionExecuteReport)>;

class RVCExecutionSession {
public:
  explicit RVCExecutionSession(
      const Stellaria::BasicX::BasicXDeviceContext &deviceContext);
  // If metalDevice is null, the system default device is retained. If
  // metalCommandQueue is null, a queue is created on the retained device.
  // A supplied queue must belong to the supplied device.
  RVCExecutionSession(void *metalDevice = nullptr,
                      void *metalCommandQueue = nullptr);
  ~RVCExecutionSession();

  RVCExecutionSession(const RVCExecutionSession &) = delete;
  RVCExecutionSession &operator=(const RVCExecutionSession &) = delete;

  // Consumes the phase-one lowering result without retaining it. Persistent
  // bytes are copied into session-owned device buffers, all graph tensors receive
  // stable TensorBindings, routing is recompiled, and Executor::Prepare is the
  // final readiness gate.
  bool Prepare(const RVCCompositeLoweringResult &lowered,
               const RVCExecutionSessionPrepareOptions &options,
               std::string *error);
  // Control-plane Reset waits for an accepted serial job and its completion
  // callback before releasing runtime resources. When invoked by that callback
  // itself, cleanup is deferred until the callback returns. It is not
  // realtime-safe.
  void Reset();

  bool IsExecutionReady() const noexcept;
  const RVCExecutionSessionCoverage &Coverage() const noexcept;
  const std::vector<RVCExecutionNodeRoute> &Routes() const noexcept;
  const spx::GraphIR &Graph() const noexcept;
  const spx::ExecutablePlan &Plan() const noexcept;
  const std::vector<spx::TensorBinding> &TensorBindings() const noexcept;

  // The returned opaque resource is a retained-by-session native buffer
  // encoded exactly as SPX TensorBinding::nativeResource. It becomes invalid
  // on Reset or the next Prepare.
  uint64_t NativeResource(std::string_view semantic) const noexcept;
  uint64_t ResourceByteSize(std::string_view semantic) const noexcept;

  // Updates a non-persistent input/activation buffer. Persistent model weights
  // cannot be mutated through this interface. The caller must synchronize this
  // write against in-flight GPU work.
  bool WriteResource(std::string_view semantic, const void *bytes,
                     uint64_t byteSize, std::string *error);

  // Executes the prepared graph wave-by-wave through the retained BasicX/SPX
  // Executor and device queue. Independent nodes in a wave remain eligible for
  // the backend's command batching. This is a synchronous validation path
  // only: waitForCompletion and dependencyCompletionGuaranteed are fixed to
  // one. The session and its buffers must not be mutated concurrently by the
  // caller.
  bool Execute(RVCExecutionSessionExecuteReport *report, std::string *error,
               uint64_t streamId = 0, uint64_t sequence = 0);
  bool Execute(
      RVCExecutionSessionExecuteReport *report, std::string *error,
      uint64_t streamId, uint64_t sequence,
      const RVCExecutionSessionSubmissionTiming &timing);
  bool ExecuteProfiled(
      RVCExecutionSessionExecuteReport *report,
      Stellaria::BasicX::TensorLayerProfile *profile,
      std::string *error, uint64_t streamId = 0,
      uint64_t sequence = 0);

  // Non-blocking control-plane submission for a future audio inference worker.
  // The accepted job runs on a private serial queue and deliberately executes
  // each SPX dependency wave with completion guaranteed before the next wave.
  // This preserves the current backend dependency contract without pretending
  // that BasicX exposes a cross-wave asynchronous fence ABI.
  // Submission allocates and takes a control mutex; call it from an inference
  // worker, never directly from a Core Audio render callback.
  //
  // One session owns one mutable tensor set, so only one execution may be
  // active. Concurrent Prepare, WriteResource, synchronous Execute, or another
  // submission is rejected. Sequence values must increase within a stream.
  // The implementation retains the session runtime, device buffers, and
  // callback until completion, even when the public session is destroyed.
  bool SubmitSerialWorkerExecution(
      uint64_t streamId, uint64_t sequence,
      RVCExecutionSessionCompletion completion, std::string *error);
  bool SubmitSerialWorkerExecution(
      uint64_t streamId, uint64_t sequence,
      const RVCExecutionSessionSubmissionTiming &timing,
      RVCExecutionSessionCompletion completion, std::string *error);

  // Thread-safe telemetry snapshot backed by BasicX's bounded feedback
  // tracker. It reports only measured worker samples and Scheduler output; it
  // does not synthesize Core Audio xrun counters or UI latency.
  RVCExecutionSessionRuntimeFeedbackSnapshot
  SnapshotRuntimeFeedback() const;

  // Copies a verified byte range from a shared Metal resource. The caller
  // guarantees synchronization with GPU work; destinationByteCapacity is
  // checked independently from the requested source range. Reading is also
  // permitted from the serial completion callback before the session accepts
  // the next mutation.
  bool ReadResource(std::string_view semantic, uint64_t sourceByteOffset,
                    void *destination, uint64_t destinationByteCapacity,
                    uint64_t byteSize, std::string *error) const;

private:
  struct Impl;
  std::shared_ptr<Impl> m_impl;
};

const char *ToString(RVCExecutionBackendPreference preference);

} // namespace auralis
