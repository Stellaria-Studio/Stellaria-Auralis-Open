#pragma once

#include "RHI/Extensions/Stellaria SPX/Core/SPXCore.h"
#include "SafeRVCImporter.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace auralis {

inline constexpr uint32_t kFCPEImportPlanVersion = 1;
inline constexpr uint32_t kFCPEMaximumFrameLimit = 4096;

struct FCPEModelConfig {
  uint32_t sampleRate = 0;
  uint32_t melBins = 0;
  uint32_t fftSize = 0;
  uint32_t windowSize = 0;
  uint32_t hopSize = 0;
  uint32_t outputDimensions = 0;
  uint32_t hiddenDimensions = 0;
  uint32_t layerCount = 0;
  uint32_t headCount = 0;
  double minimumF0 = 0.0;
  double maximumF0 = 0.0;
  bool useFastAttentionNorm = false;
  bool convolutionOnly = false;
  std::string modelType;
};

// A safe reconstruction of the checkpoint's scalar config and tensor
// descriptors. Tensor bytes remain in the caller-owned PyTorch ZIP.
struct FCPECheckpointInfo {
  bool archiveValidated = false;
  bool pickleValidated = false;
  bool pickleCallableExecuted = false;
  bool pythonExecuted = false;
  bool tensorStorageValidated = false;
  bool tensorContractVerified = false;
  bool architectureVerified = false;

  uint64_t sourceFileBytes = 0;
  uint64_t globalStep = 0;
  uint32_t archiveEntryCount = 0;
  uint32_t archiveStorageCount = 0;
  uint64_t archiveStorageBytes = 0;
  std::string archiveRoot;
  FCPEModelConfig config;
  std::vector<RVCTensorDescriptor> tensors;
  std::vector<std::string> globals;
};

struct FCPEImportOptions {
  // Zero retains a bounded symbolic T. A non-zero value specializes every
  // activation to [1,T,C] or [1,C,T] before BasicX compilation.
  uint32_t fixedFrameCount = 0;
  uint32_t maximumFrameCount = 1024;
};

struct FCPEWeightPlan {
  uint32_t sourceTensorIndex = UINT32_MAX;
  uint32_t resourceIndex = UINT32_MAX;
  std::string name;
  std::string sourceArchiveEntry;
  spx::TensorDataType sourceDataType = spx::TensorDataType::Unknown;
  spx::TensorDataType executionDataType = spx::TensorDataType::Unknown;
  std::vector<int64_t> shape;
  uint64_t sourceBytes = 0;
  uint64_t canonicalBytes = 0;
  bool usedByForward = false;
  bool requiresFP16Canonicalization = false;
};

struct FCPEOperatorPlan {
  uint32_t taskIndex = UINT32_MAX;
  std::string name;
  std::string semantic;
  std::string spxFamily;
  // An audited mapping to an existing SPX family, not a successful backend
  // Prepare. executionReady remains false for the entire import plan.
  bool directSPX = false;
  std::string blocker;
};

// A BasicX/SPX compile and scheduling input. This deliberately does not own
// weight bytes and does not claim backend preparation or execution readiness.
struct FCPEImportPlan {
  uint32_t version = kFCPEImportPlanVersion;
  bool archiveValidated = false;
  bool restrictedPickleValidated = false;
  bool tensorContractVerified = false;
  bool architectureVerified = false;
  bool graphPlanned = false;
  bool graphCompiled = false;
  bool schedulerPlanBuilt = false;
  bool pythonExecuted = false;
  bool pickleCallableExecuted = false;
  bool backendPrepareAttempted = false;
  bool backendPrepared = false;
  bool executionReady = false;

  uint32_t fixedFrameCount = 0;
  uint32_t maximumFrameCount = 0;
  uint64_t sourceWeightBytes = 0;
  uint64_t canonicalFP16WeightBytes = 0;
  uint64_t maximumActivationBytes = 0;
  uint32_t directSPXTaskCount = 0;
  uint32_t backendBlockedTaskCount = 0;

  FCPEModelConfig config;
  std::vector<FCPEWeightPlan> weights;
  std::vector<FCPEOperatorPlan> operators;
  std::vector<spx::ResourceRef> resources;
  spx::CompileRequest compileRequest;
  spx::GraphIR graph;
  spx::ExecutablePlan schedule;
  std::vector<std::string> blockers;
};

class FCPEModelImporter {
public:
  // Parses only ZIP metadata and a protocol-2 restricted pickle VM. No GLOBAL
  // is resolved, imported, instantiated, or called.
  bool InspectCheckpoint(const std::filesystem::path &checkpoint,
                         FCPECheckpointInfo *info, std::string *error) const;

  // Test/fuzz surface for the same restricted VM, without ZIP storage checks.
  bool InspectPicklePayload(const std::vector<uint8_t> &pickle,
                            FCPECheckpointInfo *info,
                            std::string *error) const;

  bool Import(const std::filesystem::path &checkpoint,
              const FCPEImportOptions &options, FCPEImportPlan *plan,
              std::string *error) const;
};

class FCPEModelPlanner {
public:
  // Public to make exact unknown-weight and shape-contract rejection
  // independently testable. Production callers normally use Import().
  bool Build(const FCPECheckpointInfo &checkpoint,
             const FCPEImportOptions &options, FCPEImportPlan *plan,
             std::string *error) const;
};

} // namespace auralis
