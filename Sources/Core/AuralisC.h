#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AuralisEngineOpaque* AuralisEngineRef;
typedef struct AuralisSongGraphJobRuntimeOpaque*
    AuralisSongGraphJobRuntimeRef;

typedef enum AuralisStatus {
    AuralisStatusOK = 0,
    AuralisStatusInvalidArgument = 1,
    AuralisStatusInvalidState = 2,
    AuralisStatusUnsupported = 3,
    AuralisStatusIOError = 4,
    AuralisStatusSecurityRejected = 5,
    AuralisStatusBackendFailure = 6
} AuralisStatus;

typedef enum AuralisBackendPreference {
    AuralisBackendAuto = 0,
    AuralisBackendSP12 = 1,
    AuralisBackendSP4 = 2,
    AuralisBackendMPSGraph = 3
} AuralisBackendPreference;

typedef enum AuralisSongGraphNodeKind {
    AuralisSongGraphNodePrompt = 0,
    AuralisSongGraphNodeScore = 1,
    AuralisSongGraphNodeAudioSource = 2,
    AuralisSongGraphNodeSeparation = 3,
    AuralisSongGraphNodeMusicGeneration = 4,
    AuralisSongGraphNodeSingingVoice = 5,
    AuralisSongGraphNodeVoicePack = 6,
    AuralisSongGraphNodeVoiceConversion = 7,
    AuralisSongGraphNodeTextToSpeech = 8,
    AuralisSongGraphNodeMix = 9,
    AuralisSongGraphNodeExport = 10,
    AuralisSongGraphNodeLyricsAlignment = 11,
    AuralisSongGraphNodeAudioToMIDI = 12,
    AuralisSongGraphNodeMultiStemSeparation = 13
} AuralisSongGraphNodeKind;

typedef struct AuralisSongGraphNodeDescriptor {
    uint32_t kind;
    uint32_t precision; /* 0 Auto, 1 SP4, 2 SP12, 3 SP24, 4 FP32 */
} AuralisSongGraphNodeDescriptor;

typedef struct AuralisSongGraphEdgeDescriptor {
    uint32_t sourceNode;
    uint32_t destinationNode;
} AuralisSongGraphEdgeDescriptor;

typedef struct AuralisSongGraphPlanInfo {
    uint32_t valid;
    uint32_t nodeCount;
    uint32_t waveCount;
    uint32_t maxConcurrentWidth;
    uint32_t spxDispatchCount;
    uint32_t providerNodeCount;
} AuralisSongGraphPlanInfo;

typedef enum AuralisSongGraphJobState {
    AuralisSongGraphJobMissing = 0,
    AuralisSongGraphJobQueued = 1,
    AuralisSongGraphJobPreparing = 2,
    AuralisSongGraphJobRunning = 3,
    AuralisSongGraphJobPaused = 4,
    AuralisSongGraphJobSucceeded = 5,
    AuralisSongGraphJobFailed = 6,
    AuralisSongGraphJobCancelled = 7
} AuralisSongGraphJobState;

typedef struct AuralisSongGraphJobRequest {
    const char* jobID;
    const char* specificationPath;
    const char* jobRoot;
    const char* runnerPath;
    const char* pythonPath; /* optional; defaults to /usr/bin/python3 */
} AuralisSongGraphJobRequest;

typedef struct AuralisSongGraphJobSnapshot {
    uint32_t state;
    float progress;
    uint32_t attempt;
    uint32_t completedTasks;
    uint32_t totalTasks;
    /* Always 1 while the Python implementation is still the admitted
     * compatibility Provider rather than a native SPX region. */
    uint32_t compatibilityProvider;
    /* Set only after the Provider's manifest and committed outputs exist. */
    uint32_t transactionalOutputReady;
} AuralisSongGraphJobSnapshot;

typedef struct AuralisRealtimeParameters {
    float pitchSemitones;
    float formantShift;
    float indexRate;
    float rmsMix;
    float noiseGateDb;
    float blockMilliseconds;
    float crossfadeMilliseconds;
    uint32_t pitchAlgorithm; /* 0 FCPE, 1 RMVPE */
    /* Compatibility alias for inputDenoiseEnabled. */
    uint32_t denoiseEnabled;
    float extraContextMilliseconds;
    uint32_t inputDenoiseEnabled;
    uint32_t outputDenoiseEnabled;
    uint32_t phaseVocoderEnabled;
} AuralisRealtimeParameters;

