#pragma once

#include "RVCExecutionResources.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace auralis {

// Coverage for the Auralis model-load lowering pass. This is deliberately
// separate from backend coverage: compiling a valid SPX graph does not prove
// that a concrete Metal/MPSGraph executor has prepared every remaining node.
struct RVCCompositeLoweringCoverage {
  uint32_t inputTaskCount = 0;
  uint32_t outputTaskCount = 0;

  uint32_t staticWeightNormMaterializations = 0;
  uint32_t explicitWeightNormMaterializeTasksElided = 0;
  uint32_t weightNormConv1DTasksLowered = 0;
  uint32_t weightNormConvTranspose1DTasksLowered = 0;
  uint32_t fusedAddTanhSigmoidTasksLowered = 0;
  uint32_t generatedFusedGatePrimitiveTasks = 0;
  uint32_t relativeAttentionTasksLowered = 0;
  uint32_t generatedRelativeAttentionTasks = 0;

  uint32_t remainingCompositeBoundaries = 0;
  std::vector<std::string> remainingCompositeFamilies;

  bool sourceBindingsValidated = false;
  bool staticWeightsMaterialized = false;
  bool dependenciesRewritten = false;
  bool graphCompiledAndValidated = false;

  // This pass never prepares an ExecutionBackend. RelativeSelfAttentionCore
  // and NSFSource remain audited target-pack boundaries, so executionReady
  // must remain false even when the SPX compiler accepts the lowered graph.
  bool executionReady = false;
};

struct RVCCompositeLoweringResult {
  std::vector<RVCPreparedResource> resources;
  spx::CompileRequest compileRequest;
  spx::GraphIR graph;

  uint64_t persistentWeightBytes = 0;
  uint64_t activationBytes = 0;
  uint64_t deterministicFingerprint = 0;
  RVCCompositeLoweringCoverage coverage;

  const RVCPreparedResource *FindResource(std::string_view semantic) const;
};

class RVCCompositeLowerer {
public:
  // Performs phase-one, model-load-only lowering:
  //   * materializes static weight_g/weight_v pairs;
  //   * rewrites WeightNormConv1D and weight-normalized ConvTranspose1D to
  //     ordinary Conv1D/ConvTranspose1D tasks with a persistent kernel;
  //   * preserves FusedAddTanhSigmoid as the executable SPX fusion ABI,
  //     removing its five primitive launches and intermediate activations.
  //
  // RelativeSelfAttention is split into persistent Q/K/V/O projections plus
  // a bounded attention core so projection work is not repeated per query.
  // NSFSource remains an audited target-pack boundary. The result owns its
  // materialized weight bytes and may outlive the source.
  bool Lower(const RVCExecutionResources &source,
             RVCCompositeLoweringResult *result, std::string *error) const;
};

} // namespace auralis
