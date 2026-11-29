// Audio routines contributed from Stellaria-Auralis acff15d. See SOF Audio provenance.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace Stellaria::SOF::Audio {

// Allocation-free tensor boundary conversion for native FP16 sessions.
// Float32 -> FP16 rejects NaN, infinity and finite values outside IEEE binary16
// before writing any destination element. FP16 -> Float32 rejects non-finite
// encoded values for the same reason. These are inference I/O guards, not
// weight canonicalizers.
bool ConvertFloat32ToFP16(const float* input,
                          uint16_t* output,
                          size_t count) noexcept;
bool ConvertFP16ToFloat32(const uint16_t* input,
                          float* output,
                          size_t count) noexcept;

enum class AudioSTFTMelLayout : uint8_t {
    // Contiguous tensor indexing: output[frame * melBins + mel].
    FramesMajor = 0,
    // Contiguous tensor indexing: output[mel * frames + frame].
    MelMajor = 1,
};

enum class AudioMelScale : uint8_t {
    Slaney = 0,
    HTK = 1,
};

struct AudioSTFTMelConfig {
    uint32_t sampleRate = 16000;
    size_t fftSize = 1024;
    size_t hopSize = 160;
    size_t melBins = 128;
    float minFrequencyHz = 0.0f;
    float maxFrequencyHz = 8000.0f;
    float logClamp = 1.0e-5f;
    float magnitudePowerFloor = 0.0f;
    bool center = true;
    AudioMelScale melScale = AudioMelScale::HTK;
    AudioSTFTMelLayout layout = AudioSTFTMelLayout::FramesMajor;
    size_t reflectPadLeft = 0;
    size_t reflectPadRight = 0;
    // The analysis window grows its right pad when necessary to form at least one FFT.
    bool extendRightPadToFFT = false;
    // torchfcpe changes the entire explicit pad from reflect to zero when its
    // right pad is not strictly smaller than the input.
    bool zeroPadWhenReflectionInvalid = false;

    // Match floor(originalSamples / hopSize) + 1. If the padded STFT is one
    // frame short, duplicate its final frame; if it is longer, trim it.
    bool tailRepeatToInputCadence = false;
};

// Reusable native magnitude-STFT -> area-normalized Slaney/HTK-mel -> log
// frontend.
// Configure() creates the vDSP setup, Hann window, mel bank, and every scratch
// buffer. Process() is allocation-free, supports overlapping input/output, and
// is intended for an inference worker -- never a Core Audio realtime callback.
//
// One instance is single-worker at a time because Process() reuses its scratch
// buffers. Concurrent model workers should own separate configured instances.
class AudioSTFTMel {
public:
    AudioSTFTMel() = default;
    ~AudioSTFTMel();

    AudioSTFTMel(const AudioSTFTMel&) = delete;
    AudioSTFTMel& operator=(const AudioSTFTMel&) = delete;
    AudioSTFTMel(AudioSTFTMel&&) = delete;
    AudioSTFTMel& operator=(AudioSTFTMel&&) = delete;

    // maxInputSamples is a hard bound that makes Process() storage predictable.
    // A failed reconfiguration leaves the previous configuration usable.
    bool Configure(const AudioSTFTMelConfig& config, size_t maxInputSamples);

    // Number of FFT windows before optional cadence trim/tail repetition.
    size_t STFTFrameCount(size_t inputSamples) const noexcept;
    size_t FrameCount(size_t inputSamples) const noexcept;
    size_t RequiredOutputElements(size_t inputSamples) const noexcept;

    // Returns false for invalid pointers/counts/capacity or an input which
    // cannot form a frame. outputFrames is set to zero on failure.
    bool Process(const float* monoSamples,
                 size_t inputSamples,
                 float* output,
                 size_t outputElementCapacity,
                 size_t* outputFrames = nullptr) noexcept;

    bool IsConfigured() const noexcept { return m_fftSetup != nullptr; }
    size_t MaxInputSamples() const noexcept { return m_maxInputSamples; }
    const AudioSTFTMelConfig& Config() const noexcept { return m_config; }

private:
    size_t EffectiveRightPad(size_t inputSamples) const noexcept;
    bool UsesExplicitZeroPadding(size_t inputSamples) const noexcept;