typedef struct AuralisStatistics {
    float inputLevelDb;
    float outputLevelDb;
    /*
     * Measured worker-chain p95 (input DSP + BasicX inference + output DSP)
     * when available, otherwise configured buffering.
     */
    float latencyMilliseconds;
    float configuredBufferMilliseconds;
    float pipelineLastMilliseconds;
    float pipelineP95Milliseconds;
    float frontendParallelMilliseconds;
    float rvcMilliseconds;
    uint64_t inputFrames;
    uint64_t outputFrames;
    uint64_t xruns;
    uint64_t pipelineBlocks;
    uint64_t pipelineFailures;
    /* Requested engine/worker session state; see audioStreamActive below. */
    uint32_t running;
    uint32_t bypass;
    uint32_t monitoring;
    uint32_t virtualMicrophoneReady;
    uint32_t backend;
    uint32_t audioRecoveryPending;
    uint32_t audioDeviceLost;
    uint64_t audioRecoveryRequests;
    uint64_t audioRecoveryAttempts;
    uint64_t audioDeviceLosses;
    uint64_t inputNominalRateChanges;
    uint64_t outputNominalRateChanges;
    double inputNominalRateHz;
    double outputNominalRateHz;
    double monitorNominalRateHz;
    /*
     * Per-output asynchronous SRC correction relative to the internal
     * producer clock. These values do not change or reinterpret the nominal
     * device sample rates above.
     */
    double primaryOutputDriftPpm;
    double monitorOutputDriftPpm;
    uint64_t primaryOutputBufferFillFrames;
    uint64_t primaryOutputBufferTargetFrames;
    uint64_t primaryOutputCorrectionFrames;
    uint64_t primaryOutputUnderflows;
    uint64_t primaryOutputOverflowEvents;
    uint64_t primaryOutputClockResets;
    uint64_t monitorOutputBufferFillFrames;
    uint64_t monitorOutputBufferTargetFrames;
    uint64_t monitorOutputCorrectionFrames;
    uint64_t monitorOutputUnderflows;
    uint64_t monitorOutputOverflowEvents;
    uint64_t monitorOutputClockResets;
    uint32_t primaryOutputPrefilling;
    uint32_t monitorOutputPrefilling;
    /*
     * ABI extension: fields below are append-only. "running" above is the
     * requested engine/worker session state. The following field reports
     * whether AUHAL input/output units are currently active, which may become
     * false temporarily while a running session recovers from device loss.
     */
    uint32_t audioStreamActive;
    uint32_t audioWaitingForDevice;
    uint32_t audioRecovering;
} AuralisStatistics;

AuralisEngineRef auralis_engine_create(void);
void auralis_engine_destroy(AuralisEngineRef engine);
AuralisStatus auralis_engine_load_model(AuralisEngineRef engine,
                                        const char* modelPath,
                                        const char* optionalIndexPath,
                                        const char* packageDestination);
AuralisStatus auralis_engine_load_package(AuralisEngineRef engine,
                                          const char* packagePath);
AuralisStatus auralis_engine_start(AuralisEngineRef engine);
AuralisStatus auralis_engine_stop(AuralisEngineRef engine);
AuralisStatus auralis_engine_set_audio_devices(
    AuralisEngineRef engine,
    const char* inputDeviceUID,
    const char* outputDeviceUID,
    const char* monitorOutputDeviceUID);
void auralis_engine_set_bypass(AuralisEngineRef engine, uint32_t enabled);
void auralis_engine_set_monitoring(AuralisEngineRef engine, uint32_t enabled);
AuralisStatus auralis_engine_set_backend_preference(
    AuralisEngineRef engine,
    uint32_t preference);
AuralisStatus auralis_engine_reprepare_pipeline(AuralisEngineRef engine);
uint32_t auralis_engine_get_backend_preference(AuralisEngineRef engine);
void auralis_engine_set_parameters(AuralisEngineRef engine,
                                   const AuralisRealtimeParameters* parameters);
