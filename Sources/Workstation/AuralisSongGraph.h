#pragma once

#include "RHI/Extensions/ComputeGraph/ComputeGraphExtension.h"

#include <cstdint>
#include <string>
#include <vector>

namespace auralis::workstation {

enum class SongOperation : uint8_t {
  VoiceConversion = 0,
  SingingVoiceConversion = 1,
  TextToSpeech = 2,
  Cover = 3,
  SingingVoiceSynthesis = 4,
  MusicGeneration = 5,
  MusicEditing = 6,
  Separation = 7,
  Mixing = 8,
};

enum class SongRunMode : uint8_t {
  Realtime = 0,
  NearRealtime = 1,
  StreamingOffline = 2,
  Offline = 3,
  Batch = 4,
  InteractivePreview = 5,
  FinalRender = 6,
};

enum class SongNodeKind : uint8_t {
  NativeCompute = 0,
  ExternalProvider = 1,
  InputOutput = 2,
  UserReview = 3,
};

enum class SongPrecision : uint8_t {
  Automatic = 0,
  SP4 = 1,
  SP12 = 2,
  SP24 = 3,
  FP32 = 4,
};

enum class CoverMode : uint8_t {
  Fast = 0,
  LyricsAligned = 1,
  ReconstructedLyrics = 2,
};

struct SongNodeSpec {
  std::string id;
  std::string displayName;
  std::string opFamily;
  std::string provider;
  std::string modelKey;
  std::string weightVersion;
  std::string fusionGroup;
  std::string stateKey;
  std::vector<std::string> dependencies;
  SongNodeKind kind = SongNodeKind::NativeCompute;
  SongPrecision precision = SongPrecision::Automatic;
  float estimatedDurationMs = 0.0f;
  uint64_t persistentBytes = 0;
  uint64_t workingSetBytes = 0;
  uint32_t maxBatchSize = 1;
  uint32_t maxConcurrency = 1;
  bool batchable = false;
  bool reentrant = true;
  bool stateful = false;
  bool allowGraphCapture = true;
  bool allowQualityDegrade = false;
  bool allowThirdParty = false;
};

struct SongGraphSpec {
  uint32_t schemaVersion = 1;
  std::string jobId;
  SongOperation operation = SongOperation::Cover;
  SongRunMode runMode = SongRunMode::Offline;
  std::vector<SongNodeSpec> nodes;
  bool deterministic = false;
  bool atomicOutput = false;
  uint64_t seed = 0;
};

struct CoverSpec {
  CoverMode mode = CoverMode::LyricsAligned;
  SongRunMode runMode = SongRunMode::Offline;
  bool hasLyrics = true;
  bool exportStems = true;
  bool preserveOriginalPerformance = true;
  bool useAuthorizedVoicePack = true;
};

struct SingingVoiceSpec {
  SongRunMode runMode = SongRunMode::Offline;
  bool hasMIDI = true;
  bool hasLyrics = true;
  bool renderHarmony = false;
  bool convertWithVoicePack = false;
};

struct MusicGenerationSpec {
  SongRunMode runMode = SongRunMode::InteractivePreview;
  bool hasReferenceAudio = false;
  bool generateLyrics = false;
  bool requestEditableStems = true;
  uint32_t candidateCount = 1;
};

struct MusicEditingSpec {
  SongRunMode runMode = SongRunMode::InteractivePreview;
  bool replaceLyrics = false;
  bool preserveUnselectedRegions = true;
  bool editSingleTrack = true;
};

struct SongGraphValidation {
  bool valid = false;
  std::vector<std::string> errors;
};

struct SongGraphSchedule {
  Stellaria::RHI::Extensions::ComputeGraphSchedulePlan plan;
  SongGraphValidation validation;
  std::string summary;
};

class SongGraphBuilder {
public:
  static SongGraphSpec BuildCover(const CoverSpec &spec);
  static SongGraphSpec BuildSingingVoice(const SingingVoiceSpec &spec);
  static SongGraphSpec BuildMusicGeneration(const MusicGenerationSpec &spec);
  static SongGraphSpec BuildMusicEditing(const MusicEditingSpec &spec);
};

class SongGraphValidator {
public:
  SongGraphValidation Validate(const SongGraphSpec &graph) const;
};

class SongGraphLowerer {
public:
  SongGraphSchedule Lower(const SongGraphSpec &graph) const;
};

const char *ToString(SongOperation value);
const char *ToString(SongRunMode value);

} // namespace auralis::workstation
