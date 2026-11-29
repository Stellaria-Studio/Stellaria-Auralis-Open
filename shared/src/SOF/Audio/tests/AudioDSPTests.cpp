#include <SOF/Audio/AudioDSP.h>
#include <SOF/Audio/LockFreeRingBuffer.h>
#include <SOF/Audio/SpscAudioRingView.h>

#include <array>
#include <cmath>
#include <iostream>
#include <limits>

using namespace Stellaria::SOF::Audio;

bool CheckSharedRing() {
    std::array<float, 5> samples{};
    std::atomic<uint64_t> write{}, read{}, xruns{};
    SpscAudioRingView ring(samples.data(), samples.size(), write, read, xruns);
    const std::array<float, 6> input{1, 2, 3, 4, 5, 6};
    std::array<float, 6> output{};
    if (ring.Push(input.data(), 3) != 3 || ring.Pop(output.data(), 2) != 2 ||
        output[0] != 1 || output[1] != 2 || ring.Push(input.data() + 2, 4) != 4 ||
        ring.Push(input.data(), 1) != 0 || ring.Pop(output.data(), 6) != 5) return false;
    if (output != std::array<float, 6>{3, 3, 4, 5, 6, 0} || xruns != 2) return false;
    LockFreeRingBuffer<float> local(5);
    if (!local.PushExact(input.data(), 3) || local.PushExact(input.data(), 3) ||
        local.PopExact(output.data(), 4) || local.Available() != 3 ||
        !local.PopExact(output.data(), 2) || !local.PushExact(input.data() + 2, 4) ||
        !local.PopExact(output.data(), 5)) return false;
    return output == std::array<float, 6>{3, 3, 4, 5, 6, 0};
}

bool CheckPitchAndMel() {
    const std::array<float, 8> salience{1, .5f, 0, 0, 0, .1f, .2f, 0};
    std::array<float, 2> output{};
    if (!DecodePitchSalience(salience.data(), 2, 4, 3, 1,
                            0, 2400, false, .4f, output.data())) return false;
    if (std::abs(output[0] - 10.f * std::exp2(1.f / 3.f)) > 1e-4f || output[1] != 0.f)
        return false;
    if (DecodePitchSalience(salience.data(), std::numeric_limits<size_t>::max(),
                            4, 3, 1, 0, 2400, true, .4f, output.data())) return false;
    AudioSTFTMelConfig config;
    config.sampleRate = 48000;
    config.minFrequencyHz = 80;
    config.maxFrequencyHz = 23000;
    AudioSTFTMel mel;
    std::array<float, 2048> silence{};
    if (!mel.Configure(config, silence.size())) return false;
    std::vector<float> spectrum(mel.RequiredOutputElements(silence.size()));
    return !spectrum.empty() &&
        mel.Process(silence.data(), silence.size(), spectrum.data(), spectrum.size()) &&
        std::all_of(spectrum.begin(), spectrum.end(), [](float sample) { return std::isfinite(sample); });
}

int main() {
    if (!CheckSharedRing()) {
        std::cerr << "Shared PCM ring violated FIFO order or xrun accounting\n";
        return 1;
    }
    if (!CheckPitchAndMel()) {
        std::cerr << "Pitch or configurable mel analysis failed\n";
        return 1;
    }
}