    AudioSTFTMelConfig m_config{};
    size_t m_maxInputSamples = 0;
    void* m_fftSetup = nullptr;
    std::vector<float> m_window;
    std::vector<float> m_melBank;
    std::vector<float> m_inputScratch;
    std::vector<float> m_fftInputEven;
    std::vector<float> m_fftInputOdd;
    std::vector<float> m_fftReal;
    std::vector<float> m_fftImaginary;
    std::vector<float> m_magnitude;
    std::vector<float> m_melFrame;
};

class NoiseGate {
public:
    // The Win reference always runs this gate at 48 kHz with a 40 ms
    // rectangular RMS window and a 10 ms hop. The two-second bound matches
    // Engine's preallocated worker block and keeps Process allocation-free.
    // Process mutates streaming history and belongs on Engine's inference
    // worker, never a Core Audio callback.
    static constexpr uint32_t kSampleRate = 48000u;
    static constexpr size_t kWindowSamples = 1920u;
    static constexpr size_t kHopSamples = 480u;
    static constexpr size_t kMaximumProcessSamples = 48000u * 2u;
    static constexpr size_t kMaximumRMSFrames =
        kMaximumProcessSamples / kHopSamples + 3u;

    void Reset() noexcept;
    void Process(float* samples, size_t count, float thresholdDb) noexcept;

private:
    std::array<float, kWindowSamples> m_history{};
    std::array<float, kMaximumRMSFrames> m_frameRMS{};
};

// Streaming voice-aware spectral suppressor derived from the TorchGate
// cadence of overlapping streaming blocks:
//
//   n_fft = 4 * (sampleRate / 100), hop = n_fft / 4,
//   n_std_thresh_stationary = 1.5, prop_decrease = 0.9,
//   frequency smoothing = 500 Hz, time smoothing = 50 ms.
//
// Unlike the reference implementation, only low-energy 10 ms observations
// enter the noise profile. Speech, breaths and vibrato therefore do not
// gradually become "noise". The binary mask is also replaced with a soft SNR
// knee to avoid musical-noise pumping. Process() remains allocation-free and
// belongs on the inference worker, never a Core Audio callback.
class SpectralNoiseGate {
public:
    SpectralNoiseGate() = default;
    ~SpectralNoiseGate();

    SpectralNoiseGate(const SpectralNoiseGate&) = delete;
    SpectralNoiseGate& operator=(const SpectralNoiseGate&) = delete;
    SpectralNoiseGate(SpectralNoiseGate&&) = delete;
    SpectralNoiseGate& operator=(SpectralNoiseGate&&) = delete;

    bool Configure(uint32_t sampleRate,
                   size_t maxSignalSamples,
                   size_t referenceHistorySamples);
    void Reset() noexcept;

    // Returns false without changing samples when the instance is not
    // configured or count exceeds the configured bound.
    bool Process(float* samples, size_t count) noexcept;

    bool IsConfigured() const noexcept {
        return m_forwardSetup != nullptr && m_inverseSetup != nullptr;
    }
    size_t FFTSize() const noexcept { return m_fftSize; }
    size_t HopSize() const noexcept { return m_hopSize; }
    size_t MaxSignalSamples() const noexcept {
        return m_maxSignalSamples;
    }
    size_t ReferenceHistorySamples() const noexcept {
        return m_history.size();
    }

private:
    size_t FrameCount(size_t samples) const noexcept;
    void AppendHistory(const float* samples, size_t count) noexcept;
    void LinearizeHistory() noexcept;
    void ForwardFrame(const float* samples,
                      size_t count,
                      int64_t frameStart,
                      float* real,
                      float* imaginary) noexcept;
    float MagnitudeAt(const float* real,
                      const float* imaginary,
                      size_t bin) const noexcept;

    uint32_t m_sampleRate = 0;
    size_t m_fftSize = 0;
    size_t m_hopSize = 0;
    size_t m_maxSignalSamples = 0;
    size_t m_maxSignalFrames = 0;
    size_t m_maxReferenceFrames = 0;
    void* m_forwardSetup = nullptr;
    void* m_inverseSetup = nullptr;

    std::vector<float> m_window;
    std::vector<float> m_history;
    std::vector<float> m_historyLinear;
    std::vector<float> m_historyAppendScratch;
    std::vector<float> m_observationRMS;
    size_t m_historyCursor = 0;

    std::vector<float> m_fftEven;
    std::vector<float> m_fftOdd;
    std::vector<float> m_fftReal;
    std::vector<float> m_fftImaginary;
    std::vector<float> m_inverseEven;
    std::vector<float> m_inverseOdd;

