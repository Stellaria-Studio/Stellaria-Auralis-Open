#include "AuralisModelIntake.h"

#include <sstream>
#include <unordered_set>

namespace auralis::workstation {
namespace {

using namespace Stellaria::RHI::Extensions;

ComputeGraphTaskDesc QualificationTask(
    const std::string &name, const std::string &family, bool native,
    float durationMs) {
  ComputeGraphTaskDesc task;
  task.name = name;
  task.taskClass = ComputeGraphTaskClass::AudioInference;
  task.preferredBackend =
      native ? ComputeGraphBackend::SPX : ComputeGraphBackend::BasicRHI;
  task.fallbackBackend =
      native ? ComputeGraphBackend::MPSGraph : ComputeGraphBackend::BasicRHI;
  task.preferredFormat =
      native ? ComputeGraphQuantFormat::SP12 : ComputeGraphQuantFormat::FP32;
  task.allowSPXDispatch = native ? 1u : 0u;
  task.allowGraphCapture = native ? 1u : 0u;
  task.allowImplicitSequentialDependency = 0;
  task.opFamily = family;
  task.analysisHints.structure =
      native ? ComputeGraphAlgorithmStructure::Heterogeneous
             : ComputeGraphAlgorithmStructure::StreamingPipeline;
  task.analysisHints.modelKey = family;
  task.analysisHints.weightVersion = "qualification";
  task.analysisHints.homogeneousBatchKey = family;
  task.analysisHints.heterogeneousBatchKey = "basicx.model-intake";
  task.analysisHints.concurrencyKey =
      native ? "spx.qualification" : "provider.reference";
  task.analysisHints.batchable = native ? 1u : 0u;
  task.analysisHints.reentrant = native ? 1u : 0u;
  task.analysisHints.maxBatchSize = native ? 8u : 1u;
  task.analysisHints.maxConcurrency = native ? 4u : 1u;
  task.timingHints.serviceClass = ComputeGraphServiceClass::Throughput;
  task.timingHints.deadlineAction = ComputeGraphDeadlineAction::RunLate;
  task.timingHints.estimatedDurationMs = durationMs;
  task.timingHints.priority = 15;
  task.timingHints.maxInFlight = native ? 4u : 1u;
  return task;
}

SPXRegionCandidate Candidate(
    const char *id, const char *semantic,
    std::vector<std::string> operatorFamilies, const char *qualityGate,
    uint64_t workingSetMiB, bool dynamicShape = false,
    bool stateful = false, bool training = false) {
  SPXRegionCandidate candidate;
  candidate.id = id;
  candidate.semantic = semantic;
  candidate.operatorFamilies = std::move(operatorFamilies);
  candidate.qualityGate = qualityGate;
  candidate.estimatedWorkingSetBytes =
      workingSetMiB * 1024ull * 1024ull;
  candidate.dynamicShape = dynamicShape;
  candidate.stateful = stateful;
  candidate.trainingCandidate = training;
  return candidate;
}

} // namespace

ModelIntakeValidation ValidateModelIntakeManifest(
    const ModelIntakeManifest &manifest) {
  ModelIntakeValidation validation;
  if (manifest.schemaVersion != 1) {
    validation.errors.emplace_back("unsupported model intake schema");
  }
  if (manifest.providerId.empty()) {
    validation.errors.emplace_back("provider id is empty");
  }
  if (manifest.upstream.empty()) {
    validation.errors.emplace_back("upstream source is empty");
  }
  if (manifest.codeLicense.empty()) {
    validation.errors.emplace_back("code license is empty");
  }
  if (manifest.weightLicense.empty()) {
    validation.errors.emplace_back("weight license is not audited");
  }
  if (manifest.level == ProviderIntegrationLevel::Rejected &&
      !manifest.candidates.empty()) {
    validation.errors.emplace_back(
        "rejected provider cannot advertise SPX candidates");
  }
  if (!manifest.isolatedProviderFallback &&
      manifest.level != ProviderIntegrationLevel::Native) {
    validation.errors.emplace_back(
        "non-native provider requires an isolated fallback");
  }
  std::unordered_set<std::string> ids;
  for (const auto &candidate : manifest.candidates) {
    if (candidate.id.empty() || !ids.insert(candidate.id).second) {
      validation.errors.emplace_back("invalid or duplicate region id");
    }
    if (candidate.semantic.empty() || candidate.operatorFamilies.empty()) {
      validation.errors.emplace_back(
          "SPX candidate has no semantic or operator family: " +
          candidate.id);
    }
    if (candidate.qualityGate.empty()) {
      validation.errors.emplace_back(
          "SPX candidate has no quality gate: " + candidate.id);
    }
  }
  validation.valid = validation.errors.empty();
  return validation;
}

ModelIntakeSchedule BuildModelQualificationSchedule(
    const ModelIntakeManifest &manifest) {
  ModelIntakeSchedule result;
  result.validation = ValidateModelIntakeManifest(manifest);
  if (!result.validation.valid) {
    result.plan.valid = 0;
    result.summary = "Model intake rejected";
    return result;
  }

  ComputeGraphExtension graph;
  auto discover = QualificationTask(
      "basicx.intake.discover", "model-intake.package-discovery", false,
      100.0f);
  const uint32_t discovery = graph.AddTask(discover);

  auto reference = QualificationTask(
      "basicx.intake.reference", "model-intake.provider-reference", false,
      1000.0f);
  reference.dependencies = {discovery};
  reference.analysisHints.modelKey = manifest.providerId;
  reference.analysisHints.weightVersion = "provider-reference";
  const uint32_t referenceTask = graph.AddTask(reference);

  std::vector<uint32_t> candidateTasks;
  for (const auto &candidate : manifest.candidates) {
    auto task = QualificationTask(
        "basicx.intake.spx." + candidate.id, candidate.semantic, true,
        200.0f);
    task.dependencies = {referenceTask};
    task.fusionGroup = "model-intake." + manifest.providerId;
    task.analysisHints.modelKey = manifest.providerId + "." + candidate.id;
    task.analysisHints.weightVersion = "candidate";
    task.analysisHints.stateful = candidate.stateful ? 1u : 0u;
    task.analysisHints.reentrant = candidate.stateful ? 0u : 1u;
    task.analysisHints.stateKey =
        candidate.stateful ? manifest.providerId + "." + candidate.id : "";
    task.analysisHints.workingSetBytes =
        candidate.estimatedWorkingSetBytes;
    task.analysisHints.structure =
        candidate.stateful ? ComputeGraphAlgorithmStructure::StreamingPipeline
                           : ComputeGraphAlgorithmStructure::Heterogeneous;
    for (const auto &family : candidate.operatorFamilies) {
      spx::OpAttribute attribute;
      attribute.name = "candidate_op";
      attribute.kind = spx::AttributeValueKind::String;
      attribute.stringValue = family;
      task.attributes.push_back(std::move(attribute));
    }
    candidateTasks.push_back(graph.AddTask(task));
  }

  auto numeric = QualificationTask(
      "basicx.intake.numeric-gate", "validation.tensor-numerics", false,
      500.0f);
  numeric.dependencies =
      candidateTasks.empty() ? std::vector<uint32_t>{referenceTask}
                             : candidateTasks;
  const uint32_t numericTask = graph.AddTask(numeric);

  auto quality = QualificationTask(
      "basicx.intake.task-quality-gate", "validation.audio-task-quality",
      false, 1000.0f);
  quality.dependencies = {numericTask, referenceTask};
  graph.AddTask(quality);

  ComputeGraphSchedulePolicy policy;
  policy.frameBudgetMs = 120000.0f;
  policy.maxWorkingSetBytes = 8ull * 1024ull * 1024ull * 1024ull;
  policy.preferGraphCapture = 1;
  result.plan = graph.BuildSchedulePlan(policy);
  std::ostringstream stream;
  stream << manifest.displayName << " · "
         << manifest.candidates.size()
         << " SPX region candidates · "
         << result.plan.waveCount << " qualification waves";
  result.summary = stream.str();
  return result;
}

std::vector<ModelIntakeManifest> KnownAudioModelIntakes() {
  std::vector<ModelIntakeManifest> manifests;

  ModelIntakeManifest mel;
  mel.providerId = "mel-roformer-kim-vocal-2-mlx";
  mel.displayName = "Mel-RoFormer Kim Vocal 2 MLX";
  mel.upstream =
      "https://huggingface.co/mlx-community/mel-roformer-kim-vocal-2-mlx";
  mel.codeLicense = "MIT";
  mel.weightLicense = "MIT";
  mel.level = ProviderIntegrationLevel::Hybrid;
  mel.trustedSource = true;
  mel.candidates = {
      Candidate("spectral-io", "audio.spectral.stft-istft",
                {"stft", "complex-pack", "istft"},
                "waveform max error + perfect reconstruction", 384),
      Candidate("band-transformer", "audio.separation.band-transformer",
                {"norm", "qkv", "attention", "linear", "gate"},
                "intermediate tensor + stem SI-SDR", 2048, true),
      Candidate("mask-decoder", "audio.separation.complex-mask",
                {"conv1d", "linear", "complex-multiply"},
                "complex mask error + mix consistency", 768)};
  manifests.push_back(std::move(mel));

  ModelIntakeManifest demucs;
  demucs.providerId = "demucs-htdemucs-6s";
  demucs.displayName = "Demucs HT 6-track";
  demucs.upstream = "https://github.com/adefossez/demucs";
  demucs.codeLicense = "MIT";
  demucs.weightLicense = "MIT";
  demucs.level = ProviderIntegrationLevel::Hybrid;
  demucs.trustedSource = true;
  demucs.candidates = {
      Candidate("spectral-io", "audio.separation.demucs.spectral-io",
                {"stft", "complex-pack", "istft", "overlap-add"},
                "perfect reconstruction + stem mix consistency", 768),
      Candidate("encoder-decoder", "audio.separation.demucs.conv-regions",
                {"conv1d", "conv2d", "conv-transpose1d",
                 "conv-transpose2d", "activation", "residual"},
                "intermediate tensor + six-stem SI-SDR", 3072, true),
      Candidate("cross-domain-transformer",
                "audio.separation.demucs.cross-domain-transformer",
                {"norm", "qkv", "attention", "linear", "gate", "residual"},
                "tensor parity + six-stem listening gate", 2048, true)};
  manifests.push_back(std::move(demucs));

  ModelIntakeManifest singer;
  singer.providerId = "openvpi-diffsinger";
  singer.displayName = "OpenVPI DiffSinger";
  singer.upstream = "https://github.com/openvpi/DiffSinger";
  singer.codeLicense = "Apache-2.0";
  singer.weightLicense = "per-voicebank audit required";
  singer.level = ProviderIntegrationLevel::Hybrid;
  singer.trustedSource = true;
  singer.candidates = {
      Candidate("linguistic", "audio.svs.linguistic-encoder",
                {"embedding", "conv1d", "attention", "duration"},
                "phoneme duration + acoustic feature parity", 768, true),
      Candidate("diffusion", "audio.svs.diffusion",
                {"timestep", "residual", "attention", "conv1d"},
                "mel error + pronunciation + F0 adherence", 2048, true),
      Candidate("vocoder", "audio.vocoder",
                {"conv1d", "conv-transpose1d", "activation", "residual"},
                "multi-resolution STFT + listening gate", 1024)};
  manifests.push_back(std::move(singer));

  ModelIntakeManifest ace;
  ace.providerId = "ace-step-1.5";
  ace.displayName = "ACE-Step 1.5";
  ace.upstream = "https://github.com/ace-step/ACE-Step-1.5";
  ace.codeLicense = "MIT";
  ace.weightLicense = "MIT official model card";
  ace.level = ProviderIntegrationLevel::Hybrid;
  ace.trustedSource = true;
  ace.candidates = {
      Candidate("condition", "audio.music.condition-encoder",
                {"embedding", "qkv", "attention", "linear"},
                "conditioning tensor + prompt adherence", 1024, true),
      Candidate("dit", "audio.music.diffusion-transformer",
                {"norm", "qkv", "attention", "mlp", "gate", "residual"},
                "latent error + CLAP + musical structure", 4096, true,
                true),
      Candidate("codec", "audio.music.codec",
                {"conv1d", "conv-transpose1d", "residual", "quantize"},
                "waveform + multi-resolution STFT + listening gate", 1536)};
  manifests.push_back(std::move(ace));

  ModelIntakeManifest seedVC;
  seedVC.providerId = "seed-vc-44k";
  seedVC.displayName = "Seed-VC 44 kHz SVC";
  seedVC.upstream = "https://github.com/Plachtaa/seed-vc";
  seedVC.codeLicense = "GPL-3.0";
  seedVC.weightLicense = "upstream model-card audit required";
  seedVC.level = ProviderIntegrationLevel::Hybrid;
  seedVC.trustedSource = true;
  seedVC.candidates = {
      Candidate("content", "audio.seedvc.content-encoder",
                {"conv1d", "layernorm", "qkv", "attention", "linear"},
                "Whisper hidden-state tensor parity", 1024, true),
      Candidate("speaker", "audio.seedvc.campplus",
                {"conv1d", "batchnorm", "relu", "statistics-pool", "linear"},
                "speaker embedding cosine and norm parity", 256, true),
      Candidate("length", "audio.seedvc.length-regulator",
                {"interpolate", "f0-coarse", "embedding", "linear"},
                "frame alignment and F0-bin exactness", 384, true),
      Candidate("dit", "audio.seedvc.dit-cfm",
                {"layernorm", "qkv", "attention", "linear", "silu",
                 "residual", "cfm_euler_step"},
                "per-step tensor error and final log-mel distance", 3072,
                true, true),
      Candidate("vocoder", "audio.seedvc.bigvgan",
                {"conv1d", "conv-transpose1d", "snake", "residual"},
                "multi-resolution STFT and listening gate", 1536, true)};
  manifests.push_back(std::move(seedVC));

  ModelIntakeManifest rvc;
  rvc.providerId = "rvc-v1-v2";
  rvc.displayName = "RVC v1/v2";
  rvc.upstream =
      "https://github.com/RVC-Project/Retrieval-based-Voice-Conversion-WebUI";
  rvc.codeLicense = "MIT";
  rvc.weightLicense = "per-checkpoint audit required";
  rvc.level = ProviderIntegrationLevel::Hybrid;
  rvc.trustedSource = true;
  rvc.candidates = {
      Candidate("content", "audio.rvc.content",
                {"conv1d", "layernorm", "qkv", "attention", "linear"},
                "HuBERT hidden-state parity", 768, true),
      Candidate("pitch", "audio.rvc.pitch",
                {"stft", "conv2d", "gru", "linear"},
                "RMVPE/FCPE cents and voicing error", 512, true),
      Candidate("synth", "audio.rvc.synthesizer",
                {"conv1d", "relative-self-attention", "nsf-source",
                 "conv-transpose1d", "fused_add_tanh_sigmoid"},
                "intermediate tensor and waveform log-mel parity", 2048,
                true)};
  manifests.push_back(std::move(rvc));

  ModelIntakeManifest gptSoVITS;
  gptSoVITS.providerId = "gpt-sovits-v2pro";
  gptSoVITS.displayName = "GPT-SoVITS V2Pro";
  gptSoVITS.upstream = "https://github.com/RVC-Boss/GPT-SoVITS";
  gptSoVITS.codeLicense = "MIT";
  gptSoVITS.weightLicense = "per-voice and foundation audit required";
  gptSoVITS.level = ProviderIntegrationLevel::Hybrid;
  gptSoVITS.trustedSource = true;
  gptSoVITS.candidates = {
      Candidate("text", "audio.gpt-sovits.text-encoder",
                {"embedding", "layernorm", "qkv", "attention", "linear"},
                "semantic token and language alignment parity", 1536, true),
      Candidate("semantic", "audio.gpt-sovits.semantic-decoder",
                {"embedding", "rmsnorm", "qkv", "attention", "linear",
                 "softmax", "argmax"},
                "token sequence and seeded sampling parity", 2048, true,
                true),
      Candidate("s2", "audio.gpt-sovits.acoustic-vocoder",
                {"conv1d", "relative-self-attention", "conv-transpose1d",
                 "fused_add_tanh_sigmoid"},
                "spectrogram, waveform and clipping gate", 2048, true)};
  manifests.push_back(std::move(gptSoVITS));

  return manifests;
}

} // namespace auralis::workstation
