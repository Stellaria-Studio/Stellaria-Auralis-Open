#include "SharedAudioRing.h"

#include <SOF/Audio/SpscAudioRingView.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <grp.h>
#include <new>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace auralis {
namespace {

constexpr uint32_t kMagic = 0x4155524cu; // AURL
constexpr uint32_t kVersion = 1;
constexpr const char* kCoreAudioServiceAccount = "_coreaudiod";

struct alignas(64) Header {
    uint32_t magic = kMagic;
    uint32_t version = kVersion;
    uint32_t sampleRate = 48000;
    uint32_t channels = 1;
    uint32_t capacityFrames = 0;
    uint32_t reserved[11]{};
    alignas(64) std::atomic<uint64_t> writeFrame{0};
    alignas(64) std::atomic<uint64_t> readFrame{0};
    alignas(64) std::atomic<uint64_t> xruns{0};
};

bool IsVirtualMicrophoneCapabilityName(const std::string& name) {
    const std::string prefix = kAuralisVirtualMicSharedRingPrefix;
    if (name.size() !=
            prefix.size() +
                kAuralisVirtualMicSharedRingTokenHexCharacters ||
        name.compare(0, prefix.size(), prefix) != 0) {
        return false;
    }
    return std::all_of(
        name.begin() + static_cast<std::ptrdiff_t>(prefix.size()),
        name.end(),
        [](char value) {
            return (value >= '0' && value <= '9') ||
                   (value >= 'a' && value <= 'f');
        });
}

} // namespace

struct SharedAudioRing::Impl {
    int descriptor = -1;
    void* mapping = MAP_FAILED;
    size_t mappingBytes = 0;
    Header* header = nullptr;
    float* samples = nullptr;
    Role role = Role::Reader;
    std::string name;
    bool ownsName = false;
};

SharedAudioRing::SharedAudioRing() : m_impl(std::make_unique<Impl>()) {}
SharedAudioRing::~SharedAudioRing() { Close(); }

bool SharedAudioRing::Open(const std::string& name,
                           Role role,
                           uint32_t capacityFrames,
                           std::string* error) {
    Close();
    if (name.empty() || name.front() != '/' || capacityFrames < 1024) {
        if (error) *error = "invalid shared audio ring configuration";
        return false;
    }
    if (role == Role::Writer &&
        IsVirtualMicrophoneCapabilityName(name)) {
        if (error) {
            *error = "virtual microphone rings must be created by the "
                     "installed _coreaudiod capability helper";
        }
        return false;
    }
    const int flags =
        role == Role::Writer ? O_CREAT | O_EXCL | O_RDWR : O_RDWR;
    const int descriptor = shm_open(name.c_str(), flags, 0600);
    if (descriptor < 0) {
        if (error) *error = "shm_open failed: " + std::string(std::strerror(errno));
        return false;
    }
    const size_t bytes = sizeof(Header) +
                         static_cast<size_t>(capacityFrames) * sizeof(float);
    if (role == Role::Writer && ftruncate(descriptor, static_cast<off_t>(bytes)) != 0) {
        if (error) *error = "ftruncate failed: " + std::string(std::strerror(errno));
        close(descriptor);
        shm_unlink(name.c_str());
        return false;
    }
    void* mapping = mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                         MAP_SHARED, descriptor, 0);
    if (mapping == MAP_FAILED) {
        if (error) *error = "mmap failed: " + std::string(std::strerror(errno));
        close(descriptor);
        if (role == Role::Writer) shm_unlink(name.c_str());
        return false;
    }
    auto* header = static_cast<Header*>(mapping);
    if (role == Role::Writer) {
        new (header) Header();
        header->capacityFrames = capacityFrames;
    } else if (header->magic != kMagic || header->version != kVersion ||
               header->capacityFrames != capacityFrames) {
        if (error) *error = "shared audio ring ABI mismatch";
        munmap(mapping, bytes);
        close(descriptor);
        return false;
    }
    m_impl->descriptor = descriptor;
    m_impl->mapping = mapping;
    m_impl->mappingBytes = bytes;
    m_impl->header = header;
    m_impl->samples = reinterpret_cast<float*>(
        static_cast<unsigned char*>(mapping) + sizeof(Header));
    m_impl->role = role;
    m_impl->name = name;
    m_impl->ownsName = role == Role::Writer;
    return true;
}