AuralisRealtimeParameters auralis_engine_get_parameters(AuralisEngineRef engine);
AuralisStatistics auralis_engine_get_statistics(AuralisEngineRef engine);
const char* auralis_engine_last_error(AuralisEngineRef engine);
const char* auralis_engine_model_summary(AuralisEngineRef engine);
const char* auralis_engine_backend_summary(AuralisEngineRef engine);
uint32_t auralis_sp12_is_placeholder(void);
uint32_t auralis_sp12_is_native(void);
uint32_t auralis_sp12_uses_metal_fp16(void);
uint32_t auralis_mpsgraph_is_supported(void);

/* Offline Studio/Voice Pack capability surface. Provider code remains in
 * isolated local processes; these calls expose discovery and the BasicX job
 * graph without loading Python into the app process. */
/* bit 0 FFmpeg, bit 1 Demucs, bit 2 Seed-VC environment,
 * bit 3 GPT-SoVITS environment, bit 4 verified Seed-VC model cache,
 * bit 5 verified GPT-SoVITS v2 model cache, bit 6 upstream RVC Provider,
 * bit 7 local MLX ASR, bit 8 RVC training assets,
 * bit 9 GPT-SoVITS training assets, bit 10 Mel-RoFormer,
 * bit 11 singer identity, bit 12 qualified native Seed-VC package,
 * bit 13 SPX conversion candidates, bit 14 declared executable SPX assets. */
uint32_t auralis_studio_provider_capabilities(void);
const char* auralis_studio_provider_summary(void);
/* 0 unavailable, 1 native SPX, 2 MPSGraph, 3 isolated PyTorch,
 * 4 other isolated Provider, 5 isolated ONNX Runtime. */
uint32_t auralis_studio_execution_provider(uint32_t model);
uint32_t auralis_training_execution_provider(uint32_t route);
uint32_t auralis_tts_execution_provider(void);
const char* auralis_studio_plan_summary(uint32_t model,
                                        uint32_t separateVocals,
                                        uint32_t separationQuality,
                                        uint32_t exportSeparatedStems,
                                        uint32_t exportDryVocal,
                                        uint32_t exportRemix,
                                        float pitchSemitones);
const char* auralis_training_plan_summary(uint32_t route,
                                          uint32_t clipCount,
                                          uint32_t batchSize,
                                          uint32_t maxSteps);
const char* auralis_tts_plan_summary(uint32_t characterCount,
                                     uint32_t batchSize);

/*
 * Validates the exact user-authored module DAG and lowers it into BasicX's
 * Compute Graph scheduler. The function only prepares a plan; it never starts
 * Provider processes or writes output files.
 */
AuralisStatus auralis_song_graph_prepare_custom(
    const AuralisSongGraphNodeDescriptor* nodes,
    uint32_t nodeCount,
    const AuralisSongGraphEdgeDescriptor* edges,
    uint32_t edgeCount,
    uint32_t runMode,
    AuralisSongGraphPlanInfo* planInfo);
const char* auralis_song_graph_last_summary(void);

/*
 * BasicX-owned Song Graph attempt lifecycle. The runner remains an isolated
 * Provider; BasicX owns admission, cancellation and BufferFabric publication.
 * The Provider performs atomic directory commit and emits manifest.json before
 * transactionalOutputReady becomes true.
 */
AuralisSongGraphJobRuntimeRef auralis_song_graph_job_runtime_create(void);
void auralis_song_graph_job_runtime_destroy(
    AuralisSongGraphJobRuntimeRef runtime);
AuralisStatus auralis_song_graph_job_start(
    AuralisSongGraphJobRuntimeRef runtime,
    const AuralisSongGraphJobRequest* request);
AuralisStatus auralis_song_graph_job_poll(
    AuralisSongGraphJobRuntimeRef runtime,
    const char* jobID,
    AuralisSongGraphJobSnapshot* snapshot);
AuralisStatus auralis_song_graph_job_cancel(
    AuralisSongGraphJobRuntimeRef runtime,
    const char* jobID);
AuralisStatus auralis_song_graph_job_checkpoint(
    AuralisSongGraphJobRuntimeRef runtime,
    const char* jobID);
AuralisStatus auralis_song_graph_job_resume(
    AuralisSongGraphJobRuntimeRef runtime,
    const char* jobID);
AuralisStatus auralis_song_graph_job_release(
    AuralisSongGraphJobRuntimeRef runtime,
    const char* jobID);
const char* auralis_song_graph_job_last_summary(
    AuralisSongGraphJobRuntimeRef runtime);

#ifdef __cplusplus
}
#endif
