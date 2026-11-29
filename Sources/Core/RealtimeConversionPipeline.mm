#include "RealtimeConversionPipeline.h"

#include "AudioDSP.h"

#if defined(__APPLE__)
#import <Metal/Metal.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <mutex>
#include <new>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

namespace auralis {
namespace {

constexpr uint64_t kHuBERTStreamId = 0x4155524842555254ull; // AURHBURT
constexpr uint64_t kPitchStreamId = 0x4155525049544348ull;  // AURPITCH
constexpr uint64_t kRVCStreamId = 0x4155525256433031ull;    // AURRVC01
constexpr uint64_t kRVCRecoveryStreamId =
    0x4155525256435231ull; // AURRVCR1
constexpr size_t kDownsampleFilterTaps = 31u;
constexpr size_t kDownsampleHistoryFrames = kDownsampleFilterTaps - 1u;
constexpr float kPosteriorNoiseAmplitude = 0.66666f;
constexpr float kNSFNoiseAmplitude = 0.003f;

bool SetError(std::string *error, std::string message) {
  if (error)
    *error = std::move(message);
  return false;
}

bool ContainsNonFinite(const void *bytes, uint64_t byteSize,
                       spx::TensorDataType dataType,
                       uint64_t *elementIndex = nullptr) noexcept {
  if (!bytes)
    return true;
  if (dataType == spx::TensorDataType::Float16) {
    if (byteSize % sizeof(uint16_t) != 0u)
      return true;
    const auto *values = static_cast<const uint16_t *>(bytes);
    const uint64_t count = byteSize / sizeof(uint16_t);
    for (uint64_t index = 0u; index < count; ++index) {
      if ((values[index] & 0x7c00u) == 0x7c00u) {
        if (elementIndex)
          *elementIndex = index;
        return true;
      }
    }
    return false;
  }
  if (dataType == spx::TensorDataType::Float32) {
    if (byteSize % sizeof(float) != 0u)
      return true;
    const auto *values = static_cast<const float *>(bytes);
    const uint64_t count = byteSize / sizeof(float);
    for (uint64_t index = 0u; index < count; ++index) {
      if (!std::isfinite(values[index])) {
        if (elementIndex)
          *elementIndex = index;
        return true;
      }
    }
  }
  return false;
}

uint64_t NowNanoseconds() noexcept {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

float ElapsedMilliseconds(uint64_t begin, uint64_t end) noexcept {
  if (end < begin)
    return 0.0f;
  return static_cast<float>(
      static_cast<double>(end - begin) / 1000000.0);
}

uint64_t SaturatingAdd(uint64_t lhs, uint64_t rhs) noexcept {
  return rhs > std::numeric_limits<uint64_t>::max() - lhs
             ? std::numeric_limits<uint64_t>::max()
             : lhs + rhs;
}

bool CheckedMultiply(uint64_t lhs, uint64_t rhs, uint64_t *result) {
  if (!result ||
      (lhs != 0u && rhs > std::numeric_limits<uint64_t>::max() / lhs)) {
    return false;
  }
  *result = lhs * rhs;
  return true;
}

uint32_t SampleRateHz(const std::string &sampleRate) {
  if (sampleRate == "32k")
    return 32000u;
  if (sampleRate == "40k")
    return 40000u;
  if (sampleRate == "48k")
    return 48000u;
  return 0u;
}

uint64_t DataTypeBytes(spx::TensorDataType dataType) {
  switch (dataType) {
  case spx::TensorDataType::Float16:
    return sizeof(uint16_t);
  case spx::TensorDataType::Float32:
    return sizeof(float);
  case spx::TensorDataType::Int64:
    return sizeof(int64_t);
  default:
    return 0u;
  }
}

bool ShapeByteSize(const std::vector<int64_t> &shape,
                   spx::TensorDataType dataType, uint64_t *byteSize) {
  uint64_t elements = 1u;
  for (const int64_t dimension : shape) {
    if (dimension <= 0 ||
        !CheckedMultiply(elements, static_cast<uint64_t>(dimension),
                         &elements)) {
      return false;
    }
  }
  return CheckedMultiply(elements, DataTypeBytes(dataType), byteSize);
}

bool ValidateResource(const RVCCompositeLoweringResult &lowered,
                      std::string_view semantic,
                      spx::TensorDataType dataType,
                      std::initializer_list<int64_t> shape,
                      uint64_t *byteSize, std::string *error) {
  const RVCPreparedResource *resource = lowered.FindResource(semantic);
  const std::vector<int64_t> expectedShape(shape);
  uint64_t expectedBytes = 0u;
  if (!resource || resource->kind == RVCPreparedResourceKind::Weight ||
      resource->persistent != 0u ||
      resource->dataType != dataType ||
      resource->layout != spx::TensorLayout::Contiguous ||
      resource->shape != expectedShape ||
      !ShapeByteSize(expectedShape, dataType, &expectedBytes) ||
      expectedBytes == 0u || resource->byteSize != expectedBytes ||
      !resource->initialData.empty()) {
    return SetError(error, std::string(semantic) +
                               " does not match the fixed realtime tensor "
                               "contract");
  }
  if (byteSize)
    *byteSize = expectedBytes;
  return true;
}

bool ParseContract(const RVCCompositeLoweringResult &lowered,
                   const RVCModelInfo &model,
                   const RVCRealtimeShapeSpec &realtimeShape,
                   RealtimeConversionTensorContract *contract,
                   std::string *error) {
  if (!contract)
    return SetError(error, "realtime tensor contract destination is null");
  *contract = {};
  if (!lowered.coverage.graphCompiledAndValidated ||
      !lowered.coverage.sourceBindingsValidated ||
      lowered.resources.empty()) {
    return SetError(error,
                    "RVC lowering is not a safely validated fixed graph");
  }
  if ((model.contentDimensions != 256u &&
       model.contentDimensions != 768u) ||
      model.config.size() != 18u) {
    return SetError(error, "RVC model metadata is not a v1/v2 fixed contract");
  }
  const uint32_t sampleRate = SampleRateHz(model.sampleRate);
  if (sampleRate == 0u || sampleRate % 100u != 0u) {
    return SetError(error, "RVC model sample rate is not 32/40/48 kHz");
  }
  const auto configInteger = [&](size_t index, uint32_t minimum,
                                 uint32_t maximum,
                                 uint32_t *destination) {
    if (!destination || index >= model.config.size() ||
        model.config[index].kind != RVCConfigValue::Kind::Integer ||
        model.config[index].integer < static_cast<int64_t>(minimum) ||
        model.config[index].integer > static_cast<int64_t>(maximum)) {
      return false;
    }
    *destination = static_cast<uint32_t>(model.config[index].integer);
    return true;
  };

  RealtimeConversionTensorContract parsed;
  parsed.sampleRateHz = sampleRate;
  parsed.hopLength = sampleRate / 100u;
  parsed.contentDimensions = model.contentDimensions;
  parsed.usesF0 = model.usesF0;
  if (!configInteger(2u, 2u, 8192u, &parsed.interChannels) ||
      !configInteger(15u, 1u, 1u << 20u, &parsed.speakerCount)) {
    return SetError(error, "RVC inter-channel/speaker metadata is invalid");
  }
  RVCRealtimeShape resolvedShape;
  if (!ResolveRVCRealtimeShape(
          realtimeShape, parsed.hopLength, &resolvedShape, error)) {
    return false;
  }
  if (realtimeShape.encoderFrames <
      realtimeShape.extraFrames + realtimeShape.blockFrames +
          realtimeShape.solaSearchFrames) {
    return SetError(error, "RVC realtime history decomposition is invalid");
  }
  parsed.contentFrames = resolvedShape.encoderFrames;
  parsed.retrievalBeginFrame = realtimeShape.extraFrames;
  parsed.retrievalFrameCount =
      realtimeShape.encoderFrames - realtimeShape.extraFrames;
  parsed.blockFrames100Hz = realtimeShape.blockFrames;
  parsed.crossfadeFrames100Hz =
      realtimeShape.encoderFrames - realtimeShape.extraFrames -
      realtimeShape.blockFrames - realtimeShape.solaSearchFrames;
  parsed.solaBufferFrames100Hz = realtimeShape.solaBufferFrames;
  parsed.solaSearchFrames100Hz = realtimeShape.solaSearchFrames;
  parsed.returnFrames = resolvedShape.returnFrames;
  parsed.synthesisFrames = resolvedShape.synthesisFrames;
  parsed.baseOutputSamples = resolvedShape.baseOutputSamples;
  parsed.outputSamples = resolvedShape.outputSamples;
  parsed.inputFrames48k = realtimeShape.blockFrames * 480u;
  parsed.analysisFrames16k = realtimeShape.blockFrames * 160u;
  parsed.historyFrames16k = realtimeShape.encoderFrames * 160u;
  parsed.outputCandidateFrames48k = resolvedShape.returnFrames * 480u;
  parsed.outputFrames48k = realtimeShape.blockFrames * 480u;

  const RVCPreparedResource *audio =
      lowered.FindResource("activation:audio");
  if (!audio || audio->shape.size() != 3u || audio->shape[0] != 1 ||
      audio->shape[1] != 1 || audio->shape[2] <= 0 ||
      audio->shape[2] % parsed.hopLength != 0) {
    return SetError(error,
                    "RVC decoder audio does not expose a fixed frame extent");
  }
  parsed.outputSamples = static_cast<uint32_t>(audio->shape[2]);
  const uint32_t loweredSynthesisFrames =
      parsed.outputSamples / parsed.hopLength;
  if (loweredSynthesisFrames == 0u ||
      loweredSynthesisFrames != parsed.synthesisFrames) {
    return SetError(error,
                    "RVC decoder synthesis specialization is out of bounds");
  }

  parsed.huBERTInputBytes =
      static_cast<uint64_t>(parsed.historyFrames16k) * sizeof(uint16_t);
  parsed.huBERTOutputBytes =
      static_cast<uint64_t>(parsed.contentFrames) *
      static_cast<uint64_t>(parsed.contentDimensions) * sizeof(uint16_t);
  if (!ValidateResource(
          lowered, "activation:phone", spx::TensorDataType::Float16,
          {1, static_cast<int64_t>(parsed.contentFrames),
           static_cast<int64_t>(parsed.contentDimensions)},
          &parsed.phoneBytes, error) ||
      !ValidateResource(lowered, "activation:length",
                        spx::TensorDataType::Int64, {1},
                        &parsed.lengthBytes, error) ||
      !ValidateResource(lowered, "activation:sid",
                        spx::TensorDataType::Int64, {1},
                        &parsed.speakerBytes, error) ||
      !ValidateResource(
          lowered, "activation:posterior_noise",
          spx::TensorDataType::Float16,
          {1, static_cast<int64_t>(parsed.interChannels),
           static_cast<int64_t>(resolvedShape.flowFrames)},
          &parsed.posteriorNoiseBytes, error) ||
      !ValidateResource(
          lowered, "activation:decoder.latent_tail",
          spx::TensorDataType::Float16,
          {1, static_cast<int64_t>(parsed.interChannels),
           static_cast<int64_t>(parsed.returnFrames)},
          nullptr, error) ||
      !ValidateResource(
          lowered, "activation:decoder.latent_resampled",
          spx::TensorDataType::Float16,
          {1, static_cast<int64_t>(parsed.interChannels),
           static_cast<int64_t>(parsed.synthesisFrames)},
          nullptr, error) ||
      !ValidateResource(
          lowered, "activation:audio", spx::TensorDataType::Float32,
          {1, 1, static_cast<int64_t>(parsed.outputSamples)},
          &parsed.audioBytes, error)) {
    return false;
  }
  if (parsed.phoneBytes != parsed.huBERTOutputBytes) {
    return SetError(error,
                    "HuBERT output and RVC phone resource byte sizes disagree");
  }

  if (parsed.usesF0) {
    if (!ValidateResource(
            lowered, "activation:pitch", spx::TensorDataType::Int64,
            {1, static_cast<int64_t>(parsed.contentFrames)},
            &parsed.pitchBytes, error) ||
        !ValidateResource(
            lowered, "activation:pitchf", spx::TensorDataType::Float32,
            {1, static_cast<int64_t>(parsed.contentFrames)},
            &parsed.pitchfBytes, error) ||
        !ValidateResource(
            lowered, "activation:nsf_noise",
            spx::TensorDataType::Float16,
            {1, static_cast<int64_t>(parsed.baseOutputSamples), 1},
            &parsed.nsfNoiseBytes, error) ||
        !ValidateResource(
            lowered, "activation:decoder.harmonic_source_raw",
            spx::TensorDataType::Float16,
            {1, 1, static_cast<int64_t>(parsed.baseOutputSamples)},
            nullptr, error) ||
        !ValidateResource(
            lowered, "activation:decoder.harmonic_source",
            spx::TensorDataType::Float16,
            {1, 1, static_cast<int64_t>(parsed.outputSamples)},
            nullptr, error)) {
      return false;
    }
  } else if (lowered.FindResource("activation:pitch") ||
             lowered.FindResource("activation:pitchf") ||
             lowered.FindResource("activation:nsf_noise")) {
    return SetError(error,
                    "non-F0 RVC lowering unexpectedly contains F0 resources");
  }

  *contract = parsed;
  return true;
}

NeuralFrontendBackend
ToFrontendBackend(RealtimeConversionBackend backend) {
  switch (backend) {
  case RealtimeConversionBackend::Auto:
    return NeuralFrontendBackend::Auto;
  case RealtimeConversionBackend::SP12:
    return NeuralFrontendBackend::SP12;
  case RealtimeConversionBackend::SP4:
    return NeuralFrontendBackend::SP4;
  case RealtimeConversionBackend::MPSGraph:
    return NeuralFrontendBackend::MPSGraph;
  }
  return NeuralFrontendBackend::Auto;
}

RVCExecutionBackendPreference
ToRVCBackend(RealtimeConversionBackend backend) {
  switch (backend) {
  case RealtimeConversionBackend::Auto:
    return RVCExecutionBackendPreference::Auto;
  case RealtimeConversionBackend::SP12:
    return RVCExecutionBackendPreference::SP12;
  case RealtimeConversionBackend::SP4:
    return RVCExecutionBackendPreference::SP4;
  case RealtimeConversionBackend::MPSGraph:
    return RVCExecutionBackendPreference::MPSGraph;
  }
  return RVCExecutionBackendPreference::Auto;
}

void FillRouteCoverage(
    const Stellaria::BasicX::TensorSessionCoverage &coverage,
    RealtimeStageRouteReport *report) {
  if (!report)
    return;
  report->nativeNodeCount = coverage.nativePrimaryNodeCount;
  report->mpsGraphNodeCount = coverage.mpsGraphPrimaryNodeCount;
  report->sp4NodeCount = coverage.sp4PrimaryNodeCount;
}

void FillExecutionReport(
    const Stellaria::BasicX::TensorExecutionReport &execution,
    RealtimeStageRouteReport *report) {
  if (!report)
    return;
  report->streamId = execution.streamId;
  report->sequence = execution.sequence;
  report->totalNodeCount = execution.totalNodeCount;
  report->completedNodeCount = execution.completedNodeCount;
  report->fallbackNodeCount = execution.fallbackNodeCount;
  report->completedWaveCount = execution.completedWaveCount;
  report->maximumConcurrentWidth = execution.maximumConcurrentWidth;
  report->admissionRetryCount = execution.admissionRetryCount;
  report->admittedPlanCount = execution.admittedPlanCount;
  report->deadlineMissPlanCount = execution.deadlineMissPlanCount;
  report->admissionDisposition = execution.admissionDisposition;
  report->xrunDelta = execution.xrunDelta;
  report->xrunRisk = execution.xrunRisk;
  report->feedbackSampleCount = execution.feedbackSampleCount;
  report->schedulerDeadlineRiskNodeCount =
      execution.schedulerDeadlineRiskNodeCount;
  report->schedulerPredictedCriticalPathMilliseconds =
      execution.schedulerPredictedCriticalPathMs;
  report->usedUnifiedCommandBuffer = execution.usedUnifiedCommandBuffer;
  report->encodedBackendSegmentCount =
      execution.encodedBackendSegmentCount;
  report->commandBufferRolloverObserved =
      execution.commandBufferRolloverObserved;
  report->queueWaitMilliseconds = execution.queueWaitMs;
  report->executionMilliseconds = execution.executionMs;
  report->cpuEncodeMilliseconds = execution.cpuEncodeMs;
  report->gpuExecutionMilliseconds = execution.gpuExecutionMs;
}

void FillRVCExecutionReport(const RVCExecutionSessionExecuteReport &execution,
                            RealtimeStageRouteReport *report) {
  if (!report)
    return;
  report->streamId = execution.streamId;
  report->sequence = execution.sequence;
  report->totalNodeCount = execution.totalNodeCount;
  report->completedNodeCount = execution.completedNodeCount;
  report->fallbackNodeCount = execution.fallbackNodeCount;
  report->completedWaveCount = execution.completedWaveCount;
  report->maximumConcurrentWidth = execution.maximumConcurrentWidth;
  report->admissionRetryCount = execution.admissionRetryCount;
  report->admittedPlanCount = execution.admittedPlanCount;
  report->deadlineMissPlanCount = execution.deadlineMissPlanCount;
  report->admissionDisposition = execution.admissionDisposition;
  report->xrunDelta = execution.xrunDelta;
  report->xrunRisk = execution.xrunRisk;
  report->feedbackSampleCount = execution.feedbackSampleCount;
  report->schedulerDeadlineRiskNodeCount =
      execution.schedulerDeadlineRiskNodeCount;
  report->schedulerPredictedCriticalPathMilliseconds =
      execution.schedulerPredictedCriticalPathMs;
  report->usedUnifiedCommandBuffer = execution.usedUnifiedCommandBuffer;
  report->encodedBackendSegmentCount =
      execution.encodedBackendSegmentCount;
  report->commandBufferRolloverObserved =
      execution.commandBufferRolloverObserved;
  report->queueWaitMilliseconds = execution.queueWaitMs;
  report->executionMilliseconds = execution.executionMs;
  report->cpuEncodeMilliseconds = execution.cpuEncodeMs;
  report->gpuExecutionMilliseconds = execution.gpuExecutionMs;
}

class ProductionRuntime final : public RealtimeConversionFixtureRuntime {
public:
#if defined(__APPLE__)
  ProductionRuntime(id<MTLDevice> device, id<MTLCommandQueue> queue)
      : m_device(device), m_queue(queue),
        m_huBERT((__bridge void *)device, (__bridge void *)queue),
        m_pitch((__bridge void *)device, (__bridge void *)queue),
        m_rvc((__bridge void *)device, (__bridge void *)queue) {}
#else
  explicit ProductionRuntime(
      const Stellaria::BasicX::BasicXDeviceContext &deviceContext)
      : m_deviceReady(
            deviceContext.kind ==
                Stellaria::BasicX::TensorPhysicalDeviceKind::Auto ||
            deviceContext.kind ==
                Stellaria::BasicX::TensorPhysicalDeviceKind::Cuda),
        m_huBERT(deviceContext), m_pitch(deviceContext),
        m_rvc(deviceContext) {}
#endif

  bool PrepareProduction(
      const RVCCompositeLoweringResult &lowered,
      const RealtimeConversionPrepareOptions &options,
      const RealtimeConversionTensorContract &contract,
      const std::shared_ptr<spx::RuntimeAdmissionController> &admission,
      std::string *error) {
    if (
#if defined(__APPLE__)
        !m_device || !m_queue ||
#else
        !m_deviceReady ||
#endif
        !admission) {
      return SetError(error,
                      "shared BasicX device/queue/admission controller is "
                      "unavailable");
    }
    m_backend = options.backend;
    m_contract = contract;

    NeuralFrontendPrepareOptions frontendOptions;
    frontendOptions.backend = ToFrontendBackend(options.backend);
    frontendOptions.frameBudgetMs = 60.0f;
    frontendOptions.maximumAllocatedBufferBytes =
        options.maximumAllocatedBufferBytes;
    frontendOptions.runtimeFeedbackWindowCapacity =
        options.runtimeFeedbackWindowCapacity;
    frontendOptions.runtimeFeedbackRefreshInterval =
        options.runtimeFeedbackRefreshInterval;
    frontendOptions.runtimeAdmissionMaximumTrackedKeys =
        options.runtimeAdmissionMaximumTrackedKeys;
    frontendOptions.runtimeAdmissionController = admission;
    frontendOptions.sp4ExecutionBackend = options.sp4ExecutionBackend;
    frontendOptions.sp4AssetProfile = options.sp4AssetProfile;
    frontendOptions.kernelArtifacts = options.huBERTKernelArtifacts;
    frontendOptions.fixedInputSamples = contract.historyFrames16k;

    const HuBERTOutputVariant huBERTVariant =
        contract.contentDimensions == 256u
            ? HuBERTOutputVariant::RVCV1Layer9Projected256
            : HuBERTOutputVariant::RVCV2Layer12Raw768;
    if (!m_huBERT.PrepareHuBERT(options.huBERTCheckpoint, huBERTVariant,
                                frontendOptions, error)) {
      Reset();
      return false;
    }
    frontendOptions.fixedFrameCount = contract.pitchFrames;
    frontendOptions.kernelArtifacts = options.pitchKernelArtifacts;
    bool pitchPrepared = false;
    if (options.pitch.algorithm == RealtimePitchAlgorithm::FCPE) {
      const auto *canonical =
          std::get_if<FCPEWeightCanonicalizationResult>(
              &options.pitch.canonical);
      if (!canonical) {
        Reset();
        return SetError(error, "FCPE canonical asset type is missing");
      }
      pitchPrepared = m_pitch.PrepareFCPE(
          options.pitch.sourcePath, *canonical, frontendOptions, error);
    } else {
      const auto *canonical =
          std::get_if<RMVPEWeightCanonicalizationResult>(
              &options.pitch.canonical);
      if (!canonical) {
        Reset();
        return SetError(error, "RMVPE canonical asset type is missing");
      }
      pitchPrepared = m_pitch.PrepareRMVPE(
          options.pitch.sourcePath, *canonical, frontendOptions, error);
    }
    if (!pitchPrepared) {
      Reset();
      return false;
    }

    RVCExecutionSessionPrepareOptions rvcOptions;
    rvcOptions.backend = ToRVCBackend(options.backend);
    rvcOptions.frameBudgetMs = 60.0f;
    rvcOptions.maximumAllocatedBufferBytes =
        options.maximumAllocatedBufferBytes;
    rvcOptions.runtimeFeedbackWindowCapacity =
        options.runtimeFeedbackWindowCapacity;
    rvcOptions.runtimeFeedbackRefreshInterval =
        options.runtimeFeedbackRefreshInterval;
    rvcOptions.runtimeAdmissionMaximumTrackedKeys =
        options.runtimeAdmissionMaximumTrackedKeys;
    rvcOptions.runtimeAdmissionController = admission;
    rvcOptions.sp4ExecutionBackend = options.sp4ExecutionBackend;
    rvcOptions.sp4AssetProfile = options.sp4AssetProfile;
    rvcOptions.kernelArtifacts = options.rvcKernelArtifacts;
    if (!m_rvc.Prepare(lowered, rvcOptions, error)) {
      Reset();
      return false;
    }

    const NeuralFrontendPackageSummary &huBERT = m_huBERT.Summary();
    const NeuralFrontendPackageSummary &pitch = m_pitch.Summary();
    if (!m_huBERT.IsExecutionReady() || !m_pitch.IsExecutionReady() ||
        !m_rvc.IsExecutionReady() ||
        huBERT.inputBytes != contract.huBERTInputBytes ||
        huBERT.outputBytes != contract.huBERTOutputBytes ||
        pitch.inputBytes != contract.pitchInputBytes ||
        pitch.outputBytes != contract.pitchOutputBytes ||
        m_rvc.ResourceByteSize("activation:phone") != contract.phoneBytes ||
        m_rvc.ResourceByteSize("activation:audio") != contract.audioBytes) {
      Reset();
      return SetError(error,
                      "prepared frontend/RVC resources disagree with the "
                      "validated byte contract");
    }
    const auto copyTensorCoverage =
        [&](const Stellaria::BasicX::TensorSessionCoverage &source,
            RealtimePreparedStageCoverage *destination) {
          destination->requestedBackend = m_backend;
          destination->totalNodeCount = source.totalNodeCount;
          destination->requestedSP12NodeCount =
              source.requestedSP12NodeCount;
          destination->nativeNodeCount = source.nativePrimaryNodeCount;
          destination->mpsGraphNodeCount =
              source.mpsGraphPrimaryNodeCount;
          destination->sp4NodeCount = source.sp4PrimaryNodeCount;
          destination->fallbackNodeCount =
              source.nativeFallbackNodeCount +
              source.mpsGraphFallbackNodeCount;
          destination->persistentWeightCount =
              source.persistentWeightCount;
          destination->allocatedBufferBytes =
              source.allocatedBufferBytes;
          destination->uploadedPersistentWeightBytes =
              source.uploadedPersistentWeightBytes;
          destination->executionReady = source.executionReady != 0u;
        };
    copyTensorCoverage(m_huBERT.Coverage(), &m_summary.huBERT);
    copyTensorCoverage(m_pitch.Coverage(), &m_summary.pitch);
    const RVCExecutionSessionCoverage &rvcCoverage = m_rvc.Coverage();
    m_summary.rvc.requestedBackend = m_backend;
    m_summary.rvc.totalNodeCount = rvcCoverage.totalNodeCount;
    m_summary.rvc.requestedSP12NodeCount =
        rvcCoverage.requestedSP12NodeCount;
    m_summary.rvc.nativeNodeCount =
        rvcCoverage.nativePrimaryNodeCount;
    m_summary.rvc.mpsGraphNodeCount =
        rvcCoverage.mpsGraphPrimaryNodeCount;
    m_summary.rvc.sp4NodeCount = rvcCoverage.sp4PrimaryNodeCount;
    m_summary.rvc.fallbackNodeCount =
        rvcCoverage.nativeFallbackNodeCount +
        rvcCoverage.mpsGraphFallbackNodeCount;
    m_summary.rvc.persistentWeightCount =
        rvcCoverage.persistentWeightCount;
    m_summary.rvc.allocatedBufferBytes =
        rvcCoverage.allocatedBufferBytes;
    m_summary.rvc.uploadedPersistentWeightBytes =
        rvcCoverage.uploadedPersistentWeightBytes;
    m_summary.rvc.executionReady = rvcCoverage.executionReady != 0u;
    m_summary.totalAllocatedBufferBytes =
        m_summary.huBERT.allocatedBufferBytes +
        m_summary.pitch.allocatedBufferBytes +
        m_summary.rvc.allocatedBufferBytes;
    m_summary.totalUploadedPersistentWeightBytes =
        m_summary.huBERT.uploadedPersistentWeightBytes +
        m_summary.pitch.uploadedPersistentWeightBytes +
        m_summary.rvc.uploadedPersistentWeightBytes;
    m_summary.sharedMetalDeviceAndQueue = true;
    m_summary.sharedRuntimeAdmissionController = true;
    m_summary.executionReady =
        m_summary.huBERT.executionReady &&
        m_summary.pitch.executionReady &&
        m_summary.rvc.executionReady;
    m_prepared = true;
    if (error)
      error->clear();
    return true;
  }

  bool Prepare(const RealtimeConversionTensorContract &contract,
               std::string *error) override {
    if (!m_prepared || contract.phoneBytes != m_contract.phoneBytes ||
        contract.audioBytes != m_contract.audioBytes) {
      return SetError(error,
                      "production tensor runtime was not fully prepared");
    }
    if (error)
      error->clear();
    return true;
  }

  bool ExecuteHuBERT(const RealtimeHuBERTInvocation &invocation,
                     RealtimeStageRouteReport *report,
                     std::string *error) override {
    if (!m_prepared || !report ||
        invocation.inputElements * sizeof(uint16_t) !=
            m_contract.huBERTInputBytes ||
        invocation.outputElements * sizeof(uint16_t) !=
            m_contract.huBERTOutputBytes) {
      return SetError(error, "HuBERT invocation byte contract is invalid");
    }
    *report = {};
    report->requestedBackend = m_backend;
    Stellaria::BasicX::TensorExecutionReport execution;
    Stellaria::BasicX::TensorSubmissionTiming timing;
    timing.enqueueMonotonicNs = invocation.timing.enqueueMonotonicNs;
    timing.deadlineMonotonicNs = invocation.timing.deadlineMonotonicNs;
    timing.xrunDelta = invocation.timing.xrunDelta;
    if (!m_huBERT.ExecuteInto(
            invocation.inputFP16, m_contract.huBERTInputBytes,
            invocation.outputFP16, m_contract.huBERTOutputBytes, &execution,
            error, invocation.streamId, invocation.sequence, timing)) {
      return false;
    }
    FillRouteCoverage(m_huBERT.Coverage(), report);
    FillExecutionReport(execution, report);
    return true;
  }

  bool ExecutePitch(const RealtimePitchInvocation &invocation,
                    RealtimeStageRouteReport *report,
                    std::string *error) override {
    if (!m_prepared || !report ||
        invocation.inputElements * sizeof(uint16_t) !=
            m_contract.pitchInputBytes ||
        invocation.outputElements * sizeof(uint16_t) !=
            m_contract.pitchOutputBytes) {
      return SetError(error, "pitch invocation byte contract is invalid");
    }
    *report = {};
    report->requestedBackend = m_backend;
    Stellaria::BasicX::TensorExecutionReport execution;
    Stellaria::BasicX::TensorSubmissionTiming timing;
    timing.enqueueMonotonicNs = invocation.timing.enqueueMonotonicNs;
    timing.deadlineMonotonicNs = invocation.timing.deadlineMonotonicNs;
    timing.xrunDelta = invocation.timing.xrunDelta;
    if (!m_pitch.ExecuteInto(
            invocation.inputFP16, m_contract.pitchInputBytes,
            invocation.outputFP16, m_contract.pitchOutputBytes, &execution,
            error, invocation.streamId, invocation.sequence, timing)) {
      return false;
    }
    FillRouteCoverage(m_pitch.Coverage(), report);
    FillExecutionReport(execution, report);
    return true;
  }

  bool ExecuteRVC(const RealtimeRVCInvocation &invocation,
                  RealtimeStageRouteReport *report,
                  std::string *error) override {
    if (!m_prepared || !report || !invocation.phoneFP16 ||
        !invocation.length || !invocation.speaker ||
        !invocation.posteriorNoiseFP16 || !invocation.audioFP32 ||
        invocation.phoneElements * sizeof(uint16_t) !=
            m_contract.phoneBytes ||
        invocation.lengthElements * sizeof(int64_t) !=
            m_contract.lengthBytes ||
        invocation.speakerElements * sizeof(int64_t) !=
            m_contract.speakerBytes ||
        invocation.posteriorNoiseElements * sizeof(uint16_t) !=
            m_contract.posteriorNoiseBytes ||
        invocation.audioElements * sizeof(float) != m_contract.audioBytes ||
        invocation.usesF0 != m_contract.usesF0) {
      return SetError(error, "RVC invocation byte contract is invalid");
    }
    if (m_contract.usesF0 &&
        (!invocation.pitch || !invocation.pitchf ||
         !invocation.nsfNoiseFP16 ||
         invocation.pitchElements * sizeof(int64_t) !=
             m_contract.pitchBytes ||
         invocation.pitchfElements * sizeof(float) !=
             m_contract.pitchfBytes ||
         invocation.nsfNoiseElements * sizeof(uint16_t) !=
             m_contract.nsfNoiseBytes)) {
      return SetError(error, "RVC F0 invocation byte contract is invalid");
    }

    if (!m_rvc.WriteResource("activation:phone", invocation.phoneFP16,
                             m_contract.phoneBytes, error) ||
        !m_rvc.WriteResource("activation:length", invocation.length,
                             m_contract.lengthBytes, error) ||
        !m_rvc.WriteResource("activation:sid", invocation.speaker,
                             m_contract.speakerBytes, error) ||
        !m_rvc.WriteResource("activation:posterior_noise",
                             invocation.posteriorNoiseFP16,
                             m_contract.posteriorNoiseBytes, error)) {
      return false;
    }
    if (m_contract.usesF0 &&
        (!m_rvc.WriteResource("activation:pitch", invocation.pitch,
                              m_contract.pitchBytes, error) ||
         !m_rvc.WriteResource("activation:pitchf", invocation.pitchf,
                              m_contract.pitchfBytes, error) ||
         !m_rvc.WriteResource("activation:nsf_noise",
                              invocation.nsfNoiseFP16,
                              m_contract.nsfNoiseBytes, error))) {
      return false;
    }

    *report = {};
    report->requestedBackend = m_backend;
    RVCExecutionSessionExecuteReport execution;
    RVCExecutionSessionSubmissionTiming timing;
    timing.enqueueMonotonicNs = invocation.timing.enqueueMonotonicNs;
    timing.deadlineMonotonicNs = invocation.timing.deadlineMonotonicNs;
    timing.xrunDelta = invocation.timing.xrunDelta;
    const auto executeAndRead =
        [&](uint64_t streamId, RVCExecutionSessionExecuteReport *result,
            std::string *executionError) {
          return m_rvc.Execute(result, executionError, streamId,
                               invocation.sequence, timing) &&
                 m_rvc.ReadResource(
                     "activation:audio", 0u, invocation.audioFP32,
                     m_contract.audioBytes, m_contract.audioBytes,
                     executionError);
        };
    if (!executeAndRead(invocation.streamId, &execution, error)) {
      return false;
    }
    uint64_t nonFiniteElement = 0u;
    if (ContainsNonFinite(invocation.audioFP32, m_contract.audioBytes,
                          spx::TensorDataType::Float32,
                          &nonFiniteElement)) {
      const std::string firstFailure =
          "RVC produced non-finite converted audio at element " +
          std::to_string(nonFiniteElement) + "; " +
          DiagnoseFirstNonFiniteRVCOutput();
      RVCExecutionSessionExecuteReport recoveredExecution;
      std::string recoveryError;
      if (!executeAndRead(kRVCRecoveryStreamId, &recoveredExecution,
                          &recoveryError)) {
        return SetError(error, firstFailure +
                                   "; one-shot recovery failed: " +
                                   recoveryError);
      }
      if (ContainsNonFinite(invocation.audioFP32, m_contract.audioBytes,
                            spx::TensorDataType::Float32,
                            &nonFiniteElement)) {
        return SetError(
            error, firstFailure +
                       "; repeated execution remained non-finite at element " +
                       std::to_string(nonFiniteElement) + "; " +
                       DiagnoseFirstNonFiniteRVCOutput());
      }
      execution = std::move(recoveredExecution);
      execution.streamId = invocation.streamId;
      execution.sequence = invocation.sequence;
      execution.diagnosticSummary +=
          " recovered_from_transient_non_finite=yes";
    }
    const RVCExecutionSessionCoverage &coverage = m_rvc.Coverage();
    report->nativeNodeCount = coverage.nativePrimaryNodeCount;
    report->mpsGraphNodeCount =
        coverage.mpsGraphPrimaryNodeCount;
    report->sp4NodeCount = coverage.sp4PrimaryNodeCount;
    FillRVCExecutionReport(execution, report);
    return true;
  }

  void Reset() noexcept override {
    m_rvc.Reset();
    m_pitch.Reset();
    m_huBERT.Reset();
    m_prepared = false;
    m_contract = {};
    m_summary = {};
  }

  void GetPreparationSummary(
      RealtimeConversionPreparationSummary *summary) const noexcept override {
    if (summary)
      *summary = m_summary;
  }

private:
  std::string DiagnoseFirstNonFiniteRVCOutput() const {
    const spx::GraphIR &graph = m_rvc.Graph();
    std::unordered_set<std::string> inspected;
    for (uint32_t opIndex = 0u; opIndex < graph.ops.size(); ++opIndex) {
      const spx::OpIR &op = graph.ops[opIndex];
      for (uint32_t outputIndex = 0u; outputIndex < op.outputCount;
           ++outputIndex) {
        const uint64_t flatIndex =
            static_cast<uint64_t>(op.outputBegin) + outputIndex;
        if (flatIndex >= graph.opOutputs.size())
          continue;
        const uint32_t tensorIndex = graph.opOutputs[flatIndex];
        if (tensorIndex >= graph.tensors.size())
          continue;
        const spx::TensorIR &tensor = graph.tensors[tensorIndex];
        const std::string &semantic = tensor.resource.semantic;
        if (semantic.empty() || !inspected.insert(semantic).second ||
            (tensor.dataType != spx::TensorDataType::Float16 &&
             tensor.dataType != spx::TensorDataType::Float32)) {
          continue;
        }
        const uint64_t byteSize = m_rvc.ResourceByteSize(semantic);
        if (byteSize == 0u ||
            byteSize > static_cast<uint64_t>(SIZE_MAX)) {
          continue;
        }
        std::vector<uint8_t> bytes(static_cast<size_t>(byteSize));
        std::string readError;
        if (!m_rvc.ReadResource(semantic, 0u, bytes.data(), byteSize,
                                byteSize, &readError)) {
          continue;
        }
        uint64_t elementIndex = 0u;
        if (ContainsNonFinite(bytes.data(), byteSize, tensor.dataType,
                              &elementIndex)) {
          return "first_non_finite_op_index=" + std::to_string(opIndex) +
                 " op=\"" + op.name + "\" family=\"" + op.opFamily +
                 "\" semantic=\"" + semantic + "\" element=" +
                 std::to_string(elementIndex);
        }
      }
    }
    return "no earlier retained graph output contained NaN/Inf";
  }

#if defined(__APPLE__)
  __strong id<MTLDevice> m_device = nil;
  __strong id<MTLCommandQueue> m_queue = nil;
#else
  bool m_deviceReady = false;
#endif
  NeuralFrontendSession m_huBERT;
  NeuralFrontendSession m_pitch;
  RVCExecutionSession m_rvc;
  RealtimeConversionBackend m_backend = RealtimeConversionBackend::Auto;
  RealtimeConversionTensorContract m_contract;
  RealtimeConversionPreparationSummary m_summary;
  bool m_prepared = false;
};

class PersistentTaskChannel {
public:
  using Job = bool (*)(void *) noexcept;

  PersistentTaskChannel(
      std::shared_ptr<RealtimeConversionFixtureRuntime> runtime,
      RealtimeWorkerKind kind)
      : m_runtime(std::move(runtime)), m_kind(kind),
        m_thread(&PersistentTaskChannel::ThreadMain, this) {
    std::unique_lock lock(m_mutex);
    m_condition.wait(lock, [&] { return m_started; });
  }

  ~PersistentTaskChannel() { Shutdown(); }
  PersistentTaskChannel(const PersistentTaskChannel &) = delete;
  PersistentTaskChannel &operator=(const PersistentTaskChannel &) = delete;

  bool Submit(Job job, void *context, uint64_t *ticket,
              std::string *error) noexcept {
    if (!job || !context || !ticket) {
      return SetError(error, "persistent frontend job is invalid");
    }
    std::lock_guard lock(m_mutex);
    if (m_stopping || m_pending || m_running) {
      return SetError(error, "persistent frontend worker is busy");
    }
    m_job = job;
    m_context = context;
    m_pending = true;
    *ticket = ++m_submitted;
    m_condition.notify_all();
    return true;
  }

  bool Wait(uint64_t ticket) noexcept {
    std::unique_lock lock(m_mutex);
    m_condition.wait(lock, [&] {
      return m_completed >= ticket || (m_stopping && !m_running);
    });
    return m_completed >= ticket && m_lastSucceeded;
  }

  void Shutdown() noexcept {
    {
      std::lock_guard lock(m_mutex);
      if (m_stopping)
        return;
      m_stopping = true;
      m_condition.notify_all();
    }
    if (m_thread.joinable())
      m_thread.join();
  }

private:
  void ThreadMain() noexcept {
    if (m_runtime)
      m_runtime->WorkerThreadStarted(m_kind);
    {
      std::lock_guard lock(m_mutex);
      m_started = true;
      m_condition.notify_all();
    }
    for (;;) {
      Job job = nullptr;
      void *context = nullptr;
      uint64_t ticket = 0u;
      {
        std::unique_lock lock(m_mutex);
        m_condition.wait(lock, [&] { return m_stopping || m_pending; });
        if (m_stopping && !m_pending)
          break;
        job = m_job;
        context = m_context;
        ticket = m_submitted;
        m_pending = false;
        m_running = true;
      }
      bool succeeded = false;
      if (job && context)
        succeeded = job(context);
      {
        std::lock_guard lock(m_mutex);
        m_lastSucceeded = succeeded;
        m_completed = ticket;
        m_running = false;
        m_condition.notify_all();
      }
    }
    if (m_runtime)
      m_runtime->WorkerThreadStopped(m_kind);
  }

  std::shared_ptr<RealtimeConversionFixtureRuntime> m_runtime;
  RealtimeWorkerKind m_kind;
  std::mutex m_mutex;
  std::condition_variable m_condition;
  Job m_job = nullptr;
  void *m_context = nullptr;
  uint64_t m_submitted = 0u;
  uint64_t m_completed = 0u;
  bool m_started = false;
  bool m_pending = false;
  bool m_running = false;
  bool m_stopping = false;
  bool m_lastSucceeded = false;
  // Keep the thread last: its entry point may observe every field above as
  // soon as construction reaches the initializer for m_thread.
  std::thread m_thread;
};

uint64_t NextRandom(uint64_t *state) noexcept {
  uint64_t value = state && *state != 0u
                       ? *state
                       : 0x9e3779b97f4a7c15ull;
  value ^= value >> 12u;
  value ^= value << 25u;
  value ^= value >> 27u;
  if (state)
    *state = value;
  return value * 0x2545f4914f6cdd1dull;
}

float BoundedRandom(uint64_t *state, float amplitude) noexcept {
  const uint32_t bits =
      static_cast<uint32_t>(NextRandom(state) >> 40u);
  const float unit =
      static_cast<float>(bits) / static_cast<float>(0x00ffffffu);
  return (unit * 2.0f - 1.0f) * amplitude;
}

bool FillNoise(uint16_t *destination, size_t count, float amplitude,
               uint64_t *state) noexcept {
  if (!destination || !state || !std::isfinite(amplitude) ||
      amplitude < 0.0f) {
    return false;
  }
  for (size_t index = 0; index < count; ++index) {
    const float value = BoundedRandom(state, amplitude);
    if (!ConvertFloat32ToFP16(&value, destination + index, 1u))
      return false;
  }
  return true;
}

bool AllFinite(const float *values, size_t count) noexcept {
  if (!values && count != 0u)
    return false;
  for (size_t index = 0; index < count; ++index) {
    if (!std::isfinite(values[index]))
      return false;
  }
  return true;
}

} // namespace

struct RealtimeConversionPipeline::Impl {
  Impl()
      : f0Caches{RealtimeF0Cache(1024u), RealtimeF0Cache(1024u)},
        sola(kRealtimeConversionMaximumOverlapFrames) {
    huBERTError.reserve(4096u);
    pitchError.reserve(4096u);
    retrievalError.reserve(4096u);
    rvcError.reserve(4096u);
  }

