#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace auralis {

struct ZipEntry {
    std::string name;
    uint16_t compression = 0;
    uint32_t crc32 = 0;
    uint64_t compressedSize = 0;
    uint64_t uncompressedSize = 0;
    uint64_t localHeaderOffset = 0;
};

class ZipStoredArchive {
public:
    bool Open(const std::filesystem::path& path, std::string* error);
    const std::vector<ZipEntry>& Entries() const { return m_entries; }
    bool Read(const ZipEntry& entry, std::vector<uint8_t>* bytes, std::string* error) const;
    // Resolves the immutable payload range of a stored entry without copying
    // it. The returned range is suitable for BasicX's bounded file-backed
    // persistent resource upload after the caller verifies the entry CRC.
    bool ResolveStoredDataRange(const ZipEntry& entry, uint64_t* fileOffset,
                                uint64_t* byteLength,
                                std::string* error) const;
    const ZipEntry* FindSuffix(const std::string& suffix) const;

private:
    std::filesystem::path m_path;
    std::vector<ZipEntry> m_entries;
};

} // namespace auralis
