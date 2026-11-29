#include "ZipStoredArchive.h"

#include <algorithm>
#include <fstream>
#include <limits>

namespace auralis {
namespace {

uint16_t U16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t U32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

bool ReadAt(std::ifstream& stream, uint64_t offset, void* destination, size_t size) {
    stream.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    return stream.read(static_cast<char*>(destination),
                       static_cast<std::streamsize>(size)).good();
}

uint32_t CRC32(const uint8_t* bytes, size_t size) {
    uint32_t crc = 0xffffffffu;
    for (size_t index = 0; index < size; ++index) {
        crc ^= bytes[index];
        for (uint32_t bit = 0; bit < 8u; ++bit)
            crc = (crc >> 1u) ^ (0xedb88320u &
                static_cast<uint32_t>(-static_cast<int32_t>(crc & 1u)));
    }
    return ~crc;
}

} // namespace

bool ZipStoredArchive::Open(const std::filesystem::path& path, std::string* error) {
    m_path.clear();
    m_entries.clear();
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        if (error) *error = "cannot open checkpoint";
        return false;
    }
    stream.seekg(0, std::ios::end);
    const uint64_t fileSize = static_cast<uint64_t>(stream.tellg());
    const uint64_t tailSize = std::min<uint64_t>(fileSize, 65557);
    std::vector<uint8_t> tail(static_cast<size_t>(tailSize));
    if (!ReadAt(stream, fileSize - tailSize, tail.data(), tail.size())) {
        if (error) *error = "cannot read ZIP footer";
        return false;
    }

    size_t eocd = std::numeric_limits<size_t>::max();
    for (size_t i = tail.size() >= 22 ? tail.size() - 22 : 0; ; --i) {
        if (i + 4 <= tail.size() && U32(tail.data() + i) == 0x06054b50u) {
            eocd = i;
            break;
        }
        if (i == 0) break;
    }
    if (eocd == std::numeric_limits<size_t>::max()) {
        if (error) *error = "legacy or malformed checkpoint: ZIP directory missing";
        return false;
    }

    const uint16_t entryCount = U16(tail.data() + eocd + 10);
    const uint32_t directorySize = U32(tail.data() + eocd + 12);
    const uint32_t directoryOffset = U32(tail.data() + eocd + 16);
    if (static_cast<uint64_t>(directoryOffset) + directorySize > fileSize) {
        if (error) *error = "ZIP directory is out of bounds";
        return false;
    }

    std::vector<uint8_t> directory(directorySize);
    if (!ReadAt(stream, directoryOffset, directory.data(), directory.size())) {
        if (error) *error = "cannot read ZIP directory";
        return false;
    }
    size_t cursor = 0;
    for (uint16_t i = 0; i < entryCount; ++i) {
        if (cursor + 46 > directory.size() ||
            U32(directory.data() + cursor) != 0x02014b50u) {
            if (error) *error = "invalid ZIP central-directory entry";
            return false;
        }
        const uint16_t flags = U16(directory.data() + cursor + 8);
        const uint16_t compression = U16(directory.data() + cursor + 10);
        const uint16_t nameLength = U16(directory.data() + cursor + 28);
        const uint16_t extraLength = U16(directory.data() + cursor + 30);
        const uint16_t commentLength = U16(directory.data() + cursor + 32);
        const size_t recordSize = 46u + nameLength + extraLength + commentLength;
        if (cursor + recordSize > directory.size() || (flags & 0x1u) != 0) {
            if (error) *error = "encrypted or truncated ZIP entry rejected";
            return false;
        }
        ZipEntry entry;
        entry.compression = compression;
        entry.crc32 = U32(directory.data() + cursor + 16);
        entry.compressedSize = U32(directory.data() + cursor + 20);
        entry.uncompressedSize = U32(directory.data() + cursor + 24);
        entry.localHeaderOffset = U32(directory.data() + cursor + 42);
        entry.name.assign(reinterpret_cast<const char*>(directory.data() + cursor + 46),
                          nameLength);
        if (entry.name.find("..") != std::string::npos ||
            (!entry.name.empty() && entry.name.front() == '/')) {
            if (error) *error = "unsafe ZIP path rejected";
            return false;
        }
        m_entries.push_back(std::move(entry));
        cursor += recordSize;
    }
    m_path = path;
    return true;
}

