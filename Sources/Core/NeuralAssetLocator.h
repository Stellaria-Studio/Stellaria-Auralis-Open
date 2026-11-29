#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace auralis {

struct NeuralAssetLocations {
  std::filesystem::path huBERTCheckpoint;
  std::filesystem::path fcpeCheckpoint;
  std::filesystem::path rmvpeModel;
  std::filesystem::path canonicalCacheRoot;
  std::string resolutionSummary;
};

struct NeuralAssetLocatorOptions {
  // Tests and embedding products may provide roots explicitly. A root can be
  // either an Auralis NeuralModels directory or the top of an RVCMAX tree.
  std::vector<std::filesystem::path> additionalRoots;
  bool inspectEnvironment = true;
  bool inspectApplicationSupport = true;
  bool inspectBundleResources = true;
  // Production callers must not infer assets from the compiled source path or
  // current working directory. On macOS these commonly sit under Downloads
  // and would trigger protected-folder prompts. Tests and developer tools can
  // still opt in explicitly.
  bool inspectDevelopmentTree = false;
};

// Resolves only local files. It never downloads, copies, executes, or mutates
// an auxiliary model. The model-specific safe importers remain the authority
// for the contents. Every accepted path is a regular file whose complete path
// contains no symbolic-link component.
class NeuralAssetLocator {
public:
  bool Resolve(const NeuralAssetLocatorOptions &options,
               NeuralAssetLocations *locations, std::string *error) const;

  static std::filesystem::path DefaultApplicationSupportRoot();
  static std::filesystem::path DefaultCanonicalCacheRoot();
};

} // namespace auralis