    std::vector<float> m_signalReal;
    std::vector<float> m_signalImaginary;
    std::vector<float> m_signalDb;
    std::vector<float> m_referenceDb;
    std::vector<float> m_frequencyMaximum;
    std::vector<float> m_noiseThreshold;
    std::vector<float> m_mask;
    std::vector<float> m_maskScratch;
    std::vector<float> m_frequencyKernel;
    std::vector<float> m_timeKernel;
    std::vector<float> m_overlapAdd;
    std::vector<float> m_overlapWeight;
};

// Fixed-length, pitch-preserving formant control for the realtime output.
// It shifts only the smoothed spectral envelope, leaving the harmonic phase
// and spacing untouched. This keeps formant changes out of the static inference
// decoder shape, so the control is allocation-free and can be changed while
// audio is running without recompiling an inference graph.
class SpectralEnvelopeFormantShifter {
public:
    SpectralEnvelopeFormantShifter() = default;
    ~SpectralEnvelopeFormantShifter();

    SpectralEnvelopeFormantShifter(
        const SpectralEnvelopeFormantShifter&) = delete;
    SpectralEnvelopeFormantShifter& operator=(
        const SpectralEnvelopeFormantShifter&) = delete;

    bool Configure(uint32_t sampleRate, size_t maxSignalSamples);
    void Reset() noexcept;
    bool Process(float* samples, size_t count, float semitones) noexcept;
    bool IsConfigured() const noexcept {
        return m_forwardSetup != nullptr && m_inverseSetup != nullptr;
    }

private:
    uint32_t m_sampleRate = 0;
    size_t m_fftSize = 0;
    size_t m_hopSize = 0;
    size_t m_maxSignalSamples = 0;
    size_t m_maxFrames = 0;
    void* m_forwardSetup = nullptr;
    void* m_inverseSetup = nullptr;
    std::vector<float> m_window;
    std::vector<float> m_even;
    std::vector<float> m_odd;
    std::vector<float> m_real;
    std::vector<float> m_imaginary;
    std::vector<float> m_inverseEven;
    std::vector<float> m_inverseOdd;
    std::vector<float> m_logMagnitude;
    std::vector<float> m_envelope;
    std::vector<float> m_envelopePrefix;
    std::vector<float> m_overlapAdd;
    std::vector<float> m_overlapWeight;
};

// Final streaming cleanup after synthesis/denoise. It removes DC and
// sub-audible wander, gently rolls off ultrasonic decoder residue, suppresses
// very-low-level hiss between phrases, and uses a soft limiter. State is kept
// across blocks to avoid clicks; no allocation occurs in Process().
class VoiceOutputConditioner {
public:
    void Reset() noexcept;
    void Process(float* samples, size_t count) noexcept;

private:
    float m_previousInput = 0.0f;
    float m_highPassState = 0.0f;
    float m_lowPassState = 0.0f;
    float m_envelope = 0.0f;
    float m_expanderGain = 1.0f;
};

class LinearResampler {
public:
    void Reset();
    size_t Process(const float* input, size_t inputCount,
                   float* output, size_t outputCapacity,
                   double ratio) noexcept;
private:
    double m_phase = 0.0;
    float m_previous = 0.0f;
};

// Streaming windowed-sinc sample-rate converter for the inference path.
// Configure() performs all allocation and coefficient generation. Process()
// is allocation-free and may be called from the non-Core-Audio worker.
class BandlimitedResampler {
public:
    explicit BandlimitedResampler(size_t taps = 32, size_t phases = 1024);

    bool Configure(double inputRate, double outputRate);
    void Reset() noexcept;
    size_t Process(const float* input, size_t inputCount,
                   float* output, size_t outputCapacity) noexcept;

    // Stateless complete-block conversion for inference results which already
    // contain their SOLA lookahead. The requested output count must equal the
    // configured-rate conversion of inputCount. Endpoint extension supplies
    // the finite filter support, so the method always emits the complete fixed
    // block without borrowing mutable history from the next inference call.
    // Input and output must not overlap.
    size_t ProcessComplete(const float* input, size_t inputCount,
                           float* output, size_t outputCount) const noexcept;

    double InputRate() const noexcept { return m_inputRate; }
    double OutputRate() const noexcept { return m_outputRate; }
    double InputFramesPerOutput() const noexcept { return m_step; }
    size_t GroupDelayInputFrames() const noexcept { return m_taps / 2; }

private:
    float SampleAt(const float* input, size_t inputCount,
                   int64_t relativeIndex) const noexcept;
    void SaveHistory(const float* input, size_t inputCount) noexcept;

