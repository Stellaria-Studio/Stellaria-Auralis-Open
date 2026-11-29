#pragma once

#include "RHI/Extensions/Stellaria SPX/Core/SPXCore.h"
#include "SafeRVCImporter.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace auralis {

inline constexpr uint32_t kHuBERTImportPlanVersion = 1;
inline constexpr uint32_t kHuBERTFixedInputSamples = 41440;
inline constexpr uint32_t kHuBERTConvolutionFrames = 129;
inline constexpr uint32_t kHuBERTTailExtendedFrames = 130;
inline constexpr uint32_t kHuBERTDoubledFrames = 260;
inline constexpr uint32_t kHuBERTOutputFrames = 259;

enum class HuBERTOutputVariant : uint8_t {
  RVCV1Layer9Projected256 = 1,
  RVCV2Layer12Raw768 = 2,
};

struct HuBERTCheckpointInfo {
  bool archiveValidated = false;
  bool restrictedPickleValidated = false;
  bool tensorStorageValidated = false;
  bool tensorContractVerified = false;
  bool architectureVerified = false;
  bool dictionaryObjectsInert = false;
  bool pickleCallableExecuted = false;
  bool pythonExecuted = false;

  uint64_t sourceFileBytes = 0;
  uint64_t modelTensorBytes = 0;
  uint64_t archiveStorageBytes = 0;
  uint32_t archiveEntryCount = 0;
  uint32_t archiveStorageCount = 0;
  uint32_t reconstructedTensorCount = 0;
  uint32_t inertDictionaryCount = 0;
  uint32_t inertOrderedMetadataCount = 0;
  std::string archiveRoot;
  // All 222 reconstructed tensor/storage descriptors, including eight
  // scalar metric tensors outside the model state_dict. Names are populated
  // only for the 214 model entries below.
  std::vector<RVCTensorDescriptor> allTensorStorages;
  std::vector<RVCTensorDescriptor> tensors;
  std::vector<std::string> globals;
};

struct HuBERTImportOptions {
  HuBERTOutputVariant variant =
      HuBERTOutputVariant::RVCV2Layer12Raw768;
  // Exact fixed 16 kHz history. RVC realtime specializations always use
  // 160 samples per 100 Hz content frame.
  uint32_t inputSamples = kHuBERTFixedInputSamples;
};

struct HuBERTWeightPlan {
  uint32_t sourceTensorIndex = UINT32_MAX;
  uint32_t resourceIndex = UINT32_MAX;
  std::string name;
  std::string sourceArchiveEntry;
  std::vector<int64_t> shape;
  uint64_t sourceBytes = 0;
  bool usedByV1 = false;
  bool usedByV2 = false;
  bool usedBySelectedPlan = false;
};

struct HuBERTOperatorPlan {
  uint32_t taskIndex = UINT32_MAX;
  std::string name;
  std::string spxFamily;
  bool directSPX = false;
  std::string blocker;
};

// A fixed-shape BasicX/SP plan. Import() owns the statically materialized
// positional-convolution weight and attention scale. Model-package preparation
// additionally creates immutable packed QKV resources for Metal 4 projection
// fusion; all checkpoint storages remain immutable in the source ZIP.
struct HuBERTImportPlan {
  uint32_t version = kHuBERTImportPlanVersion;
  bool archiveValidated = false;
  bool restrictedPickleValidated = false;
  bool tensorContractVerified = false;
  bool architectureVerified = false;
  bool dictionaryObjectsInert = false;
  bool positionalWeightMaterialized = false;
  bool graphPlanned = false;
  bool graphCompiled = false;
  bool schedulerPlanBuilt = false;
  bool operatorCoverageComplete = false;
  bool pythonExecuted = false;
  bool pickleCallableExecuted = false;
  bool backendPrepareAttempted = false;
  bool backendPrepared = false;
  bool executionReady = false;

  HuBERTOutputVariant variant =
      HuBERTOutputVariant::RVCV2Layer12Raw768;
  uint32_t inputSamples = kHuBERTFixedInputSamples;
  uint32_t convolutionFrames = kHuBERTConvolutionFrames;
  uint32_t tailExtendedFrames = kHuBERTTailExtendedFrames;
  uint32_t doubledFrames = kHuBERTDoubledFrames;
  uint32_t outputFrames = kHuBERTOutputFrames;
  uint32_t encoderLayerCount = 0;
  uint32_t outputDimensions = 0;
  uint32_t directSPXTaskCount = 0;
  uint32_t backendBlockedTaskCount = 0;
  uint64_t sourceWeightBytes = 0;
  uint64_t selectedWeightBytes = 0;
  uint64_t maximumActivationBytes = 0;
  uint32_t positionalWeightCRC32 = 0;

  std::vector<uint8_t> positionalWeightFP16;
  std::vector<uint8_t> attentionScaleFP16;
  std::vector<HuBERTWeightPlan> weights;
  std::vector<HuBERTOperatorPlan> operators;
  std::vector<spx::ResourceRef> resources;
  spx::CompileRequest compileRequest;
  spx::GraphIR graph;
  spx::ExecutablePlan schedule;
  std::vector<std::string> blockers;
};

class HuBERTModelImporter {
public:
  // Parses only stored ZIP metadata and a protocol-2 restricted pickle VM.
  // GLOBAL values are symbolic tokens; no Python module, callable, NEWOBJ
  // constructor, BUILD hook, or __setstate__ is ever invoked.
  bool InspectCheckpoint(const std::filesystem::path &checkpoint,
                         HuBERTCheckpointInfo *info,
                         std::string *error) const;

  // Test/fuzz surface for the same restricted VM without ZIP payload checks.
  bool InspectPicklePayload(const std::vector<uint8_t> &pickle,
                            HuBERTCheckpointInfo *info,
                            std::string *error) const;

  bool Import(const std::filesystem::path &checkpoint,
              const HuBERTImportOptions &options, HuBERTImportPlan *plan,
              std::string *error) const;
};

class HuBERTModelPlanner {
public:
  bool Build(const HuBERTCheckpointInfo &checkpoint,
             const HuBERTImportOptions &options, HuBERTImportPlan *plan,
             std::string *error) const;
};

} // namespace auralis