bool SharedAudioRing::OpenPrecreatedWriter(
    const std::string& name,
    uint32_t capacityFrames,
    std::string* error) {
    Close();
    if (!IsVirtualMicrophoneCapabilityName(name) ||
        capacityFrames < 1024u || capacityFrames > 480000u) {
        if (error) *error = "invalid virtual microphone capability";
        return false;
    }

    group* serviceGroup = getgrnam(kCoreAudioServiceAccount);
    if (!serviceGroup) {
        if (error) *error = "cannot resolve the _coreaudiod group";
        return false;
    }
    const int descriptor = shm_open(name.c_str(), O_RDWR, 0);
    if (descriptor < 0) {
        if (error) {
            *error = "cannot open precreated capability ring: " +
                     std::string(std::strerror(errno));
        }
        return false;
    }

    struct stat status {};
    const size_t bytes = sizeof(Header) +
                         static_cast<size_t>(capacityFrames) * sizeof(float);
    const long pageSizeValue = sysconf(_SC_PAGESIZE);
    if (pageSizeValue <= 0) {
        if (error) {
            *error = "cannot resolve the Darwin shared-memory page size";
        }
        close(descriptor);
        shm_unlink(name.c_str());
        return false;
    }
    const size_t pageSize = static_cast<size_t>(pageSizeValue);
    const size_t allocatedBytes =
        ((bytes + pageSize - 1u) / pageSize) * pageSize;
    const bool trusted =
        fstat(descriptor, &status) == 0 &&
        status.st_uid == geteuid() &&
        status.st_gid == serviceGroup->gr_gid &&
        (status.st_mode & 0777) == 0660 &&
        status.st_size == static_cast<off_t>(allocatedBytes);
    if (!trusted) {
        if (error) {
            *error = "precreated capability ring owner, group, mode, or size "
                     "did not match the installed helper contract";
        }
        close(descriptor);
        shm_unlink(name.c_str());
        return false;
    }

    void* mapping = mmap(
        nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, descriptor, 0);
    if (mapping == MAP_FAILED) {
        if (error) {
            *error = "cannot map precreated capability ring: " +
                     std::string(std::strerror(errno));
        }
        close(descriptor);
        shm_unlink(name.c_str());
        return false;
    }
    auto* header = static_cast<Header*>(mapping);
    if (header->magic != kMagic || header->version != kVersion ||
        header->sampleRate != 48000u || header->channels != 1u ||
        header->capacityFrames != capacityFrames) {
        if (error) *error = "precreated capability ring ABI mismatch";
        munmap(mapping, bytes);
        close(descriptor);
        shm_unlink(name.c_str());
        return false;
    }

    m_impl->descriptor = descriptor;
    m_impl->mapping = mapping;
    m_impl->mappingBytes = bytes;
    m_impl->header = header;
    m_impl->samples = reinterpret_cast<float*>(
        static_cast<unsigned char*>(mapping) + sizeof(Header));
    m_impl->role = Role::Writer;
    m_impl->name = name;
    m_impl->ownsName = true;
    return true;
}

void SharedAudioRing::Close() {
    if (!m_impl) return;
    if (m_impl->mapping != MAP_FAILED) {
        munmap(m_impl->mapping, m_impl->mappingBytes);
    }
    if (m_impl->descriptor >= 0) close(m_impl->descriptor);
    if (m_impl->ownsName && !m_impl->name.empty()) {
        shm_unlink(m_impl->name.c_str());
    }
    m_impl = std::make_unique<Impl>();
}

size_t SharedAudioRing::Push(const float* source, size_t frames) noexcept {
    if (!m_impl || !m_impl->header || m_impl->role != Role::Writer || !source) return 0;
    Header& header = *m_impl->header;
    return Stellaria::SOF::Audio::SpscAudioRingView(
        m_impl->samples, header.capacityFrames, header.writeFrame, header.readFrame,
        header.xruns).Push(source, frames);
}

size_t SharedAudioRing::Pop(float* destination, size_t frames) noexcept {
    if (!m_impl || !m_impl->header || m_impl->role != Role::Reader || !destination) return 0;
    Header& header = *m_impl->header;
    return Stellaria::SOF::Audio::SpscAudioRingView(
        m_impl->samples, header.capacityFrames, header.writeFrame, header.readFrame,
        header.xruns).Pop(destination, frames);
}

uint64_t SharedAudioRing::Xruns() const noexcept {
    return m_impl && m_impl->header
        ? m_impl->header->xruns.load(std::memory_order_relaxed)
        : 0;
}

bool SharedAudioRing::IsOpen() const noexcept {
    return m_impl && m_impl->header;
}

} // namespace auralis
