#include "AuralisSongGraph.h"

#include <algorithm>
#include <functional>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace auralis::workstation {
namespace {
using namespace Stellaria::RHI::Extensions;

SongNodeSpec Node(const char *id, const char *name, const char *family,
                  SongNodeKind kind, float duration,
                  std::vector<std::string> dependencies = {}) {
  SongNodeSpec node;
  node.id = id;
  node.displayName = name;
  node.opFamily = family;
  node.modelKey = family;
  node.weightVersion = family;
  node.kind = kind;
  node.estimatedDurationMs = duration;
  node.dependencies = std::move(dependencies);
  node.maxBatchSize = kind == SongNodeKind::NativeCompute ? 8u : 1u;
  node.maxConcurrency = kind == SongNodeKind::NativeCompute ? 4u : 1u;
  node.batchable = kind == SongNodeKind::NativeCompute;
  node.allowGraphCapture = kind == SongNodeKind::NativeCompute;
  node.allowThirdParty = kind == SongNodeKind::ExternalProvider;
  return node;
}

SongNodeSpec Provider(const char *id, const char *name, const char *family,
                      const char *provider, float duration,
                      std::vector<std::string> dependencies = {}) {
  auto node = Node(id, name, family, SongNodeKind::ExternalProvider, duration,
                   std::move(dependencies));
  node.provider = provider;
  node.precision = SongPrecision::SP12;
  node.persistentBytes = 1024ull * 1024ull * 1024ull;
  node.workingSetBytes = 2ull * 1024ull * 1024ull * 1024ull;
  return node;
}

SongNodeSpec IO(const char *id, const char *name, const char *family,
                float duration, std::vector<std::string> dependencies = {}) {
  auto node = Node(id, name, family, SongNodeKind::InputOutput, duration,
                   std::move(dependencies));
  node.precision = SongPrecision::FP32;
  node.reentrant = false;
  return node;
}

void ApplyPolicy(SongGraphSpec *graph) {
  const bool finalRender = graph->runMode == SongRunMode::FinalRender;
  graph->deterministic = finalRender;
  graph->atomicOutput = finalRender;
  if (finalRender && graph->seed == 0) graph->seed = 0x415552414c4953ull;
  for (auto &node : graph->nodes) {
    node.allowQualityDegrade = !finalRender &&
        (graph->runMode == SongRunMode::InteractivePreview ||
         graph->runMode == SongRunMode::NearRealtime);
  }
}

ComputeGraphServiceClass ServiceClass(SongRunMode mode) {
  switch (mode) {
  case SongRunMode::Realtime: return ComputeGraphServiceClass::Realtime;
  case SongRunMode::NearRealtime: return ComputeGraphServiceClass::Deadline;
  case SongRunMode::InteractivePreview: return ComputeGraphServiceClass::Interactive;
  case SongRunMode::Batch: return ComputeGraphServiceClass::Throughput;
  default: return ComputeGraphServiceClass::Balanced;
  }
}

ComputeGraphDeadlineAction DeadlineAction(SongRunMode mode,
                                          const SongNodeSpec &node) {
  if (mode == SongRunMode::Realtime)
    return node.kind == SongNodeKind::NativeCompute
               ? ComputeGraphDeadlineAction::Bypass
               : ComputeGraphDeadlineAction::Drop;
  if (node.allowQualityDegrade)
    return ComputeGraphDeadlineAction::DegradeQuality;
  return ComputeGraphDeadlineAction::RunLate;
}

ComputeGraphQuantFormat QuantFormat(SongPrecision precision) {
  switch (precision) {
  case SongPrecision::SP4: return ComputeGraphQuantFormat::SP4;
  case SongPrecision::SP12: return ComputeGraphQuantFormat::SP12;
  case SongPrecision::SP24: return ComputeGraphQuantFormat::SP24;
  case SongPrecision::FP32: return ComputeGraphQuantFormat::FP32;
  default: return ComputeGraphQuantFormat::FP16;
  }
}

ComputeGraphSchedulePolicy SchedulePolicy(SongRunMode mode) {
  ComputeGraphSchedulePolicy policy;
  policy.preferGraphCapture = 1;
  switch (mode) {
  case SongRunMode::Realtime:
    policy.frameBudgetMs = 20.0f;
    policy.maxWorkingSetBytes = 1ull << 30;
    break;
  case SongRunMode::NearRealtime:
    policy.frameBudgetMs = 80.0f;
    policy.maxWorkingSetBytes = 2ull << 30;
    break;
  case SongRunMode::InteractivePreview:
    policy.frameBudgetMs = 500.0f;
    policy.maxWorkingSetBytes = 4ull << 30;
    break;
  default:
    policy.frameBudgetMs = 120000.0f;
    policy.maxWorkingSetBytes = 8ull << 30;
    break;
  }
  return policy;
}
} // namespace

