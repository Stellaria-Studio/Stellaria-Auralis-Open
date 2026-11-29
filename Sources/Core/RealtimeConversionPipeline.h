#pragma once

#include "FCPEWeightCanonicalizer.h"
#include "NeuralFrontendSessions.h"
#include "RMVPEWeightCanonicalizer.h"
#include "RVCExecutionSession.h"
#include "RVCRetrievalIndex.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace auralis {

inline constexpr uint32_t kRealtimeConversionInputRate = 48000u;
inline constexpr uint32_t kRealtimeConversionAnalysisRate = 16000u;
inline constexpr size_t kRealtimeConversionInputFrames = 2880u;
inline constexpr size_t kRealtimeConversionAnalysisFrames = 960u;
inline constexpr size_t kRealtimeConversionHistoryFrames = 41440u;
inline constexpr size_t kRealtimeConversionContentFrames = 259u;
inline constexpr size_t kRealtimeConversionRetrievalTailBegin = 250u;
inline constexpr size_t kRealtimeConversionRetrievalTailFrames = 9u;
inline constexpr size_t kRealtimeConversionOutputFrames = 2880u;
inline constexpr size_t kRealtimeConversionCandidateFrames48k = 4320u;
inline constexpr size_t kRealtimeConversionSOLASearchFrames = 480u;
inline constexpr size_t kRealtimeConversionMaximumOverlapFrames = 1920u;
inline constexpr float kRealtimeConversionReleaseDeadlineMilliseconds =
    130.0f;
inline constexpr uint64_t kRealtimeConversionReleaseDeadlineNanoseconds =
    130000000ull;

enum class RealtimePitchAlgorithm : uint8_t {
  FCPE = 1,
  RMVPE = 2,
};

enum class RealtimeConversionBackend : uint8_t {
  Auto = 0,
  SP12 = 1,
  SP4 = 2,
  MPSGraph = 3,
};

enum class RealtimeWorkerKind : uint8_t {
  HuBERT = 1,
  Pitch = 2,
};

// Fully resolved byte contract. A fixture receives the same contract that the
// production runtime derives from safe RVC lowering and rejects before any
// worker starts when a dtype, shape, or byte extent disagrees.
struct RealtimeConversionTensorContract {
  uint32_t sampleRateHz = 0;
  uint32_t hopLength = 0;
  uint32_t contentDimensions = 0;
  uint32_t interChannels = 0;
  uint32_t speakerCount = 0;
  uint32_t inputFrames48k = 0;
  uint32_t analysisFrames16k = 0;
  uint32_t historyFrames16k = 0;
  uint32_t contentFrames = 0;
  uint32_t retrievalBeginFrame = 0;
  uint32_t retrievalFrameCount = 0;
  uint32_t blockFrames100Hz = 0;
  uint32_t crossfadeFrames100Hz = 0;
  uint32_t solaBufferFrames100Hz = 0;
  uint32_t solaSearchFrames100Hz = 0;
  uint32_t returnFrames = 0;
  uint32_t synthesisFrames = 0;
  uint32_t baseOutputSamples = 0;
  uint32_t outputSamples = 0;
  uint32_t outputCandidateFrames48k = 0;
  uint32_t outputFrames48k = 0;
  uint32_t pitchInputSamples = 0;
  uint32_t pitchFrames = 0;
  uint32_t pitchMelElements = 0;
  bool usesF0 = false;

  uint64_t huBERTInputBytes = 0;
  uint64_t huBERTOutputBytes = 0;
  uint64_t pitchInputBytes = 0;
  uint64_t pitchOutputBytes = 0;
  uint64_t phoneBytes = 0;
  uint64_t lengthBytes = 0;
  uint64_t speakerBytes = 0;
  uint64_t posteriorNoiseBytes = 0;
  uint64_t pitchBytes = 0;
  uint64_t pitchfBytes = 0;
  uint64_t nsfNoiseBytes = 0;
  uint64_t audioBytes = 0;
};

