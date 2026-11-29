#include "../AuralisSongGraph.h"

#include <algorithm>
#include <functional>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace auralis::workstation {
namespace {

using namespace Stellaria::RHI::Extensions;

SongNodeSpec Node(const char *id, const char *name, const char *family,
                  SongNodeKind kind, float durationMs,
                  std::vector<std::string> dependencies = {}) {
  SongNodeSpec node;
  node.id = id;
  node.displayName = name;
  node.opFamily = family;
  node.kind = kind;
  node.estimatedDurationMs = durationMs;
  node.dependencies = std::move(dependencies);
  node.modelKey = family;
  node.weightVersion = family;
  node.maxBatchSize = kind == SongNodeKind::NativeCompute ? 8u : 1u;
  node.maxConcurrency = kind == SongNodeKind::NativeCompute ? 4u : 1u;
  node.batchable = kind == SongNodeKind::NativeCompute;
  node.allowGraphCapture = kind == SongNodeKind::NativeCompute;
  node.allowThirdParty = kind == SongNodeKind::ExternalProvider;
  return node;
}

SongNodeSpec ProviderNode(const char *id, const char *name, const char *family,
                          const char *provider, float durationMs,
                          std::vector<std::string> dependencies = {}) {
  auto node = Node(id, name, family, SongNodeKind::ExternalProvider, durationMs,
                   std::move(dependencies));
  node.provider = provider;
  node.precision = SongPrecision::SP12;
  node.persistentBytes = 1024ull * 1024ull * 1024ull;
  node.workingSetBytes = 2ull * 1024ull * 1024ull * 1024ull;
  return node;
}

SongNodeSpec IONode(const char *id, const char *name, const char *family,
                    float durationMs,
                    std::vector<std::string> dependencies = {}) {
  auto node = Node(id, name, family, SongNodeKind::InputOutput, durationMs,
                   std::move(dependencies));
  node.precision = SongPrecision::FP32;
  node.reentrant = false;
  return node;
}

SongNodeSpec ReviewNode(const char *id, const char *name,
                        std::vector<std::string> dependencies) {
  auto node = Node(id, name, "audio.workflow.user-review",
                   SongNodeKind::UserReview, 0.0f, std::move(dependencies));
  node.precision = SongPrecision::FP32;
  node.reentrant = false;
  return node;
}

void ApplyRunModePolicy(SongGraphSpec *graph) {
  const bool finalRender = graph->runMode == SongRunMode::FinalRender;
  graph->deterministic = finalRender;
  graph->atomicOutput = finalRender;
  if (finalRender && graph->seed == 0) graph->seed = 0x415552414c4953ull;
  for (auto &node : graph->nodes) {
    node.allowQualityDegrade =
        graph->runMode == SongRunMode::InteractivePreview ||
        graph->runMode == SongRunMode::NearRealtime;
    if (finalRender) node.allowQualityDegrade = false;
  }
}

ComputeGraphServiceClass ServiceClass(SongRunMode mode) {
  switch (mode) {
  case SongRunMode::Realtime: return ComputeGraphServiceClass::Realtime;
  case SongRunMode::NearRealtime: return ComputeGraphServiceClass::Deadline;
  case SongRunMode::InteractivePreview:
    return ComputeGraphServiceClass::Interactive;
  case SongRunMode::StreamingOffline:
  case SongRunMode::Offline:
  case SongRunMode::FinalRender: return ComputeGraphServiceClass::Balanced;
  case SongRunMode::Batch: return ComputeGraphServiceClass::Throughput;
  }
  return ComputeGraphServiceClass::Balanced;
}

ComputeGraphDeadlineAction DeadlineAction(SongRunMode mode,
                                          const SongNodeSpec &node) {
  if (mode == SongRunMode::Realtime) {
    return node.kind == SongNodeKind::NativeCompute
               ? ComputeGraphDeadlineAction::Bypass
               : ComputeGraphDeadlineAction::Drop;
  }
  if ((mode == SongRunMode::NearRealtime ||
       mode == SongRunMode::InteractivePreview) &&
      node.allowQualityDegrade) {
    return ComputeGraphDeadlineAction::DegradeQuality;
  }
  return ComputeGraphDeadlineAction::RunLate;
}

ComputeGraphQuantFormat QuantFormat(SongPrecision precision) {
  switch (precision) {
  case SongPrecision::SP4: return ComputeGraphQuantFormat::SP4;
  case SongPrecision::SP12: return ComputeGraphQuantFormat::SP12;
  case SongPrecision::SP24: return ComputeGraphQuantFormat::SP24;
  case SongPrecision::FP32: return ComputeGraphQuantFormat::FP32;
  case SongPrecision::Automatic: return ComputeGraphQuantFormat::FP16;
  }
  return ComputeGraphQuantFormat::FP16;
}

ComputeGraphSchedulePolicy SchedulePolicy(SongRunMode mode) {
  ComputeGraphSchedulePolicy policy;
  policy.preferGraphCapture = 1;
  switch (mode) {
  case SongRunMode::Realtime:
    policy.frameBudgetMs = 20.0f;
    policy.maxWorkingSetBytes = 1024ull * 1024ull * 1024ull;
    break;
  case SongRunMode::NearRealtime:
    policy.frameBudgetMs = 80.0f;
    policy.maxWorkingSetBytes = 2ull * 1024ull * 1024ull * 1024ull;
    break;
  case SongRunMode::InteractivePreview:
    policy.frameBudgetMs = 500.0f;
    policy.maxWorkingSetBytes = 4ull * 1024ull * 1024ull * 1024ull;
    break;
  case SongRunMode::StreamingOffline:
  case SongRunMode::Offline:
  case SongRunMode::Batch:
  case SongRunMode::FinalRender:
    policy.frameBudgetMs = 120000.0f;
    policy.maxWorkingSetBytes = 8ull * 1024ull * 1024ull * 1024ull;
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
  graph.nodes.push_back(
      IONode("decode", "导入并解析原曲", "audio.io.decode-resample", 30.0f));
  graph.nodes.push_back(ProviderNode(
      "separate", "高质量人声与伴奏拆分",
      "audio.separation.mel-roformer-mlx", "mel-roformer-kim-vocal-2-mlx",
      2600.0f, {"decode"}));

  std::string performanceNode = "separate";
  if (spec.mode != CoverMode::Fast) {
    graph.nodes.push_back(ProviderNode(
        "align", "歌词、字词与原唱时间校准",
        "audio.lyrics.forced-alignment", "whisperx-fixed-lyrics", 900.0f,
        {"separate"}));
    graph.nodes.push_back(ProviderNode(
        "midi", "提取音符、滑音与表演曲线",
        "audio.singing.performance-to-midi", "openvpi-game", 1200.0f,
        {"separate"}));
  }

  if (spec.mode == CoverMode::ReconstructedLyrics) {
    graph.nodes.push_back(ProviderNode(
        "svs", "按新歌词重构歌唱表演", "audio.svs.diffsinger",
        "openvpi-diffsinger", 4500.0f, {"align", "midi"}));
    performanceNode = "svs";
  } else {
    graph.nodes.push_back(Node(
        "pitch", "保留原唱音高、气口与颤音", "audio.pitch.rmvpe",
        SongNodeKind::NativeCompute, 450.0f, {"separate"}));
    graph.nodes.push_back(ProviderNode(
        "svc", "应用目标 Voice Pack", "audio.svc.seed-vc-44k",
        "seed-vc-44k", 3800.0f,
        spec.mode == CoverMode::LyricsAligned
            ? std::vector<std::string>{"separate", "align", "pitch"}
            : std::vector<std::string>{"separate", "pitch"}));
    performanceNode = "svc";
    if (spec.mode == CoverMode::LyricsAligned) {
      graph.nodes.push_back(Node(
          "phoneme-repair", "局部发音与清辅音修复",
          "audio.lyrics.local-phoneme-repair",
          SongNodeKind::NativeCompute, 260.0f, {"svc", "align"}));
      performanceNode = "phoneme-repair";
    }
  }

  graph.nodes.push_back(Node(
      "master", "响度、齿音、共振峰与动态修复",
      "audio.master.vocal-restoration", SongNodeKind::NativeCompute, 240.0f,
      {performanceNode}));
  graph.nodes.back().fusionGroup = "auralis.cover.vocal-finish";
  graph.nodes.back().precision = SongPrecision::SP24;
  graph.nodes.push_back(Node(
      "mix", "与原伴奏重新混合", "audio.mix.song-graph",
      SongNodeKind::NativeCompute, 120.0f, {"master", "separate"}));
  graph.nodes.push_back(IONode(
      "export", spec.exportStems ? "原子导出成品与分轨" : "原子导出翻唱成品",
      "audio.io.atomic-export", 80.0f, {"mix"}));
  ApplyRunModePolicy(&graph);
  return graph;
}

SongGraphSpec
SongGraphBuilder::BuildSingingVoice(const SingingVoiceSpec &spec) {
  SongGraphSpec graph;
  graph.jobId = "auralis.svs";
  graph.operation = SongOperation::SingingVoiceSynthesis;
  graph.runMode = spec.runMode;
  graph.nodes.push_back(
      IONode("score", "导入 MIDI / MusicXML", "audio.score.import", 20.0f));
  graph.nodes.push_back(ProviderNode(
      "g2p", "歌词、音节、音素与音符对齐", "audio.lyrics.g2p-score-align",
      "openvpi-diffsinger", 220.0f, {"score"}));
  graph.nodes.push_back(ProviderNode(
      "expression", "预测音高、力度、气声、颤音与换气",
      "audio.svs.expression", "openvpi-diffsinger", 1100.0f, {"g2p"}));
  graph.nodes.push_back(ProviderNode(
      "acoustic", "合成可控歌声", "audio.svs.diffsinger",
      "openvpi-diffsinger", 4200.0f, {"expression"}));
  std::string vocalNode = "acoustic";
  if (spec.convertWithVoicePack) {
    graph.nodes.push_back(ProviderNode(
        "voice-pack", "转换为 Voice Pack 目标音色",
        "audio.svc.seed-vc-44k", "seed-vc-44k", 3200.0f, {"acoustic"}));
    vocalNode = "voice-pack";
  }
  if (spec.renderHarmony) {
    graph.nodes.push_back(ProviderNode(
        "harmony", "渲染和声轨", "audio.svs.diffsinger.harmony",
        "openvpi-diffsinger", 3500.0f, {"expression"}));
    graph.nodes.push_back(Node(
        "vocal-mix", "主唱与和声混合", "audio.mix.vocals",
        SongNodeKind::NativeCompute, 90.0f, {vocalNode, "harmony"}));
    vocalNode = "vocal-mix";
  }
  graph.nodes.push_back(
      IONode("export", "原子导出歌声轨", "audio.io.atomic-export", 60.0f,
             {vocalNode}));
  ApplyRunModePolicy(&graph);
  return graph;
}

SongGraphSpec
SongGraphBuilder::BuildMusicGeneration(const MusicGenerationSpec &spec) {
  SongGraphSpec graph;
  graph.jobId = "auralis.compose";
  graph.operation = SongOperation::MusicGeneration;
  graph.runMode = spec.runMode;
  graph.seed = 0x434f4d504f5345ull;
  graph.nodes.push_back(
      IONode("intent", "解析创作描述、歌词与结构", "audio.song.intent", 20.0f));
  if (spec.hasReferenceAudio) {
    graph.nodes.push_back(ProviderNode(
        "reference", "理解参考音乐", "audio.music.reference-understanding",
        "ace-step-1.5", 600.0f, {"intent"}));
  }
  graph.nodes.push_back(ProviderNode(
      "plan", "生成可编辑 Song Blueprint", "audio.music.song-planner",
      "ace-step-1.5", 900.0f,
      spec.hasReferenceAudio ? std::vector<std::string>{"intent", "reference"}
                             : std::vector<std::string>{"intent"}));
  graph.nodes.push_back(ProviderNode(
      "generate", "生成音乐候选", "audio.music.ace-step-1.5",
      "ace-step-1.5", 10000.0f, {"plan"}));
  graph.nodes.back().maxBatchSize =
      std::clamp(spec.candidateCount, 1u, 8u);
  graph.nodes.back().batchable = spec.candidateCount > 1;
  std::string resultNode = "generate";
  if (spec.requestEditableStems) {
    graph.nodes.push_back(ProviderNode(
        "stems", "提取可编辑分轨", "audio.separation.mel-roformer-mlx",
        "mel-roformer-kim-vocal-2-mlx", 2800.0f, {"generate"}));
    resultNode = "stems";
  }
  graph.nodes.push_back(
      IONode("export", "保存工程、生成参数与音频", "audio.io.atomic-project",
             120.0f, {resultNode}));
  ApplyRunModePolicy(&graph);
  return graph;
}

SongGraphSpec
SongGraphBuilder::BuildMusicEditing(const MusicEditingSpec &spec) {
  SongGraphSpec graph;
  graph.jobId = "auralis.edit";
  graph.operation = SongOperation::MusicEditing;
  graph.runMode = spec.runMode;
  graph.seed = 0x454449545f4155ull;
  graph.nodes.push_back(
      IONode("project", "载入工程与选区", "audio.song.project-load", 25.0f));
  graph.nodes.push_back(Node(
      "freeze", "冻结未选择轨道与区间", "audio.song.region-freeze",
      SongNodeKind::NativeCompute, 30.0f, {"project"}));
  graph.nodes.push_back(ProviderNode(
      "repaint",
      spec.replaceLyrics ? "按新歌词重绘选区" : "局部重绘选区",
      "audio.music.ace-step-1.5.repaint", "ace-step-1.5", 6000.0f,
      {"freeze"}));
  graph.nodes.push_back(Node(
      "conform", "节拍、相位与边界衔接", "audio.song.region-conform",
      SongNodeKind::NativeCompute, 180.0f, {"project", "repaint"}));
  graph.nodes.back().fusionGroup = "auralis.music-edit.region";
  graph.nodes.push_back(IONode(
      "export", "原子保存新版本", "audio.io.atomic-project", 100.0f,
      {"conform"}));
  ApplyRunModePolicy(&graph);
  return graph;
}

SongGraphValidation
SongGraphValidator::Validate(const SongGraphSpec &graph) const {
  SongGraphValidation result;
  if (graph.schemaVersion != 1) {
    result.errors.emplace_back("unsupported Song Graph schema");
  }
  if (graph.jobId.empty()) result.errors.emplace_back("job id is empty");
  if (graph.nodes.empty()) result.errors.emplace_back("graph has no nodes");
  if (graph.runMode == SongRunMode::FinalRender &&
      (!graph.deterministic || !graph.atomicOutput || graph.seed == 0)) {
    result.errors.emplace_back(
        "final render requires deterministic seed and atomic output");
  }

  std::unordered_map<std::string, size_t> indices;
  for (size_t index = 0; index < graph.nodes.size(); ++index) {
    const auto &node = graph.nodes[index];
    if (node.id.empty()) {
      result.errors.emplace_back("node id is empty");
    } else if (!indices.emplace(node.id, index).second) {
      result.errors.emplace_back("duplicate node id: " + node.id);
    }
    if (node.opFamily.empty()) {
      result.errors.emplace_back("node has no semantic family: " + node.id);
    }
    if (node.kind == SongNodeKind::ExternalProvider &&
        (!node.allowThirdParty || node.provider.empty())) {
      result.errors.emplace_back(
          "external provider was not explicitly authorized: " + node.id);
    }
    if (node.stateful && node.stateKey.empty()) {
      result.errors.emplace_back("stateful node has no state key: " + node.id);
    }
    if (graph.runMode == SongRunMode::FinalRender &&
        node.allowQualityDegrade) {
      result.errors.emplace_back(
          "final render node allows quality degradation: " + node.id);
    }
  }

  std::vector<std::vector<size_t>> adjacency(graph.nodes.size());
  for (size_t index = 0; index < graph.nodes.size(); ++index) {
    for (const auto &dependency : graph.nodes[index].dependencies) {
      const auto found = indices.find(dependency);
      if (found == indices.end()) {
        result.errors.emplace_back("dangling dependency: " + dependency);
      } else {
        adjacency[found->second].push_back(index);
      }
    }
  }

  std::vector<uint8_t> color(graph.nodes.size(), 0);
  std::function<bool(size_t)> visit = [&](size_t node) {
    if (color[node] == 1) return false;
    if (color[node] == 2) return true;
    color[node] = 1;
    for (const size_t next : adjacency[node]) {
      if (!visit(next)) return false;
    }
    color[node] = 2;
    return true;
  };
  for (size_t index = 0; index < graph.nodes.size(); ++index) {
    if (!visit(index)) {
      result.errors.emplace_back("Song Graph contains a cycle");
      break;
    }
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

  ComputeGraphExtension computeGraph;
  std::unordered_map<std::string, uint32_t> taskIndices;
  std::vector<const SongNodeSpec *> orderedNodes;
  orderedNodes.reserve(graph.nodes.size());
  std::unordered_set<std::string> scheduled;
  while (orderedNodes.size() < graph.nodes.size()) {
    bool progressed = false;
    for (const auto &candidate : graph.nodes) {
      if (scheduled.contains(candidate.id)) continue;
      const bool ready = std::all_of(
          candidate.dependencies.begin(), candidate.dependencies.end(),
          [&](const std::string &dependency) {
            return scheduled.contains(dependency);
          });
      if (!ready) continue;
      orderedNodes.push_back(&candidate);
      scheduled.insert(candidate.id);
      progressed = true;
    }
    if (!progressed) {
      result.plan.valid = 0;
      result.summary = "Song Graph topological lowering failed";
      return result;
    }
  }

  for (const auto *nodePointer : orderedNodes) {
    const auto &node = *nodePointer;
    ComputeGraphTaskDesc task;
    task.name = "auralis.song." + node.id;
    task.taskClass = ComputeGraphTaskClass::AudioInference;
    task.preferredFormat = QuantFormat(node.precision);
    task.preferredBackend =
        node.kind == SongNodeKind::NativeCompute
            ? ComputeGraphBackend::SPX
            : ComputeGraphBackend::BasicRHI;
    task.fallbackBackend =
        node.kind == SongNodeKind::NativeCompute
            ? ComputeGraphBackend::MPSGraph
            : ComputeGraphBackend::BasicRHI;
    task.allowSPXDispatch =
        node.kind == SongNodeKind::NativeCompute ? 1u : 0u;
    task.allowGraphCapture =
        node.allowGraphCapture &&
                node.kind == SongNodeKind::NativeCompute
            ? 1u
            : 0u;
    task.allowImplicitSequentialDependency = 0;
    task.opFamily = node.opFamily;
    task.fusionGroup = node.fusionGroup;
    for (const auto &dependency : node.dependencies) {
      task.dependencies.push_back(taskIndices.at(dependency));
    }
    task.analysisHints.structure =
        node.stateful ? ComputeGraphAlgorithmStructure::StreamingPipeline
                      : ComputeGraphAlgorithmStructure::Heterogeneous;
    task.analysisHints.batchable = node.batchable ? 1u : 0u;
    task.analysisHints.reentrant = node.reentrant ? 1u : 0u;
    task.analysisHints.stateful = node.stateful ? 1u : 0u;
    task.analysisHints.maxBatchSize = node.maxBatchSize;
    task.analysisHints.maxConcurrency = node.maxConcurrency;
    task.analysisHints.persistentBytes = node.persistentBytes;
    task.analysisHints.workingSetBytes = node.workingSetBytes;
    task.analysisHints.modelKey = node.modelKey;
    task.analysisHints.weightVersion = node.weightVersion;
    task.analysisHints.stateKey = node.stateKey;
    task.analysisHints.homogeneousBatchKey =
        node.batchable ? node.modelKey : "";
    task.analysisHints.heterogeneousBatchKey = "auralis.song-graph";
    task.analysisHints.concurrencyKey =
        node.kind == SongNodeKind::ExternalProvider
            ? "auralis.provider." + node.provider
            : "auralis.native.audio";
    task.timingHints.serviceClass = ServiceClass(graph.runMode);
    task.timingHints.deadlineAction = DeadlineAction(graph.runMode, node);
    task.timingHints.estimatedDurationMs = node.estimatedDurationMs;
    task.timingHints.maxInFlight =
        graph.runMode == SongRunMode::Realtime ? 2u : 4u;
    task.timingHints.priority =
        graph.runMode == SongRunMode::Realtime
            ? 100u
            : (graph.runMode == SongRunMode::InteractivePreview ? 75u : 35u);
    if (graph.runMode == SongRunMode::Realtime) {
      task.timingHints.periodMs = 20.0f;
      task.timingHints.deadlineMs = 20.0f;
      task.timingHints.maxQueueDelayMs = 2.0f;
      task.timingHints.maxJitterMs = 1.0f;
    }
    taskIndices.emplace(node.id, computeGraph.AddTask(task));
  }

  result.plan =
      computeGraph.BuildSchedulePlan(SchedulePolicy(graph.runMode));
  std::ostringstream stream;
  stream << ToString(graph.operation) << " · " << ToString(graph.runMode)
         << " · " << result.plan.nodes.size() << " nodes / "
         << result.plan.waveCount << " waves / width "
         << result.plan.maxConcurrentWidth << " / SPX "
         << result.plan.spxDispatchCount;
  result.summary = stream.str();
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