  ~Impl() { ResetUnlocked(); }

  static bool HuBERTJob(void *context) noexcept {
    return static_cast<Impl *>(context)->RunHuBERT();
  }

  static bool PitchJob(void *context) noexcept {
    return static_cast<Impl *>(context)->RunPitch();
  }

  bool RunHuBERT() noexcept {
    huBERTError.clear();
    const uint64_t begin = NowNanoseconds();
    try {
      if (!ConvertFloat32ToFP16(historyStaged.data(),
                               huBERTInputFP16.data(),
                               huBERTInputFP16.size())) {
        SetError(&huBERTError,
                 "non-finite HuBERT history rejected before FP16 write");
        return false;
      }
      RealtimeHuBERTInvocation invocation;
      invocation.inputFP16 = huBERTInputFP16.data();
      invocation.inputElements = huBERTInputFP16.size();
      invocation.outputFP16 = huBERTOutputFP16.data();
      invocation.outputElements = huBERTOutputFP16.size();
      invocation.contentDimensions = contract.contentDimensions;
      invocation.streamId = kHuBERTStreamId;
      invocation.sequence = processSequence;
      invocation.timing = processTiming;
      processResult.huBERT.requestedBackend = backend;
      if (!runtime->ExecuteHuBERT(invocation, &processResult.huBERT,
                                  &huBERTError)) {
        return false;
      }
      if (!ConvertFP16ToFloat32(huBERTOutputFP16.data(),
                               phoneFP32.data(), phoneFP32.size())) {
        SetError(&huBERTError,
                 "non-finite HuBERT output rejected at FP16 boundary");
        return false;
      }
    } catch (...) {
      SetError(&huBERTError, "HuBERT worker rejected a runtime exception");
      return false;
    }
    processResult.huBERTWallMilliseconds =
        ElapsedMilliseconds(begin, NowNanoseconds());
    return true;
  }

