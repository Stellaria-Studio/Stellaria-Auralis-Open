#include "AudioDSP.h"
#include "RealtimeConversionPipeline.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

bool Require(bool condition, const std::string &message) {
  if (!condition)
    std::cerr << "[RealtimeConversionPipelineTests] " << message << '\n';
  return condition;
}

void WriteU8(std::vector<uint8_t> *bytes, uint8_t value) {
  bytes->push_back(value);
}

void WriteU32(std::vector<uint8_t> *bytes, uint32_t value) {
  for (unsigned shift = 0u; shift < 32u; shift += 8u)
    bytes->push_back(static_cast<uint8_t>(value >> shift));
}

void WriteI32(std::vector<uint8_t> *bytes, int32_t value) {
  uint32_t bits = 0u;
  std::memcpy(&bits, &value, sizeof(bits));
  WriteU32(bytes, bits);
}

void WriteU64(std::vector<uint8_t> *bytes, uint64_t value) {
  for (unsigned shift = 0u; shift < 64u; shift += 8u)
    bytes->push_back(static_cast<uint8_t>(value >> shift));
}

void WriteI64(std::vector<uint8_t> *bytes, int64_t value) {
  uint64_t bits = 0u;
  std::memcpy(&bits, &value, sizeof(bits));
  WriteU64(bytes, bits);
}

void WriteFloat(std::vector<uint8_t> *bytes, float value) {
  uint32_t bits = 0u;
  std::memcpy(&bits, &value, sizeof(bits));
  WriteU32(bytes, bits);
}

void WriteFourCC(std::vector<uint8_t> *bytes, const char value[5]) {
  bytes->insert(bytes->end(), value, value + 4);
}

void WriteIndexHeader(std::vector<uint8_t> *bytes, uint32_t dimensions,
                      uint64_t total) {
  WriteI32(bytes, static_cast<int32_t>(dimensions));
  WriteI64(bytes, static_cast<int64_t>(total));
  WriteI64(bytes, int64_t{1} << 20);
  WriteI64(bytes, int64_t{1} << 20);
  WriteU8(bytes, 1u);
  WriteI32(bytes, 1); // faiss::METRIC_L2
}

std::vector<uint8_t> BuildRetrievalFixture(uint32_t dimensions) {
  constexpr uint64_t vectorCount = 8u;
  std::vector<uint8_t> bytes;
  WriteFourCC(&bytes, "IwFl");
  WriteIndexHeader(&bytes, dimensions, vectorCount);
  WriteU64(&bytes, 1u); // nlist
  WriteU64(&bytes, 1u); // nprobe

  WriteFourCC(&bytes, "IxF2");
  WriteIndexHeader(&bytes, dimensions, 1u);
  WriteU64(&bytes, dimensions);
  for (uint32_t dimension = 0u; dimension < dimensions; ++dimension)
    WriteFloat(&bytes, 0.0f);

  WriteU8(&bytes, 0u);  // DirectMap::NoMap
  WriteU64(&bytes, 0u); // empty direct-map array
  WriteFourCC(&bytes, "ilar");
  WriteU64(&bytes, 1u);
  WriteU64(&bytes, static_cast<uint64_t>(dimensions) * sizeof(float));
  WriteFourCC(&bytes, "full");
  WriteU64(&bytes, 1u);
  WriteU64(&bytes, vectorCount);
  for (uint64_t row = 0u; row < vectorCount; ++row) {
    const float value = static_cast<float>(row + 1u) * 0.125f;
    for (uint32_t dimension = 0u; dimension < dimensions; ++dimension)
      WriteFloat(&bytes, value);
  }
  for (uint64_t row = 0u; row < vectorCount; ++row)
    WriteI64(&bytes, static_cast<int64_t>(row));
  return bytes;
}

