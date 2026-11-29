#pragma once

#include "RHI/Extensions/Stellaria SPX/Core/SPXCore.h"
#include "SafeRVCImporter.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace auralis {

// Fixed 100 Hz frame contract used to specialize the otherwise symbolic RVC
// graph. The defaults reproduce the realtime tail selection in the Windows RVC
// pipeline for a 60 ms output block:
//
//   259 encoder frames
//     -> encoder/projection tail [226, 259) (33 flow frames)
//     -> decoder tail [24, 33)       (9 return frames)
//     -> SOLA emits 6 frames and retains 2 + 1 frames for overlap/search.
//
// extraFrames is also the pitchf slice head. flowLookbackFrames retains the
// receptive-field context immediately before that head.
struct RVCRealtimeShapeSpec {
  uint32_t encoderFrames = 259u;
  uint32_t extraFrames = 250u;
  uint32_t blockFrames = 6u;
  uint32_t solaBufferFrames = 2u;
  uint32_t solaSearchFrames = 1u;
  uint32_t flowLookbackFrames = 24u;
  // Windows returnLength2 specialization. The encoder/flow tail remains
  // block + SOLA buffer + search (normally 9 frames); only the decoder input
  // and waveform extent are linearly resampled to this frame count.
  uint32_t synthesisFrames = 9u;

  static RVCRealtimeShapeSpec WindowsRealtimeDefault();
  static RVCRealtimeShapeSpec LegacyBlockOnly60Milliseconds();

  bool operator==(const RVCRealtimeShapeSpec &) const = default;
};

struct RVCFormantSpecialization;

// Converts the public Windows realtime controls into the exact fixed graph
// specialization used by gui_v1.py at the product's internal 48 kHz rate:
//
//   blockFrames      = blockMilliseconds / 10
//   crossfadeFrames  = crossfadeMilliseconds / 10
//   extraFrames      = extraMilliseconds / 10
//   solaBufferFrames = min(crossfadeFrames, 4)
//   solaSearchFrames = 1
//   encoderFrames    = extra + crossfade + search + block
//   returnFrames     = block + SOLA buffer + search
//
// synthesisFrames is then ceil(returnFrames * 2^(formant/12)). All controls
// must already be on the Windows 10 ms cadence; callers never receive a
// silently rounded graph.
bool ResolveWindowsRVCRealtimeShapeSpec(
    uint32_t blockMilliseconds,
    uint32_t crossfadeMilliseconds,
    uint32_t extraMilliseconds,
    float formantSemitones,
    uint32_t sampleRateHz,
    RVCRealtimeShapeSpec *spec,
    RVCFormantSpecialization *formant,
    std::string *error);

// Validated, overflow-checked derived shape. outputSamples is the complete
// decoder/SOLA candidate (returnFrames * hopLength); emittedSamples is the
// block delivered after SOLA (blockFrames * hopLength).
struct RVCRealtimeShape {
  uint32_t encoderFrames = 0;
  uint32_t skipHeadFrames = 0;
  uint32_t returnFrames = 0;
  uint32_t synthesisFrames = 0;
  uint32_t flowHeadFrames = 0;
  uint32_t flowFrames = 0;
  uint32_t decoderHeadFrames = 0;
  uint32_t decoderFrames = 0;
  uint32_t blockMilliseconds = 0;
  uint32_t baseOutputSamples = 0;
  uint32_t outputSamples = 0;
  uint32_t emittedSamples = 0;
};

struct RVCFormantSpecialization {
  double factor = 1.0;
  uint32_t synthesisFrames = 9u;
  // Windows upp_res = floor(factor * sampleRate / 100). The decoder result is
  // cropped to returnFrames * resampleInputSamplesPerFrame before conversion
  // back to the checkpoint's fixed hop length.
  uint32_t resampleInputSamplesPerFrame = 0u;
};

enum class RVCFormantTransition : uint8_t {
  RealtimeUpdate,
  ReprepareRequired,
  RejectWhileRunning,
  Invalid,
};

RVCFormantTransition ClassifyRVCFormantTransition(
    uint32_t preparedSynthesisFrames,
    uint32_t requestedSynthesisFrames,
    bool running) noexcept;

