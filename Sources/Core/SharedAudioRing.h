#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace auralis {

class SharedAudioRing {
public:
    enum class Role { Writer, Reader };

    SharedAudioRing();
    ~SharedAudioRing();
    bool Open(const std::string& name, Role role, uint32_t capacityFrames,
              std::string* error);
    bool OpenPrecreatedWriter(const std::string& name,
                              uint32_t capacityFrames,
                              std::string* error);
    void Close();
    size_t Push(const float* source, size_t frames) noexcept;
    size_t Pop(float* destination, size_t frames) noexcept;
    uint64_t Xruns() const noexcept;
    bool IsOpen() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

constexpr const char* kAuralisVirtualMicSharedRingPrefix =
    "/avm.";
constexpr size_t kAuralisVirtualMicSharedRingTokenHexCharacters = 24u;

} // namespace auralis
