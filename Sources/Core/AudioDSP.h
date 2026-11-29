#pragma once

#include <SOF/Audio/AudioDSP.h>

namespace auralis {

using Stellaria::SOF::Audio::ConvertFloat32ToFP16;
using Stellaria::SOF::Audio::ConvertFP16ToFloat32;
using Stellaria::SOF::Audio::AudioSTFTMelLayout;
using Stellaria::SOF::Audio::AudioMelScale;
using Stellaria::SOF::Audio::AudioSTFTMelConfig;
using Stellaria::SOF::Audio::AudioSTFTMel;
using Stellaria::SOF::Audio::NoiseGate;
using Stellaria::SOF::Audio::SpectralNoiseGate;
using Stellaria::SOF::Audio::SpectralEnvelopeFormantShifter;
using Stellaria::SOF::Audio::VoiceOutputConditioner;
using Stellaria::SOF::Audio::LinearResampler;
using Stellaria::SOF::Audio::BandlimitedResampler;
using Stellaria::SOF::Audio::RMSLevelMatcher;
using Stellaria::SOF::Audio::SOLA;
using Stellaria::SOF::Audio::PeakDb;

AudioSTFTMelConfig FCPEMelConfig() noexcept;
AudioSTFTMelConfig RMVPEMelConfig() noexcept;

// Applies the user semitone shift and produces the 1...255 coarse F0 encoding
// expected by standard RVC checkpoints. Unvoiced/invalid frames map to 1 and
// retain a continuous-F0 value of zero.
void PrepareRVCF0(const float* inputHz,
                  size_t count,
                  float pitchSemitones,
                  int64_t* coarsePitch,
                  float* shiftedHz) noexcept;

// Decode the frame-major 360-bin salience tensors emitted by the bundled
// pitch models. Both paths reproduce the upstream local-argmax window while
// remaining allocation-free:
//   FCPE  -- clamped +/-4 bin gather over its logarithmic 32.7...1975.5 Hz
//            cent table.
//   RMVPE -- zero-padded +/-4 bin gather over its 20-cent table.
// Invalid/negative salience is treated as zero and an unconfident frame emits
// 0 Hz. salienceStride permits a larger caller-owned tensor row.
bool DecodeFCPESalience(const float* salience,
                        size_t frameCount,
                        size_t salienceStride,
                        float confidenceThreshold,
                        float* outputHz) noexcept;
bool DecodeRMVPESalience(const float* salience,
                         size_t frameCount,
                         size_t salienceStride,
                         float confidenceThreshold,
                         float* outputHz) noexcept;

// Streaming equivalent of RVC's cache_pitch/cache_pitchf pair. Update()
// shifts by blockFrames16k / 160, then replaces the tail with decoded frames
// [3, frameCount - 1), exactly matching the public realtime implementation.
// Construction is the only allocation point.
class RealtimeF0Cache {
public:
    explicit RealtimeF0Cache(size_t capacityFrames = 1024);

    void Reset() noexcept;
    bool Update(const float* decodedHz,
                size_t decodedFrameCount,
                size_t blockFrames16k,
                float pitchSemitones) noexcept;
    bool ReadTail(size_t frameCount,
                  int64_t* coarsePitch,
                  float* continuousHz) const noexcept;

    size_t Capacity() const noexcept { return m_coarsePitch.size(); }

private:
    std::vector<int64_t> m_coarsePitch;
    std::vector<float> m_continuousHz;
};

} // namespace auralis