SongGraphSpec SongGraphBuilder::BuildCover(const CoverSpec &spec) {
  SongGraphSpec graph;
  graph.jobId = "auralis.cover";
  graph.operation = SongOperation::Cover;
  graph.runMode = spec.runMode;
  graph.nodes.push_back(IO("decode", "Import and decode source",
                           "audio.io.decode-resample", 30.0f));
  graph.nodes.push_back(Provider("separate", "Separate vocal and accompaniment",
                                 "audio.separation", "separation-pack", 2600.0f,
                                 {"decode"}));
  std::string vocal = "separate";
  if (spec.mode != CoverMode::Fast) {
    graph.nodes.push_back(Provider("align", "Align lyrics and performance",
                                   "audio.lyrics.alignment", "alignment-pack",
                                   900.0f, {"separate"}));
  }
  if (spec.mode == CoverMode::ReconstructedLyrics) {
    graph.nodes.push_back(Provider("svs", "Reconstruct singing performance",
                                   "audio.svs", "singing-pack", 4500.0f,
                                   {"separate", "align"}));
    vocal = "svs";
  } else {
    graph.nodes.push_back(Node("pitch", "Extract pitch and expression",
                               "audio.pitch", SongNodeKind::NativeCompute,
                               450.0f, {"separate"}));
    graph.nodes.push_back(Provider("convert", "Apply target voice",
                                   "audio.voice-conversion", "voice-pack",
                                   3800.0f, {"separate", "pitch"}));
    vocal = "convert";
  }
  graph.nodes.push_back(Node("finish", "Restore and condition vocal",
                             "audio.vocal-finish", SongNodeKind::NativeCompute,
                             240.0f, {vocal}));
  graph.nodes.back().fusionGroup = "auralis.cover.finish";
  graph.nodes.back().precision = SongPrecision::SP24;
  graph.nodes.push_back(Node("mix", "Mix with accompaniment", "audio.mix",
                             SongNodeKind::NativeCompute, 120.0f,
                             {"finish", "separate"}));
  graph.nodes.push_back(IO("export", spec.exportStems ? "Export mix and stems"
                                                        : "Export cover",
                           "audio.io.atomic-export", 80.0f, {"mix"}));
  ApplyPolicy(&graph);
  return graph;
}

