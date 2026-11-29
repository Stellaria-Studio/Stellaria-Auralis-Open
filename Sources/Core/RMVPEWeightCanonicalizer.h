#pragma once

#include "RMVPEOnnxImporter.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace auralis {

constexpr uint32_t kRMVPEWeightAssetVersion = 1;

struct RMVPECanonicalResource {
  uint32_t resourceIndex = UINT32_MAX;
  uint64_t byteOffset = 0;
  uint64_t byteSize = 0;
  spx::TensorDataType dataType = spx::TensorDataType::Unknown;
  bool generatedAtCompileTime = false;
  bool initializer = false;
  std::string tensorName;
  std::string semantic;
  std::vector<int64_t> shape;
  std::string relativeFile;
  std::string sha256;
};

struct RMVPEWeightCanonicalizationOptions {
  RMVPEOnnxImportOptions importOptions;

  // Product imports must keep this enabled. Tests may disable it to exercise
  // the same byte compiler with deliberately small, structurally valid ONNX
  // fixtures; such output can never be reported execution-ready.
  bool requireRMVPESignature = true;
};

struct RMVPEWeightCanonicalizationResult {
  uint32_t version = kRMVPEWeightAssetVersion;
  bool canonicalizationComplete = false;
  bool rmvpeSignatureVerified = false;

  // This is deliberately independent from canonicalizationComplete. It
  // describes only whether the freshly re-imported fixed graph has no
  // operator/backend or dynamic-shape blocker.
  bool graphBackendExecutionReady = false;

  // Safe bytes plus a fully covered fixed graph are sufficient to attempt a
  // concrete Executor::Prepare, but never prove that a Metal/MPSGraph backend
  // accepted it.
  bool assetReadyForBackendPrepare = false;
  bool backendPrepareAttempted = false;
  bool backendPrepared = false;

  // The canonicalizer does not instantiate an executor. This must remain
  // false until a later runtime stage completes a real backend Prepare.
  bool executionReady = false;

  uint64_t sourceFileBytes = 0;
  uint64_t fp16CanonicalizationBytes = 0;
  uint64_t canonicalResourceBytes = 0;
  uint64_t blockedNodeCount = 0;
  uint64_t unknownShapeTensorCount = 0;
  std::string sourceSha256;
  std::filesystem::path outputDirectory;
  std::vector<RMVPECanonicalResource> resources;
  std::vector<std::string> graphBlockers;
};

class RMVPEWeightCanonicalizer {
public:
  // Re-imports and validates source with options before reading any plan
  // ranges. The caller cannot supply or reuse an RMVPEOnnxImportPlan.
  //
  // destination must not already exist. Assets are built in a private sibling
  // directory and installed with an atomic no-replace rename.
  bool Canonicalize(
      const std::filesystem::path &source,
      const RMVPEWeightCanonicalizationOptions &options,
      const std::filesystem::path &destination,
      RMVPEWeightCanonicalizationResult *result, std::string *error) const;

  // Re-imports the fixed graph and verifies an existing canonical cache
  // without executing ONNX Runtime, Python, or a deserialized callable.
  // Canonical bytes are regenerated into hash-only sinks so a resource and
  // manifest cannot be tampered together and still be accepted.
  //
  // This method is read-only. On failure neither destination nor *result is
  // modified.
  bool OpenExisting(
      const std::filesystem::path &source,
      const RMVPEWeightCanonicalizationOptions &options,
      const std::filesystem::path &destination,
      RMVPEWeightCanonicalizationResult *result, std::string *error) const;
};

} // namespace auralis
