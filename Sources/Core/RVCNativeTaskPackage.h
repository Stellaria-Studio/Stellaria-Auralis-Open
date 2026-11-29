#pragma once

#include "BasicX/BasicXTensorSession.h"
#include "RVCCompositeLowerer.h"

#include <cstdint>
#include <string>
#include <vector>

namespace auralis {

struct RVCNativeTaskPackageCoverage {
  uint32_t totalNodeCount = 0;
  uint32_t uniqueOperatorFamilyCount = 0;
  uint32_t realizedOperatorFamilyCount = 0;
  bool graphValidated = false;
  bool resourcesBound = false;
  bool fullyRealized = false;
  std::vector<std::string> realizedOperatorFamilies;
  std::vector<std::string> incompatibleOperatorFamilies;
  std::vector<std::string> missingOperatorFamilies;
};

class RVCNativeTaskPackageBuilder final {
public:
  // Converts Auralis' product-specific RVC lowering into the generic BasicX
  // package consumed by NativeTaskRegistry. It fails closed until every SPX
  // operator family has one realized StSL target-pack artifact.
  bool Build(
      const RVCCompositeLoweringResult &lowered,
      const std::vector<Stellaria::BasicX::TensorKernelArtifact> &artifacts,
      Stellaria::BasicX::TensorSessionPackage *package,
      RVCNativeTaskPackageCoverage *coverage,
      std::string *error) const;
};

} // namespace auralis