bool ZipStoredArchive::Read(const ZipEntry& entry,
                            std::vector<uint8_t>* bytes,
                            std::string* error) const {
    if (!bytes || m_path.empty()) return false;
    if (entry.compression != 0 || entry.compressedSize != entry.uncompressedSize) {
        if (error) *error = "only deterministic stored PyTorch ZIP entries are accepted";
        return false;
    }
    if (entry.uncompressedSize > (1ull << 34)) {
        if (error) *error = "checkpoint entry exceeds safety limit";
        return false;
    }
    std::ifstream stream(m_path, std::ios::binary);
    uint8_t header[30];
    if (!ReadAt(stream, entry.localHeaderOffset, header, sizeof(header)) ||
        U32(header) != 0x04034b50u) {
        if (error) *error = "invalid ZIP local header";
        return false;
    }
    const uint16_t nameLength = U16(header + 26);
    const uint16_t extraLength = U16(header + 28);
    const uint64_t offset = entry.localHeaderOffset + 30u + nameLength + extraLength;
    bytes->resize(static_cast<size_t>(entry.uncompressedSize));
    if (!bytes->empty() && !ReadAt(stream, offset, bytes->data(), bytes->size())) {
        if (error) *error = "cannot read checkpoint entry";
        return false;
    }
    if (CRC32(bytes->data(), bytes->size()) != entry.crc32) {
        bytes->clear();
        if (error) *error = "ZIP entry checksum mismatch";
        return false;
    }
    return true;
}

bool ZipStoredArchive::ResolveStoredDataRange(const ZipEntry& entry,
                                              uint64_t* fileOffset,
                                              uint64_t* byteLength,
                                              std::string* error) const {
    if (!fileOffset || !byteLength || m_path.empty()) {
        if (error) *error = "stored ZIP range destination is invalid";
        return false;
    }
    const auto owned = std::find_if(
        m_entries.begin(), m_entries.end(), [&](const ZipEntry& candidate) {
            return candidate.name == entry.name &&
                   candidate.localHeaderOffset == entry.localHeaderOffset &&
                   candidate.compressedSize == entry.compressedSize &&
                   candidate.uncompressedSize == entry.uncompressedSize &&
                   candidate.crc32 == entry.crc32;
        });
    if (owned == m_entries.end()) {
        if (error) *error = "stored ZIP entry does not belong to this archive";
        return false;
    }
    if (entry.compression != 0 ||
        entry.compressedSize != entry.uncompressedSize) {
        if (error) {
            *error =
                "only deterministic stored PyTorch ZIP entries are accepted";
        }
        return false;
    }
    std::ifstream stream(m_path, std::ios::binary);
    uint8_t header[30];
    if (!ReadAt(stream, entry.localHeaderOffset, header, sizeof(header)) ||
        U32(header) != 0x04034b50u) {
        if (error) *error = "invalid ZIP local header";
        return false;
    }
    const uint16_t nameLength = U16(header + 26);
    const uint16_t extraLength = U16(header + 28);
    std::vector<uint8_t> localName(nameLength);
    if ((nameLength != 0u &&
         !ReadAt(stream, entry.localHeaderOffset + 30u, localName.data(),
                 localName.size())) ||
        std::string(localName.begin(), localName.end()) != entry.name ||
        U16(header + 8) != entry.compression) {
        if (error) {
            *error =
                "stored ZIP local header diverges from the central directory";
        }
        return false;
    }
    const uint64_t metadataBytes =
        30u + static_cast<uint64_t>(nameLength) +
        static_cast<uint64_t>(extraLength);
    if (entry.localHeaderOffset >
        std::numeric_limits<uint64_t>::max() - metadataBytes) {
        if (error) *error = "stored ZIP payload offset overflows";
        return false;
    }
    const uint64_t offset = entry.localHeaderOffset + metadataBytes;
    std::error_code sizeError;
    const uint64_t archiveBytes = std::filesystem::file_size(m_path, sizeError);
    if (sizeError || offset > archiveBytes ||
        entry.uncompressedSize > archiveBytes - offset) {
        if (error) *error = "stored ZIP payload range leaves the archive";
        return false;
    }
    *fileOffset = offset;
    *byteLength = entry.uncompressedSize;
    if (error) error->clear();
    return true;
}

const ZipEntry* ZipStoredArchive::FindSuffix(const std::string& suffix) const {
    for (const ZipEntry& entry : m_entries) {
        if (entry.name.size() >= suffix.size() &&
            entry.name.compare(entry.name.size() - suffix.size(), suffix.size(), suffix) == 0) {
            return &entry;
        }
    }
    return nullptr;
}

} // namespace auralis
