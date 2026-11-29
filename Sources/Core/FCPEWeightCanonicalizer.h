#pragma once

#include "FCPEModelImporter.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace auralis {

inline constexpr uint32_t kFCPEWeightAssetVersion = 1;

struct FCPECanonicalResource {
  uint32_t resourceIndex = UINT32_MAX;
  uint64_t byteOffset = 0;
  uint64_t byteSize = 0;
  spx::TensorDataType dataType = spx::TensorDataType::Unknown;
  std::string tensorName;
  std::string semantic;
  std::vector<int64_t> shape;
  std::string relativeFile;
  std::string sha256;
};

struct FCPEWeightCanonicalizationOptions {
  FCPEImportOptions importOptions;
};

struct FCPEWeightCanonicalizationResult {
  uint32_t version = kFCPEWeightAssetVersion;
  bool canonicalizationComplete = false;
  bool tensorContractVerified = false;
  bool architectureVerified = false;
  bool fixedGraphOperatorCoverageComplete = false;
  bool assetReadyForBackendPrepare = false;

  // Weight compilation never calls an Executor backend.
  bool backendPrepareAttempted = false;
  bool backendPrepared = false;
  bool executionReady = false;
  bool pythonExecuted = false;
  bool pickleCallableExecuted = false;

  uint64_t sourceFileBytes = 0;
  uint64_t sourceWeightBytes = 0;
  uint64_t canonicalResourceBytes = 0;
  uint32_t directSPXTaskCount = 0;
  uint32_t backendBlockedTaskCount = 0;
  uint32_t fixedFrameCount = 0;
  uint32_t maximumFrameCount = 0;
  std::string sourceSha256;
  std::filesystem::path outputDirectory;
  std::vector<FCPECanonicalResource> resources;
  std::vector<std::string> graphBlockers;
};

class FCPEWeightCanonicalizer {
public:
  // Freshly inspects the checkpoint and rebuilds its plan. No caller-supplied
  // FCPECheckpointInfo or FCPEImportPlan is accepted.
  //
  // destination must not exist. A private sibling directory is atomically
  // committed with no-replace semantics only after all resources and the
  // manifest have been flushed.
  bool Canonicalize(
      const std::filesystem::path &checkpoint,
      const FCPEWeightCanonicalizationOptions &options,
      const std::filesystem::path &destination,
      FCPEWeightCanonicalizationResult *result, std::string *error) const;

  // Safely reopens a previously committed canonical asset. The source is
  // freshly inspected and replanned with the supplied options, and every
  // cached resource is regenerated into a hash-only sink before its on-disk
  // size/digest and manifest metadata are accepted.
  //
  // This method is read-only. On failure neither destination nor *result is
  // modified.
  bool OpenExisting(
      const std::filesystem::path &checkpoint,
      const FCPEWeightCanonicalizationOptions &options,
      const std::filesystem::path &destination,
      FCPEWeightCanonicalizationResult *result, std::string *error) const;
};

} // namespace auralis
