#pragma once

#include "AuralisPackage.h"
#include "RVCModelPlan.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace auralis {

inline constexpr uint32_t kRVCRealtimeBlockMilliseconds = 60u;

enum class RVCPreparedResourceKind : uint8_t {
  ModelInput,
  ModelOutput,
  Activation,
  Weight,
};

// CPU-side ownership and exact SPX binding metadata for one RVC resource.
// Weight bytes are retained until a concrete backend uploads them. Activation
// storage remains backend-owned and therefore has no initialData payload.
struct RVCPreparedResource {
  uint32_t bindlessIndex = UINT32_MAX;
  RVCPreparedResourceKind kind = RVCPreparedResourceKind::Activation;
  std::string semantic;
  std::string name;
  spx::TensorDataType dataType = spx::TensorDataType::Unknown;
  spx::TensorLayout layout = spx::TensorLayout::Contiguous;
  std::vector<int64_t> shape;
  std::vector<int64_t> byteStrides;
  uint64_t byteSize = 0;
  uint32_t persistent = 0;
  uint32_t sourceTensorIndex = UINT32_MAX;
  std::vector<uint8_t> initialData;
};

struct RVCExecutionPrepareCoverage {
  uint32_t totalOperatorBoundaries = 0;
  uint32_t directOperatorBoundaries = 0;
  uint32_t unsupportedOperatorBoundaries = 0;
  std::vector<std::string> unsupportedOperatorFamilies;

  bool packageIndexRevalidated = false;
  bool weightsLoadedAndVerified = false;
  bool dynamicShapesResolved = false;
  bool compileRequestBound = false;
  bool graphCompiled = false;
  bool schedulerPlanBuilt = false;

  // The resource preparer deliberately does not instantiate a Metal or
  // MPSGraph execution backend. These stay false until Executor::Prepare has
  // succeeded after every unsupported boundary is lowered.
  bool backendPrepareAttempted = false;
  bool backendPrepared = false;
  bool executionReady = false;
};

struct RVCExecutionResources {
  uint32_t blockMilliseconds = kRVCRealtimeBlockMilliseconds;
  RVCRealtimeShapeSpec realtimeShape;
  uint32_t contentFrames = 0;
  uint32_t flowFrames = 0;
  uint32_t returnFrames = 0;
  uint32_t synthesisFrames = 0;
  uint32_t emittedSamples = 0;
  uint32_t baseOutputSamples = 0;
  uint32_t outputSamples = 0;
  uint64_t persistentWeightBytes = 0;
  uint64_t activationBytes = 0;
  uint64_t deterministicFingerprint = 0;

  std::vector<RVCPreparedResource> resources;
  spx::CompileRequest compileRequest;
  spx::GraphIR graph;
  spx::ExecutablePlan executablePlan;
  RVCExecutionPrepareCoverage coverage;

  const RVCPreparedResource *FindResource(std::string_view semantic) const;
};

struct RVCExecutionPrepareOptions {
  RVCRealtimeShapeSpec realtimeShape =
      RVCRealtimeShapeSpec::WindowsRealtimeDefault();
};

class RVCExecutionResourcePreparer {
public:
  // Reopens and revalidates the pickle-free package, verifies that the
  // supplied RVCModelPlan is the canonical plan for that package, resolves the
  // default Windows-compatible 259 -> 33 -> 9 realtime tail graph (whose SOLA
  // output block is 60 ms), loads every weight exactly once, and emits stable
  // bindless references for SPX Compiler/Scheduler.
  //
  // A successful return means resource preparation succeeded. It does not
  // mean inference is executable: coverage.executionReady remains false and
  // executablePlan.valid is sealed to zero until composite/random boundaries
  // are lowered and a concrete backend has passed Executor::Prepare.
  bool Prepare(const AuralisPackageIndex &package,
               const RVCModelPlan &modelPlan,
               RVCExecutionResources *resources,
               std::string *error) const;

  bool Prepare(const AuralisPackageIndex &package,
               const RVCModelPlan &modelPlan,
               const RVCExecutionPrepareOptions &options,
               RVCExecutionResources *resources,
               std::string *error) const;
};

} // namespace auralis