SongGraphSpec SongGraphBuilder::BuildSingingVoice(const SingingVoiceSpec &spec) {
  SongGraphSpec graph;
  graph.jobId = "auralis.svs";
  graph.operation = SongOperation::SingingVoiceSynthesis;
  graph.runMode = spec.runMode;
  graph.nodes = {
      IO("score", "Import MIDI and lyrics", "audio.score.import", 20.0f),
      Provider("expression", "Predict singing expression", "audio.svs.expression",
               "singing-pack", 1100.0f, {"score"}),
      Provider("acoustic", "Synthesize singing voice", "audio.svs.acoustic",
               "singing-pack", 4200.0f, {"expression"})};
  std::string output = "acoustic";
  if (spec.convertWithVoicePack) {
    graph.nodes.push_back(Provider("convert", "Apply Voice Pack",
                                   "audio.voice-conversion", "voice-pack",
                                   3200.0f, {output}));
    output = "convert";
  }
  if (spec.renderHarmony) {
    graph.nodes.push_back(Provider("harmony", "Render harmony",
                                   "audio.svs.harmony", "singing-pack", 3000.0f,
                                   {"expression"}));
    graph.nodes.push_back(Node("mix", "Mix lead and harmony", "audio.mix.vocals",
                               SongNodeKind::NativeCompute, 90.0f,
                               {output, "harmony"}));
    output = "mix";
  }
  graph.nodes.push_back(IO("export", "Export vocal", "audio.io.atomic-export",
                           60.0f, {output}));
  ApplyPolicy(&graph);
  return graph;
}

SongGraphSpec SongGraphBuilder::BuildMusicGeneration(
    const MusicGenerationSpec &spec) {
  SongGraphSpec graph;
  graph.jobId = "auralis.compose";
  graph.operation = SongOperation::MusicGeneration;
  graph.runMode = spec.runMode;
  graph.seed = 0x434f4d504f5345ull;
  graph.nodes.push_back(IO("intent", "Parse song intent", "audio.song.intent", 20.0f));
  std::vector<std::string> planDependencies{"intent"};
  if (spec.hasReferenceAudio) {
    graph.nodes.push_back(Provider("reference", "Understand reference audio",
                                   "audio.music.reference", "music-pack", 600.0f,
                                   {"intent"}));
    planDependencies.push_back("reference");
  }
  graph.nodes.push_back(Provider("plan", "Create song blueprint",
                                 "audio.music.plan", "music-pack", 900.0f,
                                 planDependencies));
  graph.nodes.push_back(Provider("generate", "Generate candidates",
                                 "audio.music.generate", "music-pack", 10000.0f,
                                 {"plan"}));
  graph.nodes.back().batchable = spec.candidateCount > 1;
  graph.nodes.back().maxBatchSize = std::clamp(spec.candidateCount, 1u, 8u);
  std::string output = "generate";
  if (spec.requestEditableStems) {
    graph.nodes.push_back(Provider("stems", "Extract editable stems",
                                   "audio.separation", "separation-pack", 2800.0f,
                                   {output}));
    output = "stems";
  }
  graph.nodes.push_back(IO("export", "Save project", "audio.io.atomic-project",
                           120.0f, {output}));
  ApplyPolicy(&graph);
  return graph;
}

SongGraphSpec SongGraphBuilder::BuildMusicEditing(const MusicEditingSpec &spec) {
  SongGraphSpec graph;
  graph.jobId = "auralis.edit";
  graph.operation = SongOperation::MusicEditing;
  graph.runMode = spec.runMode;
  graph.seed = 0x454449545f4155ull;
  graph.nodes = {
      IO("project", "Load project and selection", "audio.song.project-load", 25.0f),
      Node("freeze", "Freeze unselected regions", "audio.song.region-freeze",
           SongNodeKind::NativeCompute, 30.0f, {"project"}),
      Provider("repaint", spec.replaceLyrics ? "Repaint with new lyrics"
                                               : "Repaint selection",
               "audio.music.repaint", "music-pack", 6000.0f, {"freeze"}),
      Node("conform", "Conform beat, phase and boundaries",
           "audio.song.region-conform", SongNodeKind::NativeCompute, 180.0f,
           {"project", "repaint"}),
      IO("export", "Save new project version", "audio.io.atomic-project", 100.0f,
         {"conform"})};
  graph.nodes[3].fusionGroup = "auralis.music-edit.region";
  ApplyPolicy(&graph);
  return graph;
}

