#pragma once

#include "BasicX/BasicXTensorSession.h"

#include <filesystem>
#include <string>
#include <vector>

namespace auralis {

// Fully verified StSL RVC target-pack realization. The manifest is the commit
// point: callers receive no artifacts unless its exact operator ABI allowlist,
// content hashes, aggregate identity, and device-specific realization
// identities all validate.
struct RVCNativeTargetPack {
  std::filesystem::path manifestPath;
  std::string target;
  std::string profile;
  std::string targetPackDigest;
  std::vector<Stellaria::BasicX::TensorKernelArtifact> artifacts;
};

struct HuBERTNativeTargetPack {
  std::filesystem::path manifestPath;
  std::string target;
  std::string profile;
  std::string targetPackDigest;
  std::vector<Stellaria::BasicX::TensorKernelArtifact> artifacts;
};

struct FCPENativeTargetPack {
  std::filesystem::path manifestPath;
  std::string target;
  std::string profile;
  std::string targetPackDigest;
  std::vector<Stellaria::BasicX::TensorKernelArtifact> artifacts;
};

struct RMVPENativeTargetPack {
  std::filesystem::path manifestPath;
  std::string target;
  std::string profile;
  std::string targetPackDigest;
  std::vector<Stellaria::BasicX::TensorKernelArtifact> artifacts;
};

struct AVFNativeTargetPack {
  std::filesystem::path manifestPath;
  std::string target;
  std::string profile;
  std::string targetPackDigest;
  std::vector<Stellaria::BasicX::TensorKernelArtifact> artifacts;
};

bool LoadRVCNativeTargetPack(
    const std::filesystem::path& manifestPath,
    std::string deviceCacheKey,
    RVCNativeTargetPack* targetPack,
    std::string* error = nullptr,
    const std::vector<std::string>& expectedArtifactKeys = {});

bool LoadHuBERTNativeTargetPack(
    const std::filesystem::path& manifestPath,
    std::string deviceCacheKey,
    HuBERTNativeTargetPack* targetPack,
    std::string* error = nullptr,
    const std::vector<std::string>& expectedArtifactKeys = {});

bool LoadFCPENativeTargetPack(
    const std::filesystem::path& manifestPath,
    std::string deviceCacheKey,
    FCPENativeTargetPack* targetPack,
    std::string* error = nullptr,
    const std::vector<std::string>& expectedArtifactKeys = {});

bool LoadRMVPENativeTargetPack(
    const std::filesystem::path& manifestPath,
    std::string deviceCacheKey,
    RMVPENativeTargetPack* targetPack,
    std::string* error = nullptr,
    const std::vector<std::string>& expectedArtifactKeys = {});

// The AVF pack is deliberately smaller than the RVC pack: it realizes the
// exact causal APF student core (including log-scale clamp) and does not imply
// that a text, score, flow, or waveform-decoder frontend has been admitted.
bool LoadAVFNativeTargetPack(
    const std::filesystem::path& manifestPath,
    std::string deviceCacheKey,
    AVFNativeTargetPack* targetPack,
    std::string* error = nullptr,
    const std::vector<std::string>& expectedArtifactKeys = {});

} // namespace auralis
