// Audio routines contributed from Stellaria-Auralis acff15d. See SOF Audio provenance.
#include "AudioDSP.h"

#if defined(__APPLE__)
#include <Accelerate/Accelerate.h>
#else
#include <algorithm>
#include <cmath>
#include <complex>
#include <new>

// Small allocation-free-after-setup compatibility layer for the subset of
// Accelerate's real DFT/vector ABI used below. The real-time pipeline owns one
// setup per worker, so the setup's preallocated complex scratch is never
// shared concurrently. Power-of-two inference transforms use radix-2 FFT;
// the non-power-of-two diagnostic denoiser retains a bounded DFT fallback.
using vDSP_Length = size_t;
inline constexpr int vDSP_DFT_FORWARD = 1;
inline constexpr int vDSP_DFT_INVERSE = -1;

struct PortableRealDFTSetup {
    size_t length = 0;
    bool inverse = false;
    std::vector<std::complex<float>> scratch;
    std::vector<std::complex<float>> secondary;
};
using vDSP_DFT_Setup = PortableRealDFTSetup*;

struct DSPSplitComplex {
    float* realp = nullptr;
    float* imagp = nullptr;
};

void PortableComplexDFT(std::vector<std::complex<float>>& values,
                        bool inverse,
                        std::vector<std::complex<float>>* secondary) noexcept {
    const size_t count = values.size();
    if (count == 0u) return;
    if ((count & (count - 1u)) == 0u) {
        for (size_t index = 1u, reversed = 0u; index < count; ++index) {
            size_t bit = count >> 1u;
            while (reversed & bit) {
                reversed ^= bit;
                bit >>= 1u;
            }
            reversed ^= bit;
            if (index < reversed) std::swap(values[index], values[reversed]);
        }
        constexpr double twoPi = 6.283185307179586476925286766559;
        for (size_t length = 2u; length <= count; length <<= 1u) {
            const float angle = static_cast<float>(
                (inverse ? twoPi : -twoPi) / static_cast<double>(length));
            const std::complex<float> step(std::cos(angle), std::sin(angle));
            for (size_t begin = 0u; begin < count; begin += length) {
                std::complex<float> twiddle(1.0f, 0.0f);
                const size_t half = length >> 1u;
                for (size_t lane = 0u; lane < half; ++lane) {
                    const auto even = values[begin + lane];
                    const auto odd = values[begin + lane + half] * twiddle;
                    values[begin + lane] = even + odd;
                    values[begin + lane + half] = even - odd;
                    twiddle *= step;
                }
            }
        }
        if (inverse) {
            const float scale = 1.0f / static_cast<float>(count);
            for (auto& value : values) value *= scale;
        }
        return;
    }

    // Only the optional spectral gate uses the 1920-point fallback. It is a
    // worker/control-path feature, never a WASAPI callback operation.
    if (!secondary || secondary->size() != count) return;
    auto& result = *secondary;
    constexpr double twoPi = 6.283185307179586476925286766559;
    for (size_t bin = 0u; bin < count; ++bin) {
        std::complex<double> sum(0.0, 0.0);
        for (size_t sample = 0u; sample < count; ++sample) {
            const double angle = (inverse ? twoPi : -twoPi) *
                static_cast<double>(bin * sample) /
                static_cast<double>(count);
            sum += static_cast<std::complex<double>>(values[sample]) *
                   std::complex<double>(std::cos(angle), std::sin(angle));
        }
        if (inverse) sum /= static_cast<double>(count);
        result[bin] = static_cast<std::complex<float>>(sum);
    }
    values.swap(result);
}

vDSP_DFT_Setup vDSP_DFT_zrop_CreateSetup(
    void*, vDSP_Length length, int direction) noexcept {
    auto* setup = new (std::nothrow) PortableRealDFTSetup;
    if (!setup) return nullptr;
    try {
        setup->length = length;
        setup->inverse = direction == vDSP_DFT_INVERSE;
        setup->scratch.resize(length);
        setup->secondary.resize(length);
    } catch (...) {
        delete setup;
        return nullptr;
    }
    return setup;
}

void vDSP_DFT_DestroySetup(vDSP_DFT_Setup setup) noexcept { delete setup; }

void vDSP_DFT_Execute(vDSP_DFT_Setup setup,
                      const float* inputEven, const float* inputOdd,
                      float* outputReal, float* outputImaginary) noexcept {
    if (!setup || !inputEven || !inputOdd || !outputReal ||
        !outputImaginary || setup->length < 2u) return;
    const size_t count = setup->length;
    const size_t half = count / 2u;
    auto& values = setup->scratch;
    if (!setup->inverse) {
        for (size_t pair = 0u; pair < half; ++pair) {
            values[pair * 2u] = {inputEven[pair], 0.0f};
            values[pair * 2u + 1u] = {inputOdd[pair], 0.0f};
        }
        PortableComplexDFT(values, false, &setup->secondary);
        outputReal[0] = 2.0f * values[0].real();
        outputImaginary[0] = 2.0f * values[half].real();
        for (size_t bin = 1u; bin < half; ++bin) {
            outputReal[bin] = 2.0f * values[bin].real();
            outputImaginary[bin] = 2.0f * values[bin].imag();
        }
        return;
    }
    values[0] = {inputEven[0] * 0.5f, 0.0f};
    values[half] = {inputOdd[0] * 0.5f, 0.0f};
    for (size_t bin = 1u; bin < half; ++bin) {
        values[bin] = {inputEven[bin] * 0.5f,
                       inputOdd[bin] * 0.5f};
        values[count - bin] = std::conj(values[bin]);
    }
    PortableComplexDFT(values, true, &setup->secondary);
    const float packedInverseScale = 2.0f * static_cast<float>(count);
    for (size_t pair = 0u; pair < half; ++pair) {
        outputReal[pair] = values[pair * 2u].real() * packedInverseScale;
        outputImaginary[pair] =
            values[pair * 2u + 1u].real() * packedInverseScale;
    }
}

void vDSP_zvabs(const DSPSplitComplex* input, int inputStride,
                float* output, int outputStride,
                vDSP_Length count) noexcept {
    for (size_t index = 0u; index < count; ++index) {
        output[index * static_cast<size_t>(outputStride)] = std::hypot(
            input->realp[index * static_cast<size_t>(inputStride)],
            input->imagp[index * static_cast<size_t>(inputStride)]);
    }
}

void vDSP_vsmul(const float* input, int inputStride, const float* scalar,
                float* output, int outputStride,
                vDSP_Length count) noexcept {
    for (size_t index = 0u; index < count; ++index) {
        output[index * static_cast<size_t>(outputStride)] =
            input[index * static_cast<size_t>(inputStride)] * *scalar;
    }
}

void vDSP_mmul(const float* left, int leftStride,
               const float* right, int rightStride,
               float* output, int outputStride,
               vDSP_Length rows, vDSP_Length columns,
               vDSP_Length inner) noexcept {
    for (size_t row = 0u; row < rows; ++row) {
        for (size_t column = 0u; column < columns; ++column) {
            double sum = 0.0;
            for (size_t index = 0u; index < inner; ++index) {
                sum += static_cast<double>(
                           left[(row * inner + index) *
                                static_cast<size_t>(leftStride)]) *
                       static_cast<double>(
                           right[(index * columns + column) *
                                 static_cast<size_t>(rightStride)]);
            }
            output[(row * columns + column) *
                   static_cast<size_t>(outputStride)] =
                static_cast<float>(sum);
        }
    }
}
#endif

#include <algorithm>
#include <bit>
#include <climits>
#include <cmath>
#include <cstring>
#include <limits>

