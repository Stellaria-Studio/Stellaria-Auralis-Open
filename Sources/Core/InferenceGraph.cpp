#include "InferenceGraph.h"

#include <initializer_list>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

namespace auralis {
using namespace Stellaria::RHI::Extensions;
namespace {

constexpr int64_t kRealtimeBlock48kSamples = 2880;
constexpr int64_t kContentInput16kSamples = 960;
constexpr int64_t kContentVecFrames = 2;
constexpr int64_t kAppendedContentFrames = 3;
constexpr int64_t kSynthesisFrames = 6;

enum AuralisGraphResource : uint32_t {
    Microphone48k = 1,
    Speech16k = 2,
    ContentVec2Frames = 3,
    ContentAppended3Frames = 4,
    ContentRetrieved3Frames = 5,
    Phone6Frames = 6,
    Pitch = 7,
    PitchF = 8,
    PhoneLength = 9,
    SpeakerId = 10,
    ModelRateAudio = 11,
    Converted48kAudio = 12,
    RMSMixed48kAudio = 13,
    VirtualMicrophone48k = 14,
};

uint64_t TensorElementBytes(ComputeGraphTensorDataType dataType) {
    switch (dataType) {
        case ComputeGraphTensorDataType::Float32:
        case ComputeGraphTensorDataType::Int32:
        case ComputeGraphTensorDataType::UInt32:
            return 4;
        case ComputeGraphTensorDataType::Float16:
        case ComputeGraphTensorDataType::Int16:
        case ComputeGraphTensorDataType::UInt16:
            return 2;
        case ComputeGraphTensorDataType::Int8:
        case ComputeGraphTensorDataType::UInt8:
            return 1;
        case ComputeGraphTensorDataType::Int64:
            return 8;
        case ComputeGraphTensorDataType::Unknown:
        default:
            return 0;
    }
}

ComputeGraphResourceRef Tensor(uint32_t resource, std::string semantic,
                               ComputeGraphTensorDataType dataType, ComputeGraphTensorLayout layout,
                               std::initializer_list<int64_t> shape, bool persistent = false) {
    ComputeGraphResourceRef tensor;
    tensor.bindlessIndex = resource;
    tensor.semantic = std::move(semantic);
    tensor.dataType = dataType;
    tensor.layout = layout;
    tensor.shape.assign(shape.begin(), shape.end());
    tensor.persistent = persistent ? 1u : 0u;

    const uint64_t elementBytes = TensorElementBytes(dataType);
    uint64_t contiguousBytes = elementBytes;
    bool validShape = elementBytes != 0;
    tensor.byteStrides.resize(tensor.shape.size());
    for (size_t axis = tensor.shape.size(); axis > 0 && validShape; --axis) {
        const int64_t dimension = tensor.shape[axis - 1];
        if (dimension <= 0 ||
            contiguousBytes > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            validShape = false;
            break;
        }
        tensor.byteStrides[axis - 1] = static_cast<int64_t>(contiguousBytes);
        if (contiguousBytes >
            std::numeric_limits<uint64_t>::max() / static_cast<uint64_t>(dimension)) {
            validShape = false;
            break;
        }
        contiguousBytes *= static_cast<uint64_t>(dimension);
    }
    tensor.byteSize = validShape ? contiguousBytes : 0;
    if (!validShape)
        tensor.byteStrides.clear();
    return tensor;
}

spx::OpAttribute IntegerAttribute(const char* name, int64_t value) {
    spx::OpAttribute attribute;
    attribute.name = name;
    attribute.kind = spx::AttributeValueKind::Integer;
    attribute.integerValue = value;
    return attribute;
}

uint32_t ModelSampleRateHz(std::string_view sampleRate) {
    if (sampleRate == "32k")
        return 32000;
    if (sampleRate == "40k")
        return 40000;
    return 48000;
}

std::string ModelSchedulingKey(const RVCModelInfo& model) {
    if (!model.name.empty())
        return model.name;
    return "auralis.rvc." + (model.version.empty() ? std::string("unknown") : model.version) + "." +
           (model.sampleRate.empty() ? std::string("unknown") : model.sampleRate);
}

ComputeGraphTaskDesc AudioTask(const char* name, const char* family, const std::string& modelKey,
                               uint32_t backendPreference) {
    ComputeGraphTaskDesc task;
    task.name = name;
    task.taskClass = ComputeGraphTaskClass::AudioInference;
    task.preferredFormat = ComputeGraphQuantFormat::FP16;
    task.preferredBackend = ComputeGraphBackend::SPX;
    task.fallbackBackend = ComputeGraphBackend::MPSGraph;
    switch (backendPreference) {
        case AuralisBackendSP12:
            task.preferredBackend = ComputeGraphBackend::SP12;
            break;
        case AuralisBackendSP4:
            // Imported packages currently contain normalized FP16 weights.
            // Preserve the SP4 request, but let SPX's strict precision check
            // select this declared FP16 fallback until .sp4 shards exist.
            task.preferredBackend = ComputeGraphBackend::SP4;
            task.fallbackBackend = ComputeGraphBackend::SPX;
            break;
        case AuralisBackendMPSGraph:
            task.preferredBackend = ComputeGraphBackend::MPSGraph;
            task.fallbackBackend = ComputeGraphBackend::SPX;
            break;
        case AuralisBackendAuto:
        default:
            break;
    }
    task.allowSPXDispatch = 1;
    task.allowGraphCapture = 1;
    task.allowImplicitSequentialDependency = 0;
    task.opFamily = family;
    task.analysisHints.structure = ComputeGraphAlgorithmStructure::StreamingPipeline;
    task.analysisHints.modelKey = modelKey;
    task.analysisHints.weightVersion = modelKey;
    task.analysisHints.homogeneousBatchKey = family;
    task.analysisHints.heterogeneousBatchKey = "auralis.realtime.audio.fp16.60ms";
    task.analysisHints.concurrencyKey = "auralis.realtime.compute";
    task.analysisHints.batchable = 1;
    task.analysisHints.reentrant = 1;
    task.analysisHints.maxBatchSize = 8;
    task.analysisHints.maxConcurrency = 4;
    task.timingHints.serviceClass = ComputeGraphServiceClass::Realtime;
    task.timingHints.deadlineAction = ComputeGraphDeadlineAction::Bypass;
    task.timingHints.periodMs = 60.0f;
    task.timingHints.deadlineMs = 80.0f;
    task.timingHints.maxQueueDelayMs = 4.0f;
    task.timingHints.maxJitterMs = 2.0f;
    task.timingHints.priority = 100;
    task.timingHints.maxInFlight = 2;
    task.latencyClass = 3;
    return task;
}

void UseBasicRHI(ComputeGraphTaskDesc& task) {
    task.preferredFormat = ComputeGraphQuantFormat::FP32;
    task.preferredBackend = ComputeGraphBackend::BasicRHI;
    task.fallbackBackend = ComputeGraphBackend::BasicRHI;
    task.allowSPXDispatch = 0;
    task.allowGraphCapture = 0;
    task.analysisHints.heterogeneousBatchKey.clear();
    task.analysisHints.concurrencyKey = "auralis.realtime.basic_rhi";
}

void MakeStatefulStreamStage(ComputeGraphTaskDesc& task, const char* stateKey) {
    task.analysisHints.stateful = 1;
    task.analysisHints.reentrant = 0;
    task.analysisHints.batchable = 0;
    task.analysisHints.maxBatchSize = 1;
    task.analysisHints.maxConcurrency = 1;
    task.analysisHints.stateKey = stateKey;
    task.analysisHints.concurrencyKey = stateKey;
    task.analysisHints.heterogeneousBatchKey.clear();
}

} // namespace

ComputeGraphSchedulePlan InferenceGraph::Build(const RVCModelInfo& model,
                                               uint32_t backendPreference) const {
    ComputeGraphExtension graph;
    const int64_t contentDimensions =
        static_cast<int64_t>(model.contentDimensions != 0 ? model.contentDimensions
                                                          : (model.version == "v2" ? 768u : 256u));
    const uint32_t modelSampleRate = ModelSampleRateHz(model.sampleRate);
    const int64_t modelOutputSamples = static_cast<int64_t>(modelSampleRate) * 60 / 1000;
    const std::string modelKey = ModelSchedulingKey(model);

    ComputeGraphTaskDesc preprocess =
        AudioTask("auralis.frontend_48k_to_16k", "audio.frontend.denoise_resample.stage",
                  "auralis.frontend", backendPreference);
    preprocess.inputs = {
        Tensor(Microphone48k, "microphone.48k.f32", ComputeGraphTensorDataType::Float32,
               ComputeGraphTensorLayout::NCT, {1, 1, kRealtimeBlock48kSamples}),
    };
    preprocess.outputs = {
        Tensor(Speech16k, "speech.16k.f32", ComputeGraphTensorDataType::Float32,
               ComputeGraphTensorLayout::NCT, {1, 1, kContentInput16kSamples}),
    };
    preprocess.attributes = {
        IntegerAttribute("source_sample_rate_hz", 48000),
        IntegerAttribute("target_sample_rate_hz", 16000),
        IntegerAttribute("source_samples", kRealtimeBlock48kSamples),
        IntegerAttribute("target_samples", kContentInput16kSamples),
    };
    preprocess.analysisHints.workingSetBytes =
        static_cast<uint64_t>(kRealtimeBlock48kSamples) * sizeof(float);
    preprocess.timingHints.estimatedDurationMs = 2.0f;
    MakeStatefulStreamStage(preprocess, "auralis.stream.frontend");
    const uint32_t preprocessTask = graph.AddTask(preprocess);

    // Length and sid are explicit RVC ABI inputs. They are known for this
    // fixed-size realtime block, so BasicX can prepare them in parallel with
    // the audio frontend instead of manufacturing them inside synthesis.
    ComputeGraphTaskDesc length = AudioTask(
        "auralis.phone_length", "audio.rvc.length.constant.stage", modelKey, backendPreference);
    UseBasicRHI(length);
    length.outputs = {
        Tensor(PhoneLength, "phone.length.int64", ComputeGraphTensorDataType::Int64,
               ComputeGraphTensorLayout::Contiguous, {1}),
    };
    length.attributes = {
        IntegerAttribute("value", kSynthesisFrames),
    };
    length.analysisHints.structure = ComputeGraphAlgorithmStructure::FeedForward;
    length.analysisHints.maxBatchSize = 16;
    length.analysisHints.maxConcurrency = 4;
    length.timingHints.estimatedDurationMs = 0.01f;
    const uint32_t lengthTask = graph.AddTask(length);

    ComputeGraphTaskDesc sid = AudioTask("auralis.speaker_id", "audio.rvc.sid.constant.stage",
                                         modelKey, backendPreference);
    UseBasicRHI(sid);
    sid.outputs = {
        Tensor(SpeakerId, "speaker.sid.int64", ComputeGraphTensorDataType::Int64,
               ComputeGraphTensorLayout::Contiguous, {1}),
    };
    sid.attributes = {
        IntegerAttribute("value", 0),
    };
    sid.analysisHints.structure = ComputeGraphAlgorithmStructure::FeedForward;
    sid.analysisHints.maxBatchSize = 16;
    sid.analysisHints.maxConcurrency = 4;
    sid.timingHints.estimatedDurationMs = 0.01f;
    const uint32_t sidTask = graph.AddTask(sid);

    ComputeGraphTaskDesc content =
        AudioTask("auralis.contentvec_2_frames", "audio.contentvec.encoder.stage", modelKey,
                  backendPreference);
    content.dependencies = {preprocessTask};
    content.inputs = {
        Tensor(Speech16k, "speech.16k.f32", ComputeGraphTensorDataType::Float32,
               ComputeGraphTensorLayout::NCT, {1, 1, kContentInput16kSamples}),
    };
    content.outputs = {
        Tensor(ContentVec2Frames, "contentvec.frames2.fp16", ComputeGraphTensorDataType::Float16,
               ComputeGraphTensorLayout::NTC, {1, kContentVecFrames, contentDimensions}),
    };
    content.attributes = {
        IntegerAttribute("input_samples", kContentInput16kSamples),
        IntegerAttribute("output_frames", kContentVecFrames),
        IntegerAttribute("content_dimensions", contentDimensions),
    };
    content.analysisHints.structure = ComputeGraphAlgorithmStructure::EncoderDecoder;
    content.analysisHints.persistentBytes = 360u * 1024u * 1024u;
    content.analysisHints.weightVersion = model.version;
    content.timingHints.estimatedDurationMs = 20.0f;
    const uint32_t contentTask = graph.AddTask(content);

    ComputeGraphTaskDesc appendLast =
        AudioTask("auralis.append_last_content_frame", "audio.contentvec.append_last.stage",
                  modelKey, backendPreference);
    appendLast.dependencies = {contentTask};
    appendLast.inputs = {
        Tensor(ContentVec2Frames, "contentvec.frames2.fp16", ComputeGraphTensorDataType::Float16,
               ComputeGraphTensorLayout::NTC, {1, kContentVecFrames, contentDimensions}),
    };
    appendLast.outputs = {
        Tensor(ContentAppended3Frames, "content.append_last.frames3.fp16",
               ComputeGraphTensorDataType::Float16, ComputeGraphTensorLayout::NTC,
               {1, kAppendedContentFrames, contentDimensions}),
    };
    appendLast.attributes = {
        IntegerAttribute("append_last_frames", 1),
        IntegerAttribute("output_frames", kAppendedContentFrames),
    };
    appendLast.analysisHints.structure = ComputeGraphAlgorithmStructure::FeedForward;
    appendLast.analysisHints.workingSetBytes =
        static_cast<uint64_t>(kAppendedContentFrames * contentDimensions) * sizeof(uint16_t);
    appendLast.timingHints.estimatedDurationMs = 0.1f;
    const uint32_t appendLastTask = graph.AddTask(appendLast);

    ComputeGraphTaskDesc pitch =
        AudioTask(model.usesF0 ? "auralis.pitch_fcpe_rmvpe" : "auralis.pitch_no_f0_bypass",
                  model.usesF0 ? "audio.pitch.fcpe_rmvpe.stage" : "audio.pitch.no_f0_bypass.stage",
                  model.usesF0 ? std::string("auralis.pitch.shared") : modelKey, backendPreference);
    if (model.usesF0) {
        pitch.dependencies = {preprocessTask};
        pitch.inputs = {
            Tensor(Speech16k, "speech.16k.f32", ComputeGraphTensorDataType::Float32,
                   ComputeGraphTensorLayout::NCT, {1, 1, kContentInput16kSamples}),
        };
        pitch.analysisHints.persistentBytes = 64u * 1024u * 1024u;
        pitch.analysisHints.weightVersion = "pitch.fcpe_rmvpe.shared";
        pitch.timingHints.estimatedDurationMs = 15.0f;
    } else {
        // Keep one stable synthesis ABI for F0 and non-F0 checkpoints. The
        // non-F0 synthesis route ignores these zero-valued tensors.
        UseBasicRHI(pitch);
        pitch.timingHints.estimatedDurationMs = 0.02f;
    }
    pitch.outputs = {
        Tensor(Pitch, "pitch.int64", ComputeGraphTensorDataType::Int64,
               ComputeGraphTensorLayout::Contiguous, {1, kSynthesisFrames}),
        Tensor(PitchF, "pitchf.float32", ComputeGraphTensorDataType::Float32,
               ComputeGraphTensorLayout::Contiguous, {1, kSynthesisFrames}),
    };
    pitch.attributes = {
        IntegerAttribute("uses_f0", model.usesF0 ? 1 : 0),
        IntegerAttribute("output_frames", kSynthesisFrames),
        IntegerAttribute("bypass_pitch_value", 0),
    };
    pitch.analysisHints.structure = ComputeGraphAlgorithmStructure::FeedForward;
    const uint32_t pitchTask = graph.AddTask(pitch);

    uint32_t selectedContentTask = appendLastTask;
    uint32_t selectedContentResource = ContentAppended3Frames;
    if (model.hasRetrievalIndex) {
        ComputeGraphTaskDesc retrieval =
            AudioTask("auralis.retrieval_3_frames", "audio.retrieval.index_blend.stage", modelKey,
                      backendPreference);
        retrieval.dependencies = {appendLastTask};
        retrieval.inputs = {
            Tensor(ContentAppended3Frames, "content.append_last.frames3.fp16",
                   ComputeGraphTensorDataType::Float16, ComputeGraphTensorLayout::NTC,
                   {1, kAppendedContentFrames, contentDimensions}),
        };
        retrieval.outputs = {
            Tensor(ContentRetrieved3Frames, "content.retrieved.frames3.fp16",
                   ComputeGraphTensorDataType::Float16, ComputeGraphTensorLayout::NTC,
                   {1, kAppendedContentFrames, contentDimensions}),
        };
        retrieval.attributes = {
            IntegerAttribute("input_frames", kAppendedContentFrames),
            IntegerAttribute("output_frames", kAppendedContentFrames),
        };
        retrieval.analysisHints.structure = ComputeGraphAlgorithmStructure::RetrievalAugmented;
        retrieval.analysisHints.workingSetBytes = 64u * 1024u * 1024u;
        retrieval.analysisHints.weightVersion = modelKey + ".index";
        retrieval.timingHints.estimatedDurationMs = 3.0f;
        selectedContentTask = graph.AddTask(retrieval);
        selectedContentResource = ContentRetrieved3Frames;
    }

    ComputeGraphTaskDesc interpolate =
        AudioTask("auralis.interpolate_content_2x", "audio.contentvec.interpolate_2x.stage",
                  modelKey, backendPreference);
    interpolate.dependencies = {selectedContentTask};
    interpolate.inputs = {
        Tensor(selectedContentResource,
               model.hasRetrievalIndex ? "content.retrieved.frames3.fp16"
                                       : "content.append_last.frames3.fp16",
               ComputeGraphTensorDataType::Float16, ComputeGraphTensorLayout::NTC,
               {1, kAppendedContentFrames, contentDimensions}),
    };
    interpolate.outputs = {
        Tensor(Phone6Frames, "phone.frames6.fp16", ComputeGraphTensorDataType::Float16,
               ComputeGraphTensorLayout::NTC, {1, kSynthesisFrames, contentDimensions}),
    };
    interpolate.attributes = {
        IntegerAttribute("scale_numerator", 2),
        IntegerAttribute("scale_denominator", 1),
        IntegerAttribute("output_frames", kSynthesisFrames),
    };
    interpolate.analysisHints.structure = ComputeGraphAlgorithmStructure::FeedForward;
    interpolate.analysisHints.workingSetBytes =
        static_cast<uint64_t>(kSynthesisFrames * contentDimensions) * sizeof(uint16_t);
    interpolate.timingHints.estimatedDurationMs = 0.2f;
    const uint32_t interpolateTask = graph.AddTask(interpolate);

    ComputeGraphTaskDesc synthesis =
        AudioTask("auralis.rvc_synthesis",
                  model.usesF0 ? "audio.rvc.vits_nsf.stage" : "audio.rvc.vits_no_f0.stage",
                  modelKey, backendPreference);
    synthesis.dependencies = {
        interpolateTask,
        lengthTask,
        pitchTask,
        sidTask,
    };
    synthesis.inputs = {
        Tensor(Phone6Frames, "phone.frames6.fp16", ComputeGraphTensorDataType::Float16,
               ComputeGraphTensorLayout::NTC, {1, kSynthesisFrames, contentDimensions}),
        Tensor(PhoneLength, "phone.length.int64", ComputeGraphTensorDataType::Int64,
               ComputeGraphTensorLayout::Contiguous, {1}),
        Tensor(Pitch, "pitch.int64", ComputeGraphTensorDataType::Int64,
               ComputeGraphTensorLayout::Contiguous, {1, kSynthesisFrames}),
        Tensor(PitchF, "pitchf.float32", ComputeGraphTensorDataType::Float32,
               ComputeGraphTensorLayout::Contiguous, {1, kSynthesisFrames}),
        Tensor(SpeakerId, "speaker.sid.int64", ComputeGraphTensorDataType::Int64,
               ComputeGraphTensorLayout::Contiguous, {1}),
    };
    synthesis.outputs = {
        Tensor(ModelRateAudio, "voice.model_rate.f32", ComputeGraphTensorDataType::Float32,
               ComputeGraphTensorLayout::NCT, {1, 1, modelOutputSamples}),
    };
    synthesis.attributes = {
        IntegerAttribute("uses_f0", model.usesF0 ? 1 : 0),
        IntegerAttribute("sample_rate_hz", modelSampleRate),
        IntegerAttribute("output_samples", modelOutputSamples),
    };
    synthesis.analysisHints.structure = ComputeGraphAlgorithmStructure::EncoderDecoder;
    synthesis.analysisHints.persistentBytes = model.tensorBytes;
    synthesis.analysisHints.weightVersion = model.version;
    synthesis.analysisHints.workingSetBytes =
        static_cast<uint64_t>(modelOutputSamples) * sizeof(float);
    synthesis.timingHints.estimatedDurationMs = 30.0f;
    const uint32_t synthesisTask = graph.AddTask(synthesis);

    // These are deliberately separate state scopes. Their histories have
    // different lifetimes and BasicX must never batch or reorder them.
    ComputeGraphTaskDesc outputResample =
        AudioTask("auralis.model_rate_to_48k", "audio.resample.model_rate_to_48k.stage",
                  "auralis.output", backendPreference);
    UseBasicRHI(outputResample);
    outputResample.dependencies = {synthesisTask};
    outputResample.inputs = {
        Tensor(ModelRateAudio, "voice.model_rate.f32", ComputeGraphTensorDataType::Float32,
               ComputeGraphTensorLayout::NCT, {1, 1, modelOutputSamples}),
    };
    outputResample.outputs = {
        Tensor(Converted48kAudio, "voice.48k.f32", ComputeGraphTensorDataType::Float32,
               ComputeGraphTensorLayout::NCT, {1, 1, kRealtimeBlock48kSamples}),
    };
    outputResample.attributes = {
        IntegerAttribute("source_sample_rate_hz", modelSampleRate),
        IntegerAttribute("target_sample_rate_hz", 48000),
        IntegerAttribute("source_samples", modelOutputSamples),
        IntegerAttribute("target_samples", kRealtimeBlock48kSamples),
    };
    outputResample.timingHints.estimatedDurationMs = 0.8f;
    MakeStatefulStreamStage(outputResample, "auralis.stream.output_resample");
    const uint32_t outputResampleTask = graph.AddTask(outputResample);

    ComputeGraphTaskDesc rms =
        AudioTask("auralis.rms_mix", "audio.rms_mix.stage", "auralis.output", backendPreference);
    UseBasicRHI(rms);
    rms.dependencies = {outputResampleTask};
    rms.inputs = {
        Tensor(Converted48kAudio, "voice.48k.f32", ComputeGraphTensorDataType::Float32,
               ComputeGraphTensorLayout::NCT, {1, 1, kRealtimeBlock48kSamples}),
        Tensor(Microphone48k, "microphone.48k.f32", ComputeGraphTensorDataType::Float32,
               ComputeGraphTensorLayout::NCT, {1, 1, kRealtimeBlock48kSamples}),
    };
    rms.outputs = {
        Tensor(RMSMixed48kAudio, "voice.rms_mixed.48k.f32", ComputeGraphTensorDataType::Float32,
               ComputeGraphTensorLayout::NCT, {1, 1, kRealtimeBlock48kSamples}),
    };
    rms.attributes = {
        IntegerAttribute("sample_rate_hz", 48000),
        IntegerAttribute("samples", kRealtimeBlock48kSamples),
    };
    rms.timingHints.estimatedDurationMs = 0.4f;
    MakeStatefulStreamStage(rms, "auralis.stream.rms_mix");
    const uint32_t rmsTask = graph.AddTask(rms);

    ComputeGraphTaskDesc sola =
        AudioTask("auralis.sola_virtual_mic", "audio.sola.virtual_mic.stage", "auralis.output",
                  backendPreference);
    UseBasicRHI(sola);
    sola.dependencies = {rmsTask};
    sola.inputs = {
        Tensor(RMSMixed48kAudio, "voice.rms_mixed.48k.f32", ComputeGraphTensorDataType::Float32,
               ComputeGraphTensorLayout::NCT, {1, 1, kRealtimeBlock48kSamples}),
    };
    sola.outputs = {
        Tensor(VirtualMicrophone48k, "virtual_mic.48k.f32", ComputeGraphTensorDataType::Float32,
               ComputeGraphTensorLayout::NCT, {1, 1, kRealtimeBlock48kSamples}),
    };
    sola.attributes = {
        IntegerAttribute("sample_rate_hz", 48000),
        IntegerAttribute("samples", kRealtimeBlock48kSamples),
    };
    sola.analysisHints.structure = ComputeGraphAlgorithmStructure::StreamingPipeline;
    sola.timingHints.estimatedDurationMs = 0.8f;
    MakeStatefulStreamStage(sola, "auralis.stream.sola_virtual_microphone");
    graph.AddTask(sola);

    return graph.BuildSchedulePlan();
}

} // namespace auralis
