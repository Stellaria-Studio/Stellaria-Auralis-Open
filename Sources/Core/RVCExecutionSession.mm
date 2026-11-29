#include "RVCExecutionSession.h"

#include "BasicX/BasicXAudioKernelQualification.h"
#include "BasicX/BasicXTensorSession.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <memory>
#include <sstream>
#include <utility>

namespace auralis {
namespace {

namespace basicx = Stellaria::BasicX;

bool SetError(std::string* error, std::string message) {
  if (error)
    *error = std::move(message);
  return false;
}

std::string CanonicalFamily(std::string_view value) {
  std::string result;
  result.reserve(value.size());
  for (const unsigned char character : value) {
    if (std::isalnum(character))
      result.push_back(static_cast<char>(std::tolower(character)));
  }
  return result;
}

bool IsRelativeSelfAttention(std::string_view family) {
  return CanonicalFamily(family) == "relativeselfattention";
}

bool IsNSFSource(std::string_view family) {
  return CanonicalFamily(family) == "nsfsource";
}

basicx::TensorBackendPreference ConvertBackend(
    RVCExecutionBackendPreference preference) {
  switch (preference) {
  case RVCExecutionBackendPreference::Auto:
    return basicx::TensorBackendPreference::Auto;
  case RVCExecutionBackendPreference::SP12:
    return basicx::TensorBackendPreference::SP12;
  case RVCExecutionBackendPreference::SP4:
    return basicx::TensorBackendPreference::SP4;
  case RVCExecutionBackendPreference::MPSGraph:
    return basicx::TensorBackendPreference::MPSGraph;
  }
  return basicx::TensorBackendPreference::Auto;
}

basicx::TensorResourceKind ConvertResourceKind(
    RVCPreparedResourceKind kind) {
  switch (kind) {
  case RVCPreparedResourceKind::ModelInput:
    return basicx::TensorResourceKind::Input;
  case RVCPreparedResourceKind::ModelOutput:
    return basicx::TensorResourceKind::Output;
  case RVCPreparedResourceKind::Activation:
    return basicx::TensorResourceKind::Activation;
  case RVCPreparedResourceKind::Weight:
    return basicx::TensorResourceKind::Weight;
  }
  return basicx::TensorResourceKind::Activation;
}

// RVC importers retain the source framework's attribute spellings. Normalize
// only the two known ABI differences before handing the graph to the generic
// BasicX tensor session.
void NormalizeRuntimeAttributes(
    spx::CompileRequest* request,
    RVCExecutionSessionCoverage* coverage) {
  if (!request || !coverage)
    return;
  for (spx::CompileTask& task : request->tasks) {
    const std::string family = CanonicalFamily(task.opFamily);
    if (family == "pad" || family == "padding") {
      for (spx::OpAttribute& attribute : task.attributes) {
        if (attribute.name != "padding" ||
            attribute.kind != spx::AttributeValueKind::IntegerList ||
            attribute.integerList.empty() ||
            (attribute.integerList.size() & 1u) != 0u) {
          continue;
        }
        const size_t rank = attribute.integerList.size() / 2u;
        std::vector<int64_t> pads(attribute.integerList.size());
        for (size_t axis = 0; axis < rank; ++axis) {
          pads[axis] = attribute.integerList[axis * 2u];
          pads[rank + axis] = attribute.integerList[axis * 2u + 1u];
        }
        attribute.name = "pads";
        attribute.integerList = std::move(pads);
        ++coverage->normalizedPadNodeCount;
        break;
      }
    } else if (family == "flip") {
      for (spx::OpAttribute& attribute : task.attributes) {
        if (attribute.name != "axis" ||
            attribute.kind != spx::AttributeValueKind::Integer) {
          continue;
        }
        const int64_t axis = attribute.integerValue;
        attribute.name = "axes";
        attribute.kind = spx::AttributeValueKind::IntegerList;
        attribute.integerList = {axis};
        ++coverage->normalizedFlipNodeCount;
        break;
      }
    }
  }
}

int64_t IntegerAttribute(const spx::CompileTask& task,
                         std::string_view name,
                         int64_t fallback) {
  for (const spx::OpAttribute& attribute : task.attributes) {
    if (attribute.name == name &&
        attribute.kind == spx::AttributeValueKind::Integer) {
      return attribute.integerValue;
    }
  }
  return fallback;
}

void SetIntegerAttribute(spx::CompileTask* task,
                         std::string name,
                         int64_t value) {
  if (!task)
    return;
  for (spx::OpAttribute& attribute : task->attributes) {
    if (attribute.name != name)
      continue;
    attribute.kind = spx::AttributeValueKind::Integer;
    attribute.integerValue = value;
    attribute.integerList.clear();
    attribute.floatList.clear();
    attribute.stringValue.clear();
    return;
  }
  spx::OpAttribute attribute;
  attribute.name = std::move(name);
  attribute.kind = spx::AttributeValueKind::Integer;
  attribute.integerValue = value;
  task->attributes.push_back(std::move(attribute));
}

std::string ConvQualificationKey(
    const ::basicx::SPXAudioKernelQualificationConfig& config) {
  std::ostringstream stream;
  stream << config.inputChannels << ':' << config.outputChannels << ':'
         << config.inputFrames << ':' << config.outputFrames << ':'
         << config.kernelSize << ':' << config.stride << ':'
         << config.dilation << ':' << config.paddingLeft << ':'
         << config.groups;
  return stream.str();
}

// Auralis supplies BasicX with the actual RVC shape fleet. BasicX owns the
// device/OS-specific measurement cache and the admission result. This runs on
// model preparation, never on a Core Audio callback; duplicate shapes reuse
// one result and subsequent launches load the per-device cache.
void QualifyConvKernelFleet(
    spx::CompileRequest* request,
    RVCExecutionSessionCoverage* coverage) {
  if (!request || !coverage)
    return;
#if !defined(__APPLE__)
  // BasicX's measured Conv1D tile qualification currently targets Metal.
  // CUDA Target Packs already encode the audited realization selected by
  // StSL, so Windows keeps the direct contract without linking Apple-only
  // qualification code.
  for (const spx::CompileTask &task : request->tasks) {
    if (CanonicalFamily(task.opFamily) == "conv1d")
      ++coverage->convDirectNodeCount;
  }
  return;
#else
  std::map<std::string, ::basicx::SPXAudioKernelQualificationReport> results;
  for (spx::CompileTask& task : request->tasks) {
    if (CanonicalFamily(task.opFamily) != "conv1d" ||
        task.inputs.size() < 2u || task.outputs.empty()) {
      continue;
    }
    const spx::ResourceRef& source = task.inputs[0];
    const spx::ResourceRef& weight = task.inputs[1];
    const spx::ResourceRef& output = task.outputs[0];
    if (source.shape.size() != 3u || weight.shape.size() != 3u ||
        output.shape.size() != 3u || source.shape[0] != 1 ||
        output.shape[0] != 1 || source.shape[1] <= 0 ||
        source.shape[2] <= 0 || weight.shape[0] <= 0 ||
        weight.shape[1] <= 0 || weight.shape[2] <= 0 ||
        output.shape[1] <= 0 || output.shape[2] <= 0) {
      ++coverage->convDirectNodeCount;
      continue;
    }
    const int64_t stride =
        std::max<int64_t>(1, IntegerAttribute(task, "stride", 1));
    const int64_t dilation =
        std::max<int64_t>(1, IntegerAttribute(task, "dilation", 1));
    const int64_t groups =
        std::max<int64_t>(1, IntegerAttribute(task, "groups", 1));
    const int64_t symmetricPadding =
        IntegerAttribute(task, "padding", 0);
    const int64_t paddingLeft = std::max<int64_t>(
        0, IntegerAttribute(task, "padding_left", symmetricPadding));
    if (source.shape[1] % groups != 0 ||
        output.shape[1] % groups != 0 ||
        weight.shape[1] != source.shape[1] / groups) {
      ++coverage->convDirectNodeCount;
      continue;
    }
    ::basicx::SPXAudioKernelQualificationConfig config;
    config.inputChannels = static_cast<uint32_t>(source.shape[1]);
    config.outputChannels = static_cast<uint32_t>(output.shape[1]);
    config.inputFrames = static_cast<uint32_t>(source.shape[2]);
    config.outputFrames = static_cast<uint32_t>(output.shape[2]);
    config.kernelSize = static_cast<uint32_t>(weight.shape[2]);
    config.stride = static_cast<uint32_t>(stride);
    config.dilation = static_cast<uint32_t>(dilation);
    config.paddingLeft = static_cast<int32_t>(paddingLeft);
    config.groups = static_cast<uint32_t>(groups);
    config.warmupCount = 7u;
    config.sampleCount = 15u;
    // Keep marginal, thermally sensitive wins out of a realtime product.
    config.singleKernelSpeedupGate = 1.10f;
    const std::string key = ConvQualificationKey(config);
    auto found = results.find(key);
    if (found == results.end()) {
      ::basicx::SPXAudioKernelQualificationReport report;
      if (!::basicx::RunSPXAudioKernelQualification(config, &report) ||
          !report.valid) {
        ++coverage->convDirectNodeCount;
        continue;
      }
      found = results.emplace(key, std::move(report)).first;
      ++coverage->convQualificationShapeCount;
    }
    const uint32_t tile = found->second.registeredOutputChannelTile;
    if (tile >= 4u) {
      SetIntegerAttribute(&task, "spx_output_channel_tile", 4);
      ++coverage->convOutputChannel4NodeCount;
    } else if (tile == 2u) {
      SetIntegerAttribute(&task, "spx_output_channel_tile", 2);
      ++coverage->convOutputChannel2NodeCount;
    } else {
      ++coverage->convDirectNodeCount;
    }
  }
#endif
}

class RVCRoutePolicy final : public basicx::TensorRoutePolicy {
public:
  bool Choose(const spx::CompileTask& task,
              const basicx::TensorRouteContext& context,
              basicx::TensorRouteChoice* choice,
              std::string* error) const override {
    if (!choice)
      return SetError(error, "RVC route destination is null");
    if (IsNSFSource(task.opFamily)) {
      choice->requested = spx::QuantBackendKind::SpxNative;
      choice->execution = spx::QuantBackendKind::SpxNative;
      choice->fallback = spx::QuantBackendKind::MPSGraphBaseline;
      choice->correctnessForced = 1u;
      choice->diagnostic =
          "RVC NSFSource correctness route uses native Metal";
      return true;
    }
    if (context.preference == basicx::TensorBackendPreference::MPSGraph &&
        task.analysisHints.modelKey == "auralis.rvc") {
      choice->requested = spx::QuantBackendKind::SpxNative;
      choice->execution = spx::QuantBackendKind::SpxNative;
      choice->fallback = spx::QuantBackendKind::MPSGraphBaseline;
      choice->correctnessForced = 1u;
      choice->diagnostic =
          "RVC MPSGraph whole-graph baseline failed deterministic audio "
          "parity; BasicX keeps the numerically qualified native SPX route "
          "and retains MPSGraph only as a per-operator fallback";
      return true;
    }
    return m_default.Choose(task, context, choice, error);
  }

private:
  basicx::DefaultTensorRoutePolicy m_default;
};

bool BuildTensorPackage(const RVCCompositeLoweringResult& lowered,
                        bool enableDeviceConvQualification,
                        basicx::TensorSessionPackage* package,
                        RVCExecutionSessionCoverage* coverage,
                        std::string* error) {
  if (!package || !coverage)
    return SetError(error, "RVC tensor package destination is null");
  *package = {};
  if (lowered.compileRequest.tasks.empty() || lowered.resources.empty() ||
      lowered.graph.abi.version != spx::kSPXIRVersion ||
      lowered.graph.ops.size() != lowered.compileRequest.tasks.size() ||
      !lowered.coverage.sourceBindingsValidated ||
      !lowered.coverage.staticWeightsMaterialized ||
      !lowered.coverage.dependenciesRewritten ||
      !lowered.coverage.graphCompiledAndValidated ||
      lowered.coverage.executionReady) {
    return SetError(error,
                    "RVC composite lowering result is not validated");
  }

  package->compileRequest = lowered.compileRequest;
  NormalizeRuntimeAttributes(&package->compileRequest, coverage);
  if (enableDeviceConvQualification)
    QualifyConvKernelFleet(&package->compileRequest, coverage);
  package->resources.reserve(lowered.resources.size());
  for (const RVCPreparedResource& source : lowered.resources) {
    basicx::TensorResourceDescriptor resource;
    resource.bindlessIndex = source.bindlessIndex;
    resource.kind = ConvertResourceKind(source.kind);
    resource.semantic = source.semantic;
    resource.name = source.name;
    resource.dataType = source.dataType;
    resource.layout = source.layout;
    resource.shape = source.shape;
    resource.byteStrides = source.byteStrides;
    resource.byteSize = source.byteSize;
    resource.persistent = source.persistent;
    resource.initialData = source.initialData;
    package->resources.push_back(std::move(resource));
  }
  package->persistentByteCount = lowered.persistentWeightBytes;
  package->validatedGraph =
      spx::Compiler{}.Compile(package->compileRequest);
  if (package->validatedGraph.abi.version != spx::kSPXIRVersion ||
      package->validatedGraph.ops.size() !=
          package->compileRequest.tasks.size()) {
    return SetError(error,
                    "SPX compiler rejected normalized RVC attributes");
  }
  package->validated = 1u;
  return true;
}

void CopyCoverage(const basicx::TensorSessionCoverage& source,
                  RVCExecutionSessionCoverage* destination) {
  if (!destination)
    return;
  const uint32_t normalizedPad = destination->normalizedPadNodeCount;
  const uint32_t normalizedFlip = destination->normalizedFlipNodeCount;
  const uint32_t convQualificationShapes =
      destination->convQualificationShapeCount;
  const uint32_t convDirect = destination->convDirectNodeCount;
  const uint32_t convOutputChannel2 =
      destination->convOutputChannel2NodeCount;
  const uint32_t convOutputChannel4 =
      destination->convOutputChannel4NodeCount;
  *destination = {};
  destination->normalizedPadNodeCount = normalizedPad;
  destination->normalizedFlipNodeCount = normalizedFlip;
  destination->convQualificationShapeCount =
      convQualificationShapes;
  destination->convDirectNodeCount = convDirect;
  destination->convOutputChannel2NodeCount =
      convOutputChannel2;
  destination->convOutputChannel4NodeCount =
      convOutputChannel4;
  destination->resourceCount = source.resourceCount;
  destination->allocatedBufferCount = source.allocatedBufferCount;
  destination->tensorBindingCount = source.tensorBindingCount;
  destination->persistentWeightCount = source.persistentWeightCount;
  destination->allocatedBufferBytes = source.allocatedBufferBytes;
  destination->uploadedPersistentWeightBytes =
      source.uploadedPersistentWeightBytes;
  destination->totalNodeCount = source.totalNodeCount;
  destination->requestedSP12NodeCount = source.requestedSP12NodeCount;
  destination->nativePrimaryNodeCount = source.nativePrimaryNodeCount;
  destination->mpsGraphPrimaryNodeCount = source.mpsGraphPrimaryNodeCount;
  destination->sp4PrimaryNodeCount = source.sp4PrimaryNodeCount;
  destination->nativeFallbackNodeCount = source.nativeFallbackNodeCount;
  destination->mpsGraphFallbackNodeCount =
      source.mpsGraphFallbackNodeCount;
  destination->nativeCapabilityProbeAttempted =
      source.nativeCapabilityProbeAttempted;
  destination->nativeCapabilityProbeRejectedNodeCount =
      source.nativeCapabilityProbeRejectedNodeCount;
  destination->fusedAddTanhSigmoidNodeCount =
      source.fusedAddTanhSigmoidNodeCount;
  destination->metalDeviceReady = source.metalDeviceReady;
  destination->resourcesValidated = source.resourcesValidated;
  destination->graphCompiled = source.graphCompiled;
  destination->schedulerPlanBuilt = source.schedulerPlanBuilt;
  destination->buffersAllocated = source.buffersAllocated;
  destination->persistentWeightsUploaded =
      source.persistentWeightsUploaded;
  destination->allTensorBindingsCreated =
      source.allTensorBindingsCreated;
  destination->allPrimaryBackendsRegistered =
      source.allPrimaryBackendsRegistered;
  destination->backendPrepareAttempted = source.backendPrepareAttempted;
  destination->backendPrepared = source.backendPrepared;
  destination->executionReady = source.executionReady;
  destination->compilerDiagnostic = source.compilerDiagnostic;
  destination->schedulerDiagnostic = source.schedulerDiagnostic;
  destination->executorDiagnostic = source.executorDiagnostic;
  destination->backendDiagnostics.reserve(
      source.backendDiagnostics.size());
  for (const basicx::TensorBackendPrepareDiagnostic& input :
       source.backendDiagnostics) {
    RVCExecutionBackendPrepareDiagnostic output;
    output.backend = input.backend;
    output.primaryNodeCount = input.primaryNodeCount;
    output.fallbackNodeCount = input.fallbackNodeCount;
    output.runtimeAvailable = input.runtimeAvailable;
    output.prepareAttempted = input.prepareAttempted;
    output.prepared = input.prepared;
    output.summary = input.summary;
    destination->backendDiagnostics.push_back(std::move(output));
  }
}

RVCExecutionSessionExecuteReport ConvertReport(
    basicx::TensorExecutionReport source) {
  RVCExecutionSessionExecuteReport destination;
  destination.status = source.status;
  destination.totalNodeCount = source.totalNodeCount;
  destination.completedNodeCount = source.completedNodeCount;
  destination.scheduledNodeCount = source.scheduledNodeCount;
  destination.fallbackNodeCount = source.fallbackNodeCount;
  destination.totalWaveCount = source.totalWaveCount;
  destination.completedWaveCount = source.completedWaveCount;
  destination.maximumConcurrentWidth = source.maximumConcurrentWidth;
  destination.failedNodeIndex = source.failedNodeIndex;
  destination.failedOpIndex = source.failedOpIndex;
  destination.waitedForCompletion = source.waitedForCompletion;
  destination.streamId = source.streamId;
  destination.sequence = source.sequence;
  destination.enqueueMonotonicNs = source.enqueueMonotonicNs;
  destination.workerStartMonotonicNs = source.workerStartMonotonicNs;
  destination.executionEndMonotonicNs = source.executionEndMonotonicNs;
  destination.queueWaitMs = source.queueWaitMs;
  destination.executionMs = source.executionMs;
  destination.endToEndMs = source.endToEndMs;
  destination.admissionDisposition = source.admissionDisposition;
  destination.admissionRetryCount = source.admissionRetryCount;
  destination.admittedPlanCount = source.admittedPlanCount;
  destination.deadlineMissPlanCount = source.deadlineMissPlanCount;
  destination.admittedWaveCount = source.admittedWaveCount;
  destination.deadlineMissWaveCount = source.deadlineMissWaveCount;
  destination.xrunDelta = source.xrunDelta;
  destination.xrunRisk = source.xrunRisk;
  destination.feedbackSampleCount = source.feedbackSampleCount;
  destination.feedbackDroppedSampleCount =
      source.feedbackDroppedSampleCount;
  destination.schedulerFeedbackApplied =
      source.schedulerFeedbackApplied;
  destination.schedulerDeadlineRiskNodeCount =
      source.schedulerDeadlineRiskNodeCount;
  destination.schedulerPredictedCriticalPathMs =
      source.schedulerPredictedCriticalPathMs;
  destination.usedUnifiedCommandBuffer =
      source.usedUnifiedCommandBuffer;
  destination.aggregateTimingOnly = source.aggregateTimingOnly;
  destination.encodedBackendSegmentCount =
      source.encodedBackendSegmentCount;
  destination.callerPlanCommitCount = source.callerPlanCommitCount;
  destination.commandBufferRolloverObserved =
      source.commandBufferRolloverObserved;
  destination.gpuTimestampValid = source.gpuTimestampValid;
  destination.recoveryBarrierCommitCount =
      source.recoveryBarrierCommitCount;
  destination.recoveryBarrierWaitCount =
      source.recoveryBarrierWaitCount;
  destination.recoveryQuiescenceConfirmed =
      source.recoveryQuiescenceConfirmed;
  destination.cpuEncodeMs = source.cpuEncodeMs;
  destination.gpuExecutionMs = source.gpuExecutionMs;
  destination.failedNodeName = std::move(source.failedNodeName);
  destination.failedOpFamily = std::move(source.failedOpFamily);
  destination.diagnosticSummary = std::move(source.diagnosticSummary);
  return destination;
}

} // namespace

struct RVCExecutionSession::Impl {
  explicit Impl(const basicx::BasicXDeviceContext &context)
      : tensorSession(context) {}
  Impl(void* device, void* commandQueue)
      : tensorSession(device, commandQueue) {}

