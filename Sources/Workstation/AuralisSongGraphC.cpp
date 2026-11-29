#include "AuralisC.h"
#include "AuralisSongGraph.h"

#include <algorithm>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

namespace {

using auralis::workstation::SongGraphLowerer;
using auralis::workstation::SongGraphSpec;
using auralis::workstation::SongNodeKind;
using auralis::workstation::SongNodeSpec;
using auralis::workstation::SongOperation;
using auralis::workstation::SongPrecision;
using auralis::workstation::SongRunMode;

thread_local std::string gSongGraphSummary = "Song Graph 尚未准备";

bool IsValidRunMode(uint32_t value) {
  return value <= static_cast<uint32_t>(SongRunMode::FinalRender);
}

bool IsValidPrecision(uint32_t value) {
  return value <= static_cast<uint32_t>(SongPrecision::FP32);
}

bool ConfigureNode(uint32_t kind, SongNodeSpec *node,
                   SongOperation *operation, uint32_t *providerCount) {
  node->maxBatchSize = 1;
  node->maxConcurrency = 1;
  node->reentrant = true;
  node->allowGraphCapture = false;

  auto configureProvider = [&](const char *name, const char *family,
                               const char *provider) {
    node->displayName = name;
    node->opFamily = family;
    node->provider = provider;
    node->modelKey = provider;
    node->weightVersion = provider;
    node->kind = SongNodeKind::ExternalProvider;
    node->precision = SongPrecision::SP12;
    node->allowThirdParty = true;
    node->workingSetBytes = 2ull * 1024ull * 1024ull * 1024ull;
    ++*providerCount;
  };
  auto configureIO = [&](const char *name, const char *family) {
    node->displayName = name;
    node->opFamily = family;
    node->modelKey = family;
    node->weightVersion = family;
    node->kind = SongNodeKind::InputOutput;
    node->precision = SongPrecision::FP32;
    node->reentrant = false;
  };
  auto configureNative = [&](const char *name, const char *family) {
    node->displayName = name;
    node->opFamily = family;
    node->modelKey = family;
    node->weightVersion = family;
    node->kind = SongNodeKind::NativeCompute;
    node->precision = SongPrecision::SP24;
    node->allowGraphCapture = true;
    node->batchable = true;
    node->maxBatchSize = 8;
    node->maxConcurrency = 4;
    node->workingSetBytes = 256ull * 1024ull * 1024ull;
  };

  switch (kind) {
  case AuralisSongGraphNodePrompt:
    configureIO("创作描述与歌词", "audio.song.intent");
    break;
  case AuralisSongGraphNodeScore:
    configureIO("MIDI / MusicXML", "audio.score.import");
    *operation = SongOperation::SingingVoiceSynthesis;
    break;
  case AuralisSongGraphNodeAudioSource:
    configureIO("音频源", "audio.io.decode-resample");
    break;
  case AuralisSongGraphNodeSeparation:
    configureProvider("高质量分轨", "audio.separation.mel-roformer-mlx",
                      "mel-roformer-kim-vocal-2-mlx");
    *operation = SongOperation::Separation;
    break;
  case AuralisSongGraphNodeMultiStemSeparation:
    configureProvider("多乐器六轨分离", "audio.separation.demucs-ht-6s",
                      "demucs-htdemucs-6s");
    node->workingSetBytes = 4ull * 1024ull * 1024ull * 1024ull;
    *operation = SongOperation::Separation;
    break;
  case AuralisSongGraphNodeMusicGeneration:
    configureProvider("音乐生成", "audio.music.ace-step-1.5",
                      "ace-step-1.5");
    node->batchable = true;
    node->maxBatchSize = 8;
    *operation = SongOperation::MusicGeneration;
    break;
  case AuralisSongGraphNodeSingingVoice:
    configureProvider("可控歌声合成", "audio.svs.diffsinger",
                      "openvpi-diffsinger");
    *operation = SongOperation::SingingVoiceSynthesis;
    break;
  case AuralisSongGraphNodeVoicePack:
    configureIO("Voice Pack", "audio.voice-pack.asset");
    break;
  case AuralisSongGraphNodeVoiceConversion:
    configureProvider("音色转换", "audio.svc.seed-vc-44k",
                      "seed-vc-44k");
    *operation = SongOperation::Cover;
    break;
  case AuralisSongGraphNodeTextToSpeech:
    configureProvider("语音合成", "audio.tts.gpt-sovits",
                      "gpt-sovits");
    *operation = SongOperation::TextToSpeech;
    break;
  case AuralisSongGraphNodeMix:
    configureNative("混音", "audio.mix.song-graph");
    node->fusionGroup = "auralis.song.mix-finish";
    *operation = SongOperation::Mixing;
    break;
  case AuralisSongGraphNodeExport:
    configureIO("原子导出", "audio.io.atomic-export");
    break;
  case AuralisSongGraphNodeLyricsAlignment:
    configureProvider("歌词校准", "audio.lyrics.fixed-alignment",
                      "mlx-whisper-fixed-lyrics");
    node->workingSetBytes = 1536ull * 1024ull * 1024ull;
    *operation = SongOperation::MusicEditing;
    break;
  case AuralisSongGraphNodeAudioToMIDI:
    configureProvider("歌曲转 MIDI", "audio.transcription.basic-pitch",
                      "spotify-basic-pitch-onnx");
    node->workingSetBytes = 768ull * 1024ull * 1024ull;
    node->batchable = true;
    node->maxBatchSize = 4;
    *operation = SongOperation::MusicEditing;
    break;
  default:
    return false;
  }
  return true;
}

} // namespace