  bool RunPitch() noexcept {
    pitchError.clear();
    const uint64_t begin = NowNanoseconds();
    try {
      if (!contract.usesF0) {
        processResult.pitch.requestedBackend = backend;
        processResult.pitch.streamId = kPitchStreamId;
        processResult.pitch.sequence = processSequence;
        processResult.pitchWallMilliseconds = 0.0f;
        return true;
      }
      const size_t inputSamples = contract.pitchInputSamples;
      const float *tail =
          historyStaged.data() + historyStaged.size() - inputSamples;
      size_t frames = 0u;
      if (!pitchMel.Process(tail, inputSamples, pitchInputFP32.data(),
                            pitchInputFP32.size(), &frames) ||
          frames != contract.pitchFrames ||
          !ConvertFloat32ToFP16(pitchInputFP32.data(),
                               pitchInputFP16.data(),
                               pitchInputFP16.size())) {
        SetError(&pitchError,
                 "pitch STFT/mel or guarded FP16 input contract failed");
        return false;
      }

      RealtimePitchInvocation invocation;
      invocation.algorithm = pitchAlgorithm;
      invocation.inputFP16 = pitchInputFP16.data();
      invocation.inputElements = pitchInputFP16.size();
      invocation.outputFP16 = pitchOutputFP16.data();
      invocation.outputElements = pitchOutputFP16.size();
      invocation.frameCount = contract.pitchFrames;
      invocation.streamId = kPitchStreamId;
      invocation.sequence = processSequence;
      invocation.timing = processTiming;
      processResult.pitch.requestedBackend = backend;
      if (!runtime->ExecutePitch(invocation, &processResult.pitch,
                                 &pitchError) ||
          !ConvertFP16ToFloat32(pitchOutputFP16.data(),
                               pitchOutputFP32.data(),
                               pitchOutputFP32.size())) {
        if (pitchError.empty()) {
          SetError(&pitchError,
                   "non-finite pitch output rejected at FP16 boundary");
        }
        return false;
      }
      const bool decoded =
          pitchAlgorithm == RealtimePitchAlgorithm::FCPE
              ? DecodeFCPESalience(
                    pitchOutputFP32.data(), contract.pitchFrames, 360u,
                    0.006f, decodedPitchHz.data())
              : DecodeRMVPESalience(
                    pitchOutputFP32.data(), contract.pitchFrames, 360u,
                    0.03f, decodedPitchHz.data());
      if (!decoded) {
        SetError(&pitchError, "pitch salience decode contract failed");
        return false;
      }
    } catch (...) {
      SetError(&pitchError, "pitch worker rejected a runtime exception");
      return false;
    }
    processResult.pitchWallMilliseconds =
        ElapsedMilliseconds(begin, NowNanoseconds());
    return true;
  }