std::shared_ptr<auralis::RVCRetrievalIndex>
CreateRetrievalFixture(const std::filesystem::path &directory,
                       std::string *error) {
  const std::filesystem::path path = directory / "pipeline.index";
  const std::vector<uint8_t> bytes = BuildRetrievalFixture(256u);
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  if (!stream) {
    if (error)
      *error = "cannot write retrieval fixture";
    return {};
  }
  stream.write(reinterpret_cast<const char *>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
  stream.close();
  auto index = std::make_shared<auralis::RVCRetrievalIndex>();
  if (!index->Load(path, 256u, error))
    return {};
  return index;
}

auralis::RVCCompositeLoweringResult SyntheticLowering(
    uint32_t synthesisFrames = 9u) {
  auralis::RVCCompositeLoweringResult lowered;
  lowered.coverage.sourceBindingsValidated = true;
  lowered.coverage.staticWeightsMaterialized = true;
  lowered.coverage.dependenciesRewritten = true;
  lowered.coverage.graphCompiledAndValidated = true;
  const auto add =
      [&](std::string semantic, spx::TensorDataType dataType,
          std::initializer_list<int64_t> shape,
          auralis::RVCPreparedResourceKind kind) {
        auralis::RVCPreparedResource resource;
        resource.bindlessIndex =
            static_cast<uint32_t>(lowered.resources.size());
        resource.kind = kind;
        resource.semantic = semantic;
        resource.name = semantic;
        resource.dataType = dataType;
        resource.layout = spx::TensorLayout::Contiguous;
        uint64_t elements = 1u;
        for (const int64_t dimension : shape)
          elements *= static_cast<uint64_t>(dimension);
        const uint64_t elementBytes =
            dataType == spx::TensorDataType::Float16
                ? sizeof(uint16_t)
                : dataType == spx::TensorDataType::Float32
                      ? sizeof(float)
                      : sizeof(int64_t);
        resource.byteSize = elements * elementBytes;
        resource.shape.assign(shape.begin(), shape.end());
        resource.persistent = 0u;
        lowered.resources.push_back(std::move(resource));
      };
  add("activation:phone", spx::TensorDataType::Float16, {1, 259, 256},
      auralis::RVCPreparedResourceKind::ModelInput);
  add("activation:length", spx::TensorDataType::Int64, {1},
      auralis::RVCPreparedResourceKind::ModelInput);
  add("activation:sid", spx::TensorDataType::Int64, {1},
      auralis::RVCPreparedResourceKind::ModelInput);
  add("activation:posterior_noise", spx::TensorDataType::Float16,
      {1, 192, 33}, auralis::RVCPreparedResourceKind::ModelInput);
  add("activation:decoder.latent_tail", spx::TensorDataType::Float16,
      {1, 192, 9}, auralis::RVCPreparedResourceKind::Activation);
  add("activation:decoder.latent_resampled", spx::TensorDataType::Float16,
      {1, 192, static_cast<int64_t>(synthesisFrames)},
      auralis::RVCPreparedResourceKind::Activation);
  add("activation:pitch", spx::TensorDataType::Int64, {1, 259},
      auralis::RVCPreparedResourceKind::ModelInput);
  add("activation:pitchf", spx::TensorDataType::Float32, {1, 259},
      auralis::RVCPreparedResourceKind::ModelInput);
  add("activation:nsf_noise", spx::TensorDataType::Float16, {1, 3600, 1},
      auralis::RVCPreparedResourceKind::ModelInput);
  add("activation:decoder.harmonic_source_raw",
      spx::TensorDataType::Float16, {1, 1, 3600},
      auralis::RVCPreparedResourceKind::Activation);
  add("activation:decoder.harmonic_source",
      spx::TensorDataType::Float16,
      {1, 1, static_cast<int64_t>(synthesisFrames * 400u)},
      auralis::RVCPreparedResourceKind::Activation);
  add("activation:audio", spx::TensorDataType::Float32,
      {1, 1, static_cast<int64_t>(synthesisFrames * 400u)},
      auralis::RVCPreparedResourceKind::ModelOutput);
  return lowered;
}

auralis::RVCModelInfo SyntheticModel() {
  auralis::RVCModelInfo model;
  model.name = "fixture-v1-40k";
  model.version = "v1";
  model.sampleRate = "40k";
  model.contentDimensions = 256u;
  model.usesF0 = true;
  model.config.resize(18u);
  for (auto &value : model.config) {
    value.kind = auralis::RVCConfigValue::Kind::Integer;
    value.integer = 1;
  }
  model.config[2].integer = 192;
  model.config[15].integer = 1;
  return model;
}

class FixtureRuntime final
    : public auralis::RealtimeConversionFixtureRuntime {
public:
  bool Prepare(
      const auralis::RealtimeConversionTensorContract &contract,
      std::string *error) override {
    preparedContract = contract;
    prepared = contract.huBERTInputBytes ==
                       auralis::kRealtimeConversionHistoryFrames *
                           sizeof(uint16_t) &&
                   contract.huBERTOutputBytes ==
                       259u * 256u * sizeof(uint16_t) &&
                   contract.pitchInputBytes ==
                       12u * 128u * sizeof(uint16_t) &&
                   contract.pitchOutputBytes ==
                       12u * 360u * sizeof(uint16_t) &&
                   contract.phoneBytes == contract.huBERTOutputBytes &&
                   contract.posteriorNoiseBytes ==
                       192u * 33u * sizeof(uint16_t) &&
                   contract.returnFrames == 9u &&
                   contract.baseOutputSamples == 3600u &&
                   contract.synthesisFrames >= 5u &&
                   contract.synthesisFrames <= 18u &&
                   contract.outputSamples ==
                       contract.synthesisFrames * 400u &&
                   contract.audioBytes ==
                       contract.outputSamples * sizeof(float);
    if (!prepared && error)
      *error = "fixture rejected pipeline byte contract";
    return prepared;
  }

  bool ExecuteHuBERT(
      const auralis::RealtimeHuBERTInvocation &invocation,
      auralis::RealtimeStageRouteReport *report,
      std::string *error) override {
    ActiveCall active(*this);
    {
      std::lock_guard lock(captureMutex);
      huBERTThreads.push_back(std::this_thread::get_id());
      huBERTHistories.emplace_back(invocation.inputFP16,
                                  invocation.inputFP16 +
                                      invocation.inputElements);
      huBERTTimings.push_back(invocation.timing);
    }
    if (!prepared || !report || !invocation.inputFP16 ||
        invocation.inputElements !=
            auralis::kRealtimeConversionHistoryFrames ||
        !invocation.outputFP16 ||
        invocation.outputElements != 259u * 256u) {
      if (error)
        *error = "fixture HuBERT shape mismatch";
      return false;
    }
    const float zero = 0.0f;
    uint16_t halfZero = 0u;
    if (!auralis::ConvertFloat32ToFP16(&zero, &halfZero, 1u))
      return false;
    std::fill_n(invocation.outputFP16, invocation.outputElements, halfZero);
    std::this_thread::sleep_for(std::chrono::milliseconds(24));
    report->streamId = invocation.streamId;
    report->sequence = invocation.sequence;
    report->totalNodeCount = 221u;
    report->completedNodeCount = 221u;
    report->nativeNodeCount = 200u;
    report->mpsGraphNodeCount = 39u;
    report->completedWaveCount = 20u;
    report->maximumConcurrentWidth = 12u;
    return true;
  }

  bool ExecutePitch(
      const auralis::RealtimePitchInvocation &invocation,
      auralis::RealtimeStageRouteReport *report,
      std::string *error) override {
    ActiveCall active(*this);
    {
      std::lock_guard lock(captureMutex);
      pitchThreads.push_back(std::this_thread::get_id());
      pitchInputElements = invocation.inputElements;
      pitchOutputElements = invocation.outputElements;
      pitchFrames = invocation.frameCount;
      pitchTimings.push_back(invocation.timing);
    }
    if (!prepared || !report || invocation.algorithm !=
                                    auralis::RealtimePitchAlgorithm::FCPE ||
        !invocation.inputFP16 || invocation.inputElements != 12u * 128u ||
        !invocation.outputFP16 ||
        invocation.outputElements != 12u * 360u ||
        invocation.frameCount != 12u) {
      if (error)
        *error = "fixture pitch shape mismatch";
      return false;
    }
    const float zero = 0.0f;
    // The Windows realtime FCPE path treats confidence >= 0.006 as voiced.
    // A 0.01 fixture catches accidental use of the older 0.05 cutoff.
    const float peak = 0.01f;
    uint16_t halfZero = 0u;
    uint16_t halfPeak = 0u;
    if (!auralis::ConvertFloat32ToFP16(&zero, &halfZero, 1u) ||
        !auralis::ConvertFloat32ToFP16(&peak, &halfPeak, 1u)) {
      return false;
    }
    std::fill_n(invocation.outputFP16, invocation.outputElements, halfZero);
    for (size_t frame = 0u; frame < invocation.frameCount; ++frame)
      invocation.outputFP16[frame * 360u + 120u] = halfPeak;
    std::this_thread::sleep_for(std::chrono::milliseconds(24));
    report->streamId = invocation.streamId;
    report->sequence = invocation.sequence;
    report->totalNodeCount = 58u;
    report->completedNodeCount = 58u;
    report->nativeNodeCount = 58u;
    report->completedWaveCount = 10u;
    report->maximumConcurrentWidth = 5u;
    return true;
  }

  bool ExecuteRVC(
      const auralis::RealtimeRVCInvocation &invocation,
      auralis::RealtimeStageRouteReport *report,
      std::string *error) override {
    ++rvcCalls;
    if (!prepared || !report || !invocation.phoneFP16 ||
        invocation.phoneElements != 259u * 256u ||
        !invocation.length || invocation.lengthElements != 1u ||
        invocation.length[0] != 259 ||
        !invocation.speaker || invocation.speakerElements != 1u ||
        invocation.speaker[0] != 0 ||
        !invocation.posteriorNoiseFP16 ||
        invocation.posteriorNoiseElements != 192u * 33u ||
        !invocation.pitch || invocation.pitchElements != 259u ||
        !invocation.pitchf || invocation.pitchfElements != 259u ||
        !invocation.nsfNoiseFP16 ||
        invocation.nsfNoiseElements != 3600u ||
        !invocation.audioFP32 ||
        invocation.audioElements != preparedContract.outputSamples ||
        !invocation.usesF0) {
      if (error)
        *error = "fixture RVC byte contract mismatch";
      return false;
    }
    bool boundedNoise = true;
    for (size_t index = 0u;
         index < invocation.posteriorNoiseElements; ++index) {
      float value = 0.0f;
      boundedNoise =
          boundedNoise &&
          auralis::ConvertFP16ToFloat32(
              invocation.posteriorNoiseFP16 + index, &value, 1u) &&
          std::isfinite(value) && std::fabs(value) <= 0.667f;
    }
    for (size_t index = 0u;
         index < invocation.nsfNoiseElements; ++index) {
      float value = 0.0f;
      boundedNoise =
          boundedNoise &&
          auralis::ConvertFP16ToFloat32(
              invocation.nsfNoiseFP16 + index, &value, 1u) &&
          std::isfinite(value) && std::fabs(value) <= 0.0031f;
    }
    boundedNoiseObserved = boundedNoise;
    if (!boundedNoise) {
      if (error)
        *error = "fixture observed unbounded or non-finite local noise";
      return false;
    }
    {
      std::lock_guard lock(captureMutex);
      rvcTimings.push_back(invocation.timing);
      capturedPhone.resize(invocation.phoneElements);
      if (!auralis::ConvertFP16ToFloat32(
              invocation.phoneFP16, capturedPhone.data(),
              capturedPhone.size())) {
        if (error)
          *error = "fixture phone tensor is non-finite";
        return false;
      }
      capturedPitchfHistory.emplace_back(
          invocation.pitchf,
          invocation.pitchf + invocation.pitchfElements);
      capturedPitchHistory.emplace_back(
          invocation.pitch,
          invocation.pitch + invocation.pitchElements);
    }
    if (failRVC.exchange(false)) {
      if (error)
        *error = "intentional fixture synthesis failure";
      return false;
    }
    constexpr double pi = 3.14159265358979323846;
    for (size_t sample = 0u; sample < invocation.audioElements; ++sample) {
      invocation.audioFP32[sample] = static_cast<float>(
          0.2 * std::sin(2.0 * pi * 220.0 *
                         static_cast<double>(sample) / 40000.0));
    }
    report->streamId = invocation.streamId;
    report->sequence = invocation.sequence;
    report->totalNodeCount = 447u;
    report->completedNodeCount = 447u;
    report->nativeNodeCount = 419u;
    report->mpsGraphNodeCount = 50u;
    report->completedWaveCount = 100u;
    report->maximumConcurrentWidth = 13u;
    return true;
  }

  void WorkerThreadStarted(
      auralis::RealtimeWorkerKind) noexcept override {
    ++workerStarts;
  }

  void WorkerThreadStopped(
      auralis::RealtimeWorkerKind) noexcept override {
    ++workerStops;
  }

  void Reset() noexcept override { ++resetCalls; }

  struct ActiveCall {
    explicit ActiveCall(FixtureRuntime &owner) : runtime(owner) {
      const int value = ++runtime.activeFrontendCalls;
      int observed = runtime.maximumConcurrentFrontendCalls.load();
      while (value > observed &&
             !runtime.maximumConcurrentFrontendCalls.compare_exchange_weak(
                 observed, value)) {
      }
    }
    ~ActiveCall() { --runtime.activeFrontendCalls; }
    FixtureRuntime &runtime;
  };

  auralis::RealtimeConversionTensorContract preparedContract;
  bool prepared = false;
  std::atomic<bool> failRVC{false};
  std::atomic<int> workerStarts{0};
  std::atomic<int> workerStops{0};
  std::atomic<int> resetCalls{0};
  std::atomic<int> rvcCalls{0};
  std::atomic<int> activeFrontendCalls{0};
  std::atomic<int> maximumConcurrentFrontendCalls{0};
  std::atomic<bool> boundedNoiseObserved{false};
  std::mutex captureMutex;
  std::vector<std::thread::id> huBERTThreads;
  std::vector<std::thread::id> pitchThreads;
  std::vector<std::vector<uint16_t>> huBERTHistories;
  std::vector<auralis::RealtimeInferenceTiming> huBERTTimings;
  std::vector<auralis::RealtimeInferenceTiming> pitchTimings;
  std::vector<auralis::RealtimeInferenceTiming> rvcTimings;
  std::vector<float> capturedPhone;
  std::vector<std::vector<float>> capturedPitchfHistory;
  std::vector<std::vector<int64_t>> capturedPitchHistory;
  size_t pitchInputElements = 0u;
  size_t pitchOutputElements = 0u;
  size_t pitchFrames = 0u;
};

bool FiniteNonSilent(const std::vector<float> &audio) {
  bool nonSilent = false;
  for (float sample : audio) {
    if (!std::isfinite(sample))
      return false;
    nonSilent = nonSilent || std::fabs(sample) > 1.0e-5f;
  }
  return nonSilent;
}

bool TestPipeline(const std::filesystem::path &directory) {
  std::string error;
  const auto index = CreateRetrievalFixture(directory, &error);
  if (!Require(index != nullptr, "retrieval fixture failed: " + error))
    return false;
  auto fixture = std::make_shared<FixtureRuntime>();

  {
    auralis::RealtimeConversionPipeline pipeline;
    auralis::RealtimeConversionPrepareOptions options;
    options.backend = auralis::RealtimeConversionBackend::SP12;
    options.pitch.algorithm = auralis::RealtimePitchAlgorithm::FCPE;
    options.retrievalIndex = index;
    options.retrievalTopK = 8u;
    options.fixtureRuntime = fixture;
    const auto lowered = SyntheticLowering();
    const auto model = SyntheticModel();
    if (!Require(pipeline.Prepare(lowered, model, options, &error),
                 "pipeline Prepare rejected fixture: " + error) ||
        !Require(pipeline.IsPrepared(),
                 "pipeline did not publish preparation readiness") ||
        !Require(fixture->workerStarts.load() == 2,
                 "exactly two persistent frontend workers must start")) {
      return false;
    }

    const auto &contract = pipeline.Contract();
    const auto &summary = pipeline.PreparationSummary();
    if (!Require(contract.huBERTInputBytes == 41440u * sizeof(uint16_t) &&
                     contract.phoneBytes == 259u * 256u * sizeof(uint16_t) &&
                     contract.pitchInputBytes ==
                         12u * 128u * sizeof(uint16_t) &&
                     contract.pitchOutputBytes ==
                         12u * 360u * sizeof(uint16_t) &&
                     contract.posteriorNoiseBytes ==
                         192u * 33u * sizeof(uint16_t) &&
                     contract.nsfNoiseBytes ==
                         3600u * sizeof(uint16_t) &&
                     contract.audioBytes == 3600u * sizeof(float),
                 "published resource-byte contract is incomplete") ||
        !Require(summary.executionReady &&
                     summary.huBERT.executionReady &&
                     summary.pitch.executionReady &&
                     summary.rvc.executionReady &&
                     summary.sharedMetalDeviceAndQueue &&
                     summary.sharedRuntimeAdmissionController &&
                     summary.totalAllocatedBufferBytes != 0u,
                 "pipeline preparation summary is not Engine-ready")) {
      return false;
    }

    auralis::RealtimeConversionProcessParameters parameters;
    parameters.indexRate = 1.0f;
    parameters.rmsMix = 1.0f;
    parameters.crossfadeMilliseconds = 20u;
    const uint64_t timingNow = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    parameters.enqueueMonotonicNs = timingNow - 1000000u;
    parameters.observedXrunDelta = 3u;
    std::vector<float> firstInput(
        auralis::kRealtimeConversionInputFrames, 0.1f);
    std::vector<float> firstOutput(
        auralis::kRealtimeConversionOutputFrames, -77.0f);
    auralis::RealtimeConversionProcessResult firstResult;
    if (!Require(pipeline.Process(
                     firstInput.data(), firstInput.size(), firstOutput.data(),
                     firstOutput.size(), parameters, &firstResult, &error),
                 "first fixed block failed: " + error) ||
        !Require(FiniteNonSilent(firstOutput),
                 "successful conversion is not finite/non-silent") ||
        !Require(firstResult.analysisFrames == 960u &&
                     firstResult.contentFrames == 259u &&
                     firstResult.pitchDecodedFrames == 12u &&
                     firstResult.f0CacheInputFrames == 12u &&
                     firstResult.retrievalApplied &&
                     firstResult.retrievalBeginFrame == 250u &&
                     firstResult.retrievalFrameCount == 9u &&
                     firstResult.outputCandidateFrames == 4320u &&
                     firstResult.outputFrames == 2880u &&
                     firstResult.solaOverlapFrames == 960u &&
                     firstResult.solaOffsetFrames <= 480u &&
                     firstResult.huBERT.requestedBackend ==
                         auralis::RealtimeConversionBackend::SP12 &&
                     firstResult.pitch.requestedBackend ==
                         auralis::RealtimeConversionBackend::SP12 &&
                     firstResult.rvc.requestedBackend ==
                         auralis::RealtimeConversionBackend::SP12 &&
                     firstResult.enqueueMonotonicNs ==
                         parameters.enqueueMonotonicNs &&
                     firstResult.deadlineMonotonicNs ==
                         parameters.enqueueMonotonicNs +
                             auralis::
                                 kRealtimeConversionReleaseDeadlineNanoseconds &&
                     !firstResult.deadlineMissed &&
                     firstResult.huBERT.sequence == firstResult.sequence &&
                     firstResult.pitch.sequence == firstResult.sequence &&
                     firstResult.rvc.sequence == firstResult.sequence,
                 "fixed realtime Process report contract is wrong") ||
        !Require(fixture->boundedNoiseObserved.load(),
                 "local PRNG noise was not finite and bounded") ||
        !Require(fixture->maximumConcurrentFrontendCalls.load() == 2,
                 "HuBERT and pitch did not overlap on persistent workers") ||
        !Require(firstResult.frontendParallelWallMilliseconds + 12.0f <
                     firstResult.huBERTWallMilliseconds +
                         firstResult.pitchWallMilliseconds,
                 "frontend wall time does not show parallel execution")) {
      return false;
    }

    {
      std::lock_guard lock(fixture->captureMutex);
      if (!Require(fixture->pitchInputElements == 12u * 128u &&
                       fixture->pitchOutputElements == 12u * 360u &&
                       fixture->pitchFrames == 12u,
                   "FCPE input/output/cache shape was not forwarded") ||
          !Require(fixture->huBERTHistories.size() == 1u &&
                       fixture->huBERTThreads.size() == 1u &&
                       fixture->pitchThreads.size() == 1u &&
                       fixture->huBERTThreads.front() !=
                           fixture->pitchThreads.front() &&
                       fixture->huBERTTimings.size() == 1u &&
                       fixture->pitchTimings.size() == 1u &&
                       fixture->rvcTimings.size() == 1u &&
                       fixture->huBERTTimings.front().enqueueMonotonicNs ==
                           firstResult.enqueueMonotonicNs &&
                       fixture->pitchTimings.front().enqueueMonotonicNs ==
                           firstResult.enqueueMonotonicNs &&
                       fixture->rvcTimings.front().enqueueMonotonicNs ==
                           firstResult.enqueueMonotonicNs &&
                       fixture->huBERTTimings.front().deadlineMonotonicNs ==
                           firstResult.deadlineMonotonicNs &&
                       fixture->pitchTimings.front().deadlineMonotonicNs ==
                           firstResult.deadlineMonotonicNs &&
                       fixture->rvcTimings.front().deadlineMonotonicNs ==
                           firstResult.deadlineMonotonicNs &&
                       fixture->huBERTTimings.front().xrunDelta == 3u &&
                       fixture->pitchTimings.front().xrunDelta == 3u &&
                       fixture->rvcTimings.front().xrunDelta == 3u,
                   "frontend workers or unified block timing contract "
                   "changed")) {
        return false;
      }
      const auto &history = fixture->huBERTHistories.front();
      const bool zeroPrefix =
          std::all_of(history.begin(), history.begin() + 40480,
                      [](uint16_t value) { return value == 0u; });
      const bool populatedTail =
          std::any_of(history.begin() + 40480, history.end(),
                      [](uint16_t value) { return value != 0u; });
      if (!Require(zeroPrefix && populatedTail,
                   "first 960-frame history roll is incorrect")) {
        return false;
      }
      bool prefixUnchanged = true;
      bool retrievalTailChanged = false;
      for (size_t frame = 0u; frame < 259u; ++frame) {
        const float *phone =
            fixture->capturedPhone.data() + frame * 256u;
        const bool nonZero =
            std::any_of(phone, phone + 256u,
                        [](float value) { return std::fabs(value) > 0.0f; });
        if (frame < 250u)
          prefixUnchanged = prefixUnchanged && !nonZero;
        else
          retrievalTailChanged = retrievalTailChanged || nonZero;
      }
      if (!Require(prefixUnchanged && retrievalTailChanged,
                   "retrieval touched frames outside [250,259)")) {
        return false;
      }
    }
    parameters.enqueueMonotonicNs = 0u;
    parameters.observedXrunDelta = 0u;

    // The production neutral decoder now keeps its fixed shape while the
    // pitch-preserving spectral-envelope stage applies formant changes.
    // Changing the control must therefore execute immediately without a
    // control-plane Prepare.
    std::vector<float> realtimeFormantOutput(
        auralis::kRealtimeConversionOutputFrames, 23.0f);
    const int rvcCallsBeforeFormant = fixture->rvcCalls.load();
    auto realtimeFormantParameters = parameters;
    realtimeFormantParameters.formantSemitones = 1.0f;
    if (!Require(
            pipeline.Process(
                firstInput.data(), firstInput.size(),
                realtimeFormantOutput.data(),
                realtimeFormantOutput.size(),
                realtimeFormantParameters, nullptr, &error) &&
                FiniteNonSilent(realtimeFormantOutput) &&
                fixture->rvcCalls.load() == rvcCallsBeforeFormant + 1,
            "neutral decoder formant update was not realtime: " + error)) {
      return false;
    }

    // A failed RVC execution must not publish output or commit the staged
    // 16 kHz history. The following successful block must still see block A
    // immediately before block C, never the failed block B.
    std::vector<float> failedInput(
        auralis::kRealtimeConversionInputFrames, 0.35f);
    std::vector<float> failedOutput(
        auralis::kRealtimeConversionOutputFrames, 31.0f);
    auralis::RealtimeConversionProcessResult failedResult;
    failedResult.sequence = 9999u;
    fixture->failRVC = true;
    if (!Require(
            !pipeline.Process(failedInput.data(), failedInput.size(),
                              failedOutput.data(), failedOutput.size(),
                              parameters, &failedResult, &error) &&
                std::all_of(failedOutput.begin(), failedOutput.end(),
                            [](float value) { return value == 31.0f; }) &&
                failedResult.sequence == 9999u,
            "failed conversion modified caller output/result")) {
      return false;
    }

    std::vector<float> thirdInput(
        auralis::kRealtimeConversionInputFrames, -0.2f);
    std::vector<float> thirdOutput(
        auralis::kRealtimeConversionOutputFrames, 0.0f);
    auralis::RealtimeConversionProcessResult thirdResult;
    if (!Require(pipeline.Process(
                     thirdInput.data(), thirdInput.size(), thirdOutput.data(),
                     thirdOutput.size(), parameters, &thirdResult, &error),
                 "post-failure conversion did not recover: " + error)) {
      return false;
    }
    {
      std::lock_guard lock(fixture->captureMutex);
      if (!Require(fixture->huBERTHistories.size() == 4u,
                   "unexpected HuBERT execution count after failure")) {
        return false;
      }
      const auto &first = fixture->huBERTHistories[1];
      const auto &third = fixture->huBERTHistories[3];
      if (!Require(std::equal(
                       first.begin() + 40480, first.end(),
                       third.begin() + 39520),
                   "failed block was committed into rolling history") ||
          !Require(fixture->huBERTThreads[0] ==
                           fixture->huBERTThreads[1] &&
                       fixture->huBERTThreads[1] ==
                           fixture->huBERTThreads[2] &&
                       fixture->huBERTThreads[2] ==
                           fixture->huBERTThreads[3] &&
                       fixture->pitchThreads[0] ==
                           fixture->pitchThreads[1] &&
                       fixture->pitchThreads[1] ==
                           fixture->pitchThreads[2] &&
                       fixture->pitchThreads[2] ==
                           fixture->pitchThreads[3],
                   "frontend thread was recreated between audio blocks")) {
        return false;
      }
    }

    auto bypassParameters = parameters;
    bypassParameters.indexRate = 0.0f;
    std::vector<float> bypassOutput(
        auralis::kRealtimeConversionOutputFrames, 0.0f);
    auralis::RealtimeConversionProcessResult bypassResult;
    if (!Require(
            pipeline.Process(thirdInput.data(), thirdInput.size(),
                             bypassOutput.data(), bypassOutput.size(),
                             bypassParameters, &bypassResult, &error) &&
                !bypassResult.retrievalApplied &&
                bypassResult.retrievalFrameCount == 0u,
            "indexRate=0 did not take the allocation-free bypass")) {
      return false;
    }
    {
      std::lock_guard lock(fixture->captureMutex);
      if (!Require(
              std::all_of(fixture->capturedPhone.begin(),
                          fixture->capturedPhone.end(),
                          [](float value) { return value == 0.0f; }),
              "indexRate=0 still modified the HuBERT phone tensor")) {
        return false;
      }
    }
  }

  if (!Require(fixture->workerStarts.load() == 2 &&
                   fixture->workerStops.load() == 2 &&
                   fixture->resetCalls.load() == 1,
               "pipeline destruction did not join both persistent workers")) {
    return false;
  }

  // A non-zero formant uses a graph prepared for ceil(9 * factor) decoder
  // frames. F0 is first shifted by pitch-formant and only its continuous
  // values are then multiplied by synthesisFrames/9, matching rtrvc.py.
  auto formantFixture = std::make_shared<FixtureRuntime>();
  {
    auralis::RealtimeConversionPipeline pipeline;
    auralis::RealtimeConversionPrepareOptions options;
    options.backend = auralis::RealtimeConversionBackend::Auto;
    options.pitch.algorithm = auralis::RealtimePitchAlgorithm::FCPE;
    options.fixtureRuntime = formantFixture;
    constexpr uint32_t synthesisFrames = 13u; // formant = +6 semitones
    auralis::RVCFormantSpecialization formantSpecialization;
    if (!Require(
            auralis::ResolveWindowsRVCRealtimeShapeSpec(
                60u, 20u, 2500u, 6.0f, 40000u,
                &options.realtimeShape, &formantSpecialization, &error),
            "formant shape specialization failed: " + error)) {
      return false;
    }
    if (!Require(
            pipeline.Prepare(SyntheticLowering(synthesisFrames),
                             SyntheticModel(), options, &error),
            "formant-specialized pipeline Prepare failed: " + error) ||
        !Require(pipeline.Contract().returnFrames == 9u &&
                     pipeline.Contract().synthesisFrames ==
                         synthesisFrames &&
                     pipeline.Contract().baseOutputSamples == 3600u &&
                     pipeline.Contract().outputSamples == 5200u,
                 "formant tensor contract did not separate base/synthesis")) {
      return false;
    }
    std::vector<float> input(
        auralis::kRealtimeConversionInputFrames, 0.1f);
    std::vector<float> output(
        auralis::kRealtimeConversionOutputFrames, 0.0f);
    auralis::RealtimeConversionProcessParameters parameters;
    parameters.formantSemitones = 6.0f;
    parameters.rmsMix = 1.0f;
    auralis::RealtimeConversionProcessResult result;
    if (!Require(
            pipeline.Process(input.data(), input.size(), output.data(),
                             output.size(), parameters, &result, &error) &&
                result.outputCandidateFrames == 4320u &&
                result.outputFrames == 2880u &&
                FiniteNonSilent(output),
            "formant crop/resample did not restore a fixed candidate: " +
                error)) {
      return false;
    }
  }
  {
    std::scoped_lock lock(fixture->captureMutex,
                          formantFixture->captureMutex);
    if (!Require(!fixture->capturedPitchfHistory.empty() &&
                     !formantFixture->capturedPitchfHistory.empty() &&
                     !fixture->capturedPitchHistory.empty() &&
                     !formantFixture->capturedPitchHistory.empty(),
                 "formant fixture did not capture F0 tensors")) {
      return false;
    }
    const float basePitchf =
        fixture->capturedPitchfHistory.front().back();
    const float formantPitchf =
        formantFixture->capturedPitchfHistory.front().back();
    const float expectedRatio =
        13.0f / (9.0f * std::sqrt(2.0f));
    if (!Require(basePitchf > 0.0f &&
                     std::fabs(formantPitchf / basePitchf -
                               expectedRatio) < 2.0e-3f &&
                     formantFixture->capturedPitchHistory.front().back() <
                         fixture->capturedPitchHistory.front().back(),
                 "pitch-formant compensation did not match Windows F0 "
                 "semantics")) {
      return false;
    }
  }

  // The Windows app keeps its global default index rate even for models
  // without an index. That must behave exactly like indexRate=0, not fail the
  // whole converted block.
  auto noIndexFixture = std::make_shared<FixtureRuntime>();
  {
    auralis::RealtimeConversionPipeline pipeline;
    auralis::RealtimeConversionPrepareOptions options;
    options.backend = auralis::RealtimeConversionBackend::Auto;
    options.pitch.algorithm = auralis::RealtimePitchAlgorithm::FCPE;
    options.fixtureRuntime = noIndexFixture;
    const auto lowered = SyntheticLowering();
    const auto model = SyntheticModel();
    if (!Require(pipeline.Prepare(lowered, model, options, &error),
                 "no-index pipeline Prepare failed: " + error)) {
      return false;
    }
    std::vector<float> input(
        auralis::kRealtimeConversionInputFrames, 0.1f);
    std::vector<float> output(
        auralis::kRealtimeConversionOutputFrames, 0.0f);
    auralis::RealtimeConversionProcessParameters parameters;
    parameters.indexRate = 0.5f;
    auralis::RealtimeConversionProcessResult result;
    if (!Require(
            pipeline.Process(input.data(), input.size(), output.data(),
                             output.size(), parameters, &result, &error) &&
                !result.retrievalApplied &&
                result.retrievalFrameCount == 0u &&
                FiniteNonSilent(output),
            "no-index model did not safely ignore the global index rate: " +
                error)) {
      return false;
    }
  }
  return Require(
      formantFixture->workerStarts.load() == 2 &&
          formantFixture->workerStops.load() == 2 &&
          formantFixture->resetCalls.load() == 1 &&
      noIndexFixture->workerStarts.load() == 2 &&
          noIndexFixture->workerStops.load() == 2 &&
          noIndexFixture->resetCalls.load() == 1,
      "no-index pipeline did not destroy both persistent workers");
}

} // namespace

int main() {
  const auto nonce =
      std::chrono::steady_clock::now().time_since_epoch().count();
  const std::filesystem::path directory =
      std::filesystem::temp_directory_path() /
      ("auralis-realtime-pipeline-" + std::to_string(nonce));
  std::error_code createError;
  if (!std::filesystem::create_directory(directory, createError) ||
      createError) {
    std::cerr << "[RealtimeConversionPipelineTests] temporary directory "
                 "creation failed\n";
    return 1;
  }
  const bool passed = TestPipeline(directory);
  std::error_code removeError;
  std::filesystem::remove_all(directory, removeError);
  if (!passed)
    return 1;
  std::cout << "[RealtimeConversionPipelineTests] passed\n";
  return 0;
}