struct RealtimeStageRouteReport {
  RealtimeConversionBackend requestedBackend =
      RealtimeConversionBackend::Auto;
  uint64_t streamId = 0;
  uint64_t sequence = 0;
  uint32_t totalNodeCount = 0;
  uint32_t completedNodeCount = 0;
  uint32_t fallbackNodeCount = 0;
  uint32_t nativeNodeCount = 0;
  uint32_t mpsGraphNodeCount = 0;
  uint32_t sp4NodeCount = 0;
  uint32_t completedWaveCount = 0;
  uint32_t maximumConcurrentWidth = 0;
  uint32_t admissionRetryCount = 0;
  uint32_t admittedPlanCount = 0;
  uint32_t deadlineMissPlanCount = 0;
  spx::AdmissionDisposition admissionDisposition =
      spx::AdmissionDisposition::Admit;
  uint32_t xrunDelta = 0;
  uint32_t xrunRisk = 0;
  uint32_t feedbackSampleCount = 0;
  uint32_t schedulerDeadlineRiskNodeCount = 0;
  float schedulerPredictedCriticalPathMilliseconds = 0.0f;
  uint32_t usedUnifiedCommandBuffer = 0;
  uint32_t encodedBackendSegmentCount = 0;
  uint32_t commandBufferRolloverObserved = 0;
  float queueWaitMilliseconds = 0.0f;
  float executionMilliseconds = 0.0f;
  float cpuEncodeMilliseconds = 0.0f;
  float gpuExecutionMilliseconds = 0.0f;
};

struct RealtimePreparedStageCoverage {
  RealtimeConversionBackend requestedBackend =
      RealtimeConversionBackend::Auto;
  uint32_t totalNodeCount = 0;
  uint32_t requestedSP12NodeCount = 0;
  uint32_t nativeNodeCount = 0;
  uint32_t mpsGraphNodeCount = 0;
  uint32_t sp4NodeCount = 0;
  uint32_t fallbackNodeCount = 0;
  uint32_t persistentWeightCount = 0;
  uint64_t allocatedBufferBytes = 0;
  uint64_t uploadedPersistentWeightBytes = 0;
  bool executionReady = false;
};

// Engine/UI consumes this summary directly. It describes the three sessions
// already owned by this pipeline; callers must not create a second RVC or
// frontend session merely to obtain backend coverage.
struct RealtimeConversionPreparationSummary {
  RealtimePreparedStageCoverage huBERT;
  RealtimePreparedStageCoverage pitch;
  RealtimePreparedStageCoverage rvc;
  uint64_t totalAllocatedBufferBytes = 0;
  uint64_t totalUploadedPersistentWeightBytes = 0;
  bool sharedMetalDeviceAndQueue = false;
  bool sharedRuntimeAdmissionController = false;
  bool executionReady = false;
};

// Every neural stage in one audio block receives this same absolute
// steady-clock interval. Stage-local budgets remain useful optimization
// signals, while the shared 130 ms deadline prevents their sum from silently
// becoming the product latency contract.
struct RealtimeInferenceTiming {
  uint64_t enqueueMonotonicNs = 0;
  uint64_t deadlineMonotonicNs = 0;
  uint32_t xrunDelta = 0;
};

struct RealtimeHuBERTInvocation {
  const uint16_t *inputFP16 = nullptr;
  size_t inputElements = 0;
  uint16_t *outputFP16 = nullptr;
  size_t outputElements = 0;
  uint32_t contentDimensions = 0;
  uint64_t streamId = 0;
  uint64_t sequence = 0;
  RealtimeInferenceTiming timing;
};

struct RealtimePitchInvocation {
  RealtimePitchAlgorithm algorithm = RealtimePitchAlgorithm::FCPE;
  const uint16_t *inputFP16 = nullptr;
  size_t inputElements = 0;
  uint16_t *outputFP16 = nullptr;
  size_t outputElements = 0;
  uint32_t frameCount = 0;
  uint64_t streamId = 0;
  uint64_t sequence = 0;
  RealtimeInferenceTiming timing;
};