SongGraphValidation SongGraphValidator::Validate(const SongGraphSpec &graph) const {
  SongGraphValidation result;
  if (graph.schemaVersion != 1) result.errors.emplace_back("unsupported schema");
  if (graph.jobId.empty()) result.errors.emplace_back("job id is empty");
  if (graph.nodes.empty()) result.errors.emplace_back("graph has no nodes");
  if (graph.runMode == SongRunMode::FinalRender &&
      (!graph.deterministic || !graph.atomicOutput || graph.seed == 0))
    result.errors.emplace_back("final render must be deterministic and atomic");

  std::unordered_map<std::string, size_t> indices;
  for (size_t i = 0; i < graph.nodes.size(); ++i) {
    const auto &node = graph.nodes[i];
    if (node.id.empty() || !indices.emplace(node.id, i).second)
      result.errors.emplace_back("empty or duplicate node id");
    if (node.opFamily.empty()) result.errors.emplace_back("missing op family");
    if (node.kind == SongNodeKind::ExternalProvider &&
        (!node.allowThirdParty || node.provider.empty()))
      result.errors.emplace_back("external provider not authorized: " + node.id);
    if (node.stateful && node.stateKey.empty())
      result.errors.emplace_back("stateful node lacks state key: " + node.id);
    if (graph.runMode == SongRunMode::FinalRender && node.allowQualityDegrade)
      result.errors.emplace_back("final render permits quality degradation");
  }
  std::vector<std::vector<size_t>> adjacency(graph.nodes.size());
  for (size_t i = 0; i < graph.nodes.size(); ++i) {
    for (const auto &dependency : graph.nodes[i].dependencies) {
      const auto found = indices.find(dependency);
      if (found == indices.end()) result.errors.emplace_back("dangling dependency: " + dependency);
      else adjacency[found->second].push_back(i);
    }
  }
  std::vector<uint8_t> state(graph.nodes.size());
  std::function<bool(size_t)> visit = [&](size_t i) {
    if (state[i] == 1) return false;
    if (state[i] == 2) return true;
    state[i] = 1;
    for (auto next : adjacency[i]) if (!visit(next)) return false;
    state[i] = 2;
    return true;
  };
  for (size_t i = 0; i < graph.nodes.size(); ++i) {
    if (!visit(i)) { result.errors.emplace_back("graph contains a cycle"); break; }
  }
  result.valid = result.errors.empty();
  return result;
}

