#pragma once

#include "FCPEWeightCanonicalizer.h"
#include "RMVPEWeightCanonicalizer.h"

#include <cstdint>
#include <filesystem>
#include <string>

namespace auralis {

template <typename CanonicalResult>
struct NeuralCanonicalCacheResult {
  CanonicalResult canonical;
  bool reusedExisting = false;
  uint32_t rejectedExistingEntries = 0;
};

// Control-plane owner for the pickle-free FCPE/RMVPE RuntimeAssets cache.
// Existing entries are never trusted directly: the canonicalizer's
// OpenExisting path re-imports the source and verifies every expected byte.
// Invalid entries are left untouched for diagnosis; a fresh, uniquely named
// no-replace entry is produced instead.
class NeuralAssetCache {
public:
  bool PrepareFCPE(
      const std::filesystem::path &checkpoint,
      const std::filesystem::path &cacheRoot,
      NeuralCanonicalCacheResult<FCPEWeightCanonicalizationResult> *result,
      std::string *error) const;
  bool PrepareFCPE(
      const std::filesystem::path &checkpoint,
      const std::filesystem::path &cacheRoot,
      uint32_t fixedFrameCount,
      NeuralCanonicalCacheResult<FCPEWeightCanonicalizationResult> *result,
      std::string *error) const;

  bool PrepareRMVPE(
      const std::filesystem::path &source,
      const std::filesystem::path &cacheRoot,
      NeuralCanonicalCacheResult<RMVPEWeightCanonicalizationResult> *result,
      std::string *error) const;
  bool PrepareRMVPE(
      const std::filesystem::path &source,
      const std::filesystem::path &cacheRoot,
      uint32_t fixedFrameCount,
      NeuralCanonicalCacheResult<RMVPEWeightCanonicalizationResult> *result,
      std::string *error) const;
};

} // namespace auralis