struct RealtimeRVCInvocation {
  const uint16_t *phoneFP16 = nullptr;
  size_t phoneElements = 0;
  const int64_t *length = nullptr;
  size_t lengthElements = 0;
  const int64_t *speaker = nullptr;
  size_t speakerElements = 0;
  const uint16_t *posteriorNoiseFP16 = nullptr;
  size_t posteriorNoiseElements = 0;
  const int64_t *pitch = nullptr;
  size_t pitchElements = 0;
  const float *pitchf = nullptr;
  size_t pitchfElements = 0;
  const uint16_t *nsfNoiseFP16 = nullptr;
  size_t nsfNoiseElements = 0;
  float *audioFP32 = nullptr;
  size_t audioElements = 0;
  bool usesF0 = false;
  uint64_t streamId = 0;
  uint64_t sequence = 0;
  RealtimeInferenceTiming timing;
};

// Test/fixture seam for deterministic data-plane tests. It is deliberately a
// tensor runtime, not a "successful bypass": ExecuteRVC must produce the full
// audited output tensor, and any failure leaves Process output untouched.
class RealtimeConversionFixtureRuntime {
public:
  virtual ~RealtimeConversionFixtureRuntime() = default;

  virtual bool Prepare(const RealtimeConversionTensorContract &contract,
                       std::string *error) = 0;
  virtual bool ExecuteHuBERT(const RealtimeHuBERTInvocation &invocation,
                             RealtimeStageRouteReport *report,
                             std::string *error) = 0;
  virtual bool ExecutePitch(const RealtimePitchInvocation &invocation,
                            RealtimeStageRouteReport *report,
                            std::string *error) = 0;
  virtual bool ExecuteRVC(const RealtimeRVCInvocation &invocation,
                          RealtimeStageRouteReport *report,
                          std::string *error) = 0;

  virtual void WorkerThreadStarted(RealtimeWorkerKind) noexcept {}
  virtual void WorkerThreadStopped(RealtimeWorkerKind) noexcept {}
  virtual void GetPreparationSummary(
      RealtimeConversionPreparationSummary *summary) const noexcept {
    if (summary)
      *summary = {};
  }
  virtual void Reset() noexcept {}
};

struct RealtimePitchAsset {
  RealtimePitchAlgorithm algorithm = RealtimePitchAlgorithm::FCPE;
  std::filesystem::path sourcePath;
  std::variant<FCPEWeightCanonicalizationResult,
               RMVPEWeightCanonicalizationResult>
      canonical = FCPEWeightCanonicalizationResult{};
};

struct RealtimeConversionPrepareOptions {
  RealtimeConversionBackend backend = RealtimeConversionBackend::Auto;
  // Explicit BasicX physical device. Windows production uses CUDA; Apple may
  // leave Auto and the pipeline creates one shared Metal device/queue.
  Stellaria::BasicX::BasicXDeviceContext deviceContext;
  std::filesystem::path huBERTCheckpoint;
  RealtimePitchAsset pitch;
  std::shared_ptr<const RVCRetrievalIndex> retrievalIndex;
  size_t retrievalTopK = 8u;
  RVCRealtimeShapeSpec realtimeShape =
      RVCRealtimeShapeSpec::WindowsRealtimeDefault();

  uint64_t maximumAllocatedBufferBytes =
      4ull * 1024ull * 1024ull * 1024ull;
  uint32_t runtimeFeedbackWindowCapacity = 8192u;
  uint32_t runtimeFeedbackRefreshInterval = 8u;
  uint32_t runtimeAdmissionMaximumTrackedKeys = 4096u;
  std::shared_ptr<spx::ExecutionBackend> sp4ExecutionBackend;
  std::string sp4AssetProfile;

