#include "RVCNativeRuntime.h"

#include "AuralisPackage.h"
#include "FCPEWeightCanonicalizer.h"
#include "RMVPEWeightCanonicalizer.h"
#include "RVCCompositeLowerer.h"
#include "RVCExecutionResources.h"
#include "RVCModelPlan.h"
#include "RVCNativeTargetPack.h"
#include "RVCRetrievalIndex.h"

#include <algorithm>
#include <filesystem>
#include <set>
#include <system_error>
#include <utility>

namespace auralis {
namespace {

bool Fail(std::string message, std::string *error) {
  if (error) *error = std::move(message);
  return false;
}

bool IsRegularFile(const std::filesystem::path &path) {
  std::error_code error;
  const auto status = std::filesystem::symlink_status(path, error);
  return !error && std::filesystem::is_regular_file(status) &&
         !std::filesystem::is_symlink(status) &&
         std::filesystem::file_size(path, error) > 0u && !error;
}

bool IsPackageRoot(const std::filesystem::path &path) {
  std::error_code error;
  const auto status = std::filesystem::symlink_status(path, error);
  return !error && !std::filesystem::is_symlink(status) &&
         (std::filesystem::is_regular_file(status) ||
          std::filesystem::is_directory(status));
}

uint32_t SampleRateHz(const std::string &sampleRate) {
  if (sampleRate == "32k") return 32000u;
  if (sampleRate == "40k") return 40000u;
  if (sampleRate == "48k") return 48000u;
  return 0u;
}

bool ValidateConfiguration(const RVCNativeRuntimeConfiguration &configuration,
                           std::string *error) {
  if (!IsPackageRoot(configuration.rvcPackage))
    return Fail("native RVC package is missing or linked: " +
                    configuration.rvcPackage.string(),
                error);
  const std::filesystem::path required[] = {
      configuration.huBERTCheckpoint,
      configuration.pitchCheckpoint, configuration.huBERTTargetPack,
      configuration.pitchTargetPack, configuration.rvcTargetPack};
  for (const auto &path : required) {
    if (!IsRegularFile(path))
      return Fail("native RVC runtime asset is missing, linked, or empty: " +
                      path.string(),
                  error);
  }
  if (!configuration.retrievalIndex.empty() &&
      !IsRegularFile(configuration.retrievalIndex)) {
    return Fail("native RVC retrieval index is missing, linked, or empty",
                error);
  }
  if (configuration.canonicalizationDirectory.empty() ||
      configuration.canonicalizationDirectory.has_filename() == false)
    return Fail("native RVC canonicalization directory is invalid", error);
  std::error_code filesystemError;
  if (std::filesystem::exists(configuration.canonicalizationDirectory,
                              filesystemError) ||
      filesystemError) {
    return Fail("native RVC canonicalization directory must not already exist",
                error);
  }
  if (configuration.deviceCacheKey.empty() ||
      configuration.deviceCacheKey.size() > 512u)
    return Fail("BasicX device cache identity is invalid", error);
  if (configuration.expectedArtifactKeys.empty())
    return Fail("Capability Plan ArtifactKey set is empty", error);
  std::set<std::string> uniqueKeys;
  for (const std::string &key : configuration.expectedArtifactKeys) {
    if (key.size() != 64u ||
        !std::all_of(key.begin(), key.end(), [](char value) {
          return (value >= '0' && value <= '9') ||
                 (value >= 'a' && value <= 'f');
        }) ||
        !uniqueKeys.insert(key).second) {
      return Fail("Capability Plan contains an invalid or duplicate ArtifactKey",
                  error);
    }
  }
  if (configuration.retrievalTopK == 0u ||
      configuration.retrievalTopK > 64u)
    return Fail("native RVC retrieval topK is out of bounds", error);
  return true;
}

template <typename Pack>
void AppendArtifactKeys(const Pack &pack, std::set<std::string> *keys) {
  for (const auto &artifact : pack.artifacts)
    keys->insert(artifact.artifactKey);
}

} // namespace

struct RVCNativeRuntime::Impl {
  std::unique_ptr<RealtimeConversionPipeline> pipeline;
  std::shared_ptr<RVCRetrievalIndex> retrieval;
  std::filesystem::path canonicalizationDirectory;
  RVCNativeRuntimeSummary summary;