  bool ConfigureScratch(std::string *error) {
    try {
      historyCommitted.assign(contract.historyFrames16k, 0.0f);
      historyStaged.assign(contract.historyFrames16k, 0.0f);
      analysisBlock.assign(contract.analysisFrames16k, 0.0f);
      const size_t historyFrames48k =
          static_cast<size_t>(contract.contentFrames) * 480u;
      inputReferenceCommitted.assign(historyFrames48k, 0.0f);
      inputReferenceStaged.assign(historyFrames48k, 0.0f);

      huBERTInputFP16.assign(contract.historyFrames16k, uint16_t{0});
      huBERTOutputFP16.assign(
          static_cast<size_t>(contract.contentFrames) *
              contract.contentDimensions,
          uint16_t{0});
      phoneFP32.assign(
          static_cast<size_t>(contract.contentFrames) *
              contract.contentDimensions,
          0.0f);
      phoneFP16.assign(phoneFP32.size(), uint16_t{0});

      pitchInputFP32.assign(contract.pitchMelElements, 0.0f);
      pitchInputFP16.assign(contract.pitchMelElements, uint16_t{0});
      pitchOutputFP16.assign(
          static_cast<size_t>(contract.pitchFrames) * 360u, uint16_t{0});
      pitchOutputFP32.assign(pitchOutputFP16.size(), 0.0f);
      decodedPitchHz.assign(contract.pitchFrames, 0.0f);

      posteriorNoiseFP16.assign(
          static_cast<size_t>(contract.posteriorNoiseBytes /
                              sizeof(uint16_t)),
          uint16_t{0});
      pitchCoarse.assign(
          contract.usesF0 ? contract.contentFrames : 0u,
          int64_t{1});
      pitchContinuous.assign(
          contract.usesF0 ? contract.contentFrames : 0u, 0.0f);
      nsfNoiseFP16.assign(
          static_cast<size_t>(contract.nsfNoiseBytes / sizeof(uint16_t)),
          uint16_t{0});
      modelAudio.assign(contract.outputSamples, 0.0f);
      fixedModelAudio.assign(contract.baseOutputSamples, 0.0f);
      outputCandidate.assign(contract.outputCandidateFrames48k, 0.0f);
      rmsCandidate.assign(contract.outputCandidateFrames48k, 0.0f);
      outputStaged.assign(contract.outputFrames48k, 0.0f);
      if (!formantShifter.Configure(
              kRealtimeConversionInputRate,
              contract.outputCandidateFrames48k)) {
        return SetError(
            error, "realtime spectral-envelope formant shifter rejected shape");
      }
    } catch (...) {
      return SetError(error,
                      "realtime pipeline scratch allocation was rejected");
    }
    return true;
  }