bool ResolveRVCFormantSpecialization(
    float formantSemitones,
    uint32_t sampleRateHz,
    uint32_t returnFrames,
    RVCFormantSpecialization *specialization,
    std::string *error);

bool ResolveRVCRealtimeShape(const RVCRealtimeShapeSpec &spec,
                             uint32_t hopLength,
                             RVCRealtimeShape *shape,
                             std::string *error);

// A symbolic value in the RVC inference graph. A -1 dimension is the runtime
// audio/content-frame axis; every other dimension is validated before lowering.
struct RVCPlanValue {
  std::string name;
  spx::TensorDataType dataType = spx::TensorDataType::Unknown;
  std::vector<int64_t> shape;
  bool modelInput = false;
  bool modelOutput = false;
};

// An exact reference back to a tensor reconstructed by SafeRVCImporter.
// The index is stable for the lifetime of the source RVCModelInfo.
struct RVCPlanWeight {
  uint32_t sourceTensorIndex = UINT32_MAX;
  std::string name;
  std::string role;
  // Matches torch.export state/parameter targets produced by an offline
  // audited RVC graph-template compiler (for example
  // "model.enc_p.emb_phone.weight"). Runtime never imports Python.
  std::string graphTemplateTarget;
};

// A lowering boundary, not an opaque semantic pipeline stage. Most entries are
// primitive operators. RelativeSelfAttention and NSFSource are deliberately
// retained as named composites and publish their complete primitive
// requirements through RVCModelPlan::requiredSPXOperators.
struct RVCPlanOperator {
  uint32_t index = 0;
  std::string name;
  std::string module;
  std::string graphTemplateModuleTarget;
  std::string opFamily;
  std::vector<std::string> inputs;
  std::vector<std::string> outputs;
  std::vector<RVCPlanWeight> weights;
  std::vector<spx::OpAttribute> attributes;
};

struct RVCArchitecturePlan {
  std::string version;
  uint32_t sampleRateHz = 0;
  uint32_t contentDimensions = 0;
  bool usesF0 = false;

  uint32_t interChannels = 0;
  uint32_t hiddenChannels = 0;
  uint32_t filterChannels = 0;
  uint32_t attentionHeads = 0;
  uint32_t encoderLayers = 0;
  uint32_t encoderKernelSize = 0;
  uint32_t speakerCount = 0;
  uint32_t speakerEmbeddingChannels = 0;
  uint32_t flowCount = 0;
  uint32_t flowLayers = 0;
  uint32_t upsampleInitialChannels = 0;
  uint32_t hopLength = 0;

  std::string residualBlockType;
  std::vector<uint32_t> residualKernelSizes;
  std::vector<std::vector<uint32_t>> residualDilations;
  std::vector<uint32_t> upsampleRates;
  std::vector<uint32_t> upsampleKernelSizes;
};

struct RVCModelPlan {
  RVCArchitecturePlan architecture;
  RVCRealtimeShapeSpec realtimeShape;
  std::vector<RVCPlanValue> values;
  std::vector<RVCPlanOperator> operators;

  // Deterministic diagnostics consumed by UI/packaging tests.
  std::map<std::string, uint32_t> operatorCoverageHistogram;
  std::vector<std::string> requiredSPXOperators;
  uint64_t parameterElements = 0;
  uint64_t referencedParameterElements = 0;

  // Unbound, lowering-ready SPX graph. ResourceRef::bindlessIndex remains
  // UINT32_MAX until an .auralis package binds persistent weight buffers.
  spx::CompileRequest loweringRequest;
  bool loweringReady = false;
  bool executionResourcesBound = false;
};

class RVCModelPlanner {
public:
  // Recognizes the standard inference-only RVC v1/v2 checkpoint topology,
  // validates every weight and channel contract, and rejects both missing and
  // unconsumed tensors. No checkpoint bytes are executed or interpreted here.
  bool Build(const RVCModelInfo &model, RVCModelPlan *plan,
             std::string *error) const;

  // Specializes the realtime tail topology for an audited fixed-frame caller.
  // The overload above uses WindowsRealtimeDefault().
  bool Build(const RVCModelInfo &model,
             const RVCRealtimeShapeSpec &realtimeShape,
             RVCModelPlan *plan,
             std::string *error) const;
};

} // namespace auralis