  void Reset() noexcept {
    if (pipeline) pipeline->Reset();
    pipeline.reset();
    retrieval.reset();
    summary = {};
    if (!canonicalizationDirectory.empty()) {
      std::error_code ignored;
      std::filesystem::remove_all(canonicalizationDirectory, ignored);
      canonicalizationDirectory.clear();
    }
  }
};

RVCNativeRuntime::RVCNativeRuntime() : impl_(std::make_unique<Impl>()) {}
RVCNativeRuntime::~RVCNativeRuntime() { Reset(); }

bool RVCNativeRuntime::Prepare(
    const RVCNativeRuntimeConfiguration &configuration, std::string *error) {
  if (!impl_) return Fail("native RVC runtime is unavailable", error);
  impl_->Reset();
  if (error) error->clear();
  if (!ValidateConfiguration(configuration, error)) return false;

  AuralisPackageIndex package;
  RVCModelPlan plan;
  RVCExecutionResources resources;
  RVCCompositeLoweringResult lowered;
  if (!AuralisPackageReader{}.Open(configuration.rvcPackage, &package, error))
    return false;
  RVCRealtimeShapeSpec realtimeShape = configuration.realtimeShape;
  if (configuration.resolveWindowsRealtimeShape &&
      !ResolveWindowsRVCRealtimeShapeSpec(
          configuration.blockMilliseconds,
          configuration.crossfadeMilliseconds,
          configuration.extraContextMilliseconds,
          configuration.formantSemitones,
          SampleRateHz(package.model.sampleRate), &realtimeShape, nullptr,
          error)) {
    return false;
  }
  if (!RVCModelPlanner{}.Build(package.model, realtimeShape,
                               &plan, error) ||
      !RVCExecutionResourcePreparer{}.Prepare(package, plan, &resources,
                                               error) ||
      !RVCCompositeLowerer{}.Lower(resources, &lowered, error)) {
    return false;
  }

  HuBERTNativeTargetPack huBERTPack;
  FCPENativeTargetPack fcpePack;
  RMVPENativeTargetPack rmvpePack;
  RVCNativeTargetPack rvcPack;
  if (!LoadHuBERTNativeTargetPack(configuration.huBERTTargetPack,
                                   configuration.deviceCacheKey,
                                   &huBERTPack, error) ||
      (configuration.pitchAlgorithm == RealtimePitchAlgorithm::FCPE
           ? !LoadFCPENativeTargetPack(configuration.pitchTargetPack,
                                       configuration.deviceCacheKey,
                                       &fcpePack, error)
           : !LoadRMVPENativeTargetPack(configuration.pitchTargetPack,
                                        configuration.deviceCacheKey,
                                        &rmvpePack, error)) ||
      !LoadRVCNativeTargetPack(configuration.rvcTargetPack,
                               configuration.deviceCacheKey, &rvcPack,
                               error)) {
    return false;
  }

  // The Auralis Native Task registration owns the generator graph and its
  // 26-family RVC Target Pack. HuBERT and pitch are separate strict sessions;
  // their loaders have already verified their own exact family allowlists,
  // aggregate identities and device RealizationKeys above.
  std::set<std::string> realizedKeys;
  AppendArtifactKeys(rvcPack, &realizedKeys);
  const std::set<std::string> expectedKeys(
      configuration.expectedArtifactKeys.begin(),
      configuration.expectedArtifactKeys.end());
  if (realizedKeys != expectedKeys) {
    return Fail(
        "installed Target Packs do not exactly realize the Capability Plan",
        error);
  }

  RealtimeConversionPrepareOptions options;
  options.backend = configuration.backend;
  options.deviceContext = configuration.deviceContext;
  options.huBERTCheckpoint = configuration.huBERTCheckpoint;
  options.pitch.algorithm = configuration.pitchAlgorithm;
  options.pitch.sourcePath = configuration.pitchCheckpoint;
  options.realtimeShape = realtimeShape;
  options.retrievalTopK = configuration.retrievalTopK;

  std::error_code filesystemError;
  std::filesystem::create_directories(
      configuration.canonicalizationDirectory.parent_path(), filesystemError);
  if (filesystemError)
    return Fail("cannot create the native RVC canonical cache root", error);
  impl_->canonicalizationDirectory = configuration.canonicalizationDirectory;
  if (configuration.pitchAlgorithm == RealtimePitchAlgorithm::FCPE) {
    FCPEWeightCanonicalizationOptions canonicalOptions;
    canonicalOptions.importOptions.fixedFrameCount =
        realtimeShape.blockFrames + 6u;
    canonicalOptions.importOptions.maximumFrameCount =
        canonicalOptions.importOptions.fixedFrameCount;
    FCPEWeightCanonicalizationResult canonical;
    if (!FCPEWeightCanonicalizer{}.Canonicalize(
            configuration.pitchCheckpoint, canonicalOptions,
            configuration.canonicalizationDirectory, &canonical, error)) {
      impl_->Reset();
      return false;
    }
    options.pitch.canonical = std::move(canonical);
    options.pitchKernelArtifacts = std::move(fcpePack.artifacts);
    impl_->summary.pitchTargetPackDigest =
        std::move(fcpePack.targetPackDigest);
  } else {
    const uint32_t groups =
        (realtimeShape.blockFrames + 5u + 31u) / 32u;
    RMVPEWeightCanonicalizationOptions canonicalOptions;
    canonicalOptions.importOptions.fixedInputShapes.push_back(
        {"input", {1, 128, static_cast<int64_t>(groups * 32u)}});
    RMVPEWeightCanonicalizationResult canonical;
    if (!RMVPEWeightCanonicalizer{}.Canonicalize(
            configuration.pitchCheckpoint, canonicalOptions,
            configuration.canonicalizationDirectory, &canonical, error)) {
      impl_->Reset();
      return false;
    }
    options.pitch.canonical = std::move(canonical);
    options.pitchKernelArtifacts = std::move(rmvpePack.artifacts);
    impl_->summary.pitchTargetPackDigest =
        std::move(rmvpePack.targetPackDigest);
  }

  if (!configuration.retrievalIndex.empty()) {
    auto retrieval = std::make_shared<RVCRetrievalIndex>();
    if (!retrieval->Load(configuration.retrievalIndex,
                         package.model.contentDimensions, error)) {
      impl_->Reset();
      return false;
    }
    options.retrievalIndex = retrieval;
    impl_->retrieval = std::move(retrieval);
  }
  options.huBERTKernelArtifacts = std::move(huBERTPack.artifacts);
  options.rvcKernelArtifacts = std::move(rvcPack.artifacts);

  auto pipeline = std::make_unique<RealtimeConversionPipeline>();
  if (!pipeline->Prepare(lowered, package.model, options, error)) {
    impl_->Reset();
    return false;
  }
  const auto &preparation = pipeline->PreparationSummary();
  if (!pipeline->IsPrepared() || !preparation.executionReady ||
      preparation.huBERT.fallbackNodeCount != 0u ||
      preparation.pitch.fallbackNodeCount != 0u ||
      preparation.rvc.fallbackNodeCount != 0u) {
    impl_->Reset();
    return Fail("native RVC runtime did not reach zero-fallback readiness",
                error);
  }

  impl_->summary.modelName = package.model.name;
  impl_->summary.modelVersion = package.model.version;
  impl_->summary.sampleRate = package.model.sampleRate;
  impl_->summary.contentDimensions = package.model.contentDimensions;
  impl_->summary.usesF0 = package.model.usesF0;
  impl_->summary.retrievalReady = static_cast<bool>(impl_->retrieval);
  impl_->summary.realtimeShape = realtimeShape;
  impl_->summary.huBERTTargetPackDigest =
      std::move(huBERTPack.targetPackDigest);
  impl_->summary.rvcTargetPackDigest = std::move(rvcPack.targetPackDigest);
  impl_->summary.preparation = preparation;
  impl_->pipeline = std::move(pipeline);
  return true;
}

bool RVCNativeRuntime::Process(
    const float *input48kMono, size_t inputFrames, float *output48kMono,
    size_t outputCapacity,
    const RealtimeConversionProcessParameters &parameters,
    RealtimeConversionProcessResult *result, std::string *error) {
  if (!impl_ || !impl_->pipeline)
    return Fail("native RVC runtime is not prepared", error);
  return impl_->pipeline->Process(input48kMono, inputFrames, output48kMono,
                                  outputCapacity, parameters, result, error);
}

void RVCNativeRuntime::Reset() noexcept {
  if (impl_) impl_->Reset();
}

bool RVCNativeRuntime::IsPrepared() const noexcept {
  return impl_ && impl_->pipeline && impl_->pipeline->IsPrepared();
}

size_t RVCNativeRuntime::InputFrames() const noexcept {
  return IsPrepared() ? impl_->pipeline->Contract().inputFrames48k : 0u;
}

size_t RVCNativeRuntime::OutputFrames() const noexcept {
  return IsPrepared() ? impl_->pipeline->Contract().outputFrames48k : 0u;
}

const RVCNativeRuntimeSummary &RVCNativeRuntime::Summary() const noexcept {
  static const RVCNativeRuntimeSummary empty;
  return impl_ ? impl_->summary : empty;
}

} // namespace auralis