  void ConfigureDownsampleFilter() noexcept {
    constexpr double pi = 3.1415926535897932384626433832795;
    constexpr double cutoff = 0.94 / 3.0;
    constexpr double center =
        static_cast<double>(kDownsampleFilterTaps - 1u) * 0.5;
    double sum = 0.0;
    for (size_t tap = 0u; tap < downsampleCoefficients.size(); ++tap) {
      const double x = static_cast<double>(tap) - center;
      const double sinc =
          std::fabs(x) < 1.0e-12
              ? cutoff
              : std::sin(pi * cutoff * x) / (pi * x);
      const double phase =
          2.0 * pi * static_cast<double>(tap) /
          static_cast<double>(kDownsampleFilterTaps - 1u);
      const double window =
          0.42 - 0.5 * std::cos(phase) + 0.08 * std::cos(2.0 * phase);
      downsampleCoefficients[tap] =
          static_cast<float>(sinc * window);
      sum += sinc * window;
    }
    if (!std::isfinite(sum) || std::fabs(sum) < 1.0e-12)
      sum = 1.0;
    for (float &coefficient : downsampleCoefficients)
      coefficient = static_cast<float>(
          static_cast<double>(coefficient) / sum);
  }

  void Downsample48kTo16k(const float *input) noexcept {
    for (size_t frame = 0u;
         frame < contract.analysisFrames16k; ++frame) {
      const int64_t source = static_cast<int64_t>(frame * 3u);
      double value = 0.0;
      for (size_t tap = 0u; tap < downsampleCoefficients.size(); ++tap) {
        const int64_t index = source - static_cast<int64_t>(tap);
        float sample = 0.0f;
        if (index >= 0) {
          sample = input[static_cast<size_t>(index)];
        } else {
          const int64_t historyIndex =
              static_cast<int64_t>(downsampleHistoryCommitted.size()) +
              index;
          if (historyIndex >= 0) {
            sample = downsampleHistoryCommitted[
                static_cast<size_t>(historyIndex)];
          }
        }
        value += static_cast<double>(sample) *
                 static_cast<double>(downsampleCoefficients[tap]);
      }
      analysisBlock[frame] =
          std::isfinite(value) ? static_cast<float>(value) : 0.0f;
    }
    std::copy_n(
        input + contract.inputFrames48k -
            downsampleHistoryStaged.size(),
        downsampleHistoryStaged.size(), downsampleHistoryStaged.begin());
  }