extern "C" AuralisStatus auralis_song_graph_prepare_custom(
    const AuralisSongGraphNodeDescriptor *nodes, uint32_t nodeCount,
    const AuralisSongGraphEdgeDescriptor *edges, uint32_t edgeCount,
    uint32_t runMode, AuralisSongGraphPlanInfo *planInfo) {
  if (planInfo == nullptr || nodes == nullptr || nodeCount == 0 ||
      (edgeCount > 0 && edges == nullptr) || !IsValidRunMode(runMode)) {
    gSongGraphSummary = "Song Graph 参数无效";
    return AuralisStatusInvalidArgument;
  }

  *planInfo = {};
  SongGraphSpec graph;
  graph.jobId = "auralis.custom-workflow";
  graph.runMode = static_cast<SongRunMode>(runMode);
  graph.operation = SongOperation::Cover;
  graph.deterministic = graph.runMode == SongRunMode::FinalRender;
  graph.atomicOutput = graph.runMode == SongRunMode::FinalRender;
  graph.seed = graph.deterministic ? 0x415552414c4953ull : 0;
  graph.nodes.reserve(nodeCount);

  uint32_t providerCount = 0;
  for (uint32_t index = 0; index < nodeCount; ++index) {
    if (!IsValidPrecision(nodes[index].precision)) {
      gSongGraphSummary = "Song Graph 包含未知精度";
      return AuralisStatusInvalidArgument;
    }
    SongNodeSpec node;
    node.id = "node-" + std::to_string(index);
    if (!ConfigureNode(nodes[index].kind, &node, &graph.operation,
                       &providerCount)) {
      gSongGraphSummary = "Song Graph 包含未知模块";
      return AuralisStatusInvalidArgument;
    }
    if (nodes[index].precision != 0) {
      node.precision = static_cast<SongPrecision>(nodes[index].precision);
    }
    node.allowQualityDegrade =
        graph.runMode == SongRunMode::NearRealtime ||
        graph.runMode == SongRunMode::InteractivePreview;
    graph.nodes.push_back(std::move(node));
  }

  std::vector<std::unordered_set<uint32_t>> uniqueDependencies(nodeCount);
  for (uint32_t index = 0; index < edgeCount; ++index) {
    const auto &edge = edges[index];
    if (edge.sourceNode >= nodeCount || edge.destinationNode >= nodeCount ||
        edge.sourceNode == edge.destinationNode) {
      gSongGraphSummary = "Song Graph 连接索引无效";
      return AuralisStatusInvalidArgument;
    }
    if (uniqueDependencies[edge.destinationNode].insert(edge.sourceNode)
            .second) {
      graph.nodes[edge.destinationNode].dependencies.push_back(
          graph.nodes[edge.sourceNode].id);
    }
  }

  const auto schedule = SongGraphLowerer{}.Lower(graph);
  planInfo->valid = schedule.validation.valid && schedule.plan.valid;
  planInfo->nodeCount = static_cast<uint32_t>(schedule.plan.nodes.size());
  planInfo->waveCount = schedule.plan.waveCount;
  planInfo->maxConcurrentWidth = schedule.plan.maxConcurrentWidth;
  planInfo->spxDispatchCount = schedule.plan.spxDispatchCount;
  planInfo->providerNodeCount = providerCount;

  if (!schedule.validation.valid || !schedule.plan.valid) {
    std::ostringstream error;
    error << "BasicX 拒绝执行图";
    for (const auto &message : schedule.validation.errors) {
      error << " · " << message;
    }
    gSongGraphSummary = error.str();
    return AuralisStatusInvalidState;
  }

  std::ostringstream summary;
  summary << "BasicX 已接收 " << planInfo->nodeCount << " 节点 · "
          << planInfo->waveCount << " 波次 · 最大并发 "
          << planInfo->maxConcurrentWidth << " · SPX 原生区域 "
          << planInfo->spxDispatchCount << " · 隔离 Provider "
          << planInfo->providerNodeCount;
  gSongGraphSummary = summary.str();
  return AuralisStatusOK;
}

extern "C" const char *auralis_song_graph_last_summary(void) {
  return gSongGraphSummary.c_str();
}
