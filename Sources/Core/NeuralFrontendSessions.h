#pragma once

#include "BasicX/BasicXTensorSession.h"
#include "FCPEWeightCanonicalizer.h"
#include "HuBERTModelImporter.h"
#include "RMVPEWeightCanonicalizer.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace auralis {

enum class NeuralFrontendKind : uint8_t {
  FCPE = 1,
  RMVPE = 2,
  HuBERTV1 = 3,
  HuBERTV2 = 4,
};

enum class NeuralFrontendBackend : uint8_t {
  Auto = 0,
  SP12 = 1,
  SP4 = 2,
  MPSGraph = 3,
};

Stellaria::BasicX::TensorBackendPreference
ToBasicXBackend(NeuralFrontendBackend backend);

struct NeuralFrontendPackageSummary {
  NeuralFrontendKind kind = NeuralFrontendKind::FCPE;
  uint32_t nodeCount = 0;
  uint32_t resourceCount = 0;
  uint32_t canonicalResourceCount = 0;
  uint32_t generatedPersistentResourceCount = 0;
  uint32_t persistentResourceCount = 0;
  uint64_t persistentBytes = 0;
  uint64_t totalResourceBytes = 0;
  std::string inputSemantic;
  std::string outputSemantic;
  spx::TensorDataType inputDataType = spx::TensorDataType::Unknown;
  spx::TensorDataType outputDataType = spx::TensorDataType::Unknown;
  std::vector<int64_t> inputShape;
  std::vector<int64_t> outputShape;
  uint64_t inputBytes = 0;
  uint64_t outputBytes = 0;
};

// Converts already-safe, fixed-shape import plans and their canonical bytes
// into the product-neutral BasicX execution package. Every ResourceRef field
// and every persistent byte range is checked before validated is set.
class NeuralFrontendPackageBuilder {
public:
  bool BuildFCPE(
      const std::filesystem::path &checkpoint,
      const FCPEWeightCanonicalizationResult &canonical,
      Stellaria::BasicX::TensorSessionPackage *package,
      NeuralFrontendPackageSummary *summary, std::string *error) const;

  bool BuildRMVPE(
      const std::filesystem::path &onnx,
      const RMVPEWeightCanonicalizationResult &canonical,
      uint32_t fixedFrameCount,
      Stellaria::BasicX::TensorSessionPackage *package,
      NeuralFrontendPackageSummary *summary, std::string *error) const;

  bool BuildHuBERT(
      const std::filesystem::path &checkpoint, HuBERTOutputVariant variant,
      uint32_t fixedInputSamples,
      Stellaria::BasicX::TensorSessionPackage *package,
      NeuralFrontendPackageSummary *summary, std::string *error) const;
};

struct NeuralFrontendPrepareOptions {
  NeuralFrontendBackend backend = NeuralFrontendBackend::Auto;
  float frameBudgetMs = 60.0f;
  uint64_t maximumAllocatedBufferBytes =
      4ull * 1024ull * 1024ull * 1024ull;
  uint32_t runtimeFeedbackWindowCapacity = 8192;
  uint32_t runtimeFeedbackRefreshInterval = 8;
  uint32_t runtimeAdmissionMaximumTrackedKeys = 4096;
  std::shared_ptr<spx::RuntimeAdmissionController> runtimeAdmissionController;
  std::shared_ptr<spx::ExecutionBackend> sp4ExecutionBackend;
  std::string sp4AssetProfile;
  // Compiled StSL artifacts from a verified, device-specific Capability Pack.
  // Supplying any artifact makes preparation fail closed: every graph operator
  // must realize on the physical device, runtime fallback is forbidden, and
  // ArtifactKey/RealizationKey provenance is required.
  std::vector<Stellaria::BasicX::TensorKernelArtifact> kernelArtifacts;
  uint32_t fixedInputSamples = kHuBERTFixedInputSamples;
  uint32_t fixedFrameCount = 32u;
};

struct NeuralFrontendExecutionResult {
  Stellaria::BasicX::TensorExecutionReport execution;
  std::vector<uint8_t> outputBytes;
};

// Owns one mutable tensor set. Prepare uploads immutable weights through
// BasicX; Execute performs a strict Write -> Execute -> Read transaction.
class NeuralFrontendSession {
public:
  explicit NeuralFrontendSession(
      const Stellaria::BasicX::BasicXDeviceContext &deviceContext);
  NeuralFrontendSession(void *metalDevice = nullptr,
                        void *metalCommandQueue = nullptr);
  ~NeuralFrontendSession();
  NeuralFrontendSession(const NeuralFrontendSession &) = delete;
  NeuralFrontendSession &operator=(const NeuralFrontendSession &) = delete;

  bool PrepareFCPE(
      const std::filesystem::path &checkpoint,
      const FCPEWeightCanonicalizationResult &canonical,
      const NeuralFrontendPrepareOptions &options, std::string *error);
  bool PrepareRMVPE(
      const std::filesystem::path &onnx,
      const RMVPEWeightCanonicalizationResult &canonical,
      const NeuralFrontendPrepareOptions &options, std::string *error);
  bool PrepareHuBERT(const std::filesystem::path &checkpoint,
                     HuBERTOutputVariant variant,
                     const NeuralFrontendPrepareOptions &options,
                     std::string *error);

  bool Execute(const void *inputBytes, uint64_t inputByteCount,
               NeuralFrontendExecutionResult *result, std::string *error,
               uint64_t streamId = 0, uint64_t sequence = 0);
  bool Execute(
      const void *inputBytes, uint64_t inputByteCount,
      NeuralFrontendExecutionResult *result, std::string *error,
      uint64_t streamId, uint64_t sequence,
      const Stellaria::BasicX::TensorSubmissionTiming &timing);
  bool ExecuteInto(
      const void *inputBytes, uint64_t inputByteCount, void *outputBytes,
      uint64_t outputByteCapacity,
      Stellaria::BasicX::TensorExecutionReport *report, std::string *error,
      uint64_t streamId = 0, uint64_t sequence = 0);
  bool ExecuteInto(
      const void *inputBytes, uint64_t inputByteCount, void *outputBytes,
      uint64_t outputByteCapacity,
      Stellaria::BasicX::TensorExecutionReport *report, std::string *error,
      uint64_t streamId, uint64_t sequence,
      const Stellaria::BasicX::TensorSubmissionTiming &timing);
  bool ExecuteProfiledInto(
      const void *inputBytes, uint64_t inputByteCount, void *outputBytes,
      uint64_t outputByteCapacity,
      Stellaria::BasicX::TensorExecutionReport *report,
      Stellaria::BasicX::TensorLayerProfile *profile,
      std::string *error, uint64_t streamId = 0,
      uint64_t sequence = 0);
  void Reset();

  bool IsExecutionReady() const noexcept;
  const NeuralFrontendPackageSummary &Summary() const noexcept;
  const Stellaria::BasicX::TensorSessionCoverage &Coverage() const noexcept;
  const std::vector<Stellaria::BasicX::TensorNodeRoute> &Routes() const noexcept;

private:
  bool PreparePackage(
      Stellaria::BasicX::TensorSessionPackage package,
      NeuralFrontendPackageSummary summary,
      const NeuralFrontendPrepareOptions &options, std::string *error);
  struct Impl;
  std::unique_ptr<Impl> m_impl;
};

const char *ToString(NeuralFrontendKind kind);
const char *ToString(NeuralFrontendBackend backend);

} // namespace auralis