  // Device-specific realizations loaded from installed Capability Packs.
  // Windows production requires all three sets and each session uses strict
  // BasicX ABI 6 admission with runtime fallback disabled.
  std::vector<Stellaria::BasicX::TensorKernelArtifact>
      huBERTKernelArtifacts;
  std::vector<Stellaria::BasicX::TensorKernelArtifact>
      pitchKernelArtifacts;
  std::vector<Stellaria::BasicX::TensorKernelArtifact>
      rvcKernelArtifacts;

  // Non-null only in deterministic tests. Production never substitutes this
  // for a failed BasicX/SP backend.
  std::shared_ptr<RealtimeConversionFixtureRuntime> fixtureRuntime;
};

struct RealtimeConversionProcessParameters {
  float pitchSemitones = 0.0f;
  float formantSemitones = 0.0f;
  // Windows-compatible behavior: this is safely treated as zero when the
  // prepared model has no retrieval index.
  float indexRate = 0.0f;
  float rmsMix = 1.0f;
  uint32_t crossfadeMilliseconds = 20u;
  bool phaseVocoder = false;
  int64_t speakerId = 0;
  // Zero means Process captures its own steady-clock entry timestamp. The
  // Engine supplies its earlier worker-block timestamp so denoise and tensor
  // preparation are included in the same absolute product deadline.
  uint64_t enqueueMonotonicNs = 0;
  // Observed audio-layer delta since the previous submitted converted block.
  uint32_t observedXrunDelta = 0;
};

struct RealtimeConversionProcessResult {
  uint64_t sequence = 0;
  size_t inputFrames = 0;
  size_t analysisFrames = 0;
  size_t contentFrames = 0;
  size_t pitchDecodedFrames = 0;
  size_t f0CacheInputFrames = 0;
  size_t retrievalBeginFrame = 0;
  size_t retrievalFrameCount = 0;
  size_t outputCandidateFrames = 0;
  size_t outputFrames = 0;
  size_t solaOffsetFrames = 0;
  size_t solaOverlapFrames = 0;
  bool retrievalApplied = false;
  bool phaseVocoderRequested = false;
  uint64_t enqueueMonotonicNs = 0;
  uint64_t deadlineMonotonicNs = 0;
  bool deadlineMissed = false;

  float huBERTWallMilliseconds = 0.0f;
  float pitchWallMilliseconds = 0.0f;
  float frontendParallelWallMilliseconds = 0.0f;
  float rvcWallMilliseconds = 0.0f;
  float totalWallMilliseconds = 0.0f;
  RealtimeStageRouteReport huBERT;
  RealtimeStageRouteReport pitch;
  RealtimeStageRouteReport rvc;
};

// One instance owns one mutable stream. Prepare/Reset/Process are serialized;
// Process is an inference-worker API and must never be called from a Core Audio
// render callback. HuBERT and pitch use two persistent worker threads and
// share the same BasicX RuntimeAdmissionController and Metal command queue.
class RealtimeConversionPipeline {
public:
  RealtimeConversionPipeline();
  ~RealtimeConversionPipeline();
  RealtimeConversionPipeline(const RealtimeConversionPipeline &) = delete;
  RealtimeConversionPipeline &
  operator=(const RealtimeConversionPipeline &) = delete;

  bool Prepare(const RVCCompositeLoweringResult &lowered,
               const RVCModelInfo &model,
               const RealtimeConversionPrepareOptions &options,
               std::string *error);
  void Reset() noexcept;

  bool Process(const float *input48kMono, size_t inputFrames,
               float *output48kMono, size_t outputCapacity,
               const RealtimeConversionProcessParameters &parameters,
               RealtimeConversionProcessResult *result,
               std::string *error);

  bool IsPrepared() const noexcept;
  const RealtimeConversionTensorContract &Contract() const noexcept;
  const RealtimeConversionPreparationSummary &
  PreparationSummary() const noexcept;

private:
  struct Impl;
  std::unique_ptr<Impl> m_impl;
};

const char *ToString(RealtimePitchAlgorithm algorithm);
const char *ToString(RealtimeConversionBackend backend);

} // namespace auralis
