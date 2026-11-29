#include "AudioDSP.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace auralis {

AudioSTFTMelConfig FCPEMelConfig() noexcept {
    AudioSTFTMelConfig config;
    config.minFrequencyHz = 0.0f;
    config.maxFrequencyHz = 8000.0f;
    config.magnitudePowerFloor = 1.0e-9f;
    config.center = false;
    config.melScale = AudioMelScale::Slaney;
    config.layout = AudioSTFTMelLayout::FramesMajor;
    config.reflectPadLeft = 432;
    config.reflectPadRight = 432;
    config.extendRightPadToFFT = true;
    config.zeroPadWhenReflectionInvalid = true;
    config.tailRepeatToInputCadence = true;
    return config;
}

AudioSTFTMelConfig RMVPEMelConfig() noexcept {
    AudioSTFTMelConfig config;
    config.minFrequencyHz = 30.0f;
    config.maxFrequencyHz = 8000.0f;
    config.center = true;
    config.melScale = AudioMelScale::HTK;
    config.layout = AudioSTFTMelLayout::MelMajor;
    return config;
}

void PrepareRVCF0(
    const float* inputHz,
    size_t count,
    float pitchSemitones,
    int64_t* coarsePitch,
    float* shiftedHz) noexcept {
    if (!inputHz || !coarsePitch || !shiftedHz) return;
    const double semitones =
        std::clamp(static_cast<double>((std::isfinite(pitchSemitones) ? pitchSemitones : 0.0f)),
                   -48.0, 48.0);
    const double pitchScale = std::exp2(semitones / 12.0);
    constexpr double kF0Min = 50.0;
    constexpr double kF0Max = 1100.0;
    const double melMin = 1127.0 * std::log1p(kF0Min / 700.0);
    const double melMax = 1127.0 * std::log1p(kF0Max / 700.0);
    for (size_t i = 0; i < count; ++i) {
        const double source = static_cast<double>(inputHz[i]);
        if (!std::isfinite(source) || source <= 0.0) {
            shiftedHz[i] = 0.0f;
            coarsePitch[i] = 1;
            continue;
        }
        const double shifted =
            std::clamp(source * pitchScale, 1.0, 20000.0);
        shiftedHz[i] = static_cast<float>(shifted);
        const double mel = 1127.0 * std::log1p(shifted / 700.0);
        const double encoded =
            (mel - melMin) * 254.0 / (melMax - melMin) + 1.0;
        coarsePitch[i] = std::clamp<int64_t>(
            static_cast<int64_t>(std::llround(encoded)), 1, 255);
    }
}

bool DecodeFCPESalience(
    const float* salience,
    size_t frameCount,
    size_t salienceStride,
    float confidenceThreshold,
    float* outputHz) noexcept {
    const double minimum = 1200.0 * std::log2(32.7 / 10.0);
    const double maximum = 1200.0 * std::log2(1975.5 / 10.0);
    return Stellaria::SOF::Audio::DecodePitchSalience(
        salience, frameCount, salienceStride, 360, 4, minimum, maximum - minimum,
        true, confidenceThreshold, outputHz);
}

bool DecodeRMVPESalience(
    const float* salience,
    size_t frameCount,
    size_t salienceStride,
    float confidenceThreshold,
    float* outputHz) noexcept {
    return Stellaria::SOF::Audio::DecodePitchSalience(
        salience, frameCount, salienceStride, 360, 4, 1997.3794084376191, 359.0 * 20,
        false, confidenceThreshold, outputHz);
}

RealtimeF0Cache::RealtimeF0Cache(size_t capacityFrames)
    : m_coarsePitch(capacityFrames, 1),
      m_continuousHz(capacityFrames, 0.0f) {}

void RealtimeF0Cache::Reset() noexcept {
    std::fill(m_coarsePitch.begin(), m_coarsePitch.end(), int64_t{1});
    std::fill(m_continuousHz.begin(), m_continuousHz.end(), 0.0f);
}

bool RealtimeF0Cache::Update(
    const float* decodedHz,
    size_t decodedFrameCount,
    size_t blockFrames16k,
    float pitchSemitones) noexcept {
    const size_t capacity = Capacity();
    if (!decodedHz || capacity == 0 || decodedFrameCount < 4 ||
        blockFrames16k < 160 || blockFrames16k % 160 != 0) {
        return false;
    }
    const size_t shift = blockFrames16k / 160;
    const size_t replacementCount = decodedFrameCount - 4;
    if (shift > capacity || replacementCount > capacity) return false;

    for (size_t i = 0; i < capacity - shift; ++i) {
        m_coarsePitch[i] = m_coarsePitch[i + shift];
        m_continuousHz[i] = m_continuousHz[i + shift];
    }
    std::fill(
        m_coarsePitch.end() - static_cast<std::ptrdiff_t>(shift),
        m_coarsePitch.end(), int64_t{1});
    std::fill(
        m_continuousHz.end() - static_cast<std::ptrdiff_t>(shift),
        m_continuousHz.end(), 0.0f);

    const size_t destination = capacity - replacementCount;
    PrepareRVCF0(
        decodedHz + 3, replacementCount, pitchSemitones,
        m_coarsePitch.data() + destination,
        m_continuousHz.data() + destination);
    return true;
}

bool RealtimeF0Cache::ReadTail(
    size_t frameCount,
    int64_t* coarsePitch,
    float* continuousHz) const noexcept {
    if (!coarsePitch || !continuousHz ||
        frameCount > Capacity()) {
        return false;
    }
    const size_t begin = Capacity() - frameCount;
    std::copy_n(m_coarsePitch.data() + begin, frameCount, coarsePitch);
    std::copy_n(m_continuousHz.data() + begin, frameCount, continuousHz);
    return true;
}

} // namespace auralis
