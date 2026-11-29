#include "AudioDSP.h"

#include <array>
#include <cmath>
#include <iostream>

int main() {
    const auto fcpe = auralis::FCPEMelConfig();
    const auto rmvpe = auralis::RMVPEMelConfig();
    if (fcpe.reflectPadLeft != 432 || !fcpe.tailRepeatToInputCadence ||
        rmvpe.minFrequencyHz != 30 || rmvpe.layout != auralis::AudioSTFTMelLayout::MelMajor)
        return 1;

    constexpr double rmvpeCenterCents = 1997.3794084376191;
    std::array<float, 362> bins{};
    bins[0] = 1.f;
    bins[1] = .5f;
    float f0 = 0;
    if (!auralis::DecodeRMVPESalience(bins.data(), 1, bins.size(), .25f, &f0) ||
        std::abs(f0 - 10.0 * std::exp2((rmvpeCenterCents + 20.0 / 3.0) / 1200.0)) > 1e-4)
        return 2;
    if (!auralis::DecodeFCPESalience(bins.data(), 1, bins.size(), .25f, &f0) ||
        f0 <= 32.7f || f0 >= 33.f) return 3;

    const std::array<float, 3> source{0.f, 220.f, 440.f};
    std::array<float, 3> destination{};
    std::array<int64_t, 3> coarse{};
    auralis::PrepareRVCF0(source.data(), source.size(), 12.f, coarse.data(), destination.data());
    if (destination != std::array<float, 3>{0.f, 440.f, 880.f} ||
        coarse[0] != 1 || coarse[1] >= coarse[2]) return 4;
    std::cout << "Auralis mel presets, pitch decoding and semitone quantization passed\n";
}