    size_t m_taps = 0;
    size_t m_phases = 0;
    double m_inputRate = 0.0;
    double m_outputRate = 0.0;
    double m_step = 0.0;
    double m_position = 0.0;
    std::vector<float> m_coefficients;
    std::vector<float> m_history;
};

// The RMS mix parameter uses 1.0 for the converted signal's native level and
// 0.0 for full input-envelope matching. This is the exact fixed-48-kHz
// realtime framing used by the Win reference: 40 ms rectangular centered
// RMS frames at a 10 ms hop, linearly interpolated to every output sample
// with align_corners=true. Process is allocation-free and intentionally has
// no cross-block smoothing or private gain clamp; it runs on the inference
// worker after conversion, never on a Core Audio callback.
class RMSLevelMatcher {
public:
    static constexpr uint32_t kSampleRate = 48000u;
    static constexpr size_t kWindowSamples = 1920u;
    static constexpr size_t kHopSamples = 480u;
    static constexpr size_t kMaximumProcessSamples = 48000u * 2u;
    static constexpr size_t kMaximumRMSFrames =
        kMaximumProcessSamples / kHopSamples + 1u;

    void Reset() noexcept { m_lastGain = 1.0f; }
    void Process(const float* inputReference,
                 const float* converted,
                 float* output,
                 size_t count,
                 float convertedLevelMix) noexcept;
    float LastGain() const noexcept { return m_lastGain; }

private:
    std::array<float, kMaximumRMSFrames> m_inputRMS{};
    std::array<float, kMaximumRMSFrames> m_convertedRMS{};
    float m_lastGain = 1.0f;
};

// Decode a frame-major, evenly spaced pitch salience grid (cents above 10 Hz).
// Edge bins can repeat the endpoints or ignore samples outside the grid.
bool DecodePitchSalience(const float* salience,
                         size_t frameCount,
                         size_t salienceStride,
                         size_t bins,
                         int localRadius,
                         double firstCent,
                         double centSpan,
                         bool repeatEdgeBins,
                         float confidenceThreshold,
                         float* outputHz) noexcept;

class SOLA {
public:
    explicit SOLA(size_t maxWindow);

    void Reset() noexcept;

    // Legacy fixed-size path. It deliberately performs no offset search because
    // callers may provide exactly one output block with no inference lookahead.
    size_t Process(const float* input, size_t count,
                   float* output, size_t outputCapacity,
                   size_t crossfadeFrames) noexcept;

    // Alignment path. outputCapacity is also the desired output block size.
    // For a full search and a reusable next overlap, input should contain:
    //   outputCapacity + searchFrames + crossfadeFrames
    // samples. The method clamps the search so it never reads past input and
    // normally returns outputCapacity frames.
    size_t Process(const float* input, size_t count,
                   float* output, size_t outputCapacity,
                   size_t crossfadeFrames,
                   size_t searchFrames) noexcept;

    // Explicit fixed-output variant for callers whose destination allocation is
    // larger than the current audio block.
    size_t Process(const float* input, size_t count,
                   float* output, size_t outputCapacity,
                   size_t crossfadeFrames,
                   size_t searchFrames,
                   size_t desiredOutputFrames) noexcept;

    // Win-compatible optional phase-coherent overlap. This follows the
    // streaming phase-vocoder crossfade while keeping every scratch buffer
    // preallocated by the constructor. It is deliberately part of SOLA rather
    // than a Core Audio callback path.
    size_t Process(const float* input, size_t count,
                   float* output, size_t outputCapacity,
                   size_t crossfadeFrames,
                   size_t searchFrames,
                   size_t desiredOutputFrames,
                   bool phaseVocoderCrossfade) noexcept;

    size_t LastOffset() const noexcept { return m_lastOffset; }

private:
    bool PhaseVocoderBlend(const float* previous,
                           const float* current,
                           size_t count,
                           float* output) noexcept;
    void SaveNextOverlap(const float* input, size_t inputCount,
                         size_t alignedOutputEnd,
                         const float* output, size_t outputCount,
                         size_t overlapFrames) noexcept;

    std::vector<float> m_overlap;
    std::vector<double> m_phaseMagnitude;
    std::vector<double> m_phaseInitial;
    std::vector<double> m_phaseStep;
    std::vector<double> m_phaseAccumulator;
    size_t m_overlapCount = 0;
    size_t m_lastOffset = 0;
};

float PeakDb(const float* samples, size_t count) noexcept;

} // namespace Stellaria::SOF::Audio