  basicx::BasicXTensorSession tensorSession;
  RVCExecutionSessionCoverage coverage;
  std::vector<RVCExecutionNodeRoute> routes;
};

RVCExecutionSession::RVCExecutionSession(
    const basicx::BasicXDeviceContext &deviceContext)
    : m_impl(std::make_shared<Impl>(deviceContext)) {}

RVCExecutionSession::RVCExecutionSession(void* metalDevice,
                                         void* metalCommandQueue)
    : m_impl(std::make_shared<Impl>(metalDevice, metalCommandQueue)) {}

RVCExecutionSession::~RVCExecutionSession() = default;

bool RVCExecutionSession::Prepare(
    const RVCCompositeLoweringResult& lowered,
    const RVCExecutionSessionPrepareOptions& options,
    std::string* error) {
  if (!m_impl)
    return SetError(error, "RVC execution session is unavailable");
  m_impl->coverage = {};
  m_impl->routes.clear();

  basicx::TensorSessionPackage package;
  if (!BuildTensorPackage(
          lowered, options.enableDeviceConvQualification != 0u,
          &package, &m_impl->coverage, error))
    return false;
  package.kernelArtifacts = options.kernelArtifacts;

  const RVCRoutePolicy routePolicy;
  basicx::TensorSessionPrepareOptions tensorOptions;
  tensorOptions.backend = ConvertBackend(options.backend);
  tensorOptions.frameBudgetMs = options.frameBudgetMs;
  tensorOptions.schedulerWorkingSetLimitBytes =
      options.schedulerWorkingSetLimitBytes;
  tensorOptions.maximumAllocatedBufferBytes =
      options.maximumAllocatedBufferBytes;
  tensorOptions.preferGraphCapture = options.preferGraphCapture;
  tensorOptions.runtimeFeedbackWindowCapacity =
      options.runtimeFeedbackWindowCapacity;
  tensorOptions.runtimeFeedbackRefreshInterval =
      options.runtimeFeedbackRefreshInterval;
  tensorOptions.runtimeAdmissionMaximumTrackedKeys =
      options.runtimeAdmissionMaximumTrackedKeys;
  tensorOptions.runtimeAdmissionController =
      options.runtimeAdmissionController;
  tensorOptions.sp4ExecutionBackend = options.sp4ExecutionBackend;
  tensorOptions.sp4AssetProfile = options.sp4AssetProfile;
  tensorOptions.routePolicy = &routePolicy;
#if defined(__APPLE__)
  // Canonical Metal artifacts own their typed execution contract. Let BasicX
  // validate and route them strictly; the legacy policy carries a framework
  // fallback that ABI 6 correctly forbids. Keep old/no-contract paths intact.
  if (!options.kernelArtifacts.empty() &&
      (options.backend == RVCExecutionBackendPreference::Auto ||
       options.backend == RVCExecutionBackendPreference::SP12) &&
      std::all_of(options.kernelArtifacts.begin(), options.kernelArtifacts.end(),
          [](const auto& artifact) {
            if constexpr (requires { artifact.executionContractJson; })
              return !artifact.executionContractJson.empty();
            return false;
          })) {
    tensorOptions.routePolicy = nullptr;
  }
#endif

  bool prepared = false;
  if (options.kernelArtifacts.empty()) {
    prepared = m_impl->tensorSession.Prepare(package, tensorOptions, error);
  } else {
    basicx::TensorSessionPrepareOptionsV6 nativeOptions;
    nativeOptions.base.base = std::move(tensorOptions);
    nativeOptions.requireDeviceNativeExecution = 1u;
    nativeOptions.forbidRuntimeFallback = 1u;
    nativeOptions.requireArtifactIdentity = 1u;
    prepared = m_impl->tensorSession.Prepare(package, nativeOptions, error);
  }
  CopyCoverage(m_impl->tensorSession.Coverage(), &m_impl->coverage);
  m_impl->routes.reserve(m_impl->tensorSession.Routes().size());
  for (const basicx::TensorNodeRoute& input :
       m_impl->tensorSession.Routes()) {
    RVCExecutionNodeRoute output;
    output.nodeIndex = input.nodeIndex;
    output.opIndex = input.opIndex;
    output.name = input.name;
    output.opFamily = input.opFamily;
    output.requestedBackend = input.requestedBackend;
    output.executionBackend = input.executionBackend;
    output.fallbackBackend = input.fallbackBackend;
    output.backendProfile = input.backendProfile;
    output.correctnessForced = input.correctnessForced;
    output.routingDiagnostic = input.routingDiagnostic;
    if (IsRelativeSelfAttention(input.opFamily) &&
        input.executionBackend ==
            spx::QuantBackendKind::MPSGraphBaseline) {
      ++m_impl->coverage.attentionMPSGraphNodeCount;
    }
    if (IsNSFSource(input.opFamily) &&
        input.executionBackend == spx::QuantBackendKind::SpxNative) {
      ++m_impl->coverage.nsfNativeNodeCount;
    }
    m_impl->routes.push_back(std::move(output));
  }
  return prepared;
}

void RVCExecutionSession::Reset() {
  if (!m_impl)
    return;
  m_impl->tensorSession.Reset();
  m_impl->coverage = {};
  m_impl->routes.clear();
}

bool RVCExecutionSession::IsExecutionReady() const noexcept {
  return m_impl && m_impl->tensorSession.IsExecutionReady();
}

const RVCExecutionSessionCoverage&
RVCExecutionSession::Coverage() const noexcept {
  static const RVCExecutionSessionCoverage empty;
  return m_impl ? m_impl->coverage : empty;
}

const std::vector<RVCExecutionNodeRoute>&
RVCExecutionSession::Routes() const noexcept {
  static const std::vector<RVCExecutionNodeRoute> empty;
  return m_impl ? m_impl->routes : empty;
}

const spx::GraphIR& RVCExecutionSession::Graph() const noexcept {
  static const spx::GraphIR empty;
  return m_impl ? m_impl->tensorSession.Graph() : empty;
}

const spx::ExecutablePlan& RVCExecutionSession::Plan() const noexcept {
  static const spx::ExecutablePlan empty;
  return m_impl ? m_impl->tensorSession.Plan() : empty;
}

const std::vector<spx::TensorBinding>&
RVCExecutionSession::TensorBindings() const noexcept {
  static const std::vector<spx::TensorBinding> empty;
  return m_impl ? m_impl->tensorSession.TensorBindings() : empty;
}

uint64_t RVCExecutionSession::NativeResource(
    std::string_view semantic) const noexcept {
  return m_impl ? m_impl->tensorSession.NativeResource(semantic) : 0u;
}

uint64_t RVCExecutionSession::ResourceByteSize(
    std::string_view semantic) const noexcept {
  return m_impl ? m_impl->tensorSession.ResourceByteSize(semantic) : 0u;
}

bool RVCExecutionSession::WriteResource(std::string_view semantic,
                                        const void* bytes,
                                        uint64_t byteSize,
                                        std::string* error) {
  return m_impl
             ? m_impl->tensorSession.Write(semantic, bytes, byteSize, error)
             : SetError(error, "RVC execution session is unavailable");
}

bool RVCExecutionSession::Execute(
    RVCExecutionSessionExecuteReport* report, std::string* error,
    uint64_t streamId, uint64_t sequence) {
  if (!report)
    return SetError(error, "RVC execution report pointer is null");
  basicx::TensorExecutionReport tensorReport;
  const bool succeeded =
      m_impl &&
      m_impl->tensorSession.Execute(&tensorReport, error, streamId, sequence);
  if (!m_impl) {
    tensorReport.status = spx::ExecutionStatus::Failed;
    tensorReport.streamId = streamId;
    tensorReport.sequence = sequence;
    tensorReport.diagnosticSummary =
        "RVC execution session is unavailable";
    SetError(error, tensorReport.diagnosticSummary);
  }
  *report = ConvertReport(std::move(tensorReport));
  return succeeded;
}

bool RVCExecutionSession::Execute(
    RVCExecutionSessionExecuteReport *report, std::string *error,
    uint64_t streamId, uint64_t sequence,
    const RVCExecutionSessionSubmissionTiming &timing) {
  if (!report)
    return SetError(error, "RVC execution report pointer is null");
  basicx::TensorExecutionReport tensorReport;
  basicx::TensorSubmissionTiming tensorTiming;
  tensorTiming.enqueueMonotonicNs = timing.enqueueMonotonicNs;
  tensorTiming.deadlineMonotonicNs = timing.deadlineMonotonicNs;
  tensorTiming.xrunDelta = timing.xrunDelta;
  const bool succeeded =
      m_impl && m_impl->tensorSession.Execute(
                    &tensorReport, error, streamId, sequence, tensorTiming);
  if (!m_impl) {
    tensorReport.status = spx::ExecutionStatus::Failed;
    tensorReport.streamId = streamId;
    tensorReport.sequence = sequence;
    tensorReport.enqueueMonotonicNs = timing.enqueueMonotonicNs;
    tensorReport.xrunDelta = timing.xrunDelta;
    tensorReport.diagnosticSummary =
        "RVC execution session is unavailable";
    SetError(error, tensorReport.diagnosticSummary);
  }
  *report = ConvertReport(std::move(tensorReport));
  return succeeded;
}

bool RVCExecutionSession::ExecuteProfiled(
    RVCExecutionSessionExecuteReport *report,
    basicx::TensorLayerProfile *profile, std::string *error,
    uint64_t streamId, uint64_t sequence) {
  if (!report || !profile) {
    return SetError(
        error,
        "profiled RVC execution requires execution and layer reports");
  }
  basicx::TensorExecutionReport tensorReport;
  const bool succeeded =
      m_impl &&
      m_impl->tensorSession.ExecuteProfiled(
          &tensorReport, profile, error, streamId, sequence);
  if (!m_impl) {
    *profile = {};
    profile->requested = 1u;
    profile->diagnosticSummary =
        "RVC execution session is unavailable";
    tensorReport.status = spx::ExecutionStatus::Failed;
    tensorReport.streamId = streamId;
    tensorReport.sequence = sequence;
    tensorReport.diagnosticSummary =
        profile->diagnosticSummary;
    SetError(error, tensorReport.diagnosticSummary);
  }
  *report = ConvertReport(std::move(tensorReport));
  return succeeded;
}

bool RVCExecutionSession::SubmitSerialWorkerExecution(
    uint64_t streamId, uint64_t sequence,
    RVCExecutionSessionCompletion completion, std::string* error) {
  return SubmitSerialWorkerExecution(
      streamId, sequence, RVCExecutionSessionSubmissionTiming{},
      std::move(completion), error);
}

bool RVCExecutionSession::SubmitSerialWorkerExecution(
    uint64_t streamId, uint64_t sequence,
    const RVCExecutionSessionSubmissionTiming& timing,
    RVCExecutionSessionCompletion completion, std::string* error) {
  if (!m_impl)
    return SetError(error, "RVC execution session is unavailable");
  if (!completion)
    return SetError(error, "RVC serial execution completion is empty");
  basicx::TensorSubmissionTiming tensorTiming;
  tensorTiming.enqueueMonotonicNs = timing.enqueueMonotonicNs;
  tensorTiming.deadlineMonotonicNs = timing.deadlineMonotonicNs;
  tensorTiming.xrunDelta = timing.xrunDelta;
  return m_impl->tensorSession.Submit(
      streamId, sequence, tensorTiming,
      [completion = std::move(completion)](
          basicx::TensorExecutionReport report) mutable {
        RVCExecutionSessionExecuteReport converted;
        try {
          converted = ConvertReport(std::move(report));
        } catch (...) {
          // Conversion allocation failure must not turn an accepted BasicX
          // submission into a missing product callback.
          converted.status = spx::ExecutionStatus::Failed;
        }
        completion(std::move(converted));
      },
      error);
}

RVCExecutionSessionRuntimeFeedbackSnapshot
RVCExecutionSession::SnapshotRuntimeFeedback() const {
  RVCExecutionSessionRuntimeFeedbackSnapshot destination;
  if (!m_impl)
    return destination;
  basicx::TensorRuntimeFeedbackSnapshot source =
      m_impl->tensorSession.SnapshotRuntimeFeedback();
  destination.sampleCount = source.sampleCount;
  destination.droppedSampleCount = source.droppedSampleCount;
  destination.completedExecutionCount = source.completedExecutionCount;
  destination.schedulerRefreshCount = source.schedulerRefreshCount;
  destination.schedulerDeadlineRiskNodeCount =
      source.schedulerDeadlineRiskNodeCount;
  destination.schedulerPredictedCriticalPathMs =
      source.schedulerPredictedCriticalPathMs;
  destination.tasks = std::move(source.tasks);
  return destination;
}

bool RVCExecutionSession::ReadResource(
    std::string_view semantic, uint64_t sourceByteOffset,
    void* destination, uint64_t destinationByteCapacity,
    uint64_t byteSize, std::string* error) const {
  return m_impl
             ? m_impl->tensorSession.Read(
                   semantic, sourceByteOffset, destination,
                   destinationByteCapacity, byteSize, error)
             : SetError(error, "RVC execution session is unavailable");
}

const char* ToString(RVCExecutionBackendPreference preference) {
  switch (preference) {
  case RVCExecutionBackendPreference::Auto:
    return "Auto";
  case RVCExecutionBackendPreference::SP12:
    return "SP12";
  case RVCExecutionBackendPreference::SP4:
    return "SP4";
  case RVCExecutionBackendPreference::MPSGraph:
    return "MPSGraph";
  }
  return "Unknown";
}

} // namespace auralis