namespace Stellaria::SOF::Audio {

namespace {

#if !defined(__APPLE__)
uint16_t FloatToHalfBits(float value) noexcept {
    const uint32_t bits = std::bit_cast<uint32_t>(value);
    const uint32_t sign = (bits >> 16u) & 0x8000u;
    const uint32_t exponent = (bits >> 23u) & 0xffu;
    uint32_t mantissa = bits & 0x7fffffu;
    if (exponent == 0xffu)
        return static_cast<uint16_t>(sign | 0x7c00u |
                                     (mantissa ? 0x0200u : 0u));
    const int32_t halfExponent = static_cast<int32_t>(exponent) - 112;
    if (halfExponent >= 31)
        return static_cast<uint16_t>(sign | 0x7c00u);
    if (halfExponent <= 0) {
        if (halfExponent < -10)
            return static_cast<uint16_t>(sign);
        mantissa |= 0x800000u;
        const uint32_t shift = static_cast<uint32_t>(14 - halfExponent);
        uint32_t rounded = mantissa >> shift;
        const uint32_t remainder = mantissa & ((1u << shift) - 1u);
        const uint32_t halfway = 1u << (shift - 1u);
        if (remainder > halfway ||
            (remainder == halfway && (rounded & 1u))) ++rounded;
        return static_cast<uint16_t>(sign | rounded);
    }
    uint32_t rounded = mantissa >> 13u;
    const uint32_t remainder = mantissa & 0x1fffu;
    if (remainder > 0x1000u ||
        (remainder == 0x1000u && (rounded & 1u))) {
        ++rounded;
        if (rounded == 0x0400u) {
            rounded = 0u;
            if (halfExponent + 1 >= 31)
                return static_cast<uint16_t>(sign | 0x7c00u);
            return static_cast<uint16_t>(
                sign | (static_cast<uint32_t>(halfExponent + 1) << 10u));
        }
    }
    return static_cast<uint16_t>(
        sign | (static_cast<uint32_t>(halfExponent) << 10u) | rounded);
}

float HalfBitsToFloat(uint16_t value) noexcept {
    const uint32_t sign = static_cast<uint32_t>(value & 0x8000u) << 16u;
    uint32_t exponent = (value >> 10u) & 0x1fu;
    uint32_t mantissa = value & 0x03ffu;
    uint32_t bits = 0u;
    if (exponent == 0u) {
        if (mantissa == 0u) {
            bits = sign;
        } else {
            int32_t unbiased = -14;
            while ((mantissa & 0x0400u) == 0u) {
                mantissa <<= 1u;
                --unbiased;
            }
            mantissa &= 0x03ffu;
            bits = sign |
                (static_cast<uint32_t>(unbiased + 127) << 23u) |
                (mantissa << 13u);
        }
    } else if (exponent == 0x1fu) {
        bits = sign | 0x7f800000u | (mantissa << 13u);
    } else {
        bits = sign | ((exponent + 112u) << 23u) | (mantissa << 13u);
    }
    return std::bit_cast<float>(bits);
}
#endif

constexpr double kHTKMelScale = 2595.0;
constexpr double kHTKMelReferenceHz = 700.0;
constexpr double kSlaneyLinearSpacing = 200.0 / 3.0;
constexpr double kSlaneyLogStartHz = 1000.0;
constexpr double kSlaneyLogStartMel =
    kSlaneyLogStartHz / kSlaneyLinearSpacing;
const double kSlaneyLogStep = std::log(6.4) / 27.0;

double HertzToMel(
    double frequencyHz,
    AudioMelScale scale) noexcept {
    if (scale == AudioMelScale::HTK) {
        return kHTKMelScale *
               std::log10(1.0 + frequencyHz / kHTKMelReferenceHz);
    }
    if (frequencyHz < kSlaneyLogStartHz) {
        return frequencyHz / kSlaneyLinearSpacing;
    }
    return kSlaneyLogStartMel +
           std::log(frequencyHz / kSlaneyLogStartHz) /
               kSlaneyLogStep;
}

double MelToHertz(double mel, AudioMelScale scale) noexcept {
    if (scale == AudioMelScale::HTK) {
        return kHTKMelReferenceHz *
               (std::pow(10.0, mel / kHTKMelScale) - 1.0);
    }
    if (mel < kSlaneyLogStartMel) {
        return kSlaneyLinearSpacing * mel;
    }
    return kSlaneyLogStartHz *
           std::exp(kSlaneyLogStep *
                    (mel - kSlaneyLogStartMel));
}

size_t ReflectSampleIndex(int64_t index, size_t sampleCount) noexcept {
    // Repeated reflection makes the operation defined even when a caller
    // configures a transform whose half-window exceeds a short input. As with
    // torch's reflect mode, the boundary sample itself is not duplicated.
    if (sampleCount < 2) return 0;
    const int64_t length = static_cast<int64_t>(sampleCount);
    const int64_t period = 2 * (length - 1);
    int64_t folded = index % period;
    if (folded < 0) folded += period;
    if (folded >= length) folded = period - folded;
    return static_cast<size_t>(folded);
}

} // namespace

bool ConvertFloat32ToFP16(const float* input,
                          uint16_t* output,
                          size_t count) noexcept {
    if ((!input || !output) && count != 0) return false;
    for (size_t index = 0; index < count; ++index) {
        if (!std::isfinite(input[index]) ||
            std::fabs(input[index]) > 65504.0f) {
            return false;
        }
    }
    for (size_t index = 0; index < count; ++index) {
#if defined(__APPLE__)
        const _Float16 converted = static_cast<_Float16>(input[index]);
        static_assert(sizeof(converted) == sizeof(uint16_t));
        std::memcpy(output + index, &converted, sizeof(converted));
#else
        output[index] = FloatToHalfBits(input[index]);
#endif
    }
    return true;
}

bool ConvertFP16ToFloat32(const uint16_t* input,
                          float* output,
                          size_t count) noexcept {
    if ((!input || !output) && count != 0) return false;
    for (size_t index = 0; index < count; ++index) {
#if defined(__APPLE__)
        _Float16 encoded = 0;
        std::memcpy(&encoded, input + index, sizeof(encoded));
        const float converted = static_cast<float>(encoded);
#else
        const float converted = HalfBitsToFloat(input[index]);
#endif
        if (!std::isfinite(converted)) return false;
    }
    for (size_t index = 0; index < count; ++index) {
#if defined(__APPLE__)
        _Float16 encoded = 0;
        std::memcpy(&encoded, input + index, sizeof(encoded));
        output[index] = static_cast<float>(encoded);
#else
        output[index] = HalfBitsToFloat(input[index]);
#endif
    }
    return true;
}

AudioSTFTMel::~AudioSTFTMel() {
    if (m_fftSetup) {
        vDSP_DFT_DestroySetup(
            static_cast<vDSP_DFT_Setup>(m_fftSetup));
    }
}

bool AudioSTFTMel::Configure(
    const AudioSTFTMelConfig& config,
    size_t maxInputSamples) {
    const double nyquist =
        static_cast<double>(config.sampleRate) * 0.5;
    if (config.sampleRate == 0 ||
        config.fftSize < 16 || (config.fftSize & 1u) != 0 ||
        config.hopSize == 0 || config.melBins == 0 ||
        config.melBins > static_cast<size_t>(INT_MAX) ||
        !std::isfinite(config.minFrequencyHz) ||
        !std::isfinite(config.maxFrequencyHz) ||
        !std::isfinite(config.logClamp) ||
        !std::isfinite(config.magnitudePowerFloor) ||
        config.minFrequencyHz < 0.0f ||
        config.maxFrequencyHz <= config.minFrequencyHz ||
        static_cast<double>(config.maxFrequencyHz) > nyquist ||
        config.logClamp <= 0.0f ||
        config.magnitudePowerFloor < 0.0f ||
        maxInputSamples == 0 ||
        (config.center &&
         (config.reflectPadLeft != 0 ||
          config.reflectPadRight != 0 ||
          config.extendRightPadToFFT ||
          config.zeroPadWhenReflectionInvalid)) ||
        maxInputSamples >
            static_cast<size_t>(std::numeric_limits<int64_t>::max() / 2) ||
        config.fftSize >
            static_cast<size_t>(std::numeric_limits<int64_t>::max() / 2)) {
        return false;
    }

    const size_t maxSigned =
        static_cast<size_t>(std::numeric_limits<int64_t>::max());
    const size_t validationRightPad =
        config.extendRightPadToFFT
            ? std::max(config.reflectPadRight, config.fftSize)
            : config.reflectPadRight;
    if (config.reflectPadLeft > maxSigned - validationRightPad) {
        return false;
    }
    size_t totalPadding =
        config.reflectPadLeft + validationRightPad;
    if (config.center) {
        if (totalPadding > maxSigned - config.fftSize) return false;
        totalPadding += config.fftSize;
    }
    if (maxInputSamples > maxSigned - totalPadding ||
        maxInputSamples + totalPadding < config.fftSize ||
        (totalPadding != 0 && maxInputSamples < 2)) {
        return false;
    }

    vDSP_DFT_Setup newSetup = vDSP_DFT_zrop_CreateSetup(
        nullptr, static_cast<vDSP_Length>(config.fftSize),
        vDSP_DFT_FORWARD);
    if (!newSetup) return false;

    std::vector<float> newWindow;
    std::vector<float> newMelBank;
    std::vector<float> newInputScratch;
    std::vector<float> newFFTInputEven;
    std::vector<float> newFFTInputOdd;
    std::vector<float> newFFTReal;
    std::vector<float> newFFTImaginary;
    std::vector<float> newMagnitude;
    std::vector<float> newMelFrame;
    try {
        const size_t splitSize = config.fftSize / 2;
        const size_t spectrumBins = splitSize + 1;
        if (config.melBins >
            std::numeric_limits<size_t>::max() / spectrumBins) {
            vDSP_DFT_DestroySetup(newSetup);
            return false;
        }

        newWindow.resize(config.fftSize);
        newMelBank.assign(config.melBins * spectrumBins, 0.0f);
        newInputScratch.resize(maxInputSamples);
        newFFTInputEven.resize(splitSize);
        newFFTInputOdd.resize(splitSize);
        newFFTReal.resize(splitSize);
        newFFTImaginary.resize(splitSize);
        newMagnitude.resize(spectrumBins);
        newMelFrame.resize(config.melBins);

        // torch.hann_window's default is periodic=True. Dividing by N rather
        // than N-1 exactly matches that convention for n_fft == win_length.
        const double twoPi = 6.283185307179586476925286766559;
        for (size_t i = 0; i < config.fftSize; ++i) {
            newWindow[i] = static_cast<float>(
                0.5 - 0.5 *
                          std::cos(twoPi * static_cast<double>(i) /
                                   static_cast<double>(config.fftSize)));
        }

        // Librosa-compatible selected frequency spacing with Slaney area
        // normalization. The mel scale selects the
        // default Slaney frequency scale; both use norm="slaney".
        std::vector<double> melEdges(config.melBins + 2);
        const double minMel =
            HertzToMel(config.minFrequencyHz, config.melScale);
        const double maxMel =
            HertzToMel(config.maxFrequencyHz, config.melScale);
        for (size_t edge = 0; edge < melEdges.size(); ++edge) {
            const double interpolation =
                static_cast<double>(edge) /
                static_cast<double>(melEdges.size() - 1);
            melEdges[edge] = MelToHertz(
                minMel + (maxMel - minMel) * interpolation,
                config.melScale);
        }
        for (size_t mel = 0; mel < config.melBins; ++mel) {
            const double lower = melEdges[mel];
            const double center = melEdges[mel + 1];
            const double upper = melEdges[mel + 2];
            const double lowerWidth = center - lower;
            const double upperWidth = upper - center;
            const double areaScale = 2.0 / (upper - lower);
            for (size_t bin = 0; bin < spectrumBins; ++bin) {
                const double frequency =
                    static_cast<double>(bin) *
                    static_cast<double>(config.sampleRate) /
                    static_cast<double>(config.fftSize);
                const double rising =
                    (frequency - lower) / lowerWidth;
                const double falling =
                    (upper - frequency) / upperWidth;
                const double weight =
                    std::max(0.0, std::min(rising, falling)) *
                    areaScale;
                newMelBank[mel * spectrumBins + bin] =
                    static_cast<float>(weight);
            }
        }
    } catch (...) {
        vDSP_DFT_DestroySetup(newSetup);
        return false;
    }

    if (m_fftSetup) {
        vDSP_DFT_DestroySetup(
            static_cast<vDSP_DFT_Setup>(m_fftSetup));
    }
    m_config = config;
    m_maxInputSamples = maxInputSamples;
    m_fftSetup = newSetup;
    m_window.swap(newWindow);
    m_melBank.swap(newMelBank);
    m_inputScratch.swap(newInputScratch);
    m_fftInputEven.swap(newFFTInputEven);
    m_fftInputOdd.swap(newFFTInputOdd);
    m_fftReal.swap(newFFTReal);
    m_fftImaginary.swap(newFFTImaginary);
    m_magnitude.swap(newMagnitude);
    m_melFrame.swap(newMelFrame);
    return true;
}

size_t AudioSTFTMel::EffectiveRightPad(
    size_t inputSamples) const noexcept {
    size_t rightPad = m_config.reflectPadRight;
    if (m_config.extendRightPadToFFT &&
        inputSamples <=
            std::numeric_limits<size_t>::max() -
                m_config.reflectPadLeft) {
        const size_t samplesWithLeftPad =
            inputSamples + m_config.reflectPadLeft;
        if (samplesWithLeftPad < m_config.fftSize) {
            rightPad = std::max(
                rightPad,
                m_config.fftSize - samplesWithLeftPad);
        }
    }
    return rightPad;
}

bool AudioSTFTMel::UsesExplicitZeroPadding(
    size_t inputSamples) const noexcept {
    return m_config.zeroPadWhenReflectionInvalid &&
           (m_config.reflectPadLeft >= inputSamples ||
            EffectiveRightPad(inputSamples) >= inputSamples);
}

size_t AudioSTFTMel::STFTFrameCount(
    size_t inputSamples) const noexcept {
    if (!m_fftSetup || inputSamples == 0 ||
        inputSamples > m_maxInputSamples) {
        return 0;
    }
    const size_t rightPad = EffectiveRightPad(inputSamples);
    size_t padding = m_config.reflectPadLeft + rightPad;
    if (m_config.center) padding += m_config.fftSize;
    if (m_config.center && inputSamples <= m_config.fftSize / 2) {
        return 0;
    }
    const bool hasExplicitPadding =
        m_config.reflectPadLeft != 0 || rightPad != 0;
    if (hasExplicitPadding &&
        !UsesExplicitZeroPadding(inputSamples) &&
        inputSamples <=
            std::max(m_config.reflectPadLeft, rightPad)) {
        return 0;
    }
    const size_t paddedSamples = inputSamples + padding;
    if (paddedSamples < m_config.fftSize) return 0;
    return 1 +
           (paddedSamples - m_config.fftSize) /
               m_config.hopSize;
}

size_t AudioSTFTMel::FrameCount(size_t inputSamples) const noexcept {
    const size_t stftFrames = STFTFrameCount(inputSamples);
    if (stftFrames == 0) return 0;
    if (m_config.tailRepeatToInputCadence) {
        return 1 + inputSamples / m_config.hopSize;
    }
    return stftFrames;
}

size_t AudioSTFTMel::RequiredOutputElements(
    size_t inputSamples) const noexcept {
    const size_t frames = FrameCount(inputSamples);
    if (frames == 0 ||
        frames >
            std::numeric_limits<size_t>::max() / m_config.melBins) {
        return 0;
    }
    return frames * m_config.melBins;
}

bool AudioSTFTMel::Process(
    const float* monoSamples,
    size_t inputSamples,
    float* output,
    size_t outputElementCapacity,
    size_t* outputFrames) noexcept {
    if (outputFrames) *outputFrames = 0;
    const size_t stftFrames = STFTFrameCount(inputSamples);
    const size_t frames = FrameCount(inputSamples);
    const size_t required = RequiredOutputElements(inputSamples);
    if (!monoSamples || !output || frames == 0 || required == 0 ||
        outputElementCapacity < required) {
        return false;
    }

    // Copy before writing output so callers may reuse one sufficiently large
    // tensor allocation for both the waveform and its features.
    for (size_t i = 0; i < inputSamples; ++i) {
        m_inputScratch[i] =
            std::isfinite(monoSamples[i]) ? monoSamples[i] : 0.0f;
    }

    const size_t fftSize = m_config.fftSize;
    const size_t splitSize = fftSize / 2;
    const size_t spectrumBins = splitSize + 1;
    const int64_t leftPadding =
        static_cast<int64_t>(m_config.reflectPadLeft) +
        (m_config.center ? static_cast<int64_t>(splitSize) : 0);
    const bool usesReflection =
        m_config.center ||
        ((m_config.reflectPadLeft != 0 ||
          EffectiveRightPad(inputSamples) != 0) &&
         !UsesExplicitZeroPadding(inputSamples));
    const bool usesZeroPadding =
        UsesExplicitZeroPadding(inputSamples);
    const float dftScale = 0.5f;
    const size_t transformedFrames = std::min(frames, stftFrames);

    for (size_t frame = 0; frame < transformedFrames; ++frame) {
        const int64_t frameStart =
            static_cast<int64_t>(frame * m_config.hopSize) -
            leftPadding;
        for (size_t pair = 0; pair < splitSize; ++pair) {
            const size_t evenWindowIndex = pair * 2;
            const size_t oddWindowIndex = evenWindowIndex + 1;
            const int64_t evenSource =
                frameStart + static_cast<int64_t>(evenWindowIndex);
            const int64_t oddSource =
                frameStart + static_cast<int64_t>(oddWindowIndex);

            const auto sampleAt = [&](int64_t source) noexcept {
                if (source >= 0 &&
                    source < static_cast<int64_t>(inputSamples)) {
                    return m_inputScratch[static_cast<size_t>(source)];
                }
                if (usesZeroPadding) return 0.0f;
                if (usesReflection) {
                    return m_inputScratch[
                        ReflectSampleIndex(source, inputSamples)];
                }
                return 0.0f;
            };
            m_fftInputEven[pair] =
                sampleAt(evenSource) * m_window[evenWindowIndex];
            m_fftInputOdd[pair] =
                sampleAt(oddSource) * m_window[oddWindowIndex];
        }

        vDSP_DFT_Execute(
            static_cast<vDSP_DFT_Setup>(m_fftSetup),
            m_fftInputEven.data(), m_fftInputOdd.data(),
            m_fftReal.data(), m_fftImaginary.data());

        // zrop stores Nyquist in imag[0] and returns twice the conventional
        // unnormalized DFT. Preserve Nyquist, clear the packed slot, then let
        // vDSP calculate all other complex magnitudes in one pass.
        const float nyquist =
            std::fabs(m_fftImaginary[0]) * dftScale;
        m_fftImaginary[0] = 0.0f;
        DSPSplitComplex spectrum{
            m_fftReal.data(), m_fftImaginary.data()};
        vDSP_zvabs(
            &spectrum, 1, m_magnitude.data(), 1,
            static_cast<vDSP_Length>(splitSize));
        vDSP_vsmul(
            m_magnitude.data(), 1, &dftScale,
            m_magnitude.data(), 1,
            static_cast<vDSP_Length>(splitSize));
        m_magnitude[splitSize] = nyquist;
        if (m_config.magnitudePowerFloor > 0.0f) {
            for (size_t bin = 0; bin < spectrumBins; ++bin) {
                const float magnitude = m_magnitude[bin];
                m_magnitude[bin] = std::sqrt(
                    magnitude * magnitude +
                    m_config.magnitudePowerFloor);
            }
        }

        vDSP_mmul(
            m_melBank.data(), 1,
            m_magnitude.data(), 1,
            m_melFrame.data(), 1,
            static_cast<vDSP_Length>(m_config.melBins), 1,
            static_cast<vDSP_Length>(spectrumBins));
        for (size_t mel = 0; mel < m_config.melBins; ++mel) {
            m_melFrame[mel] = std::log(
                std::max(m_melFrame[mel], m_config.logClamp));
        }

        if (m_config.layout == AudioSTFTMelLayout::FramesMajor) {
            std::copy_n(
                m_melFrame.data(), m_config.melBins,
                output + frame * m_config.melBins);
        } else {
            for (size_t mel = 0; mel < m_config.melBins; ++mel) {
                output[mel * frames + frame] = m_melFrame[mel];
            }
        }
    }

    if (frames > transformedFrames) {
        if (m_config.layout == AudioSTFTMelLayout::FramesMajor) {
            const float* finalFrame =
                output + (transformedFrames - 1) * m_config.melBins;
            for (size_t frame = transformedFrames;
                 frame < frames; ++frame) {
                std::copy_n(
                    finalFrame, m_config.melBins,
                    output + frame * m_config.melBins);
            }
        } else {
            for (size_t mel = 0; mel < m_config.melBins; ++mel) {
                const float finalValue =
                    output[mel * frames + transformedFrames - 1];
                for (size_t frame = transformedFrames;
                     frame < frames; ++frame) {
                    output[mel * frames + frame] = finalValue;
                }
            }
        }
    }

    if (outputFrames) *outputFrames = frames;
    return true;
}

void NoiseGate::Reset() noexcept {
    m_history.fill(0.0f);
    m_frameRMS.fill(0.0f);
}

void NoiseGate::Process(float* samples, size_t count, float thresholdDb) noexcept {
    // gui_v1.py uses -60 dB as an exact disabled sentinel. Its disabled
    // branch does not mutate rms_buffer, so preserve both samples and history.
    if (!samples || count == 0u || !std::isfinite(thresholdDb) ||
        thresholdDb <= -60.0f || count > kMaximumProcessSamples) {
        return;
    }

    // librosa.feature.rms(center=True) over [rms_buffer, indata], followed by
    // [:, 2:], is equivalent to these unpadded 40 ms windows. There are three
    // more RMS frames than complete 10 ms input hops because the final two
    // frames include librosa's centered zero padding.
    const size_t frameCount = count / kHopSamples + 3u;
    const size_t concatenatedSamples = kWindowSamples + count;
    float maximumDb = -std::numeric_limits<float>::infinity();
    for (size_t frame = 0; frame < frameCount; ++frame) {
        const size_t frameStart = frame * kHopSamples;
        double energy = 0.0;
        for (size_t offset = 0; offset < kWindowSamples; ++offset) {
            const size_t source = frameStart + offset;
            float sample = 0.0f;
            if (source < kWindowSamples) {
                sample = m_history[source];
            } else if (source < concatenatedSamples) {
                sample = samples[source - kWindowSamples];
            }
            if (!std::isfinite(sample)) sample = 0.0f;
            energy += static_cast<double>(sample) *
                      static_cast<double>(sample);
        }
        const float rms = static_cast<float>(
            std::sqrt(energy / static_cast<double>(kWindowSamples)));
        m_frameRMS[frame] = rms;
        const float db = 20.0f * std::log10(std::max(rms, 1.0e-5f));
        maximumDb = std::max(maximumDb, db);
    }

    // Save the raw, ungated tail exactly as gui_v1.py updates rms_buffer.
    if (count >= kWindowSamples) {
        std::copy_n(
            samples + count - kWindowSamples,
            kWindowSamples, m_history.begin());
    } else {
        std::move(
            m_history.begin() + static_cast<std::ptrdiff_t>(count),
            m_history.end(), m_history.begin());
        std::copy_n(
            samples, count,
            m_history.end() - static_cast<std::ptrdiff_t>(count));
    }

    // The Python path trims 15 ms before applying 10 ms decisions, then trims
    // another 5 ms. Selecting the current-input tail therefore maps sample t
    // to floor((t + 25 ms) / 10 ms). This preserves its half-hop first/last
    // boundary while every interior decision remains a hard 10 ms zero.
    const float topDbFloor = maximumDb - 80.0f;
    for (size_t frame = 0; frame < frameCount; ++frame) {
        const float db = 20.0f * std::log10(
            std::max(m_frameRMS[frame], 1.0e-5f));
        m_frameRMS[frame] =
            std::max(db, topDbFloor) < thresholdDb ? 0.0f : 1.0f;
    }
    constexpr size_t kCurrentTailOffset =
        kWindowSamples / 2u + kHopSamples / 2u;
    for (size_t index = 0; index < count; ++index) {
        const size_t frame =
            (index + kCurrentTailOffset) / kHopSamples;
        if (m_frameRMS[frame] == 0.0f) {
            samples[index] = 0.0f;
        }
    }
}

SpectralNoiseGate::~SpectralNoiseGate() {
    if (m_forwardSetup) {
        vDSP_DFT_DestroySetup(
            static_cast<vDSP_DFT_Setup>(m_forwardSetup));
    }
    if (m_inverseSetup) {
        vDSP_DFT_DestroySetup(
            static_cast<vDSP_DFT_Setup>(m_inverseSetup));
    }
}

bool SpectralNoiseGate::Configure(
    uint32_t sampleRate,
    size_t maxSignalSamples,
    size_t referenceHistorySamples) {
    if (sampleRate < 8000u || sampleRate % 100u != 0u ||
        maxSignalSamples == 0u || referenceHistorySamples == 0u) {
        return false;
    }

    const size_t hopSize = static_cast<size_t>(sampleRate / 100u);
    if (hopSize > std::numeric_limits<size_t>::max() / 4u) {
        return false;
    }
    const size_t fftSize = hopSize * 4u;
    if ((fftSize & 1u) != 0u ||
        fftSize > static_cast<size_t>(
                      std::numeric_limits<vDSP_Length>::max()) ||
        maxSignalSamples >
            std::numeric_limits<size_t>::max() - hopSize ||
        referenceHistorySamples >
            std::numeric_limits<size_t>::max() - hopSize) {
        return false;
    }

    const size_t half = fftSize / 2u;
    const size_t bins = half + 1u;
    const size_t maxSignalFrames = maxSignalSamples / hopSize + 1u;
    const size_t maxReferenceFrames =
        referenceHistorySamples / hopSize + 1u;
    if (maxSignalFrames >
            std::numeric_limits<size_t>::max() / bins ||
        maxReferenceFrames >
            std::numeric_limits<size_t>::max() / bins) {
        return false;
    }

    vDSP_DFT_Setup newForward = vDSP_DFT_zrop_CreateSetup(
        nullptr,
        static_cast<vDSP_Length>(fftSize),
        vDSP_DFT_FORWARD);
    if (!newForward) return false;
    vDSP_DFT_Setup newInverse = vDSP_DFT_zrop_CreateSetup(
        nullptr,
        static_cast<vDSP_Length>(fftSize),
        vDSP_DFT_INVERSE);
    if (!newInverse) {
        vDSP_DFT_DestroySetup(newForward);
        return false;
    }

    std::vector<float> window;
    std::vector<float> history;
    std::vector<float> historyLinear;
    std::vector<float> historyAppendScratch;
    std::vector<float> observationRMS;
    std::vector<float> fftEven;
    std::vector<float> fftOdd;
    std::vector<float> fftReal;
    std::vector<float> fftImaginary;
    std::vector<float> inverseEven;
    std::vector<float> inverseOdd;
    std::vector<float> signalReal;
    std::vector<float> signalImaginary;
    std::vector<float> signalDb;
    std::vector<float> referenceDb;
    std::vector<float> frequencyMaximum;
    std::vector<float> noiseThreshold;
    std::vector<float> mask;
    std::vector<float> maskScratch;
    std::vector<float> frequencyKernel;
    std::vector<float> timeKernel;
    std::vector<float> overlapAdd;
    std::vector<float> overlapWeight;

    try {
        window.resize(fftSize);
        history.assign(referenceHistorySamples, 0.0f);
        historyLinear.resize(referenceHistorySamples);
        historyAppendScratch.resize(maxSignalSamples);
        observationRMS.resize(maxSignalFrames);
        fftEven.resize(half);
        fftOdd.resize(half);
        fftReal.resize(half);
        fftImaginary.resize(half);
        inverseEven.resize(half);
        inverseOdd.resize(half);
        signalReal.resize(maxSignalFrames * half);
        signalImaginary.resize(maxSignalFrames * half);
        signalDb.resize(maxSignalFrames * bins);
        referenceDb.resize(maxReferenceFrames * bins);
        frequencyMaximum.resize(bins);
        noiseThreshold.resize(bins);
        mask.resize(maxSignalFrames * bins);
        maskScratch.resize(maxSignalFrames * bins);
        overlapAdd.resize(maxSignalSamples);
        overlapWeight.resize(maxSignalSamples);

        const double twoPi =
            6.283185307179586476925286766559;
        for (size_t index = 0; index < fftSize; ++index) {
            window[index] = static_cast<float>(
                0.5 - 0.5 *
                          std::cos(
                              twoPi * static_cast<double>(index) /
                              static_cast<double>(fftSize)));
        }

        const double binWidth =
            static_cast<double>(sampleRate) /
            static_cast<double>(half);
        const size_t frequencyRadius = std::max<size_t>(
            1u, static_cast<size_t>(500.0 / binWidth));
        const double hopMilliseconds =
            1000.0 * static_cast<double>(hopSize) /
            static_cast<double>(sampleRate);
        const size_t timeRadius = std::max<size_t>(
            1u, static_cast<size_t>(50.0 / hopMilliseconds));

        frequencyKernel.resize(frequencyRadius * 2u + 1u);
        timeKernel.resize(timeRadius * 2u + 1u);
        const auto initializeTriangularKernel =
            [](std::vector<float>& kernel, size_t radius) {
                double sum = 0.0;
                for (size_t index = 0; index < kernel.size(); ++index) {
                    const size_t distance =
                        index > radius ? index - radius : radius - index;
                    const float value = static_cast<float>(
                        radius + 1u - distance);
                    kernel[index] = value;
                    sum += static_cast<double>(value);
                }
                const float inverseSum =
                    static_cast<float>(1.0 / sum);
                for (float& value : kernel) value *= inverseSum;
            };
        initializeTriangularKernel(
            frequencyKernel, frequencyRadius);
        initializeTriangularKernel(timeKernel, timeRadius);
    } catch (...) {
        vDSP_DFT_DestroySetup(newForward);
        vDSP_DFT_DestroySetup(newInverse);
        return false;
    }

    if (m_forwardSetup) {
        vDSP_DFT_DestroySetup(
            static_cast<vDSP_DFT_Setup>(m_forwardSetup));
    }
    if (m_inverseSetup) {
        vDSP_DFT_DestroySetup(
            static_cast<vDSP_DFT_Setup>(m_inverseSetup));
    }

    m_sampleRate = sampleRate;
    m_fftSize = fftSize;
    m_hopSize = hopSize;
    m_maxSignalSamples = maxSignalSamples;
    m_maxSignalFrames = maxSignalFrames;
    m_maxReferenceFrames = maxReferenceFrames;
    m_forwardSetup = newForward;
    m_inverseSetup = newInverse;
    m_window.swap(window);
    m_history.swap(history);
    m_historyLinear.swap(historyLinear);
    m_historyAppendScratch.swap(historyAppendScratch);
    m_observationRMS.swap(observationRMS);
    m_historyCursor = 0u;
    m_fftEven.swap(fftEven);
    m_fftOdd.swap(fftOdd);
    m_fftReal.swap(fftReal);
    m_fftImaginary.swap(fftImaginary);
    m_inverseEven.swap(inverseEven);
    m_inverseOdd.swap(inverseOdd);
    m_signalReal.swap(signalReal);
    m_signalImaginary.swap(signalImaginary);
    m_signalDb.swap(signalDb);
    m_referenceDb.swap(referenceDb);
    m_frequencyMaximum.swap(frequencyMaximum);
    m_noiseThreshold.swap(noiseThreshold);
    m_mask.swap(mask);
    m_maskScratch.swap(maskScratch);
    m_frequencyKernel.swap(frequencyKernel);
    m_timeKernel.swap(timeKernel);
    m_overlapAdd.swap(overlapAdd);
    m_overlapWeight.swap(overlapWeight);
    return true;
}

void SpectralNoiseGate::Reset() noexcept {
    std::fill(m_history.begin(), m_history.end(), 0.0f);
    m_historyCursor = 0u;
}

size_t SpectralNoiseGate::FrameCount(size_t samples) const noexcept {
    return m_hopSize == 0u ? 0u : samples / m_hopSize + 1u;
}

void SpectralNoiseGate::AppendHistory(
    const float* samples,
    size_t count) noexcept {
    if (m_history.empty() || count == 0u) return;
    if (count >= m_history.size()) {
        std::copy_n(
            samples + (count - m_history.size()),
            m_history.size(),
            m_history.begin());
        m_historyCursor = 0u;
        return;
    }
    const size_t first =
        std::min(count, m_history.size() - m_historyCursor);
    std::copy_n(samples, first, m_history.begin() + m_historyCursor);
    const size_t remaining = count - first;
    if (remaining != 0u) {
        std::copy_n(
            samples + first, remaining, m_history.begin());
    }
    m_historyCursor =
        (m_historyCursor + count) % m_history.size();
}

void SpectralNoiseGate::LinearizeHistory() noexcept {
    if (m_history.empty()) return;
    const size_t tail = m_history.size() - m_historyCursor;
    std::copy_n(
        m_history.begin() + m_historyCursor,
        tail,
        m_historyLinear.begin());
    if (m_historyCursor != 0u) {
        std::copy_n(
            m_history.begin(),
            m_historyCursor,
            m_historyLinear.begin() + tail);
    }
}

void SpectralNoiseGate::ForwardFrame(
    const float* samples,
    size_t count,
    int64_t frameStart,
    float* real,
    float* imaginary) noexcept {
    const size_t half = m_fftSize / 2u;
    for (size_t pair = 0; pair < half; ++pair) {
        const size_t evenWindow = pair * 2u;
        const size_t oddWindow = evenWindow + 1u;
        const int64_t evenSource =
            frameStart + static_cast<int64_t>(evenWindow);
        const int64_t oddSource =
            frameStart + static_cast<int64_t>(oddWindow);
        const float evenSample =
            evenSource >= 0 &&
                    evenSource < static_cast<int64_t>(count)
                ? samples[static_cast<size_t>(evenSource)]
                : 0.0f;
        const float oddSample =
            oddSource >= 0 &&
                    oddSource < static_cast<int64_t>(count)
                ? samples[static_cast<size_t>(oddSource)]
                : 0.0f;
        m_fftEven[pair] =
            (std::isfinite(evenSample) ? evenSample : 0.0f) *
            m_window[evenWindow];
        m_fftOdd[pair] =
            (std::isfinite(oddSample) ? oddSample : 0.0f) *
            m_window[oddWindow];
    }
    vDSP_DFT_Execute(
        static_cast<vDSP_DFT_Setup>(m_forwardSetup),
        m_fftEven.data(),
        m_fftOdd.data(),
        real,
        imaginary);
}

float SpectralNoiseGate::MagnitudeAt(
    const float* real,
    const float* imaginary,
    size_t bin) const noexcept {
    const size_t half = m_fftSize / 2u;
    if (bin == 0u) return std::fabs(real[0]) * 0.5f;
    if (bin == half) return std::fabs(imaginary[0]) * 0.5f;
    return std::hypot(real[bin], imaginary[bin]) * 0.5f;
}

bool SpectralNoiseGate::Process(
    float* samples,
    size_t count) noexcept {
    if (!IsConfigured() || (!samples && count != 0u) ||
        count > m_maxSignalSamples) {
        return false;
    }
    if (count == 0u) return true;

    const size_t half = m_fftSize / 2u;
    const size_t bins = half + 1u;
    const size_t signalFrames = FrameCount(count);
    const size_t referenceFrames = FrameCount(m_history.size());
    if (signalFrames == 0u ||
        signalFrames > m_maxSignalFrames ||
        referenceFrames < 2u ||
        referenceFrames > m_maxReferenceFrames) {
        return false;
    }

    // Learn only from quiet 10 ms observations. The absolute -35 dBFS ceiling
    // prevents a sustained vowel or loud accompaniment from poisoning the
    // profile; the relative knee still follows a changing fan/room floor.
    const size_t observations =
        (count + m_hopSize - 1u) / m_hopSize;
    float minimumRMS = std::numeric_limits<float>::infinity();
    for (size_t frame = 0; frame < observations; ++frame) {
        const size_t begin = frame * m_hopSize;
        const size_t end = std::min(count, begin + m_hopSize);
        double energy = 0.0;
        for (size_t sample = begin; sample < end; ++sample) {
            const float value =
                std::isfinite(samples[sample]) ? samples[sample] : 0.0f;
            energy += static_cast<double>(value) * value;
        }
        const float rms = static_cast<float>(
            std::sqrt(energy / static_cast<double>(end - begin)));
        m_observationRMS[frame] = rms;
        minimumRMS = std::min(minimumRMS, rms);
    }
    constexpr float kMaximumLearnRMS = 0.017782794f; // -35 dBFS
    const float learnCeiling = std::min(
        kMaximumLearnRMS,
        std::max(0.0025f, minimumRMS * 1.65f));
    size_t quietSamples = 0u;
    for (size_t frame = 0; frame < observations; ++frame) {
        if (m_observationRMS[frame] > learnCeiling) continue;
        const size_t begin = frame * m_hopSize;
        const size_t amount = std::min(m_hopSize, count - begin);
        std::copy_n(samples + begin, amount,
                    m_historyAppendScratch.data() + quietSamples);
        quietSamples += amount;
    }
    if (quietSamples != 0u) {
        AppendHistory(m_historyAppendScratch.data(), quietSamples);
    }
    LinearizeHistory();

    constexpr float kAmplitudeEpsilon =
        2.2204460492503131e-16f;
    constexpr float kTopDb = 40.0f;
    constexpr float kNoiseStdMultiplier = 1.5f;
    constexpr float kRejectedGain = 0.12f;

    std::fill(
        m_frequencyMaximum.begin(),
        m_frequencyMaximum.begin() +
            static_cast<std::ptrdiff_t>(bins),
        -std::numeric_limits<float>::infinity());
    const int64_t centerOffset =
        static_cast<int64_t>(half);
    for (size_t frame = 0; frame < referenceFrames; ++frame) {
        const int64_t frameStart =
            static_cast<int64_t>(frame * m_hopSize) -
            centerOffset;
        ForwardFrame(
            m_historyLinear.data(),
            m_historyLinear.size(),
            frameStart,
            m_fftReal.data(),
            m_fftImaginary.data());
        float* row = m_referenceDb.data() + frame * bins;
        for (size_t bin = 0; bin < bins; ++bin) {
            const float db = 20.0f * std::log10(
                MagnitudeAt(
                    m_fftReal.data(),
                    m_fftImaginary.data(),
                    bin) +
                kAmplitudeEpsilon);
            row[bin] = db;
            m_frequencyMaximum[bin] =
                std::max(m_frequencyMaximum[bin], db);
        }
    }

    for (size_t bin = 0; bin < bins; ++bin) {
        const float floorDb =
            m_frequencyMaximum[bin] - kTopDb;
        double mean = 0.0;
        double sumSquaredDifference = 0.0;
        size_t observed = 0u;
        for (size_t frame = 0; frame < referenceFrames; ++frame) {
            const double value = static_cast<double>(
                std::max(
                    m_referenceDb[frame * bins + bin],
                    floorDb));
            ++observed;
            const double delta = value - mean;
            mean += delta / static_cast<double>(observed);
            sumSquaredDifference +=
                delta * (value - mean);
        }
        const double standardDeviation = std::sqrt(
            sumSquaredDifference /
            static_cast<double>(observed - 1u));
        m_noiseThreshold[bin] = static_cast<float>(
            mean +
            static_cast<double>(kNoiseStdMultiplier) *
                standardDeviation);
    }

    std::fill(
        m_frequencyMaximum.begin(),
        m_frequencyMaximum.begin() +
            static_cast<std::ptrdiff_t>(bins),
        -std::numeric_limits<float>::infinity());
    for (size_t frame = 0; frame < signalFrames; ++frame) {
        const int64_t frameStart =
            static_cast<int64_t>(frame * m_hopSize) -
            centerOffset;
        float* real = m_signalReal.data() + frame * half;
        float* imaginary =
            m_signalImaginary.data() + frame * half;
        ForwardFrame(
            samples, count, frameStart, real, imaginary);
        float* row = m_signalDb.data() + frame * bins;
        for (size_t bin = 0; bin < bins; ++bin) {
            const float db = 20.0f * std::log10(
                MagnitudeAt(real, imaginary, bin) +
                kAmplitudeEpsilon);
            row[bin] = db;
            m_frequencyMaximum[bin] =
                std::max(m_frequencyMaximum[bin], db);
        }
    }

    for (size_t frame = 0; frame < signalFrames; ++frame) {
        for (size_t bin = 0; bin < bins; ++bin) {
            const float clippedDb = std::max(
                m_signalDb[frame * bins + bin],
                m_frequencyMaximum[bin] - kTopDb);
            // A 7 dB logistic knee retains consonant edges and breath detail
            // while attenuating stationary residuals without binary chatter.
            const float margin =
                clippedDb - m_noiseThreshold[bin];
            const float speechProbability =
                1.0f / (1.0f + std::exp(-margin / 3.5f));
            m_mask[frame * bins + bin] =
                kRejectedGain +
                (1.0f - kRejectedGain) * speechProbability;
        }
    }

    const int64_t frequencyRadius =
        static_cast<int64_t>((m_frequencyKernel.size() - 1u) / 2u);
    for (size_t frame = 0; frame < signalFrames; ++frame) {
        for (size_t bin = 0; bin < bins; ++bin) {
            double smoothed = 0.0;
            for (size_t kernel = 0;
                 kernel < m_frequencyKernel.size();
                 ++kernel) {
                const int64_t source =
                    static_cast<int64_t>(bin) +
                    static_cast<int64_t>(kernel) -
                    frequencyRadius;
                if (source < 0 ||
                    source >= static_cast<int64_t>(bins)) {
                    continue;
                }
                smoothed +=
                    static_cast<double>(
                        m_mask[
                            frame * bins +
                            static_cast<size_t>(source)]) *
                    static_cast<double>(
                        m_frequencyKernel[kernel]);
            }
            m_maskScratch[frame * bins + bin] =
                static_cast<float>(smoothed);
        }
    }

    const int64_t timeRadius =
        static_cast<int64_t>((m_timeKernel.size() - 1u) / 2u);
    for (size_t frame = 0; frame < signalFrames; ++frame) {
        for (size_t bin = 0; bin < bins; ++bin) {
            double smoothed = 0.0;
            for (size_t kernel = 0;
                 kernel < m_timeKernel.size();
                 ++kernel) {
                const int64_t source =
                    static_cast<int64_t>(frame) +
                    static_cast<int64_t>(kernel) -
                    timeRadius;
                if (source < 0 ||
                    source >=
                        static_cast<int64_t>(signalFrames)) {
                    continue;
                }
                smoothed +=
                    static_cast<double>(
                        m_maskScratch[
                            static_cast<size_t>(source) * bins +
                            bin]) *
                    static_cast<double>(m_timeKernel[kernel]);
            }
            m_mask[frame * bins + bin] =
                static_cast<float>(smoothed);
        }
    }

    std::fill_n(m_overlapAdd.data(), count, 0.0f);
    std::fill_n(m_overlapWeight.data(), count, 0.0f);
    const float inverseScale =
        1.0f / static_cast<float>(2u * m_fftSize);
    for (size_t frame = 0; frame < signalFrames; ++frame) {
        float* real = m_signalReal.data() + frame * half;
        float* imaginary =
            m_signalImaginary.data() + frame * half;
        const float* mask = m_mask.data() + frame * bins;
        real[0] *= mask[0];
        imaginary[0] *= mask[half];
        for (size_t bin = 1; bin < half; ++bin) {
            real[bin] *= mask[bin];
            imaginary[bin] *= mask[bin];
        }

        vDSP_DFT_Execute(
            static_cast<vDSP_DFT_Setup>(m_inverseSetup),
            real,
            imaginary,
            m_inverseEven.data(),
            m_inverseOdd.data());

        const int64_t frameStart =
            static_cast<int64_t>(frame * m_hopSize) -
            centerOffset;
        for (size_t pair = 0; pair < half; ++pair) {
            const size_t evenWindow = pair * 2u;
            const size_t oddWindow = evenWindow + 1u;
            const int64_t evenDestination =
                frameStart + static_cast<int64_t>(evenWindow);
            const int64_t oddDestination =
                frameStart + static_cast<int64_t>(oddWindow);
            if (evenDestination >= 0 &&
                evenDestination < static_cast<int64_t>(count)) {
                const size_t destination =
                    static_cast<size_t>(evenDestination);
                const float window = m_window[evenWindow];
                m_overlapAdd[destination] +=
                    m_inverseEven[pair] *
                    inverseScale * window;
                m_overlapWeight[destination] +=
                    window * window;
            }
            if (oddDestination >= 0 &&
                oddDestination < static_cast<int64_t>(count)) {
                const size_t destination =
                    static_cast<size_t>(oddDestination);
                const float window = m_window[oddWindow];
                m_overlapAdd[destination] +=
                    m_inverseOdd[pair] *
                    inverseScale * window;
                m_overlapWeight[destination] +=
                    window * window;
            }
        }
    }

    for (size_t sample = 0; sample < count; ++sample) {
        const float weight = m_overlapWeight[sample];
        const float value =
            weight > 1.0e-8f
                ? m_overlapAdd[sample] / weight
                : 0.0f;
        samples[sample] =
            std::isfinite(value) ? value : 0.0f;
    }
    return true;
}

SpectralEnvelopeFormantShifter::~SpectralEnvelopeFormantShifter() {
    if (m_forwardSetup) {
        vDSP_DFT_DestroySetup(
            static_cast<vDSP_DFT_Setup>(m_forwardSetup));
    }
    if (m_inverseSetup) {
        vDSP_DFT_DestroySetup(
            static_cast<vDSP_DFT_Setup>(m_inverseSetup));
    }
}

bool SpectralEnvelopeFormantShifter::Configure(
    uint32_t sampleRate, size_t maxSignalSamples) {
    if (sampleRate < 16000u || maxSignalSamples == 0u) return false;
    constexpr size_t fftSize = 2048u;
    constexpr size_t hopSize = 512u;
    const size_t half = fftSize / 2u;
    const size_t bins = half + 1u;
    const size_t maxFrames = maxSignalSamples / hopSize + 2u;
    auto* forward = vDSP_DFT_zrop_CreateSetup(
        nullptr, fftSize, vDSP_DFT_FORWARD);
    if (!forward) return false;
    auto* inverse = vDSP_DFT_zrop_CreateSetup(
        nullptr, fftSize, vDSP_DFT_INVERSE);
    if (!inverse) {
        vDSP_DFT_DestroySetup(forward);
        return false;
    }
    try {
        m_window.resize(fftSize);
        m_even.resize(half);
        m_odd.resize(half);
        m_real.resize(maxFrames * half);
        m_imaginary.resize(maxFrames * half);
        m_inverseEven.resize(half);
        m_inverseOdd.resize(half);
        m_logMagnitude.resize(maxFrames * bins);
        m_envelope.resize(maxFrames * bins);
        m_envelopePrefix.resize(bins + 1u);
        m_overlapAdd.resize(maxSignalSamples);
        m_overlapWeight.resize(maxSignalSamples);
        constexpr double twoPi =
            6.283185307179586476925286766559;
        for (size_t i = 0; i < fftSize; ++i) {
            m_window[i] = static_cast<float>(
                0.5 - 0.5 * std::cos(
                    twoPi * static_cast<double>(i) /
                    static_cast<double>(fftSize)));
        }
    } catch (...) {
        vDSP_DFT_DestroySetup(forward);
        vDSP_DFT_DestroySetup(inverse);
        return false;
    }
    if (m_forwardSetup) {
        vDSP_DFT_DestroySetup(
            static_cast<vDSP_DFT_Setup>(m_forwardSetup));
    }
    if (m_inverseSetup) {
        vDSP_DFT_DestroySetup(
            static_cast<vDSP_DFT_Setup>(m_inverseSetup));
    }
    m_sampleRate = sampleRate;
    m_fftSize = fftSize;
    m_hopSize = hopSize;
    m_maxSignalSamples = maxSignalSamples;
    m_maxFrames = maxFrames;
    m_forwardSetup = forward;
    m_inverseSetup = inverse;
    return true;
}

void SpectralEnvelopeFormantShifter::Reset() noexcept {
    std::fill(m_overlapAdd.begin(), m_overlapAdd.end(), 0.0f);
    std::fill(m_overlapWeight.begin(), m_overlapWeight.end(), 0.0f);
}

bool SpectralEnvelopeFormantShifter::Process(
    float* samples, size_t count, float semitones) noexcept {
    if (!IsConfigured() || !samples || count == 0u ||
        count > m_maxSignalSamples || !std::isfinite(semitones) ||
        semitones < -12.0f || semitones > 12.0f) {
        return false;
    }
    if (std::fabs(semitones) < 0.01f) return true;
    const size_t half = m_fftSize / 2u;
    const size_t bins = half + 1u;
    const size_t frames = count / m_hopSize + 2u;
    if (frames > m_maxFrames) return false;
    constexpr float epsilon = 1.0e-7f;
    const int64_t center = static_cast<int64_t>(half);
    double inputEnergy = 0.0;
    for (size_t i = 0; i < count; ++i) {
        const float value = std::isfinite(samples[i]) ? samples[i] : 0.0f;
        inputEnergy += static_cast<double>(value) * value;
    }

    for (size_t frame = 0; frame < frames; ++frame) {
        const int64_t start =
            static_cast<int64_t>(frame * m_hopSize) - center;
        for (size_t pair = 0; pair < half; ++pair) {
            const size_t evenIndex = pair * 2u;
            const size_t oddIndex = evenIndex + 1u;
            const int64_t evenSource = start + static_cast<int64_t>(evenIndex);
            const int64_t oddSource = start + static_cast<int64_t>(oddIndex);
            const auto read = [&](int64_t source) noexcept {
                return source >= 0 &&
                               source < static_cast<int64_t>(count)
                           ? samples[static_cast<size_t>(source)]
                           : 0.0f;
            };
            m_even[pair] = read(evenSource) * m_window[evenIndex];
            m_odd[pair] = read(oddSource) * m_window[oddIndex];
        }
        float* real = m_real.data() + frame * half;
        float* imaginary = m_imaginary.data() + frame * half;
        vDSP_DFT_Execute(
            static_cast<vDSP_DFT_Setup>(m_forwardSetup),
            m_even.data(), m_odd.data(), real, imaginary);
        float* logMagnitude = m_logMagnitude.data() + frame * bins;
        logMagnitude[0] =
            std::log(std::fabs(real[0]) * 0.5f + epsilon);
        for (size_t bin = 1; bin < half; ++bin) {
            logMagnitude[bin] =
                std::log(std::hypot(real[bin], imaginary[bin]) *
                             0.5f +
                         epsilon);
        }
        logMagnitude[half] =
            std::log(std::fabs(imaginary[0]) * 0.5f + epsilon);

        // Roughly 560 Hz-wide cepstral-envelope equivalent. A moving mean is
        // deliberately used here: it is stable on short speech blocks and
        // avoids moving individual pitch harmonics with the formants.
        const size_t radius = std::max<size_t>(
            6u, static_cast<size_t>(
                    280.0 * static_cast<double>(m_fftSize) /
                    static_cast<double>(m_sampleRate)));
        m_envelopePrefix[0] = 0.0f;
        for (size_t bin = 0; bin < bins; ++bin) {
            m_envelopePrefix[bin + 1u] =
                m_envelopePrefix[bin] + logMagnitude[bin];
        }
        float* envelope = m_envelope.data() + frame * bins;
        for (size_t bin = 0; bin < bins; ++bin) {
            const size_t begin = bin > radius ? bin - radius : 0u;
            const size_t end = std::min(bins, bin + radius + 1u);
            envelope[bin] =
                (m_envelopePrefix[end] - m_envelopePrefix[begin]) /
                static_cast<float>(end - begin);
        }
    }

    const double factor =
        std::pow(2.0, static_cast<double>(semitones) / 12.0);
    const float strength = std::min(0.92f,
        0.62f + 0.025f * std::fabs(semitones));
    for (size_t frame = 0; frame < frames; ++frame) {
        float* real = m_real.data() + frame * half;
        float* imaginary = m_imaginary.data() + frame * half;
        const float* envelope = m_envelope.data() + frame * bins;
        for (size_t bin = 0; bin < bins; ++bin) {
            const double source = static_cast<double>(bin) / factor;
            const size_t lower = std::min(
                static_cast<size_t>(source), bins - 1u);
            const size_t upper = std::min(lower + 1u, bins - 1u);
            const float fraction =
                static_cast<float>(source - static_cast<double>(lower));
            const float target =
                envelope[lower] +
                (envelope[upper] - envelope[lower]) * fraction;
            const float delta = std::clamp(
                (target - envelope[bin]) * strength, -1.0f, 1.0f);
            const float gain = std::exp(delta);
            if (bin == 0u) real[0] *= gain;
            else if (bin == half) imaginary[0] *= gain;
            else {
                real[bin] *= gain;
                imaginary[bin] *= gain;
            }
        }
    }

    std::fill_n(m_overlapAdd.data(), count, 0.0f);
    std::fill_n(m_overlapWeight.data(), count, 0.0f);
    const float inverseScale =
        1.0f / static_cast<float>(2u * m_fftSize);
    for (size_t frame = 0; frame < frames; ++frame) {
        float* real = m_real.data() + frame * half;
        float* imaginary = m_imaginary.data() + frame * half;
        vDSP_DFT_Execute(
            static_cast<vDSP_DFT_Setup>(m_inverseSetup),
            real, imaginary, m_inverseEven.data(), m_inverseOdd.data());
        const int64_t start =
            static_cast<int64_t>(frame * m_hopSize) - center;
        for (size_t pair = 0; pair < half; ++pair) {
            for (size_t lane = 0; lane < 2u; ++lane) {
                const size_t windowIndex = pair * 2u + lane;
                const int64_t destination =
                    start + static_cast<int64_t>(windowIndex);
                if (destination < 0 ||
                    destination >= static_cast<int64_t>(count)) continue;
                const float transformed =
                    lane == 0u ? m_inverseEven[pair]
                               : m_inverseOdd[pair];
                const float window = m_window[windowIndex];
                const size_t out = static_cast<size_t>(destination);
                m_overlapAdd[out] +=
                    transformed * inverseScale * window;
                m_overlapWeight[out] += window * window;
            }
        }
    }
    double outputEnergy = 0.0;
    for (size_t i = 0; i < count; ++i) {
        const float weight = m_overlapWeight[i];
        const float value =
            weight > 1.0e-8f ? m_overlapAdd[i] / weight : 0.0f;
        samples[i] = std::isfinite(value) ? value : 0.0f;
        outputEnergy += static_cast<double>(samples[i]) * samples[i];
    }
    if (inputEnergy > 1.0e-12 && outputEnergy > 1.0e-12) {
        const float gain = std::clamp(
            static_cast<float>(std::sqrt(inputEnergy / outputEnergy)),
            0.75f, 1.35f);
        vDSP_vsmul(samples, 1, &gain, samples, 1, count);
    }
    return true;
}

void VoiceOutputConditioner::Reset() noexcept {
    m_previousInput = 0.0f;
    m_highPassState = 0.0f;
    m_lowPassState = 0.0f;
    m_envelope = 0.0f;
    m_expanderGain = 1.0f;
}

void VoiceOutputConditioner::Process(
    float* samples, size_t count) noexcept {
    if (!samples) return;
    constexpr float highPassPole = 0.9958f; // about 32 Hz at 48 kHz
    constexpr float lowPassBlend = 0.904f;  // about 17.8 kHz
    constexpr float attack = 0.025f;
    constexpr float release = 0.00035f;
    constexpr float gainAttack = 0.0035f;
    constexpr float gainRelease = 0.00018f;
    for (size_t i = 0; i < count; ++i) {
        const float input =
            std::isfinite(samples[i]) ? samples[i] : 0.0f;
        const float highPassed =
            input - m_previousInput +
            highPassPole * m_highPassState;
        m_previousInput = input;
        m_highPassState = highPassed;
        m_lowPassState +=
            lowPassBlend * (highPassed - m_lowPassState);
        const float magnitude = std::fabs(m_lowPassState);
        m_envelope +=
            (magnitude > m_envelope ? attack : release) *
            (magnitude - m_envelope);
        // 0.07% (-63 dBFS) residual gets about 12 dB attenuation. The knee
        // is shallow so breaths and consonant tails remain expressive.
        const float targetGain = m_envelope >= 0.0030f
            ? 1.0f
            : std::clamp(0.25f + m_envelope * 250.0f, 0.25f, 1.0f);
        m_expanderGain +=
            (targetGain > m_expanderGain ? gainAttack : gainRelease) *
            (targetGain - m_expanderGain);
        const float conditioned = m_lowPassState * m_expanderGain;
        samples[i] = std::tanh(conditioned * 1.08f) / 1.08f;
    }
}

void LinearResampler::Reset() {
    m_phase = 0.0;
    m_previous = 0.0f;
}

size_t LinearResampler::Process(const float* input, size_t inputCount,
                                float* output, size_t outputCapacity,
                                double ratio) noexcept {
    if (!input || !output || inputCount == 0 || ratio <= 0.0) return 0;
    size_t produced = 0;
    while (produced < outputCapacity) {
        const size_t index = static_cast<size_t>(m_phase);
        if (index >= inputCount) break;
        const double fraction = m_phase - static_cast<double>(index);
        const float a = index == 0 ? m_previous : input[index - 1];
        const float b = input[index];
        output[produced++] = a + (b - a) * static_cast<float>(fraction);
        m_phase += ratio;
    }
    m_phase -= static_cast<double>(inputCount);
    if (m_phase < 0.0) m_phase = 0.0;
    m_previous = input[inputCount - 1];
    return produced;
}

namespace {

constexpr double kCorrelationEnergyFloor = 1.0e-12;
constexpr double kHalfPi = 1.57079632679489661923;
constexpr double kPi = 3.14159265358979323846;

float FiniteSample(float sample) noexcept {
    return std::isfinite(sample) ? sample : 0.0f;
}

double Sinc(double value) noexcept {
    if (std::fabs(value) < 1.0e-12) return 1.0;
    const double angle = kPi * value;
    return std::sin(angle) / angle;
}

} // namespace

BandlimitedResampler::BandlimitedResampler(size_t taps, size_t phases)
    : m_taps(std::clamp<size_t>((taps + 1u) & ~size_t{1}, 8u, 128u)),
      m_phases(std::clamp<size_t>(phases, 32u, 4096u)),
      m_coefficients(m_taps * m_phases, 0.0f),
      m_history(m_taps, 0.0f) {}

bool BandlimitedResampler::Configure(double inputRate, double outputRate) {
    if (!std::isfinite(inputRate) || !std::isfinite(outputRate) ||
        inputRate < 1000.0 || outputRate < 1000.0 ||
        inputRate > 768000.0 || outputRate > 768000.0) {
        return false;
    }

    m_inputRate = inputRate;
    m_outputRate = outputRate;
    m_step = inputRate / outputRate;

    // In the normalized sinc form below, 1.0 represents the source Nyquist
    // bandwidth. Leave a small transition band for finite-tap rejection.
    const double cutoff =
        0.94 * std::min(1.0, outputRate / inputRate);
    const double half = static_cast<double>(m_taps) * 0.5;
    for (size_t phase = 0; phase < m_phases; ++phase) {
        const double fraction =
            static_cast<double>(phase) / static_cast<double>(m_phases);
        double sum = 0.0;
        for (size_t tap = 0; tap < m_taps; ++tap) {
            const double distance =
                fraction + half - 1.0 - static_cast<double>(tap);
            const double normalized = distance / half;
            const double window =
                std::fabs(normalized) <= 1.0
                    ? 0.42 +
                          0.5 * std::cos(kPi * normalized) +
                          0.08 * std::cos(2.0 * kPi * normalized)
                    : 0.0;
            const double coefficient =
                cutoff * Sinc(cutoff * distance) * window;
            m_coefficients[phase * m_taps + tap] =
                static_cast<float>(coefficient);
            sum += coefficient;
        }
        if (!std::isfinite(sum) || std::fabs(sum) < 1.0e-12) {
            m_inputRate = 0.0;
            m_outputRate = 0.0;
            m_step = 0.0;
            return false;
        }
        const float normalization = static_cast<float>(1.0 / sum);
        for (size_t tap = 0; tap < m_taps; ++tap) {
            m_coefficients[phase * m_taps + tap] *= normalization;
        }
    }
    Reset();
    return true;
}

void BandlimitedResampler::Reset() noexcept {
    m_position = 0.0;
    std::fill(m_history.begin(), m_history.end(), 0.0f);
}

float BandlimitedResampler::SampleAt(
    const float* input,
    size_t inputCount,
    int64_t relativeIndex) const noexcept {
    if (relativeIndex >= 0) {
        const uint64_t index = static_cast<uint64_t>(relativeIndex);
        return index < inputCount ? FiniteSample(input[index]) : 0.0f;
    }
    const int64_t historyIndex =
        static_cast<int64_t>(m_history.size()) + relativeIndex;
    return historyIndex >= 0
        ? FiniteSample(m_history[static_cast<size_t>(historyIndex)])
        : 0.0f;
}

void BandlimitedResampler::SaveHistory(
    const float* input,
    size_t inputCount) noexcept {
    if (inputCount >= m_history.size()) {
        const size_t begin = inputCount - m_history.size();
        for (size_t i = 0; i < m_history.size(); ++i) {
            m_history[i] = FiniteSample(input[begin + i]);
        }
        return;
    }
    const size_t retained = m_history.size() - inputCount;
    std::move(
        m_history.end() - static_cast<std::ptrdiff_t>(retained),
        m_history.end(),
        m_history.begin());
    for (size_t i = 0; i < inputCount; ++i) {
        m_history[retained + i] = FiniteSample(input[i]);
    }
}

size_t BandlimitedResampler::Process(
    const float* input,
    size_t inputCount,
    float* output,
    size_t outputCapacity) noexcept {
    if (!input || !output || inputCount == 0 || outputCapacity == 0 ||
        m_step <= 0.0 || !std::isfinite(m_position)) {
        return 0;
    }

    const int64_t half = static_cast<int64_t>(m_taps / 2);
    size_t produced = 0;
    while (produced < outputCapacity) {
        const double floored = std::floor(m_position);
        if (floored < static_cast<double>(
                          std::numeric_limits<int64_t>::min() + half) ||
            floored > static_cast<double>(
                          std::numeric_limits<int64_t>::max() - half)) {
            break;
        }
        const int64_t center = static_cast<int64_t>(floored);
        const int64_t first = center - half + 1;
        const int64_t last = first + static_cast<int64_t>(m_taps) - 1;
        if (first < -static_cast<int64_t>(m_history.size()) ||
            last >= static_cast<int64_t>(inputCount)) {
            break;
        }

        const double fraction = m_position - floored;
        const size_t phase = std::min(
            m_phases - 1,
            static_cast<size_t>(
                fraction * static_cast<double>(m_phases)));
        const float* coefficients =
            m_coefficients.data() + phase * m_taps;
        double sample = 0.0;
        for (size_t tap = 0; tap < m_taps; ++tap) {
            sample += static_cast<double>(
                          SampleAt(input, inputCount,
                                   first + static_cast<int64_t>(tap))) *
                      static_cast<double>(coefficients[tap]);
        }
        output[produced++] = FiniteSample(static_cast<float>(sample));
        m_position += m_step;
    }

    m_position -= static_cast<double>(inputCount);
    SaveHistory(input, inputCount);
    return produced;
}

size_t BandlimitedResampler::ProcessComplete(
    const float* input,
    size_t inputCount,
    float* output,
    size_t outputCount) const noexcept {
    if (!input || !output || inputCount == 0 || outputCount == 0 ||
        m_step <= 0.0 || !std::isfinite(m_step) ||
        m_taps == 0 || m_phases == 0 ||
        m_coefficients.size() != m_taps * m_phases) {
        return 0;
    }

    const long double exactOutput =
        static_cast<long double>(inputCount) *
        static_cast<long double>(m_outputRate) /
        static_cast<long double>(m_inputRate);
    if (!std::isfinite(exactOutput) ||
        exactOutput >
            static_cast<long double>(
                std::numeric_limits<long long>::max())) {
        return 0;
    }
    const size_t expectedOutput =
        static_cast<size_t>(std::llround(exactOutput));
    if (outputCount != expectedOutput ||
        inputCount > std::numeric_limits<size_t>::max() / sizeof(float) ||
        outputCount > std::numeric_limits<size_t>::max() / sizeof(float)) {
        return 0;
    }

    const uintptr_t inputBegin = reinterpret_cast<uintptr_t>(input);
    const uintptr_t outputBegin = reinterpret_cast<uintptr_t>(output);
    const size_t inputBytes = inputCount * sizeof(float);
    const size_t outputBytes = outputCount * sizeof(float);
    if (inputBegin > std::numeric_limits<uintptr_t>::max() - inputBytes ||
        outputBegin > std::numeric_limits<uintptr_t>::max() - outputBytes) {
        return 0;
    }
    const uintptr_t inputEnd = inputBegin + inputBytes;
    const uintptr_t outputEnd = outputBegin + outputBytes;
    if (inputBegin < outputEnd && outputBegin < inputEnd) {
        return 0;
    }

    const int64_t half = static_cast<int64_t>(m_taps / 2);
    const int64_t maximumInput =
        static_cast<int64_t>(inputCount - 1u);
    for (size_t outputIndex = 0; outputIndex < outputCount;
         ++outputIndex) {
        // Centre-to-centre mapping avoids the half-sample bias of mapping the
        // two left edges when the rates differ.
        const double position =
            (static_cast<double>(outputIndex) + 0.5) * m_step - 0.5;
        const double floored = std::floor(position);
        if (!std::isfinite(floored) ||
            floored <
                static_cast<double>(
                    std::numeric_limits<int64_t>::min() + half) ||
            floored >
                static_cast<double>(
                    std::numeric_limits<int64_t>::max() - half)) {
            return 0;
        }
        const int64_t center = static_cast<int64_t>(floored);
        const int64_t first = center - half + 1;
        const double fraction = position - floored;
        const size_t phase = std::min(
            m_phases - 1u,
            static_cast<size_t>(
                fraction * static_cast<double>(m_phases)));
        const float* coefficients =
            m_coefficients.data() + phase * m_taps;
        double sample = 0.0;
        for (size_t tap = 0; tap < m_taps; ++tap) {
            const int64_t source = std::clamp<int64_t>(
                first + static_cast<int64_t>(tap), 0, maximumInput);
            sample +=
                static_cast<double>(
                    FiniteSample(input[static_cast<size_t>(source)])) *
                static_cast<double>(coefficients[tap]);
        }
        output[outputIndex] =
            FiniteSample(static_cast<float>(sample));
    }
    return outputCount;
}

void RMSLevelMatcher::Process(
    const float* inputReference,
    const float* converted,
    float* output,
    size_t count,
    float convertedLevelMix) noexcept {
    if (!inputReference || !converted || !output || count == 0) return;
    convertedLevelMix =
        std::clamp(FiniteSample(convertedLevelMix), 0.0f, 1.0f);

    // The reference bypasses this operation entirely at 1.0.
    if (convertedLevelMix >= 1.0f ||
        count > kMaximumProcessSamples) {
        for (size_t index = 0; index < count; ++index) {
            output[index] = FiniteSample(converted[index]);
        }
        m_lastGain = 1.0f;
        return;
    }

    // librosa.feature.rms(center=True) pads 20 ms of zeros at both ends.
    // Its output frame centers are 0, 10 ms, ... floor(count / hop).
    const size_t frameCount = count / kHopSamples + 1u;
    constexpr int64_t halfWindow =
        static_cast<int64_t>(kWindowSamples / 2u);
    for (size_t frame = 0; frame < frameCount; ++frame) {
        const int64_t frameStart =
            static_cast<int64_t>(frame * kHopSamples) - halfWindow;
        double inputEnergy = 0.0;
        double convertedEnergy = 0.0;
        for (size_t offset = 0; offset < kWindowSamples; ++offset) {
            const int64_t source =
                frameStart + static_cast<int64_t>(offset);
            if (source < 0 ||
                source >= static_cast<int64_t>(count)) {
                continue;
            }
            const float input =
                FiniteSample(inputReference[static_cast<size_t>(source)]);
            const float wet =
                FiniteSample(converted[static_cast<size_t>(source)]);
            inputEnergy += static_cast<double>(input) *
                           static_cast<double>(input);
            convertedEnergy += static_cast<double>(wet) *
                               static_cast<double>(wet);
        }
        m_inputRMS[frame] = static_cast<float>(
            std::sqrt(
                inputEnergy / static_cast<double>(kWindowSamples)));
        m_convertedRMS[frame] = static_cast<float>(
            std::sqrt(
                convertedEnergy / static_cast<double>(kWindowSamples)));
    }

    const float exponent = 1.0f - convertedLevelMix;
    float finalGain = 1.0f;
    for (size_t index = 0; index < count; ++index) {
        // F.interpolate(..., size=count + 1, mode="linear",
        // align_corners=True)[..., :-1].
        const double sourcePosition =
            frameCount > 1u
                ? static_cast<double>(index) *
                      static_cast<double>(frameCount - 1u) /
                      static_cast<double>(count)
                : 0.0;
        const size_t left = static_cast<size_t>(sourcePosition);
        const size_t right =
            std::min(left + 1u, frameCount - 1u);
        const float fraction = static_cast<float>(
            sourcePosition - static_cast<double>(left));
        const float inputRms =
            m_inputRMS[left] +
            (m_inputRMS[right] - m_inputRMS[left]) * fraction;
        const float convertedRms =
            m_convertedRMS[left] +
            (m_convertedRMS[right] - m_convertedRMS[left]) * fraction;
        const float gain = std::pow(
            inputRms / std::max(convertedRms, 1.0e-3f),
            exponent);
        finalGain = std::isfinite(gain) ? gain : 0.0f;
        output[index] = FiniteSample(
            FiniteSample(converted[index]) * finalGain);
    }
    m_lastGain = finalGain;
}

static float NonNegativeFinite(float value) noexcept {
    return std::isfinite(value) && value > 0.0f ? value : 0.0f;
}

bool DecodePitchSalience(
    const float* salience,
    size_t frameCount,
    size_t salienceStride,
    size_t bins,
    int localRadius,
    double firstCent,
    double centSpan,
    bool repeatEdgeBins,
    float confidenceThreshold,
    float* outputHz) noexcept {
    if (!salience || !outputHz || bins == 0 || bins > INT_MAX || salienceStride < bins ||
        (frameCount > 1 && (frameCount - 1) > (SIZE_MAX - bins) / salienceStride) ||
        localRadius < 0 || localRadius > static_cast<int>(bins) ||
        !std::isfinite(firstCent) || !std::isfinite(centSpan) ||
        centSpan < 0.0 ||
        !std::isfinite(confidenceThreshold) ||
        confidenceThreshold < 0.0f) {
        return false;
    }
    for (size_t frame = 0; frame < frameCount; ++frame) {
        const float* row = salience + frame * salienceStride;
        size_t center = 0;
        float confidence = NonNegativeFinite(row[0]);
        for (size_t bin = 1; bin < bins; ++bin) {
            const float candidate = NonNegativeFinite(row[bin]);
            // Strict comparison retains the first bin on a tie, matching
            // torch.max/numpy.argmax.
            if (candidate > confidence) {
                confidence = candidate;
                center = bin;
            }
        }
        if (confidence <= confidenceThreshold) {
            outputHz[frame] = 0.0f;
            continue;
        }

        double weightedCents = 0.0;
        double totalWeight = 0.0;
        for (int64_t delta = -localRadius;
             delta <= localRadius;
             ++delta) {
            const int64_t requested =
                static_cast<int64_t>(center) + delta;
            size_t selected = 0;
            if (repeatEdgeBins) {
                selected = static_cast<size_t>(std::clamp<int64_t>(
                    requested, 0,
                    static_cast<int64_t>(bins - 1)));
            } else {
                if (requested < 0 ||
                    requested >=
                        static_cast<int64_t>(bins)) {
                    continue;
                }
                selected = static_cast<size_t>(requested);
            }
            const double weight =
                static_cast<double>(NonNegativeFinite(row[selected]));
            const double cents = firstCent + centSpan * static_cast<double>(selected) /
            static_cast<double>(bins > 1 ? bins - 1 : 1);
            weightedCents += weight * cents;
            totalWeight += weight;
        }
        if (!(totalWeight > 0.0) ||
            !std::isfinite(weightedCents)) {
            outputHz[frame] = 0.0f;
            continue;
        }
        const double cents = weightedCents / totalWeight;
        const double frequency = 10.0 * std::exp2(cents / 1200.0);
        outputHz[frame] =
            std::isfinite(frequency) && frequency > 0.0
                ? static_cast<float>(frequency)
                : 0.0f;
    }
    return true;
}

SOLA::SOLA(size_t maxWindow)
    : m_overlap(maxWindow, 0.0f),
      m_phaseMagnitude(maxWindow / 2u + 1u, 0.0),
      m_phaseInitial(maxWindow / 2u + 1u, 0.0),
      m_phaseStep(maxWindow / 2u + 1u, 0.0),
      m_phaseAccumulator(maxWindow, 0.0) {}

void SOLA::Reset() noexcept {
    std::fill(m_overlap.begin(), m_overlap.end(), 0.0f);
    m_overlapCount = 0;
    m_lastOffset = 0;
}

size_t SOLA::Process(const float* input, size_t count,
                     float* output, size_t outputCapacity,
                     size_t crossfadeFrames) noexcept {
    // Existing callers feed exactly one block. Keeping search disabled prevents
    // a positive offset from shortening every realtime block.
    return Process(input, count, output, outputCapacity, crossfadeFrames, 0,
                   std::min(count, outputCapacity));
}

size_t SOLA::Process(const float* input, size_t count,
                     float* output, size_t outputCapacity,
                     size_t crossfadeFrames,
                     size_t searchFrames) noexcept {
    return Process(input, count, output, outputCapacity, crossfadeFrames,
                   searchFrames, std::min(count, outputCapacity));
}

size_t SOLA::Process(const float* input, size_t count,
                     float* output, size_t outputCapacity,
                     size_t crossfadeFrames,
                     size_t searchFrames,
                     size_t desiredOutputFrames) noexcept {
    return Process(input, count, output, outputCapacity, crossfadeFrames,
                   searchFrames, desiredOutputFrames, false);
}

size_t SOLA::Process(const float* input, size_t count,
                     float* output, size_t outputCapacity,
                     size_t crossfadeFrames,
                     size_t searchFrames,
                     size_t desiredOutputFrames,
                     bool phaseVocoderCrossfade) noexcept {
    m_lastOffset = 0;
    if (!input || !output || count == 0 || outputCapacity == 0 ||
        desiredOutputFrames == 0) {
        return 0;
    }

    const size_t written =
        std::min({desiredOutputFrames, outputCapacity, count});
    const size_t overlapFrames =
        std::min({crossfadeFrames, m_overlapCount, m_overlap.size(), written});

    // A positive offset is legal only when enough lookahead remains to preserve
    // the requested fixed output size.
    size_t maxOffset = std::min(searchFrames, count - written);
    if (overlapFrames == 0 || maxOffset == 0) {
        maxOffset = 0;
    } else if (maxOffset > count - overlapFrames) {
        maxOffset = count - overlapFrames;
    }

    if (maxOffset != 0) {
        double referenceEnergy = 0.0;
        for (size_t i = 0; i < overlapFrames; ++i) {
            const double sample = static_cast<double>(
                FiniteSample(m_overlap[m_overlapCount - overlapFrames + i]));
            referenceEnergy += sample * sample;
        }

        const double silenceFloor =
            kCorrelationEnergyFloor * static_cast<double>(overlapFrames);
        if (std::isfinite(referenceEnergy) && referenceEnergy > silenceFloor) {
            double bestScore = -2.0;
            size_t bestOffset = 0;
            for (size_t offset = 0; offset <= maxOffset; ++offset) {
                double dot = 0.0;
                double candidateEnergy = 0.0;
                for (size_t i = 0; i < overlapFrames; ++i) {
                    const double reference = static_cast<double>(
                        FiniteSample(
                            m_overlap[m_overlapCount - overlapFrames + i]));
                    const double candidate =
                        static_cast<double>(FiniteSample(input[offset + i]));
                    dot += reference * candidate;
                    candidateEnergy += candidate * candidate;
                }

                if (!std::isfinite(dot) ||
                    !std::isfinite(candidateEnergy) ||
                    candidateEnergy <= silenceFloor) {
                    continue;
                }
                const double denominator =
                    std::sqrt(referenceEnergy * candidateEnergy);
                if (!std::isfinite(denominator) ||
                    denominator <= kCorrelationEnergyFloor) {
                    continue;
                }
                const double score = std::clamp(dot / denominator, -1.0, 1.0);
                // Keep the earliest candidate on an exact/near tie. Besides
                // being deterministic, this minimizes skipped audio.
                if (score > bestScore + 1.0e-12) {
                    bestScore = score;
                    bestOffset = offset;
                }
            }
            m_lastOffset = bestOffset;
        }
    }

    const float* previous =
        m_overlap.data() + (m_overlapCount - overlapFrames);
    const float* current = input + m_lastOffset;
    const bool phaseVocoderApplied =
        phaseVocoderCrossfade && overlapFrames > 1 &&
        PhaseVocoderBlend(previous, current, overlapFrames, output);
    if (!phaseVocoderApplied) {
        for (size_t i = 0; i < overlapFrames; ++i) {
            double phase = kHalfPi * 0.5;
            if (overlapFrames > 1) {
                phase = kHalfPi * static_cast<double>(i) /
                        static_cast<double>(overlapFrames - 1);
            }
            const double sine = std::sin(phase);
            const double cosine = std::cos(phase);
            const float fadeIn = static_cast<float>(sine * sine);
            const float fadeOut = static_cast<float>(cosine * cosine);
            const float mixed =
                FiniteSample(previous[i]) * fadeOut +
                FiniteSample(current[i]) * fadeIn;
            output[i] = FiniteSample(mixed);
        }
    }
    for (size_t i = overlapFrames; i < written; ++i) {
        output[i] = FiniteSample(input[m_lastOffset + i]);
    }

    SaveNextOverlap(input, count, m_lastOffset + written,
                    output, written, crossfadeFrames);
    return written;
}

bool SOLA::PhaseVocoderBlend(const float* previous,
                             const float* current,
                             size_t count,
                             float* output) noexcept {
    if (!previous || !current || !output || count < 2 ||
        count > m_phaseAccumulator.size()) {
        return false;
    }
    const size_t binCount = count / 2u + 1u;
    if (binCount > m_phaseMagnitude.size()) return false;

    const double inverseCount = 1.0 / static_cast<double>(count);
    const double twoPi = 2.0 * kPi;
    for (size_t bin = 0; bin < binCount; ++bin) {
        const double angleStep =
            -twoPi * static_cast<double>(bin) * inverseCount;
        const double stepCosine = std::cos(angleStep);
        const double stepSine = std::sin(angleStep);
        double oscillatorCosine = 1.0;
        double oscillatorSine = 0.0;
        double previousReal = 0.0;
        double previousImaginary = 0.0;
        double currentReal = 0.0;
        double currentImaginary = 0.0;

        for (size_t sample = 0; sample < count; ++sample) {
            const double phase =
                kHalfPi * static_cast<double>(sample) /
                static_cast<double>(count - 1u);
            const double fadeIn = std::sin(phase);
            const double fadeOut = std::cos(phase);
            const double window = fadeIn * fadeOut;
            const double a =
                static_cast<double>(FiniteSample(previous[sample])) * window;
            const double b =
                static_cast<double>(FiniteSample(current[sample])) * window;
            previousReal += a * oscillatorCosine;
            previousImaginary += a * oscillatorSine;
            currentReal += b * oscillatorCosine;
            currentImaginary += b * oscillatorSine;

            const double nextCosine =
                oscillatorCosine * stepCosine -
                oscillatorSine * stepSine;
            oscillatorSine =
                oscillatorSine * stepCosine +
                oscillatorCosine * stepSine;
            oscillatorCosine = nextCosine;
            if ((sample & 255u) == 255u) {
                const double norm = std::hypot(
                    oscillatorCosine, oscillatorSine);
                if (std::isfinite(norm) && norm > 0.0) {
                    oscillatorCosine /= norm;
                    oscillatorSine /= norm;
                }
            }
        }

        double magnitude =
            std::hypot(previousReal, previousImaginary) +
            std::hypot(currentReal, currentImaginary);
        const bool hasMirroredNegativeBin =
            bin != 0u && (count % 2u != 0u || bin != count / 2u);
        if (hasMirroredNegativeBin) magnitude *= 2.0;
        const double previousPhase =
            std::atan2(previousImaginary, previousReal);
        const double currentPhase =
            std::atan2(currentImaginary, currentReal);
        const double deltaPhase =
            std::remainder(currentPhase - previousPhase, twoPi);
        m_phaseMagnitude[bin] =
            std::isfinite(magnitude) ? magnitude : 0.0;
        m_phaseInitial[bin] =
            std::isfinite(previousPhase) ? previousPhase : 0.0;
        m_phaseStep[bin] =
            (twoPi * static_cast<double>(bin) + deltaPhase) *
            inverseCount;
    }

    std::fill_n(m_phaseAccumulator.data(), count, 0.0);
    for (size_t bin = 0; bin < binCount; ++bin) {
        double oscillatorCosine = std::cos(m_phaseInitial[bin]);
        double oscillatorSine = std::sin(m_phaseInitial[bin]);
        const double stepCosine = std::cos(m_phaseStep[bin]);
        const double stepSine = std::sin(m_phaseStep[bin]);
        const double magnitude = m_phaseMagnitude[bin];
        for (size_t sample = 0; sample < count; ++sample) {
            m_phaseAccumulator[sample] += magnitude * oscillatorCosine;
            const double nextCosine =
                oscillatorCosine * stepCosine -
                oscillatorSine * stepSine;
            oscillatorSine =
                oscillatorSine * stepCosine +
                oscillatorCosine * stepSine;
            oscillatorCosine = nextCosine;
            if ((sample & 255u) == 255u) {
                const double norm = std::hypot(
                    oscillatorCosine, oscillatorSine);
                if (std::isfinite(norm) && norm > 0.0) {
                    oscillatorCosine /= norm;
                    oscillatorSine /= norm;
                }
            }
        }
    }

    for (size_t sample = 0; sample < count; ++sample) {
        const double phase =
            kHalfPi * static_cast<double>(sample) /
            static_cast<double>(count - 1u);
        const double fadeIn = std::sin(phase);
        const double fadeOut = std::cos(phase);
        const double window = fadeIn * fadeOut;
        const double blended =
            static_cast<double>(FiniteSample(previous[sample])) *
                fadeOut * fadeOut * fadeOut * fadeOut +
            static_cast<double>(FiniteSample(current[sample])) *
                fadeIn * fadeIn * fadeIn * fadeIn +
            m_phaseAccumulator[sample] * window * inverseCount;
        output[sample] =
            FiniteSample(static_cast<float>(blended));
    }
    return true;
}

void SOLA::SaveNextOverlap(const float* input, size_t inputCount,
                           size_t alignedOutputEnd,
                           const float* output, size_t outputCount,
                           size_t overlapFrames) noexcept {
    const size_t requested = std::min(overlapFrames, m_overlap.size());
    if (requested == 0) {
        m_overlapCount = 0;
        return;
    }

    // The streaming producer supplies future overlap after the emitted block.
    // Prefer that region so the next NCC compares against un-emitted lookahead.
    if (alignedOutputEnd < inputCount) {
        m_overlapCount =
            std::min(requested, inputCount - alignedOutputEnd);
        for (size_t i = 0; i < m_overlapCount; ++i) {
            m_overlap[i] = FiniteSample(input[alignedOutputEnd + i]);
        }
        return;
    }

    // Legacy/pass-through callers have no lookahead. Retaining the emitted tail
    // preserves the old crossfade behavior without allocating or dropping
    // frames.
    m_overlapCount = std::min(requested, outputCount);
    const size_t begin = outputCount - m_overlapCount;
    for (size_t i = 0; i < m_overlapCount; ++i) {
        m_overlap[i] = FiniteSample(output[begin + i]);
    }
}

float PeakDb(const float* samples, size_t count) noexcept {
    float peak = 0.0f;
    for (size_t i = 0; i < count; ++i) peak = std::max(peak, std::fabs(samples[i]));
    return 20.0f * std::log10(std::max(peak, 1.0e-7f));
}

} // namespace Stellaria::SOF::Audio