  void StageHistories(const float *input) noexcept {
    std::copy(historyCommitted.begin() +
                  static_cast<std::ptrdiff_t>(
                      contract.analysisFrames16k),
              historyCommitted.end(), historyStaged.begin());
    std::copy(analysisBlock.begin(), analysisBlock.end(),
              historyStaged.end() -
                  static_cast<std::ptrdiff_t>(
                      contract.analysisFrames16k));

    const size_t retained =
        inputReferenceCommitted.size() - contract.inputFrames48k;
    std::copy(inputReferenceCommitted.end() -
                  static_cast<std::ptrdiff_t>(retained),
              inputReferenceCommitted.end(),
              inputReferenceStaged.begin());
    std::copy_n(input, contract.inputFrames48k,
                inputReferenceStaged.begin() +
                    static_cast<std::ptrdiff_t>(retained));
  }

  bool ResampleCompleteCandidate(float formantSemitones) noexcept {
    if (contract.baseOutputSamples > modelAudio.size() ||
        fixedModelAudio.size() != contract.baseOutputSamples) {
      return false;
    }
    if (contract.synthesisFrames == contract.returnFrames) {
      std::copy_n(modelAudio.data(), fixedModelAudio.size(),
                  fixedModelAudio.data());
    } else {
      RVCFormantSpecialization specialization;
      if (!ResolveRVCFormantSpecialization(
              formantSemitones, contract.sampleRateHz,
              contract.returnFrames, &specialization, nullptr) ||
          specialization.synthesisFrames != contract.synthesisFrames) {
        return false;
      }
      const size_t croppedSamples =
          static_cast<size_t>(contract.returnFrames) *
          specialization.resampleInputSamplesPerFrame;
      if (croppedSamples == 0u || croppedSamples > modelAudio.size()) {
        return false;
      }
      if (configuredFormantInputRate !=
          static_cast<double>(
              specialization.resampleInputSamplesPerFrame) * 100.0) {
        configuredFormantInputRate =
            static_cast<double>(
                specialization.resampleInputSamplesPerFrame) * 100.0;
        if (!formantResampler.Configure(
                configuredFormantInputRate,
                static_cast<double>(contract.sampleRateHz))) {
          return false;
        }
      }
      if (formantResampler.ProcessComplete(
              modelAudio.data(), croppedSamples,
              fixedModelAudio.data(), fixedModelAudio.size()) !=
          fixedModelAudio.size()) {
        return false;
      }
    }
    if (contract.sampleRateHz == kRealtimeConversionInputRate &&
        fixedModelAudio.size() == outputCandidate.size()) {
      std::copy(fixedModelAudio.begin(), fixedModelAudio.end(),
                outputCandidate.begin());
      return true;
    }
    return outputResampler.ProcessComplete(
               fixedModelAudio.data(), fixedModelAudio.size(),
               outputCandidate.data(), outputCandidate.size()) ==
           outputCandidate.size();
  }

  bool WriteRVCInputsAndExecute(uint64_t *nextRandomState,
                                std::string *error) {
    if (!nextRandomState ||
        !FillNoise(posteriorNoiseFP16.data(),
                   posteriorNoiseFP16.size(),
                   kPosteriorNoiseAmplitude, nextRandomState)) {
      return SetError(error, "bounded posterior-noise generation failed");
    }
    if (contract.usesF0 &&
        !FillNoise(nsfNoiseFP16.data(), nsfNoiseFP16.size(),
                   kNSFNoiseAmplitude, nextRandomState)) {
      return SetError(error, "bounded NSF-noise generation failed");
    }

    const int64_t length =
        static_cast<int64_t>(contract.contentFrames);
    const int64_t speaker = processParameters.speakerId;
    RealtimeRVCInvocation invocation;
    invocation.phoneFP16 = phoneFP16.data();
    invocation.phoneElements = phoneFP16.size();
    invocation.length = &length;
    invocation.lengthElements = 1u;
    invocation.speaker = &speaker;
    invocation.speakerElements = 1u;
    invocation.posteriorNoiseFP16 = posteriorNoiseFP16.data();
    invocation.posteriorNoiseElements = posteriorNoiseFP16.size();
    invocation.usesF0 = contract.usesF0;
    if (contract.usesF0) {
      invocation.pitch = pitchCoarse.data();
      invocation.pitchElements = pitchCoarse.size();
      invocation.pitchf = pitchContinuous.data();
      invocation.pitchfElements = pitchContinuous.size();
      invocation.nsfNoiseFP16 = nsfNoiseFP16.data();
      invocation.nsfNoiseElements = nsfNoiseFP16.size();
    }
    invocation.audioFP32 = modelAudio.data();
    invocation.audioElements = modelAudio.size();
    invocation.streamId = kRVCStreamId;
    invocation.sequence = processSequence;
    invocation.timing = processTiming;
    processResult.rvc.requestedBackend = backend;
    return runtime->ExecuteRVC(invocation, &processResult.rvc, error);
  }

  void ResetUnlocked() noexcept {
    prepared.store(false, std::memory_order_release);
    if (huBERTChannel)
      huBERTChannel->Shutdown();
    if (pitchChannel)
      pitchChannel->Shutdown();
    huBERTChannel.reset();
    pitchChannel.reset();
    if (runtime)
      runtime->Reset();
    runtime.reset();
    retrievalIndex.reset();
    retrievalWorkspace.Reset();
    admission.reset();
    contract = {};
    formantShifter.Reset();
    configuredFormantInputRate = 0.0;
    preparationSummary = {};
    std::fill(historyCommitted.begin(), historyCommitted.end(), 0.0f);
    std::fill(historyStaged.begin(), historyStaged.end(), 0.0f);
    std::fill(analysisBlock.begin(), analysisBlock.end(), 0.0f);
    downsampleHistoryCommitted.fill(0.0f);
    downsampleHistoryStaged.fill(0.0f);
    f0Caches[0].Reset();
    f0Caches[1].Reset();
    activeF0Cache = 0u;
    rmsMatcher.Reset();
    sola.Reset();
    processTiming = {};
    processParameters = {};
    processResult = {};
    processSequence = 0u;
    sequence = 0u;
    randomState = 0x415552414c495331ull;
  }

  mutable std::mutex processMutex;
  std::atomic<bool> prepared{false};
  RealtimeConversionTensorContract contract;
  RealtimeConversionPreparationSummary preparationSummary;
  RealtimeConversionBackend backend = RealtimeConversionBackend::Auto;
  RealtimePitchAlgorithm pitchAlgorithm = RealtimePitchAlgorithm::FCPE;
  std::shared_ptr<spx::RuntimeAdmissionController> admission;
  std::shared_ptr<RealtimeConversionFixtureRuntime> runtime;
  std::unique_ptr<PersistentTaskChannel> huBERTChannel;
  std::unique_ptr<PersistentTaskChannel> pitchChannel;
  std::shared_ptr<const RVCRetrievalIndex> retrievalIndex;
  RVCRetrievalSearchWorkspace retrievalWorkspace;
  size_t retrievalTopK = 8u;

  AudioSTFTMel pitchMel;
  BandlimitedResampler formantResampler;
  BandlimitedResampler outputResampler;
  SpectralEnvelopeFormantShifter formantShifter;
  std::array<RealtimeF0Cache, 2> f0Caches;
  size_t activeF0Cache = 0u;
  RMSLevelMatcher rmsMatcher;
  SOLA sola;

  std::vector<float> historyCommitted;
  std::vector<float> historyStaged;
  std::vector<float> analysisBlock;
  std::array<float, kDownsampleFilterTaps> downsampleCoefficients{};
  std::array<float, kDownsampleHistoryFrames>
      downsampleHistoryCommitted{};
  std::array<float, kDownsampleHistoryFrames> downsampleHistoryStaged{};

  std::vector<uint16_t> huBERTInputFP16;
  std::vector<uint16_t> huBERTOutputFP16;
  std::vector<float> phoneFP32;
  std::vector<uint16_t> phoneFP16;
  std::vector<float> pitchInputFP32;
  std::vector<uint16_t> pitchInputFP16;
  std::vector<uint16_t> pitchOutputFP16;
  std::vector<float> pitchOutputFP32;
  std::vector<float> decodedPitchHz;
  std::vector<uint16_t> posteriorNoiseFP16;
  std::vector<int64_t> pitchCoarse;
  std::vector<float> pitchContinuous;
  std::vector<uint16_t> nsfNoiseFP16;
  std::vector<float> modelAudio;
  std::vector<float> fixedModelAudio;
  std::vector<float> outputCandidate;
  std::vector<float> inputReferenceCommitted;
  std::vector<float> inputReferenceStaged;
  std::vector<float> rmsCandidate;
  std::vector<float> outputStaged;

