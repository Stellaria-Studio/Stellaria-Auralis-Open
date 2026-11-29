#include "RVCNativeTaskPackage.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <set>
#include <utility>

namespace auralis {
namespace {

bool Fail(std::string *error, std::string message) {
  if (error) *error = std::move(message);
  return false;
}

std::string CanonicalFamily(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char c) {
                   return static_cast<char>(std::tolower(c));
                 });
  return value;
}

Stellaria::BasicX::TensorResourceKind ConvertKind(
    RVCPreparedResourceKind kind) {
  using Stellaria::BasicX::TensorResourceKind;
  switch (kind) {
  case RVCPreparedResourceKind::ModelInput: return TensorResourceKind::Input;
  case RVCPreparedResourceKind::ModelOutput: return TensorResourceKind::Output;
  case RVCPreparedResourceKind::Activation:
    return TensorResourceKind::Activation;
  case RVCPreparedResourceKind::Weight: return TensorResourceKind::Weight;
  }
  return TensorResourceKind::Activation;
}

void NormalizeRuntimeAttributes(spx::CompileRequest *request) {
  if (!request) return;
  for (spx::CompileTask &task : request->tasks) {
    const std::string family = CanonicalFamily(task.opFamily);
    if (family == "pad" || family == "padding") {
      for (spx::OpAttribute &attribute : task.attributes) {
        if (attribute.name != "padding" ||
            attribute.kind != spx::AttributeValueKind::IntegerList ||
            attribute.integerList.empty() ||
            (attribute.integerList.size() & 1u) != 0u) {
          continue;
        }
        const size_t rank = attribute.integerList.size() / 2u;
        std::vector<int64_t> pads(attribute.integerList.size());
        for (size_t axis = 0u; axis < rank; ++axis) {
          pads[axis] = attribute.integerList[axis * 2u];
          pads[rank + axis] = attribute.integerList[axis * 2u + 1u];
        }
        attribute.name = "pads";
        attribute.integerList = std::move(pads);
        break;
      }
    } else if (family == "flip") {
      for (spx::OpAttribute &attribute : task.attributes) {
        if (attribute.name != "axis" ||
            attribute.kind != spx::AttributeValueKind::Integer) {
          continue;
        }
        attribute.name = "axes";
        attribute.kind = spx::AttributeValueKind::IntegerList;
        attribute.integerList = {attribute.integerValue};
        break;
      }
    }
  }
}

} // namespace

bool RVCNativeTaskPackageBuilder::Build(
    const RVCCompositeLoweringResult &lowered,
    const std::vector<Stellaria::BasicX::TensorKernelArtifact> &artifacts,
    Stellaria::BasicX::TensorSessionPackage *package,
    RVCNativeTaskPackageCoverage *coverage, std::string *error) const {
  if (!package || !coverage)
    return Fail(error, "RVC native task package destination is null");
  *package = {};
  *coverage = {};
  if (lowered.compileRequest.tasks.empty() || lowered.resources.empty() ||
      lowered.graph.abi.version != spx::kSPXIRVersion ||
      lowered.graph.ops.size() != lowered.compileRequest.tasks.size() ||
      !lowered.coverage.sourceBindingsValidated ||
      !lowered.coverage.staticWeightsMaterialized ||
      !lowered.coverage.dependenciesRewritten ||
      !lowered.coverage.graphCompiledAndValidated ||
      lowered.coverage.executionReady) {
    return Fail(error, "RVC lowering is not valid for a native task");
  }

  package->compileRequest = lowered.compileRequest;
  NormalizeRuntimeAttributes(&package->compileRequest);
  package->resources.reserve(lowered.resources.size());
  for (const RVCPreparedResource &source : lowered.resources) {
    Stellaria::BasicX::TensorResourceDescriptor destination;
    destination.bindlessIndex = source.bindlessIndex;
    destination.kind = ConvertKind(source.kind);
    destination.semantic = source.semantic;
    destination.name = source.name;
    destination.dataType = source.dataType;
    destination.layout = source.layout;
    destination.shape = source.shape;
    destination.byteStrides = source.byteStrides;
    destination.byteSize = source.byteSize;
    destination.persistent = source.persistent;
    destination.initialData = source.initialData;
    package->resources.push_back(std::move(destination));
  }
  package->persistentByteCount = lowered.persistentWeightBytes;
  package->validatedGraph = spx::Compiler{}.Compile(package->compileRequest);
  if (package->validatedGraph.abi.version != spx::kSPXIRVersion ||
      package->validatedGraph.ops.size() !=
          package->compileRequest.tasks.size()) {
    return Fail(error, "SPX rejected the normalized RVC native task graph");
  }
  package->kernelArtifacts = artifacts;
  package->validated = 1u;
  coverage->graphValidated = true;
  coverage->resourcesBound = true;
  coverage->totalNodeCount =
      static_cast<uint32_t>(package->validatedGraph.ops.size());

  std::set<std::string> required;
  std::map<std::string, std::string> displayNames;
  for (const spx::CompileTask &task : package->compileRequest.tasks) {
    const std::string canonical = CanonicalFamily(task.opFamily);
    required.insert(canonical);
    displayNames.try_emplace(canonical, task.opFamily);
  }
  std::map<std::string,
           const Stellaria::BasicX::TensorKernelArtifact *> realized;
  for (const auto &artifact : artifacts)
    realized.try_emplace(CanonicalFamily(artifact.opFamily), &artifact);

  coverage->uniqueOperatorFamilyCount =
      static_cast<uint32_t>(required.size());
  for (const std::string &family : required) {
    const auto artifact = realized.find(family);
    bool compatible = artifact != realized.end();
    if (compatible) {
      for (const spx::CompileTask &task : package->compileRequest.tasks) {
        if (CanonicalFamily(task.opFamily) != family) continue;
        if (!Stellaria::BasicX::TensorKernelArtifactSupportsTask(
                *artifact->second, task)) {
          compatible = false;
          coverage->incompatibleOperatorFamilies.push_back(
              displayNames[family]);
          break;
        }
      }
    }
    if (compatible)
      coverage->realizedOperatorFamilies.push_back(displayNames[family]);
    else
      coverage->missingOperatorFamilies.push_back(displayNames[family]);
  }
  coverage->realizedOperatorFamilyCount =
      static_cast<uint32_t>(coverage->realizedOperatorFamilies.size());
  coverage->fullyRealized = coverage->missingOperatorFamilies.empty();
  if (!coverage->fullyRealized) {
    std::string message = "RVC StSL target pack is missing operator families:";
    for (const std::string &family : coverage->missingOperatorFamilies)
      message += " " + family;
    return Fail(error, std::move(message));
  }
  return true;
}

} // namespace auralis
