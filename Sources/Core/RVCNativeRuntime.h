#pragma once

#include "RealtimeConversionPipeline.h"

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace auralis {

// Fully resolved, control-plane-only description of one installed RVC runtime
// set. Paths are resolved and confined by the model-component layer before
// they reach this class. The runtime still revalidates every model, index and
// Target Pack through their native readers before creating a TensorSession.
struct RVCNativeRuntimeConfiguration {
  std::filesystem::path rvcPackage;
  std::filesystem::path huBERTCheckpoint;
  std::filesystem::path pitchCheckpoint;
  std::filesystem::path retrievalIndex;
  std::filesystem::path huBERTTargetPack;
  std::filesystem::path pitchTargetPack;
  std::filesystem::path rvcTargetPack;
  // Must not exist when Prepare starts. The canonicalizer creates it and this
  // runtime removes only this exact directory after all sessions are reset.
  std::filesystem::path canonicalizationDirectory;
  RealtimePitchAlgorithm pitchAlgorithm = RealtimePitchAlgorithm::RMVPE;
  RealtimeConversionBackend backend = RealtimeConversionBackend::SP12;
  Stellaria::BasicX::BasicXDeviceContext deviceContext;
  std::string deviceCacheKey;
  RVCRealtimeShapeSpec realtimeShape =
      RVCRealtimeShapeSpec::WindowsRealtimeDefault();
  // Product manifests carry model-independent controls. When enabled, the
  // exact fixed graph shape is derived only after the safe package reader has
  // established the checkpoint sample rate.
  bool resolveWindowsRealtimeShape = false;
  uint32_t blockMilliseconds = 60u;
  uint32_t crossfadeMilliseconds = 20u;
  uint32_t extraContextMilliseconds = 2500u;
  float formantSemitones = 0.0f;
  size_t retrievalTopK = 8u;
  std::vector<std::string> expectedArtifactKeys;
};

struct RVCNativeRuntimeSummary {
  std::string modelName;
  std::string modelVersion;
  std::string sampleRate;
  uint32_t contentDimensions = 0u;
  bool usesF0 = false;
  bool retrievalReady = false;
  RVCRealtimeShapeSpec realtimeShape;
  std::string huBERTTargetPackDigest;
  std::string pitchTargetPackDigest;
  std::string rvcTargetPackDigest;
  RealtimeConversionPreparationSummary preparation;
};

// Owns the complete ContentVec/HuBERT + pitch + optional retrieval + RVC +
// RMS/SOLA data plane. Prepare is a control-plane operation. Process is called
// only by a dedicated realtime/offline inference worker and never compiles,
// imports or allocates model resources.
class RVCNativeRuntime final {
public:
  RVCNativeRuntime();
  ~RVCNativeRuntime();
  RVCNativeRuntime(const RVCNativeRuntime &) = delete;
  RVCNativeRuntime &operator=(const RVCNativeRuntime &) = delete;

  bool Prepare(const RVCNativeRuntimeConfiguration &configuration,
               std::string *error);
  bool Process(const float *input48kMono, size_t inputFrames,
               float *output48kMono, size_t outputCapacity,
               const RealtimeConversionProcessParameters &parameters,
               RealtimeConversionProcessResult *result,
               std::string *error);
  void Reset() noexcept;

  bool IsPrepared() const noexcept;
  size_t InputFrames() const noexcept;
  size_t OutputFrames() const noexcept;
  const RVCNativeRuntimeSummary &Summary() const noexcept;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace auralis