  std::string huBERTError;
  std::string pitchError;
  std::string retrievalError;
  std::string rvcError;
  RealtimeConversionProcessParameters processParameters;
  RealtimeConversionProcessResult processResult;
  RealtimeInferenceTiming processTiming;
  uint64_t processSequence = 0u;
  uint64_t sequence = 0u;
  uint64_t randomState = 0x415552414c495331ull;
  double configuredFormantInputRate = 0.0;
};

RealtimeConversionPipeline::RealtimeConversionPipeline()
    : m_impl(std::make_unique<Impl>()) {}

RealtimeConversionPipeline::~RealtimeConversionPipeline() = default;

bool RealtimeConversionPipeline::Prepare(
    const RVCCompositeLoweringResult &lowered, const RVCModelInfo &model,
    const RealtimeConversionPrepareOptions &options, std::string *error) {
  if (!m_impl)
    return SetError(error, "realtime conversion pipeline is unavailable");
  std::lock_guard lock(m_impl->processMutex);
  m_impl->ResetUnlocked();
  if (error)
    error->clear();

  RealtimeConversionTensorContract contract;
  if (!ParseContract(lowered, model, options.realtimeShape,
                     &contract, error))
    return false;
  if (options.retrievalTopK == 0u ||
      options.retrievalTopK > 64u) {
    return SetError(error, "realtime retrieval topK is out of bounds");
  }
  if (options.backend == RealtimeConversionBackend::SP4 &&
      (!options.sp4ExecutionBackend || options.sp4AssetProfile.empty())) {
    return SetError(
        error,
        "SP4 requires a live BasicX execution backend and audited profile");
  }

  if (options.pitch.algorithm == RealtimePitchAlgorithm::FCPE) {
    contract.pitchInputSamples =
        (contract.blockFrames100Hz + 5u) * 160u;
    contract.pitchFrames = contract.blockFrames100Hz + 6u;
  } else {
    const uint32_t groups =
        (contract.blockFrames100Hz + 5u + 31u) / 32u;
    contract.pitchInputSamples = groups * 5120u - 160u;
    contract.pitchFrames = groups * 32u;
  }
  contract.pitchMelElements =
      options.pitch.algorithm == RealtimePitchAlgorithm::FCPE
          ? contract.pitchFrames * 128u
          : 128u * contract.pitchFrames;
  contract.pitchInputBytes =
      static_cast<uint64_t>(contract.pitchMelElements) * sizeof(uint16_t);
  contract.pitchOutputBytes =
      static_cast<uint64_t>(contract.pitchFrames) * 360u * sizeof(uint16_t);

  if (!options.fixtureRuntime) {
    if (options.huBERTCheckpoint.empty() ||
        options.pitch.sourcePath.empty()) {
      return SetError(error,
                      "HuBERT and pitch source paths are required");
    }
#if !defined(__APPLE__)
    if (options.huBERTKernelArtifacts.empty() ||
        options.pitchKernelArtifacts.empty() ||
        options.rvcKernelArtifacts.empty()) {
      return SetError(
          error,
          "Windows realtime conversion requires installed HuBERT, pitch, "
          "and RVC StSL Target Pack realizations");
    }
    if (options.deviceContext.kind !=
            Stellaria::BasicX::TensorPhysicalDeviceKind::Auto &&
        options.deviceContext.kind !=
            Stellaria::BasicX::TensorPhysicalDeviceKind::Cuda) {
      return SetError(error,
                      "Windows realtime conversion requires a BasicX CUDA "
                      "device context");
    }
#endif
    if (options.pitch.algorithm == RealtimePitchAlgorithm::FCPE) {
      const auto *canonical =
          std::get_if<FCPEWeightCanonicalizationResult>(
              &options.pitch.canonical);
      if (!canonical || !canonical->canonicalizationComplete ||
          !canonical->tensorContractVerified ||
          !canonical->architectureVerified ||
          !canonical->assetReadyForBackendPrepare ||
          canonical->fixedFrameCount != contract.pitchFrames) {
        return SetError(error,
                        "FCPE safe canonical asset is not prepare-ready");
      }
    } else {
      const auto *canonical =
          std::get_if<RMVPEWeightCanonicalizationResult>(
              &options.pitch.canonical);
      if (!canonical || !canonical->canonicalizationComplete ||
          !canonical->rmvpeSignatureVerified ||
          !canonical->assetReadyForBackendPrepare) {
        return SetError(error,
                        "RMVPE safe canonical asset is not prepare-ready");
      }
    }
  }

  if (options.retrievalIndex) {
    if (options.retrievalIndex->Dimensions() !=
            contract.contentDimensions ||
        options.retrievalIndex->TotalVectors() < options.retrievalTopK ||
        !m_impl->retrievalWorkspace.Configure(
            *options.retrievalIndex, options.retrievalTopK, error)) {
      if (error && error->empty()) {
        *error =
            "retrieval index dimensions/topK do not match the RVC model";
      }
      return false;
    }
  }

  m_impl->contract = contract;
  m_impl->backend = options.backend;
  m_impl->pitchAlgorithm = options.pitch.algorithm;
  m_impl->retrievalIndex = options.retrievalIndex;
  m_impl->retrievalTopK = options.retrievalTopK;
  m_impl->ConfigureDownsampleFilter();
  const AudioSTFTMelConfig melConfig =
      options.pitch.algorithm == RealtimePitchAlgorithm::FCPE
          ? FCPEMelConfig()
          : RMVPEMelConfig();
  const size_t pitchSamples = contract.pitchInputSamples;
  if (!m_impl->pitchMel.Configure(melConfig, pitchSamples) ||
      !m_impl->outputResampler.Configure(
          static_cast<double>(contract.sampleRateHz),
          static_cast<double>(kRealtimeConversionInputRate)) ||
      !m_impl->ConfigureScratch(error)) {
    m_impl->ResetUnlocked();
    if (error && error->empty())
      *error = "pitch frontend scratch configuration failed";
    return false;
  }

  try {
    m_impl->admission = std::make_shared<spx::RuntimeAdmissionController>(
        options.runtimeAdmissionMaximumTrackedKeys);
    if (options.fixtureRuntime) {
      m_impl->runtime = options.fixtureRuntime;
    } else {
#if defined(__APPLE__)
      id<MTLDevice> device = MTLCreateSystemDefaultDevice();
      id<MTLCommandQueue> queue = device ? [device newCommandQueue] : nil;
      if (!device || !queue) {
        m_impl->ResetUnlocked();
        return SetError(error, "default Metal device/command queue unavailable");
      }
      auto production =
          std::make_shared<ProductionRuntime>(device, queue);
#else
      auto production =
          std::make_shared<ProductionRuntime>(options.deviceContext);
#endif
      if (!production->PrepareProduction(lowered, options, contract,
                                         m_impl->admission, error)) {
        m_impl->ResetUnlocked();
        return false;
      }
      m_impl->runtime = std::move(production);
    }
    if (!m_impl->runtime ||
        !m_impl->runtime->Prepare(contract, error)) {
      m_impl->ResetUnlocked();
      return false;
    }
    m_impl->runtime->GetPreparationSummary(
        &m_impl->preparationSummary);
    if (options.fixtureRuntime) {
      auto markFixtureStage =
          [&](RealtimePreparedStageCoverage *stage,
              uint64_t allocatedBytes) {
            stage->requestedBackend = options.backend;
            stage->allocatedBufferBytes = allocatedBytes;
            stage->executionReady = true;
          };
      markFixtureStage(
          &m_impl->preparationSummary.huBERT,
          contract.huBERTInputBytes + contract.huBERTOutputBytes);
      markFixtureStage(
          &m_impl->preparationSummary.pitch,
          contract.pitchInputBytes + contract.pitchOutputBytes);
      markFixtureStage(
          &m_impl->preparationSummary.rvc,
          contract.phoneBytes + contract.lengthBytes +
              contract.speakerBytes + contract.posteriorNoiseBytes +
              contract.pitchBytes + contract.pitchfBytes +
              contract.nsfNoiseBytes + contract.audioBytes);
      m_impl->preparationSummary.totalAllocatedBufferBytes =
          m_impl->preparationSummary.huBERT.allocatedBufferBytes +
          m_impl->preparationSummary.pitch.allocatedBufferBytes +
          m_impl->preparationSummary.rvc.allocatedBufferBytes;
      m_impl->preparationSummary.sharedMetalDeviceAndQueue = true;
      m_impl->preparationSummary.sharedRuntimeAdmissionController = true;
      m_impl->preparationSummary.executionReady = true;
    }
    m_impl->huBERTChannel = std::make_unique<PersistentTaskChannel>(
        m_impl->runtime, RealtimeWorkerKind::HuBERT);
    m_impl->pitchChannel = std::make_unique<PersistentTaskChannel>(
        m_impl->runtime, RealtimeWorkerKind::Pitch);
  } catch (...) {
    m_impl->ResetUnlocked();
    return SetError(error,
                    "realtime runtime/worker construction was rejected");
  }

  m_impl->prepared.store(true, std::memory_order_release);
  if (error)
    error->clear();
  return true;
}

void RealtimeConversionPipeline::Reset() noexcept {
  if (!m_impl)
    return;
  std::lock_guard lock(m_impl->processMutex);
  m_impl->ResetUnlocked();
}

bool RealtimeConversionPipeline::Process(
    const float *input48kMono, size_t inputFrames, float *output48kMono,
    size_t outputCapacity,
    const RealtimeConversionProcessParameters &parameters,
    RealtimeConversionProcessResult *result, std::string *error) {
  if (!m_impl)
    return SetError(error, "realtime conversion pipeline is unavailable");
  std::lock_guard lock(m_impl->processMutex);
  if (error)
    error->clear();
  if (!m_impl->prepared.load(std::memory_order_acquire) ||
      !m_impl->runtime || !m_impl->huBERTChannel ||
      !m_impl->pitchChannel) {
    return SetError(error, "realtime conversion pipeline is not prepared");
  }
  if (!input48kMono || !output48kMono ||
      inputFrames != m_impl->contract.inputFrames48k ||
      outputCapacity < m_impl->contract.outputFrames48k) {
    return SetError(error,
                    "Process block does not match the prepared fixed shape");
  }
  if (!AllFinite(input48kMono, inputFrames)) {
    return SetError(error, "non-finite microphone input was rejected");
  }
  if (!std::isfinite(parameters.pitchSemitones) ||
      parameters.pitchSemitones < -24.0f ||
      parameters.pitchSemitones > 24.0f ||
      !std::isfinite(parameters.formantSemitones) ||
      parameters.formantSemitones < -12.0f ||
      parameters.formantSemitones > 12.0f ||
      !std::isfinite(parameters.indexRate) ||
      parameters.indexRate < 0.0f || parameters.indexRate > 1.0f ||
      !std::isfinite(parameters.rmsMix) || parameters.rmsMix < 0.0f ||
      parameters.rmsMix > 1.0f ||
      parameters.crossfadeMilliseconds < 10u ||
      parameters.crossfadeMilliseconds > 150u ||
      parameters.crossfadeMilliseconds % 10u != 0u ||
      parameters.crossfadeMilliseconds / 10u !=
          m_impl->contract.crossfadeFrames100Hz ||
      parameters.speakerId < 0 ||
      static_cast<uint64_t>(parameters.speakerId) >=
          m_impl->contract.speakerCount) {
    return SetError(error, "Process parameters are out of bounds");
  }
  if (m_impl->contract.synthesisFrames !=
      m_impl->contract.returnFrames) {
    RVCFormantSpecialization specialization;
    if (!ResolveRVCFormantSpecialization(
            parameters.formantSemitones,
            m_impl->contract.sampleRateHz,
            m_impl->contract.returnFrames,
            &specialization, error) ||
        specialization.synthesisFrames !=
            m_impl->contract.synthesisFrames) {
      return SetError(
          error,
          "legacy formant requires its precompiled synthesis specialization");
    }
  }
  const uint64_t totalBegin = NowNanoseconds();
  const uint64_t enqueueMonotonicNs =
      parameters.enqueueMonotonicNs == 0u
          ? totalBegin
          : parameters.enqueueMonotonicNs;
  if (enqueueMonotonicNs > totalBegin) {
    return SetError(
        error,
        "Process enqueue timestamp is in the steady-clock future");
  }
  const uint64_t deadlineMonotonicNs = SaturatingAdd(
      enqueueMonotonicNs,
      kRealtimeConversionReleaseDeadlineNanoseconds);
  m_impl->processParameters = parameters;
  m_impl->processResult = {};
  m_impl->processTiming.enqueueMonotonicNs = enqueueMonotonicNs;
  m_impl->processTiming.deadlineMonotonicNs = deadlineMonotonicNs;
  m_impl->processTiming.xrunDelta = parameters.observedXrunDelta;
  m_impl->processSequence = ++m_impl->sequence;
  m_impl->processResult.sequence = m_impl->processSequence;
  m_impl->processResult.enqueueMonotonicNs = enqueueMonotonicNs;
  m_impl->processResult.deadlineMonotonicNs = deadlineMonotonicNs;
  m_impl->processResult.inputFrames = inputFrames;
  m_impl->processResult.analysisFrames =
      m_impl->contract.analysisFrames16k;
  m_impl->processResult.contentFrames =
      m_impl->contract.contentFrames;
  m_impl->processResult.pitchDecodedFrames =
      m_impl->contract.usesF0 ? m_impl->contract.pitchFrames : 0u;
  m_impl->processResult.f0CacheInputFrames =
      m_impl->contract.usesF0 ? m_impl->contract.pitchFrames : 0u;
  m_impl->processResult.outputCandidateFrames =
      m_impl->contract.outputCandidateFrames48k;
  m_impl->processResult.phaseVocoderRequested =
      parameters.phaseVocoder;

  m_impl->Downsample48kTo16k(input48kMono);
  m_impl->StageHistories(input48kMono);

  uint64_t huBERTTicket = 0u;
  uint64_t pitchTicket = 0u;
  const uint64_t frontendBegin = NowNanoseconds();
  if (!m_impl->huBERTChannel->Submit(&Impl::HuBERTJob, m_impl.get(),
                                     &huBERTTicket, error) ||
      !m_impl->pitchChannel->Submit(&Impl::PitchJob, m_impl.get(),
                                    &pitchTicket, error)) {
    if (huBERTTicket != 0u)
      m_impl->huBERTChannel->Wait(huBERTTicket);
    if (pitchTicket != 0u)
      m_impl->pitchChannel->Wait(pitchTicket);
    return false;
  }
  const bool huBERTSucceeded =
      m_impl->huBERTChannel->Wait(huBERTTicket);
  const bool pitchSucceeded =
      m_impl->pitchChannel->Wait(pitchTicket);
  m_impl->processResult.frontendParallelWallMilliseconds =
      ElapsedMilliseconds(frontendBegin, NowNanoseconds());
  if (!huBERTSucceeded || !pitchSucceeded) {
    return SetError(
        error,
        !huBERTSucceeded ? m_impl->huBERTError : m_impl->pitchError);
  }

  if (m_impl->retrievalIndex && parameters.indexRate > 0.0f) {
    m_impl->retrievalError.clear();
    float *tail =
        m_impl->phoneFP32.data() +
        m_impl->contract.retrievalBeginFrame *
            static_cast<size_t>(m_impl->contract.contentDimensions);
    if (!m_impl->retrievalIndex->SearchBlend(
            tail, m_impl->contract.retrievalFrameCount, tail,
            m_impl->retrievalWorkspace, m_impl->retrievalTopK,
            parameters.indexRate, &m_impl->retrievalError)) {
      return SetError(error, m_impl->retrievalError);
    }
    m_impl->processResult.retrievalApplied = true;
    m_impl->processResult.retrievalBeginFrame =
        m_impl->contract.retrievalBeginFrame;
    m_impl->processResult.retrievalFrameCount =
        m_impl->contract.retrievalFrameCount;
  }
  if (!ConvertFloat32ToFP16(
          m_impl->phoneFP32.data(), m_impl->phoneFP16.data(),
          m_impl->phoneFP16.size())) {
    return SetError(error,
                    "retrieved phone tensor failed guarded FP16 conversion");
  }

  size_t stagedF0Cache = m_impl->activeF0Cache;
  if (m_impl->contract.usesF0) {
    stagedF0Cache = 1u - m_impl->activeF0Cache;
    m_impl->f0Caches[stagedF0Cache] =
        m_impl->f0Caches[m_impl->activeF0Cache];
    if (!m_impl->f0Caches[stagedF0Cache].Update(
            m_impl->decodedPitchHz.data(),
            m_impl->contract.pitchFrames,
            m_impl->contract.analysisFrames16k,
            parameters.pitchSemitones -
                (m_impl->contract.synthesisFrames ==
                         m_impl->contract.returnFrames
                     ? 0.0f
                     : parameters.formantSemitones)) ||
        !m_impl->f0Caches[stagedF0Cache].ReadTail(
            m_impl->contract.contentFrames,
            m_impl->pitchCoarse.data(),
            m_impl->pitchContinuous.data())) {
      return SetError(error, "realtime F0 cache update/read contract failed");
    }
    const float synthesisScale =
        static_cast<float>(m_impl->contract.synthesisFrames) /
        static_cast<float>(m_impl->contract.returnFrames);
    for (float &pitchValue : m_impl->pitchContinuous)
      pitchValue *= synthesisScale;
  }

  uint64_t nextRandomState = m_impl->randomState;
  m_impl->rvcError.clear();
  const uint64_t rvcBegin = NowNanoseconds();
  if (!m_impl->WriteRVCInputsAndExecute(&nextRandomState,
                                        &m_impl->rvcError)) {
    return SetError(error, m_impl->rvcError);
  }
  m_impl->processResult.rvcWallMilliseconds =
      ElapsedMilliseconds(rvcBegin, NowNanoseconds());
  if (!AllFinite(m_impl->modelAudio.data(),
                 m_impl->modelAudio.size())) {
    return SetError(error, "RVC produced non-finite converted audio");
  }

  if (!m_impl->ResampleCompleteCandidate(
          parameters.formantSemitones)) {
    return SetError(
        error,
        "model-rate conversion did not produce "
        "the prepared fixed-shape candidate block");
  }
  if (m_impl->contract.synthesisFrames ==
          m_impl->contract.returnFrames &&
      !m_impl->formantShifter.Process(
          m_impl->outputCandidate.data(),
          m_impl->outputCandidate.size(),
          parameters.formantSemitones)) {
    return SetError(
        error,
        "realtime spectral-envelope formant processing failed");
  }
  if (!AllFinite(m_impl->outputCandidate.data(),
                 m_impl->outputCandidate.size())) {
    return SetError(error,
                    "model-rate to 48 kHz conversion produced non-finite "
                    "audio");
  }
  RMSLevelMatcher stagedMatcher = m_impl->rmsMatcher;
  stagedMatcher.Process(
      m_impl->inputReferenceStaged.data() +
          static_cast<size_t>(
              m_impl->contract.retrievalBeginFrame) *
              480u,
      m_impl->outputCandidate.data(), m_impl->rmsCandidate.data(),
      m_impl->rmsCandidate.size(), parameters.rmsMix);

  const size_t overlapFrames = std::min(
      kRealtimeConversionMaximumOverlapFrames,
      static_cast<size_t>(
          m_impl->contract.solaBufferFrames100Hz) *
          480u);
  const size_t written = m_impl->sola.Process(
      m_impl->rmsCandidate.data(), m_impl->rmsCandidate.size(),
      m_impl->outputStaged.data(), m_impl->outputStaged.size(),
      overlapFrames, kRealtimeConversionSOLASearchFrames,
      m_impl->contract.outputFrames48k, parameters.phaseVocoder);
  if (written != m_impl->contract.outputFrames48k ||
      !AllFinite(m_impl->outputStaged.data(), written)) {
    return SetError(error,
                    "SOLA did not produce one finite prepared output block");
  }

  // Commit stream state only after the converted block is complete. The
  // caller's destination and result remain untouched on every earlier error.
  m_impl->historyCommitted = m_impl->historyStaged;
  m_impl->downsampleHistoryCommitted =
      m_impl->downsampleHistoryStaged;
  m_impl->inputReferenceCommitted =
      m_impl->inputReferenceStaged;
  if (m_impl->contract.usesF0)
    m_impl->activeF0Cache = stagedF0Cache;
  m_impl->randomState = nextRandomState;
  m_impl->rmsMatcher = stagedMatcher;

  m_impl->processResult.outputFrames = written;
  m_impl->processResult.solaOffsetFrames = m_impl->sola.LastOffset();
  m_impl->processResult.solaOverlapFrames = overlapFrames;
  const uint64_t totalEnd = NowNanoseconds();
  m_impl->processResult.totalWallMilliseconds =
      ElapsedMilliseconds(totalBegin, totalEnd);
  m_impl->processResult.deadlineMissed =
      totalEnd > deadlineMonotonicNs;
  std::copy_n(m_impl->outputStaged.data(), written, output48kMono);
  if (result)
    *result = m_impl->processResult;
  if (error)
    error->clear();
  return true;
}

bool RealtimeConversionPipeline::IsPrepared() const noexcept {
  return m_impl &&
         m_impl->prepared.load(std::memory_order_acquire);
}

const RealtimeConversionTensorContract &
RealtimeConversionPipeline::Contract() const noexcept {
  static const RealtimeConversionTensorContract empty;
  return m_impl ? m_impl->contract : empty;
}

const RealtimeConversionPreparationSummary &
RealtimeConversionPipeline::PreparationSummary() const noexcept {
  static const RealtimeConversionPreparationSummary empty;
  return m_impl ? m_impl->preparationSummary : empty;
}

const char *ToString(RealtimePitchAlgorithm algorithm) {
  switch (algorithm) {
  case RealtimePitchAlgorithm::FCPE:
    return "FCPE";
  case RealtimePitchAlgorithm::RMVPE:
    return "RMVPE";
  }
  return "Unknown";
}

const char *ToString(RealtimeConversionBackend backend) {
  switch (backend) {
  case RealtimeConversionBackend::Auto:
    return "Auto";
  case RealtimeConversionBackend::SP12:
    return "SP12";
  case RealtimeConversionBackend::SP4:
    return "SP4";
  case RealtimeConversionBackend::MPSGraph:
    return "MPSGraph";
  }
  return "Unknown";
}

} // namespace auralis
