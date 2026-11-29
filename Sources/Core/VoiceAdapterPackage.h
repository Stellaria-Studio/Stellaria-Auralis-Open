#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace auralis {

struct VoiceAdapterPackage {
    std::string character;
    std::string architecture;
    std::string compatibleFoundation;
    std::vector<float> voice;
    bool internalOnly = true;
    bool rightsConfirmed = false;
};

// Safe, pickle-free reader for AVF's portable `.ava` voice-only package.
// Exactly manifest.json and tensors/voice.float32le are accepted.
bool LoadVoiceAdapterPackage(const std::filesystem::path& path,
                             uint32_t expectedDimensions,
                             VoiceAdapterPackage* package,
                             std::string* error);

} // namespace auralis