SongGraphSchedule SongGraphLowerer::Lower(const SongGraphSpec &graph) const {
  SongGraphSchedule result;
  result.validation = SongGraphValidator{}.Validate(graph);
  if (!result.validation.valid) {
    result.plan.valid = 0;
    result.summary = "Song Graph rejected";
    return result;
  }
  ComputeGraphExtension compiler;
  std::unordered_map<std::string, uint32_t> taskIndices;
  std::unordered_set<std::string> scheduled;
  while (scheduled.size() < graph.nodes.size()) {
    bool progressed = false;
    for (const auto &node : graph.nodes) {
      if (scheduled.contains(node.id)) continue;
      if (!std::all_of(node.dependencies.begin(), node.dependencies.end(),
                       [&](const auto &id) { return scheduled.contains(id); }))
        continue;
      ComputeGraphTaskDesc task;
      task.name = "auralis.song." + node.id;
      task.taskClass = ComputeGraphTaskClass::AudioInference;
      task.preferredFormat = QuantFormat(node.precision);
      task.preferredBackend = node.kind == SongNodeKind::NativeCompute
                                  ? ComputeGraphBackend::SPX
                                  : ComputeGraphBackend::BasicRHI;
      task.fallbackBackend = ComputeGraphBackend::BasicRHI;
      task.allowSPXDispatch = node.kind == SongNodeKind::NativeCompute;
      task.allowGraphCapture = node.allowGraphCapture && task.allowSPXDispatch;
      task.allowImplicitSequentialDependency = 0;
      task.opFamily = node.opFamily;
      task.fusionGroup = node.fusionGroup;
      for (const auto &dependency : node.dependencies)
        task.dependencies.push_back(taskIndices.at(dependency));
      task.analysisHints.structure = node.stateful
          ? ComputeGraphAlgorithmStructure::StreamingPipeline
          : ComputeGraphAlgorithmStructure::Heterogeneous;
      task.analysisHints.batchable = node.batchable;
      task.analysisHints.reentrant = node.reentrant;
      task.analysisHints.stateful = node.stateful;
      task.analysisHints.maxBatchSize = node.maxBatchSize;
      task.analysisHints.maxConcurrency = node.maxConcurrency;
      task.analysisHints.persistentBytes = node.persistentBytes;
      task.analysisHints.workingSetBytes = node.workingSetBytes;
      task.analysisHints.modelKey = node.modelKey;
      task.analysisHints.weightVersion = node.weightVersion;
      task.analysisHints.stateKey = node.stateKey;
      task.analysisHints.homogeneousBatchKey = node.batchable ? node.modelKey : "";
      task.analysisHints.heterogeneousBatchKey = "auralis.song-graph";
      task.analysisHints.concurrencyKey = node.kind == SongNodeKind::ExternalProvider
                                              ? "auralis.provider." + node.provider
                                              : "auralis.native.audio";
      task.timingHints.serviceClass = ServiceClass(graph.runMode);
      task.timingHints.deadlineAction = DeadlineAction(graph.runMode, node);
      task.timingHints.estimatedDurationMs = node.estimatedDurationMs;
      task.timingHints.maxInFlight = graph.runMode == SongRunMode::Realtime ? 2u : 4u;
      task.timingHints.priority = graph.runMode == SongRunMode::Realtime ? 100u : 35u;
      if (graph.runMode == SongRunMode::Realtime) {
        task.timingHints.periodMs = 20.0f;
        task.timingHints.deadlineMs = 20.0f;
        task.timingHints.maxQueueDelayMs = 2.0f;
        task.timingHints.maxJitterMs = 1.0f;
      }
      taskIndices.emplace(node.id, compiler.AddTask(task));
      scheduled.insert(node.id);
      progressed = true;
    }
    if (!progressed) {
      result.plan.valid = 0;
      result.summary = "topological lowering failed";
      return result;
    }
  }
  result.plan = compiler.BuildSchedulePlan(SchedulePolicy(graph.runMode));
  std::ostringstream summary;
  summary << ToString(graph.operation) << " | " << ToString(graph.runMode)
          << " | " << result.plan.nodes.size() << " nodes | "
          << result.plan.waveCount << " waves | SPX "
          << result.plan.spxDispatchCount;
  result.summary = summary.str();
  return result;
}

const char *ToString(SongOperation value) {
  switch (value) {
  case SongOperation::VoiceConversion: return "VC";
  case SongOperation::SingingVoiceConversion: return "SVC";
  case SongOperation::TextToSpeech: return "TTS";
  case SongOperation::Cover: return "Cover";
  case SongOperation::SingingVoiceSynthesis: return "SVS";
  case SongOperation::MusicGeneration: return "MusicGeneration";
  case SongOperation::MusicEditing: return "MusicEditing";
  case SongOperation::Separation: return "Separation";
  case SongOperation::Mixing: return "Mixing";
  }
  return "Unknown";
}

const char *ToString(SongRunMode value) {
  switch (value) {
  case SongRunMode::Realtime: return "Realtime";
  case SongRunMode::NearRealtime: return "NearRealtime";
  case SongRunMode::StreamingOffline: return "StreamingOffline";
  case SongRunMode::Offline: return "Offline";
  case SongRunMode::Batch: return "Batch";
  case SongRunMode::InteractivePreview: return "InteractivePreview";
  case SongRunMode::FinalRender: return "FinalRender";
  }
  return "Unknown";
}

} // namespace auralis::workstation
