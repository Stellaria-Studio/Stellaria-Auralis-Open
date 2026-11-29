#pragma once

#include "BasicX/BasicXTensorSession.h"

#include <cstdint>
#include <string>
#include <vector>

namespace auralis {

struct NeuralFrontendOperatorFamilyCoverage {
  std::string opFamily;
  uint32_t taskCount = 0;
  uint32_t compatibleTaskCount = 0;
  bool artifactPresent = false;
  bool fullyRealized = false;
  std::string blocker;
};

struct NeuralFrontendNativeCoverage {
  uint32_t totalTaskCount = 0;
  uint32_t uniqueOperatorFamilyCount = 0;
  uint32_t realizedOperatorFamilyCount = 0;
  uint32_t realizedTaskCount = 0;
  bool fixedDispatchGraph = false;
  bool fullyRealized = false;
  std::vector<NeuralFrontendOperatorFamilyCoverage> families;
  std::vector<std::string> missingOperatorFamilies;
  std::vector<std::string> incompatibleOperatorFamilies;
};

// Audits a fixed neural frontend CompileRequest against realized StSL
// artifacts. This is a control-plane gate: it never prepares a backend and
// never treats an op-family name alone as evidence that its tensor ABI fits.
bool AnalyzeNeuralFrontendNativeCoverage(
    const spx::CompileRequest &request,
    const std::vector<Stellaria::BasicX::TensorKernelArtifact> &artifacts,
    NeuralFrontendNativeCoverage *coverage,
    std::string *error = nullptr);

} // namespace auralis
