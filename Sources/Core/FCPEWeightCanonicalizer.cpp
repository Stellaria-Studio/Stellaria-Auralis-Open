#include "FCPEWeightCanonicalizer.h"
#include "nlohmann/json.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <string_view>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(__APPLE__)
#include <sys/stdio.h>
#endif

namespace auralis {
namespace {

constexpr size_t kStreamChunkBytes = 64 * 1024;
constexpr uint64_t kMaximumCheckpointBytes = 512ull * 1024ull * 1024ull;
constexpr uint64_t kMaximumCanonicalBytes = 256ull * 1024ull * 1024ull;
constexpr uint64_t kMaximumManifestBytes = 512ull * 1024ull;
constexpr uint32_t kExpectedEntryCount = 77;
constexpr uint32_t kExpectedStorageCount = 73;

bool Fail(std::string message, std::string *error) {
  if (error)
    *error = std::move(message);
  return false;
}

bool CheckedAdd(uint64_t left, uint64_t right, uint64_t *result) {
  if (!result || right > std::numeric_limits<uint64_t>::max() - left)
    return false;
  *result = left + right;
  return true;
}

class ScopedFD {
public:
  ScopedFD() = default;
  explicit ScopedFD(int descriptor) : m_descriptor(descriptor) {}
  ~ScopedFD() {
    if (m_descriptor >= 0)
      close(m_descriptor);
  }
  ScopedFD(const ScopedFD &) = delete;
  ScopedFD &operator=(const ScopedFD &) = delete;
  ScopedFD(ScopedFD &&other) noexcept : m_descriptor(other.m_descriptor) {
    other.m_descriptor = -1;
  }
  ScopedFD &operator=(ScopedFD &&other) noexcept {
    if (this != &other) {
      if (m_descriptor >= 0)
        close(m_descriptor);
      m_descriptor = other.m_descriptor;
      other.m_descriptor = -1;
    }
    return *this;
  }
  int Get() const { return m_descriptor; }
  explicit operator bool() const { return m_descriptor >= 0; }

private:
  int m_descriptor = -1;
};

bool ReadExact(int descriptor, uint64_t offset, void *destination,
               size_t byteCount, std::string *error) {
  auto *output = static_cast<uint8_t *>(destination);
  while (byteCount != 0) {
    if (offset >
        static_cast<uint64_t>(std::numeric_limits<off_t>::max())) {
      return Fail("FCPE ZIP offset exceeds the platform range", error);
    }
    const ssize_t count =
        pread(descriptor, output, byteCount, static_cast<off_t>(offset));
    if (count <= 0)
      return Fail("FCPE ZIP changed or became truncated", error);
    output += count;
    offset += static_cast<uint64_t>(count);
    byteCount -= static_cast<size_t>(count);
  }
  return true;
}

uint16_t U16(const uint8_t *bytes) {
  return static_cast<uint16_t>(
      bytes[0] | (static_cast<uint16_t>(bytes[1]) << 8));
}

uint32_t U32(const uint8_t *bytes) {
  return static_cast<uint32_t>(bytes[0]) |
         (static_cast<uint32_t>(bytes[1]) << 8) |
         (static_cast<uint32_t>(bytes[2]) << 16) |
         (static_cast<uint32_t>(bytes[3]) << 24);
}

uint64_t U64(const uint8_t *bytes) {
  return static_cast<uint64_t>(U32(bytes)) |
         (static_cast<uint64_t>(U32(bytes + 4)) << 32);
}

uint32_t RotateRight(uint32_t value, uint32_t amount) {
  return (value >> amount) | (value << (32 - amount));
}

class SHA256 {
public:
  void Update(const void *bytes, size_t byteCount) {
    const auto *input = static_cast<const uint8_t *>(bytes);
    m_totalBytes += byteCount;
    while (byteCount != 0) {
      const size_t copied =
          std::min(byteCount, m_block.size() - m_blockBytes);
      std::memcpy(m_block.data() + m_blockBytes, input, copied);
      m_blockBytes += copied;
      input += copied;
      byteCount -= copied;
      if (m_blockBytes == m_block.size()) {
        Transform(m_block.data());
        m_blockBytes = 0;
      }
    }
  }

  std::string FinishHex() {
    const uint64_t bitCount = m_totalBytes * 8;
    const uint8_t marker = 0x80;
    Update(&marker, 1);
    const uint8_t zero = 0;
    while (m_blockBytes != 56)
      Update(&zero, 1);
    std::array<uint8_t, 8> length{};
    for (size_t index = 0; index < length.size(); ++index) {
      length[length.size() - index - 1] =
          static_cast<uint8_t>(bitCount >> (index * 8));
    }
    Update(length.data(), length.size());

    constexpr char digits[] = "0123456789abcdef";
    std::string digest(64, '0');
    for (size_t word = 0; word < m_state.size(); ++word) {
      for (size_t byte = 0; byte < 4; ++byte) {
        const uint8_t value =
            static_cast<uint8_t>(m_state[word] >> ((3 - byte) * 8));
        digest[(word * 4 + byte) * 2] = digits[value >> 4];
        digest[(word * 4 + byte) * 2 + 1] = digits[value & 15];
      }
    }
    return digest;
  }

private:
  void Transform(const uint8_t *block) {
    static constexpr std::array<uint32_t, 64> constants{
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b,
        0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
        0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7,
        0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
        0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152,
        0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
        0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
        0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819,
        0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
        0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f,
        0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
        0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    std::array<uint32_t, 64> words{};
    for (size_t index = 0; index < 16; ++index) {
      const size_t offset = index * 4;
      words[index] = (static_cast<uint32_t>(block[offset]) << 24) |
                     (static_cast<uint32_t>(block[offset + 1]) << 16) |
                     (static_cast<uint32_t>(block[offset + 2]) << 8) |
                     static_cast<uint32_t>(block[offset + 3]);
    }
    for (size_t index = 16; index < words.size(); ++index) {
      const uint32_t s0 = RotateRight(words[index - 15], 7) ^
                          RotateRight(words[index - 15], 18) ^
                          (words[index - 15] >> 3);
      const uint32_t s1 = RotateRight(words[index - 2], 17) ^
                          RotateRight(words[index - 2], 19) ^
                          (words[index - 2] >> 10);
      words[index] =
          words[index - 16] + s0 + words[index - 7] + s1;
    }

    uint32_t a = m_state[0];
    uint32_t b = m_state[1];
    uint32_t c = m_state[2];
    uint32_t d = m_state[3];
    uint32_t e = m_state[4];
    uint32_t f = m_state[5];
    uint32_t g = m_state[6];
    uint32_t h = m_state[7];
    for (size_t index = 0; index < words.size(); ++index) {
      const uint32_t s1 =
          RotateRight(e, 6) ^ RotateRight(e, 11) ^ RotateRight(e, 25);
      const uint32_t choice = (e & f) ^ ((~e) & g);
      const uint32_t first =
          h + s1 + choice + constants[index] + words[index];
      const uint32_t s0 =
          RotateRight(a, 2) ^ RotateRight(a, 13) ^ RotateRight(a, 22);
      const uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
      const uint32_t second = s0 + majority;
      h = g;
      g = f;
      f = e;
      e = d + first;
      d = c;
      c = b;
      b = a;
      a = first + second;
    }
    m_state[0] += a;
    m_state[1] += b;
    m_state[2] += c;
    m_state[3] += d;
    m_state[4] += e;
    m_state[5] += f;
    m_state[6] += g;
    m_state[7] += h;
  }

  std::array<uint32_t, 8> m_state{
      0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
      0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  std::array<uint8_t, 64> m_block{};
  size_t m_blockBytes = 0;
  uint64_t m_totalBytes = 0;
};

class CRC32 {
public:
  void Update(const void *bytes, size_t byteCount) {
    const auto *input = static_cast<const uint8_t *>(bytes);
    for (size_t index = 0; index < byteCount; ++index) {
      m_crc ^= input[index];
      for (uint32_t bit = 0; bit < 8; ++bit) {
        m_crc =
            (m_crc >> 1) ^ (0xedb88320u & (0u - (m_crc & 1u)));
      }
    }
  }
  uint32_t Finish() const { return ~m_crc; }

private:
  uint32_t m_crc = 0xffffffffu;
};

bool ValidatePathWithoutSymlinks(const std::filesystem::path &path,
                                 bool requireRegular,
                                 std::filesystem::path *canonicalPath,
                                 std::string *error) {
  std::error_code pathError;
  const auto absolute =
      std::filesystem::absolute(path, pathError).lexically_normal();
  if (pathError || absolute.empty())
    return Fail("cannot make FCPE path absolute", error);
  const auto linkStatus =
      std::filesystem::symlink_status(absolute, pathError);
  if (pathError || std::filesystem::is_symlink(linkStatus))
    return Fail("FCPE symbolic-link path rejected", error);
  const auto canonical = std::filesystem::canonical(absolute, pathError);
  if (pathError || canonical != absolute)
    return Fail("FCPE symbolic-link path component rejected", error);
  const auto status = std::filesystem::status(canonical, pathError);
  if (pathError ||
      (requireRegular && !std::filesystem::is_regular_file(status))) {
    return Fail("FCPE source is not a regular file", error);
  }
  if (canonicalPath)
    *canonicalPath = canonical;
  return true;
}

bool ValidateDestination(const std::filesystem::path &destination,
                         std::filesystem::path *canonicalDestination,
                         std::string *error) {
  if (!canonicalDestination || destination.filename().empty() ||
      destination.filename() == "." || destination.filename() == "..") {
    return Fail("FCPE canonical destination is invalid", error);
  }
  std::error_code pathError;
  const auto absolute =
      std::filesystem::absolute(destination, pathError).lexically_normal();
  if (pathError)
    return Fail("cannot make FCPE destination absolute", error);
  const auto leafStatus =
      std::filesystem::symlink_status(absolute, pathError);
  if ((!pathError && leafStatus.type() !=
                         std::filesystem::file_type::not_found) ||
      std::filesystem::exists(absolute, pathError)) {
    return Fail("FCPE canonical destination already exists", error);
  }
  pathError.clear();
  std::filesystem::path canonicalParent;
  if (!ValidatePathWithoutSymlinks(absolute.parent_path(), false,
                                   &canonicalParent, error)) {
    return false;
  }
  if (!std::filesystem::is_directory(canonicalParent))
    return Fail("FCPE destination parent is not a directory", error);
  *canonicalDestination = canonicalParent / absolute.filename();
  return true;
}

bool SourceStatusMatches(int descriptor, const struct stat &initial,
                         std::string *error) {
  struct stat current {};
  if (fstat(descriptor, &current) != 0 ||
      current.st_dev != initial.st_dev || current.st_ino != initial.st_ino ||
      current.st_size != initial.st_size ||
      current.st_mtimespec.tv_sec != initial.st_mtimespec.tv_sec ||
      current.st_mtimespec.tv_nsec != initial.st_mtimespec.tv_nsec ||
      current.st_ctimespec.tv_sec != initial.st_ctimespec.tv_sec ||
      current.st_ctimespec.tv_nsec != initial.st_ctimespec.tv_nsec) {
    return Fail("FCPE checkpoint changed during canonicalization", error);
  }
  return true;
}

bool HashFile(int descriptor, uint64_t byteSize, std::string *digest,
              std::string *error) {
  if (!digest)
    return Fail("FCPE SHA-256 destination is null", error);
  SHA256 hash;
  std::array<uint8_t, kStreamChunkBytes> buffer{};
  uint64_t offset = 0;
  while (offset != byteSize) {
    const size_t count =
        static_cast<size_t>(std::min<uint64_t>(buffer.size(),
                                               byteSize - offset));
    if (!ReadExact(descriptor, offset, buffer.data(), count, error))
      return false;
    hash.Update(buffer.data(), count);
    offset += count;
  }
  *digest = hash.FinishHex();
  return true;
}

bool SafeZipName(std::string_view name) {
  if (name.empty() || name.size() > 4096 || name.front() == '/' ||
      name.find('\\') != std::string_view::npos ||
      name.find('\0') != std::string_view::npos) {
    return false;
  }
  size_t begin = 0;
  while (begin < name.size()) {
    const size_t end = name.find('/', begin);
    const auto component =
        name.substr(begin, end == std::string_view::npos
                               ? name.size() - begin
                               : end - begin);
    if (component.empty() || component == "." || component == "..")
      return false;
    if (end == std::string_view::npos)
      break;
    begin = end + 1;
  }
  return true;
}

struct StoredZipEntry {
  std::string name;
  uint16_t flags = 0;
  uint16_t compression = 0;
  uint32_t crc32 = 0;
  uint64_t compressedBytes = 0;
  uint64_t uncompressedBytes = 0;
  uint64_t localHeaderOffset = 0;
  uint64_t dataOffset = 0;
  uint64_t recordEnd = 0;
};

struct StoredZipLayout {
  uint64_t directoryOffset = 0;
  std::vector<StoredZipEntry> entries;
};

bool ParseStoredZip(int descriptor, uint64_t fileBytes,
                    StoredZipLayout *layout, std::string *error) {
  if (!layout || fileBytes < 22 || fileBytes > kMaximumCheckpointBytes)
    return Fail("FCPE ZIP size is outside the safety limit", error);
  *layout = {};
  const uint64_t tailBytes = std::min<uint64_t>(fileBytes, 65557);
  std::vector<uint8_t> tail(static_cast<size_t>(tailBytes));
  if (!ReadExact(descriptor, fileBytes - tailBytes, tail.data(), tail.size(),
                 error)) {
    return false;
  }

  size_t eocd = std::numeric_limits<size_t>::max();
  for (size_t candidate = tail.size() - 22;; --candidate) {
    if (U32(tail.data() + candidate) == 0x06054b50u) {
      const uint16_t commentBytes = U16(tail.data() + candidate + 20);
      if (candidate + 22u + commentBytes == tail.size()) {
        eocd = candidate;
        break;
      }
    }
    if (candidate == 0)
      break;
  }
  if (eocd == std::numeric_limits<size_t>::max())
    return Fail("FCPE ZIP end-of-central-directory is missing", error);
  if (U16(tail.data() + eocd + 4) != 0 ||
      U16(tail.data() + eocd + 6) != 0 ||
      U16(tail.data() + eocd + 8) !=
          U16(tail.data() + eocd + 10)) {
    return Fail("multi-disk FCPE ZIP rejected", error);
  }
  const uint16_t entryCount = U16(tail.data() + eocd + 10);
  const uint64_t directoryBytes = U32(tail.data() + eocd + 12);
  const uint64_t directoryOffset = U32(tail.data() + eocd + 16);
  const uint64_t absoluteEOCD = fileBytes - tailBytes + eocd;
  uint64_t directoryEnd = 0;
  if (entryCount != kExpectedEntryCount ||
      !CheckedAdd(directoryOffset, directoryBytes, &directoryEnd) ||
      directoryEnd > absoluteEOCD || directoryBytes > (16ull << 20)) {
    return Fail("FCPE ZIP central-directory contract rejected", error);
  }
  if (directoryEnd != absoluteEOCD) {
    uint64_t zip64TrailerEnd = 0;
    std::array<uint8_t, 76> zip64Trailer{};
    if (!CheckedAdd(directoryEnd, zip64Trailer.size(),
                    &zip64TrailerEnd) ||
        zip64TrailerEnd != absoluteEOCD ||
        !ReadExact(descriptor, directoryEnd, zip64Trailer.data(),
                   zip64Trailer.size(), error) ||
        U32(zip64Trailer.data()) != 0x06064b50u ||
        U64(zip64Trailer.data() + 4) != 44 ||
        U32(zip64Trailer.data() + 16) != 0 ||
        U32(zip64Trailer.data() + 20) != 0 ||
        U64(zip64Trailer.data() + 24) != entryCount ||
        U64(zip64Trailer.data() + 32) != entryCount ||
        U64(zip64Trailer.data() + 40) != directoryBytes ||
        U64(zip64Trailer.data() + 48) != directoryOffset ||
        U32(zip64Trailer.data() + 56) != 0x07064b50u ||
        U32(zip64Trailer.data() + 60) != 0 ||
        U64(zip64Trailer.data() + 64) != directoryEnd ||
        U32(zip64Trailer.data() + 72) != 1) {
      return Fail("FCPE ZIP64 directory trailer rejected", error);
    }
  }

  std::vector<uint8_t> directory(static_cast<size_t>(directoryBytes));
  if (!ReadExact(descriptor, directoryOffset, directory.data(),
                 directory.size(), error)) {
    return false;
  }
  std::unordered_set<std::string> names;
  std::unordered_set<uint64_t> localOffsets;
  size_t cursor = 0;
  layout->directoryOffset = directoryOffset;
  layout->entries.reserve(entryCount);
  for (uint32_t index = 0; index < entryCount; ++index) {
    if (cursor + 46 > directory.size() ||
        U32(directory.data() + cursor) != 0x02014b50u) {
      return Fail("invalid FCPE ZIP central entry", error);
    }
    const uint16_t flags = U16(directory.data() + cursor + 8);
    const uint16_t compression = U16(directory.data() + cursor + 10);
    const uint32_t crc = U32(directory.data() + cursor + 16);
    const uint32_t compressed = U32(directory.data() + cursor + 20);
    const uint32_t uncompressed = U32(directory.data() + cursor + 24);
    const uint16_t nameBytes = U16(directory.data() + cursor + 28);
    const uint16_t extraBytes = U16(directory.data() + cursor + 30);
    const uint16_t commentBytes = U16(directory.data() + cursor + 32);
    const uint16_t disk = U16(directory.data() + cursor + 34);
    const uint32_t localOffset = U32(directory.data() + cursor + 42);
    const uint64_t recordBytes =
        46ull + nameBytes + extraBytes + commentBytes;
    if (recordBytes > directory.size() - cursor || disk != 0 ||
        (flags & ~uint16_t{0x0808}) != 0 || compression != 0 ||
        compressed != uncompressed) {
      return Fail("unsupported FCPE ZIP central entry rejected", error);
    }
    StoredZipEntry entry;
    entry.name.assign(
        reinterpret_cast<const char *>(directory.data() + cursor + 46),
        nameBytes);
    entry.flags = flags;
    entry.compression = compression;
    entry.crc32 = crc;
    entry.compressedBytes = compressed;
    entry.uncompressedBytes = uncompressed;
    entry.localHeaderOffset = localOffset;
    if (!SafeZipName(entry.name) || !names.insert(entry.name).second ||
        !localOffsets.insert(entry.localHeaderOffset).second) {
      return Fail("unsafe or duplicate FCPE ZIP entry rejected", error);
    }

    std::array<uint8_t, 30> local{};
    if (entry.localHeaderOffset > directoryOffset ||
        directoryOffset - entry.localHeaderOffset < local.size() ||
        !ReadExact(descriptor, entry.localHeaderOffset, local.data(),
                   local.size(), error) ||
        U32(local.data()) != 0x04034b50u ||
        U16(local.data() + 6) != flags ||
        U16(local.data() + 8) != compression) {
      return Fail("FCPE ZIP local header mismatch", error);
    }
    const uint16_t localNameBytes = U16(local.data() + 26);
    const uint16_t localExtraBytes = U16(local.data() + 28);
    std::vector<uint8_t> localName(localNameBytes);
    if (!ReadExact(descriptor, entry.localHeaderOffset + 30,
                   localName.data(), localName.size(), error) ||
        std::string_view(reinterpret_cast<const char *>(localName.data()),
                         localName.size()) != entry.name) {
      return Fail("FCPE ZIP local name mismatch", error);
    }
    const uint32_t localCRC = U32(local.data() + 14);
    const uint32_t localCompressed = U32(local.data() + 18);
    const uint32_t localUncompressed = U32(local.data() + 22);
    if ((flags & 0x0008u) == 0) {
      if (localCRC != crc || localCompressed != compressed ||
          localUncompressed != uncompressed) {
        return Fail("FCPE ZIP local size/CRC mismatch", error);
      }
    } else if ((localCRC != 0 && localCRC != crc) ||
               (localCompressed != 0 && localCompressed != compressed) ||
               (localUncompressed != 0 &&
                localUncompressed != uncompressed)) {
      return Fail("FCPE ZIP deferred local size/CRC mismatch", error);
    }
    uint64_t dataOffset = 0;
    uint64_t dataEnd = 0;
    if (!CheckedAdd(entry.localHeaderOffset,
                    30ull + localNameBytes + localExtraBytes, &dataOffset) ||
        !CheckedAdd(dataOffset, entry.compressedBytes, &dataEnd) ||
        dataEnd > directoryOffset) {
      return Fail("FCPE ZIP stored-data range is out of bounds", error);
    }
    entry.dataOffset = dataOffset;
    entry.recordEnd = dataEnd;
    if ((flags & 0x0008u) != 0) {
      std::array<uint8_t, 16> descriptorBytes{};
      if (directoryOffset - dataEnd < descriptorBytes.size() ||
          !ReadExact(descriptor, dataEnd, descriptorBytes.data(),
                     descriptorBytes.size(), error) ||
          U32(descriptorBytes.data()) != 0x08074b50u ||
          U32(descriptorBytes.data() + 4) != crc ||
          U32(descriptorBytes.data() + 8) != compressed ||
          U32(descriptorBytes.data() + 12) != uncompressed) {
        return Fail("FCPE ZIP data descriptor mismatch", error);
      }
      entry.recordEnd += descriptorBytes.size();
    }
    layout->entries.push_back(std::move(entry));
    cursor += static_cast<size_t>(recordBytes);
  }
  if (cursor != directory.size())
    return Fail("trailing FCPE ZIP central-directory bytes rejected", error);

  std::vector<std::pair<uint64_t, uint64_t>> ranges;
  ranges.reserve(layout->entries.size());
  for (const auto &entry : layout->entries)
    ranges.emplace_back(entry.localHeaderOffset, entry.recordEnd);
  std::sort(ranges.begin(), ranges.end());
  for (size_t index = 0; index < ranges.size(); ++index) {
    if (ranges[index].first >= ranges[index].second ||
        ranges[index].second > directoryOffset ||
        (index != 0 && ranges[index - 1].second > ranges[index].first)) {
      return Fail("overlapping FCPE ZIP local-entry ranges rejected", error);
    }
  }
  return true;
}

bool Float32BitsToFiniteHalf(uint32_t bits, uint16_t *half,
                             std::string *error) {
  const uint32_t sign = (bits >> 16) & 0x8000u;
  const uint32_t exponent = (bits >> 23) & 0xffu;
  uint32_t significand = bits & 0x7fffffu;
  if (exponent == 0xffu)
    return Fail("non-finite FCPE Float32 weight rejected", error);
  int32_t halfExponent = static_cast<int32_t>(exponent) - 127 + 15;
  uint32_t rounded = 0;
  if (halfExponent <= 0) {
    if (halfExponent < -10) {
      rounded = 0;
    } else {
      significand |= 0x800000u;
      const uint32_t shift = static_cast<uint32_t>(14 - halfExponent);
      rounded = significand >> shift;
      const uint32_t remainder =
          significand & ((uint32_t{1} << shift) - 1);
      const uint32_t midpoint = uint32_t{1} << (shift - 1);
      if (remainder > midpoint ||
          (remainder == midpoint && (rounded & 1u) != 0)) {
        ++rounded;
      }
    }
  } else {
    rounded = significand >> 13;
    const uint32_t remainder = significand & 0x1fffu;
    if (remainder > 0x1000u ||
        (remainder == 0x1000u && (rounded & 1u) != 0)) {
      ++rounded;
      if (rounded == 0x400u) {
        rounded = 0;
        ++halfExponent;
      }
    }
    if (halfExponent >= 31)
      return Fail("FCPE Float32 weight overflows finite Float16", error);
    rounded |= static_cast<uint32_t>(halfExponent) << 10;
  }
  const uint16_t value = static_cast<uint16_t>(sign | rounded);
  if ((value & 0x7c00u) == 0x7c00u)
    return Fail("FCPE canonical Float16 weight became non-finite", error);
  *half = value;
  return true;
}

class AssetWriter {
public:
  bool Open(const std::filesystem::path &path, std::string *error) {
    m_descriptor = ScopedFD(
        open(path.c_str(),
             O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
    return m_descriptor
               ? true
               : Fail("cannot create FCPE canonical resource", error);
  }

  void OpenHashOnly() { m_hashOnly = true; }

  bool Write(const void *bytes, size_t byteCount, std::string *error) {
    const auto *input = static_cast<const uint8_t *>(bytes);
    if (byteCount > std::numeric_limits<uint64_t>::max() - m_bytes)
      return Fail("FCPE canonical resource size overflow", error);
    m_hash.Update(bytes, byteCount);
    m_bytes += byteCount;
    if (m_hashOnly)
      return true;
    while (byteCount != 0) {
      const ssize_t count = write(m_descriptor.Get(), input, byteCount);
      if (count <= 0)
        return Fail("cannot write FCPE canonical resource", error);
      input += count;
      byteCount -= static_cast<size_t>(count);
    }
    return true;
  }

  bool Finish(uint64_t expectedBytes, std::string *sha256,
              std::string *error) {
    if (m_bytes != expectedBytes)
      return Fail("FCPE canonical resource size disagrees with plan", error);
    if (!m_hashOnly && fsync(m_descriptor.Get()) != 0)
      return Fail("cannot flush FCPE canonical resource", error);
    if (sha256)
      *sha256 = m_hash.FinishHex();
    return true;
  }

private:
  ScopedFD m_descriptor;
  SHA256 m_hash;
  uint64_t m_bytes = 0;
  bool m_hashOnly = false;
};

bool CanonicalizeStorage(int sourceDescriptor, const StoredZipEntry &entry,
                         const FCPEWeightPlan &weight, AssetWriter *writer,
                         std::string *error) {
  if (entry.compression != 0 ||
      entry.uncompressedBytes != weight.sourceBytes ||
      entry.compressedBytes != entry.uncompressedBytes ||
      entry.uncompressedBytes % 4 != 0 ||
      entry.uncompressedBytes / 4 * 2 != weight.canonicalBytes) {
    return Fail("FCPE storage size/dtype contract mismatch", error);
  }
  std::array<uint8_t, kStreamChunkBytes> input{};
  std::array<uint8_t, kStreamChunkBytes / 2> output{};
  CRC32 crc;
  uint64_t sourceOffset = entry.dataOffset;
  uint64_t remaining = entry.uncompressedBytes;
  while (remaining != 0) {
    size_t count =
        static_cast<size_t>(std::min<uint64_t>(input.size(), remaining));
    count -= count % 4;
    if (count == 0 ||
        !ReadExact(sourceDescriptor, sourceOffset, input.data(), count,
                   error)) {
      return count == 0 ? Fail("FCPE Float32 storage is misaligned", error)
                        : false;
    }
    crc.Update(input.data(), count);
    for (size_t inputOffset = 0, outputOffset = 0; inputOffset < count;
         inputOffset += 4, outputOffset += 2) {
      const uint32_t bits =
          static_cast<uint32_t>(input[inputOffset]) |
          (static_cast<uint32_t>(input[inputOffset + 1]) << 8) |
          (static_cast<uint32_t>(input[inputOffset + 2]) << 16) |
          (static_cast<uint32_t>(input[inputOffset + 3]) << 24);
      uint16_t half = 0;
      if (!Float32BitsToFiniteHalf(bits, &half, error))
        return false;
      output[outputOffset] = static_cast<uint8_t>(half);
      output[outputOffset + 1] = static_cast<uint8_t>(half >> 8);
    }
    if (!writer->Write(output.data(), count / 2, error))
      return false;
    sourceOffset += count;
    remaining -= count;
  }
  return crc.Finish() == entry.crc32
             ? true
             : Fail("FCPE ZIP storage CRC mismatch during streaming", error);
}

std::vector<uint64_t>
ContiguousElementStrides(const std::vector<uint64_t> &shape) {
  std::vector<uint64_t> strides(shape.size(), 1);
  uint64_t running = 1;
  for (size_t index = shape.size(); index > 0; --index) {
    strides[index - 1] = running;
    if (shape[index - 1] != 0 &&
        running <=
            std::numeric_limits<uint64_t>::max() / shape[index - 1]) {
      running *= shape[index - 1];
    } else {
      return {};
    }
  }
  return strides;
}

bool ContiguousByteStrides(const std::vector<int64_t> &shape,
                           uint64_t elementBytes,
                           std::vector<int64_t> *strides) {
  if (!strides || shape.empty() || elementBytes == 0)
    return false;
  strides->assign(shape.size(), 0);
  uint64_t running = elementBytes;
  for (size_t index = shape.size(); index > 0; --index) {
    if (shape[index - 1] <= 0 ||
        running >
            static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
      return false;
    }
    (*strides)[index - 1] = static_cast<int64_t>(running);
    const uint64_t dimension = static_cast<uint64_t>(shape[index - 1]);
    if (running > std::numeric_limits<uint64_t>::max() / dimension)
      return false;
    running *= dimension;
  }
  return true;
}

std::string ResourceFilename(uint32_t resourceIndex) {
  std::array<char, 32> buffer{};
  const auto converted = std::to_chars(
      buffer.data(), buffer.data() + buffer.size(), resourceIndex);
  std::string digits(buffer.data(), converted.ptr);
  if (digits.size() < 8)
    digits.insert(digits.begin(), 8 - digits.size(), '0');
  return "resources/resource-" + digits + ".bin";
}

std::string JSONString(std::string_view value) {
  constexpr char digits[] = "0123456789abcdef";
  std::string escaped;
  escaped.reserve(value.size() + 2);
  escaped.push_back('"');
  for (const unsigned char byte : value) {
    if (byte == '"' || byte == '\\') {
      escaped.push_back('\\');
      escaped.push_back(static_cast<char>(byte));
    } else if (byte >= 0x20 && byte <= 0x7e) {
      escaped.push_back(static_cast<char>(byte));
    } else {
      escaped.append("\\u00");
      escaped.push_back(digits[byte >> 4]);
      escaped.push_back(digits[byte & 15]);
    }
  }
  escaped.push_back('"');
  return escaped;
}

const char *JSONBool(bool value) { return value ? "true" : "false"; }

std::string BuildManifest(
    const FCPEWeightCanonicalizationResult &result,
    const FCPEWeightCanonicalizationOptions &options) {
  std::ostringstream stream;
  stream << "{\n"
         << "  \"format\": \"stellaria.auralis.fcpe.weights\",\n"
         << "  \"version\": " << result.version << ",\n"
         << "  \"sourceBytes\": " << result.sourceFileBytes << ",\n"
         << "  \"sourceWeightBytes\": " << result.sourceWeightBytes << ",\n"
         << "  \"canonicalResourceBytes\": "
         << result.canonicalResourceBytes << ",\n"
         << "  \"sourceSha256\": \"" << result.sourceSha256 << "\",\n"
         << "  \"fixedFrameCount\": " << options.importOptions.fixedFrameCount
         << ",\n"
         << "  \"maximumFrameCount\": "
         << options.importOptions.maximumFrameCount << ",\n"
         << "  \"canonicalizationComplete\": "
         << JSONBool(result.canonicalizationComplete) << ",\n"
         << "  \"tensorContractVerified\": "
         << JSONBool(result.tensorContractVerified) << ",\n"
         << "  \"architectureVerified\": "
         << JSONBool(result.architectureVerified) << ",\n"
         << "  \"fixedGraphOperatorCoverageComplete\": "
         << JSONBool(result.fixedGraphOperatorCoverageComplete) << ",\n"
         << "  \"assetReadyForBackendPrepare\": "
         << JSONBool(result.assetReadyForBackendPrepare) << ",\n"
         << "  \"backendPrepareAttempted\": "
         << JSONBool(result.backendPrepareAttempted) << ",\n"
         << "  \"backendPrepared\": " << JSONBool(result.backendPrepared)
         << ",\n"
         << "  \"executionReady\": " << JSONBool(result.executionReady)
         << ",\n"
         << "  \"pythonExecuted\": " << JSONBool(result.pythonExecuted)
         << ",\n"
         << "  \"pickleCallableExecuted\": "
         << JSONBool(result.pickleCallableExecuted) << ",\n"
         << "  \"directSPXTaskCount\": " << result.directSPXTaskCount
         << ",\n"
         << "  \"backendBlockedTaskCount\": "
         << result.backendBlockedTaskCount << ",\n"
         << "  \"resources\": [\n";
  for (size_t index = 0; index < result.resources.size(); ++index) {
    const auto &resource = result.resources[index];
    stream << "    {\"resourceIndex\": " << resource.resourceIndex
           << ", \"name\": " << JSONString(resource.tensorName)
           << ", \"semantic\": " << JSONString(resource.semantic)
           << ", \"file\": " << JSONString(resource.relativeFile)
           << ", \"offset\": " << resource.byteOffset
           << ", \"length\": " << resource.byteSize
           << ", \"dataType\": "
           << static_cast<uint32_t>(resource.dataType)
           << ", \"shape\": [";
    for (size_t dimension = 0; dimension < resource.shape.size();
         ++dimension) {
      if (dimension != 0)
        stream << ", ";
      stream << resource.shape[dimension];
    }
    stream << "], \"sha256\": \"" << resource.sha256 << "\"}";
    if (index + 1 != result.resources.size())
      stream << ',';
    stream << '\n';
  }
  stream << "  ]\n}\n";
  return stream.str();
}

bool WriteManifest(const std::filesystem::path &path,
                   const std::string &manifest, std::string *error) {
  AssetWriter writer;
  std::string ignored;
  return writer.Open(path, error) &&
         writer.Write(manifest.data(), manifest.size(), error) &&
         writer.Finish(manifest.size(), &ignored, error);
}

bool FileStatusMatches(int descriptor, const struct stat &initial,
                       std::string_view label, std::string *error) {
  struct stat current {};
  if (fstat(descriptor, &current) != 0 ||
      current.st_dev != initial.st_dev || current.st_ino != initial.st_ino ||
      current.st_mode != initial.st_mode || current.st_size != initial.st_size ||
      current.st_mtimespec.tv_sec != initial.st_mtimespec.tv_sec ||
      current.st_mtimespec.tv_nsec != initial.st_mtimespec.tv_nsec ||
      current.st_ctimespec.tv_sec != initial.st_ctimespec.tv_sec ||
      current.st_ctimespec.tv_nsec != initial.st_ctimespec.tv_nsec) {
    return Fail(std::string(label) + " changed while it was being verified",
                error);
  }
  return true;
}

bool ValidateExistingDirectoryWithoutSymlinks(
    const std::filesystem::path &directory,
    std::filesystem::path *canonicalDirectory, std::string *error) {
  std::filesystem::path canonical;
  if (!ValidatePathWithoutSymlinks(directory, false, &canonical, error))
    return false;
  std::error_code statusError;
  const auto status = std::filesystem::status(canonical, statusError);
  if (statusError || !std::filesystem::is_directory(status))
    return Fail("FCPE canonical asset is not a directory", error);
  if (canonicalDirectory)
    *canonicalDirectory = canonical;
  return true;
}

ScopedFD OpenDirectoryNoFollow(const std::filesystem::path &directory,
                               std::string_view label,
                               std::string *error) {
  ScopedFD descriptor(open(directory.c_str(),
                           O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
  if (!descriptor)
    Fail("cannot securely open FCPE " + std::string(label), error);
  return descriptor;
}

bool DirectoryNames(int descriptor, std::set<std::string> *names,
                    std::string *error) {
  if (!names)
    return Fail("FCPE directory-name result is null", error);
  names->clear();
  const int duplicate = fcntl(descriptor, F_DUPFD_CLOEXEC, 0);
  if (duplicate < 0)
    return Fail("cannot duplicate FCPE canonical directory", error);
  DIR *directory = fdopendir(duplicate);
  if (!directory) {
    close(duplicate);
    return Fail("cannot enumerate FCPE canonical directory", error);
  }
  errno = 0;
  while (const dirent *entry = readdir(directory)) {
    const std::string name(entry->d_name);
    if (name == "." || name == "..")
      continue;
    if (!names->insert(name).second) {
      closedir(directory);
      return Fail("duplicate FCPE canonical directory entry", error);
    }
    errno = 0;
  }
  const int enumerationError = errno;
  closedir(directory);
  return enumerationError == 0
             ? true
             : Fail("cannot completely enumerate FCPE canonical directory",
                    error);
}

bool ReadBoundedRegularAt(int directoryDescriptor, const char *name,
                          uint64_t maximumBytes, std::string *text,
                          std::string *error) {
  if (!text)
    return Fail("FCPE manifest output is null", error);
  ScopedFD descriptor(openat(directoryDescriptor, name,
                             O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
  struct stat initial {};
  if (!descriptor || fstat(descriptor.Get(), &initial) != 0 ||
      !S_ISREG(initial.st_mode) || initial.st_size < 0 ||
      static_cast<uint64_t>(initial.st_size) > maximumBytes) {
    return Fail("FCPE manifest must be a bounded regular non-symlink file",
                error);
  }
  text->resize(static_cast<size_t>(initial.st_size));
  if (!text->empty() &&
      !ReadExact(descriptor.Get(), 0, text->data(), text->size(), error)) {
    return false;
  }
  return FileStatusMatches(descriptor.Get(), initial, "FCPE manifest", error);
}

bool HashRegularAt(int directoryDescriptor, const std::string &name,
                   uint64_t expectedBytes, std::string *digest,
                   std::string *error) {
  if (!SafeZipName(name) || name.find('/') != std::string::npos)
    return Fail("unsafe FCPE cached resource filename rejected", error);
  ScopedFD descriptor(openat(directoryDescriptor, name.c_str(),
                             O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
  struct stat initial {};
  if (!descriptor || fstat(descriptor.Get(), &initial) != 0 ||
      !S_ISREG(initial.st_mode) || initial.st_size < 0 ||
      static_cast<uint64_t>(initial.st_size) != expectedBytes) {
    return Fail("FCPE cached resource size/type does not match source plan",
                error);
  }
  if (!HashFile(descriptor.Get(), expectedBytes, digest, error))
    return false;
  return FileStatusMatches(descriptor.Get(), initial,
                           "FCPE cached resource", error);
}

bool ManifestMatchesExactly(std::string_view observed,
                            std::string_view expected, std::string *error) {
  try {
    const auto observedJSON = nlohmann::json::parse(observed);
    const auto expectedJSON = nlohmann::json::parse(expected);
    if (!observedJSON.is_object() || observedJSON != expectedJSON ||
        observed != expected) {
      return Fail(
          "FCPE manifest does not exactly match the freshly rebuilt contract",
          error);
    }
  } catch (const nlohmann::json::exception &) {
    return Fail("malformed FCPE canonical manifest rejected", error);
  }
  return true;
}

class TemporaryDirectoryGuard {
public:
  explicit TemporaryDirectoryGuard(std::filesystem::path path)
      : m_path(std::move(path)) {}
  ~TemporaryDirectoryGuard() {
    if (!m_committed && !m_path.empty()) {
      std::error_code ignored;
      std::filesystem::remove_all(m_path, ignored);
    }
  }
  void Commit() { m_committed = true; }

private:
  std::filesystem::path m_path;
  bool m_committed = false;
};

bool CanonicalizeImpl(
    const std::filesystem::path &checkpoint,
    const FCPEWeightCanonicalizationOptions &options,
    const std::filesystem::path &destination,
    FCPEWeightCanonicalizationResult *result, std::string *error) {
  std::filesystem::path source;
  std::filesystem::path target;
  if (!ValidatePathWithoutSymlinks(checkpoint, true, &source, error) ||
      !ValidateDestination(destination, &target, error)) {
    return false;
  }
  if (source.extension() != ".pt")
    return Fail("FCPE source must retain the .pt extension", error);

  ScopedFD sourceDescriptor(
      open(source.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
  if (!sourceDescriptor)
    return Fail("cannot securely open FCPE checkpoint", error);
  struct stat initialStatus {};
  if (fstat(sourceDescriptor.Get(), &initialStatus) != 0 ||
      !S_ISREG(initialStatus.st_mode) || initialStatus.st_size <= 0 ||
      static_cast<uint64_t>(initialStatus.st_size) >
          kMaximumCheckpointBytes) {
    return Fail("FCPE checkpoint file status is invalid", error);
  }

  FCPECheckpointInfo checkpointInfo;
  FCPEModelImporter importer;
  if (!importer.InspectCheckpoint(source, &checkpointInfo, error))
    return false;
  FCPEImportPlan plan;
  if (!FCPEModelPlanner{}.Build(checkpointInfo, options.importOptions, &plan,
                                error)) {
    return false;
  }
  struct stat pathStatus {};
  if (lstat(source.c_str(), &pathStatus) != 0 ||
      pathStatus.st_dev != initialStatus.st_dev ||
      pathStatus.st_ino != initialStatus.st_ino) {
    return Fail("FCPE checkpoint path changed during fresh import", error);
  }
  if (!SourceStatusMatches(sourceDescriptor.Get(), initialStatus, error)) {
    return false;
  }
  if (!checkpointInfo.archiveValidated ||
      !checkpointInfo.pickleValidated ||
      !checkpointInfo.tensorStorageValidated ||
      !checkpointInfo.tensorContractVerified ||
      !checkpointInfo.architectureVerified ||
      checkpointInfo.archiveEntryCount != kExpectedEntryCount ||
      checkpointInfo.archiveStorageCount != kExpectedStorageCount ||
      checkpointInfo.tensors.size() != kExpectedStorageCount ||
      checkpointInfo.pythonExecuted ||
      checkpointInfo.pickleCallableExecuted ||
      plan.weights.size() != kExpectedStorageCount ||
      plan.sourceWeightBytes != checkpointInfo.archiveStorageBytes ||
      !plan.graphPlanned || !plan.graphCompiled ||
      !plan.schedulerPlanBuilt || plan.backendPrepareAttempted ||
      plan.backendPrepared || plan.executionReady) {
    return Fail("fresh FCPE import/plan contract is incomplete", error);
  }

  StoredZipLayout zip;
  const uint64_t sourceFileBytes =
      static_cast<uint64_t>(initialStatus.st_size);
  if (!ParseStoredZip(sourceDescriptor.Get(), sourceFileBytes, &zip, error))
    return false;
  if (zip.entries.size() != checkpointInfo.archiveEntryCount)
    return Fail("FCPE ZIP entry count changed after inspection", error);
  std::unordered_map<std::string, const StoredZipEntry *> entries;
  for (const auto &entry : zip.entries) {
    if (!entries.emplace(entry.name, &entry).second)
      return Fail("duplicate FCPE ZIP entry after inspection", error);
  }
  uint32_t localStorageEntryCount = 0;
  const std::string storagePrefix = checkpointInfo.archiveRoot + "data/";
  for (const auto &entry : zip.entries) {
    if (entry.name.starts_with(storagePrefix))
      ++localStorageEntryCount;
  }
  if (localStorageEntryCount != kExpectedStorageCount)
    return Fail("FCPE local ZIP storage count changed after inspection",
                error);

  FCPEWeightCanonicalizationResult built;
  built.tensorContractVerified = checkpointInfo.tensorContractVerified;
  built.architectureVerified = checkpointInfo.architectureVerified;
  built.backendPrepareAttempted = false;
  built.backendPrepared = false;
  built.executionReady = false;
  built.pythonExecuted = false;
  built.pickleCallableExecuted = false;
  built.sourceFileBytes = sourceFileBytes;
  built.sourceWeightBytes = plan.sourceWeightBytes;
  built.directSPXTaskCount = plan.directSPXTaskCount;
  built.backendBlockedTaskCount = plan.backendBlockedTaskCount;
  built.fixedFrameCount = plan.fixedFrameCount;
  built.maximumFrameCount = plan.maximumFrameCount;
  built.fixedGraphOperatorCoverageComplete =
      plan.fixedFrameCount != 0 && plan.directSPXTaskCount == 58 &&
      plan.backendBlockedTaskCount == 0 &&
      plan.compileRequest.tasks.size() == 58;
  for (const auto &blocker : plan.blockers) {
    if (blocker.find("Float32 storages") == std::string::npos &&
        blocker.find("no Metal/MPSGraph Executor::Prepare") ==
            std::string::npos) {
      built.graphBlockers.push_back(blocker);
    }
  }
  if (!HashFile(sourceDescriptor.Get(), sourceFileBytes, &built.sourceSha256,
                error)) {
    return false;
  }

  uint64_t expectedCanonicalBytes = 0;
  std::unordered_set<std::string> usedEntries;
  std::unordered_set<uint32_t> resourceIndices;
  for (const auto &weight : plan.weights) {
    if (weight.sourceTensorIndex >= checkpointInfo.tensors.size() ||
        weight.resourceIndex >= plan.resources.size() ||
        !resourceIndices.insert(weight.resourceIndex).second) {
      return Fail("FCPE weight/resource plan index audit failed", error);
    }
    const auto &plannedResource = plan.resources[weight.resourceIndex];
    if (weight.sourceDataType != spx::TensorDataType::Float32 ||
        weight.executionDataType != spx::TensorDataType::Float16 ||
        !weight.requiresFP16Canonicalization ||
        plannedResource.bindlessIndex != weight.resourceIndex ||
        plannedResource.byteOffset != 0 || !plannedResource.persistent ||
        plannedResource.dataType != spx::TensorDataType::Float16 ||
        plannedResource.layout != spx::TensorLayout::Contiguous ||
        plannedResource.semantic != "fcpe.weight:" + weight.name ||
        plannedResource.byteSize != weight.canonicalBytes) {
      return Fail("FCPE weight/resource plan audit failed", error);
    }
    const auto &tensor = checkpointInfo.tensors[weight.sourceTensorIndex];
    uint64_t tensorElements = 1;
    std::vector<int64_t> exactShape;
    exactShape.reserve(tensor.shape.size());
    if (tensor.shape.empty())
      tensorElements = 1;
    for (uint64_t dimension : tensor.shape) {
      if (dimension == 0 ||
          dimension >
              static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) ||
          dimension >
              std::numeric_limits<uint64_t>::max() / tensorElements) {
        return Fail("FCPE tensor shape overflow during weight audit", error);
      }
      tensorElements *= dimension;
      exactShape.push_back(static_cast<int64_t>(dimension));
    }
    const std::vector<int64_t> executionShape =
        exactShape.empty() ? std::vector<int64_t>{1} : exactShape;
    std::vector<int64_t> expectedByteStrides;
    if (!ContiguousByteStrides(executionShape, 2, &expectedByteStrides))
      return Fail("FCPE execution resource stride overflow", error);
    if (tensor.name != weight.name ||
        tensor.dtype != RVCTensorDType::Float32 ||
        tensor.storageOffset != 0 ||
        tensor.storageElementCount != tensorElements ||
        tensor.stride != ContiguousElementStrides(tensor.shape) ||
        weight.shape != exactShape ||
        plannedResource.shape != executionShape ||
        plannedResource.byteStrides != expectedByteStrides ||
        weight.sourceBytes != tensorElements * 4 ||
        weight.canonicalBytes != tensorElements * 2 ||
        !usedEntries.insert(weight.sourceArchiveEntry).second ||
        !CheckedAdd(expectedCanonicalBytes, weight.canonicalBytes,
                    &expectedCanonicalBytes) ||
        expectedCanonicalBytes > kMaximumCanonicalBytes) {
      return Fail("FCPE owning storage/shape/stride contract mismatch", error);
    }
    const auto entry = entries.find(weight.sourceArchiveEntry);
    if (entry == entries.end() ||
        entry->second->uncompressedBytes != weight.sourceBytes) {
      return Fail("FCPE planned storage entry is absent or wrong-sized", error);
    }
  }
  if (usedEntries.size() != kExpectedStorageCount ||
      expectedCanonicalBytes != plan.canonicalFP16WeightBytes) {
    return Fail("FCPE canonical weight accounting mismatch", error);
  }
  for (uint32_t index = 0; index < kExpectedStorageCount; ++index) {
    if (!resourceIndices.contains(index))
      return Fail("FCPE canonical resource index set is not contiguous",
                  error);
  }
  for (const auto &entry : zip.entries) {
    if (entry.name.starts_with(storagePrefix) &&
        !usedEntries.contains(entry.name)) {
      return Fail("FCPE ZIP contains an unbound storage entry", error);
    }
  }

  const auto parent = target.parent_path();
  const auto nonce =
      std::chrono::steady_clock::now().time_since_epoch().count();
  const auto temporary =
      parent / (".auralis-fcpe-weights-" + std::to_string(getpid()) + "-" +
                std::to_string(nonce));
  if (mkdir(temporary.c_str(), 0700) != 0) {
    return Fail("cannot create private FCPE canonicalization directory",
                error);
  }
  TemporaryDirectoryGuard temporaryGuard(temporary);
  if (mkdir((temporary / "resources").c_str(), 0700) != 0) {
    return Fail("cannot create private FCPE resource directory", error);
  }

  built.resources.reserve(plan.weights.size());
  for (const auto &weight : plan.weights) {
    const auto entry = entries.find(weight.sourceArchiveEntry);
    FCPECanonicalResource resource;
    resource.resourceIndex = weight.resourceIndex;
    resource.byteOffset = 0;
    resource.byteSize = weight.canonicalBytes;
    resource.dataType = weight.executionDataType;
    resource.tensorName = weight.name;
    resource.semantic = plan.resources[weight.resourceIndex].semantic;
    resource.shape = weight.shape.empty() ? std::vector<int64_t>{1}
                                          : weight.shape;
    resource.relativeFile = ResourceFilename(weight.resourceIndex);
    AssetWriter writer;
    if (entry == entries.end() ||
        !writer.Open(temporary / resource.relativeFile, error) ||
        !CanonicalizeStorage(sourceDescriptor.Get(), *entry->second, weight,
                             &writer, error) ||
        !writer.Finish(weight.canonicalBytes, &resource.sha256, error) ||
        !CheckedAdd(built.canonicalResourceBytes, weight.canonicalBytes,
                    &built.canonicalResourceBytes)) {
      return false;
    }
    built.resources.push_back(std::move(resource));
  }
  if (built.resources.size() != kExpectedStorageCount ||
      built.canonicalResourceBytes != plan.canonicalFP16WeightBytes ||
      built.canonicalResourceBytes != expectedCanonicalBytes) {
    return Fail("FCPE emitted resource accounting mismatch", error);
  }

  std::string finalDigest;
  if (!SourceStatusMatches(sourceDescriptor.Get(), initialStatus, error) ||
      !HashFile(sourceDescriptor.Get(), sourceFileBytes, &finalDigest, error) ||
      finalDigest != built.sourceSha256) {
    if (error && error->empty())
      *error = "FCPE checkpoint digest changed during canonicalization";
    return false;
  }
  built.canonicalizationComplete = true;
  built.assetReadyForBackendPrepare =
      built.canonicalizationComplete && built.tensorContractVerified &&
      built.architectureVerified &&
      built.fixedGraphOperatorCoverageComplete && built.graphBlockers.empty();
  // This stage never attempts backend preparation.
  built.backendPrepareAttempted = false;
  built.backendPrepared = false;
  built.executionReady = false;

  const std::string manifest = BuildManifest(built, options);
  if (!WriteManifest(temporary / "manifest.json", manifest, error))
    return false;
  ScopedFD resourcesDirectory(
      open((temporary / "resources").c_str(),
           O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
  ScopedFD rootDirectory(open(temporary.c_str(),
                              O_RDONLY | O_DIRECTORY | O_CLOEXEC |
                                  O_NOFOLLOW));
  if (!resourcesDirectory || !rootDirectory ||
      fsync(resourcesDirectory.Get()) != 0 || fsync(rootDirectory.Get()) != 0) {
    return Fail("cannot flush FCPE canonical asset directories", error);
  }

#if defined(__APPLE__)
  if (renamex_np(temporary.c_str(), target.c_str(), RENAME_EXCL) != 0) {
    return Fail(errno == EEXIST
                    ? "FCPE destination appeared during atomic commit"
                    : "cannot atomically commit FCPE canonical assets",
                error);
  }
#else
#error "FCPE canonical assets require macOS renamex_np"
#endif
  temporaryGuard.Commit();
  ScopedFD parentDirectory(
      open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
  if (parentDirectory)
    (void)fsync(parentDirectory.Get());
  built.outputDirectory = target;
  *result = std::move(built);
  return true;
}

bool OpenExistingImpl(
    const std::filesystem::path &checkpoint,
    const FCPEWeightCanonicalizationOptions &options,
    const std::filesystem::path &destination,
    FCPEWeightCanonicalizationResult *result, std::string *error) {
  std::filesystem::path source;
  std::filesystem::path target;
  if (!ValidatePathWithoutSymlinks(checkpoint, true, &source, error) ||
      !ValidateExistingDirectoryWithoutSymlinks(destination, &target, error)) {
    return false;
  }
  if (source.extension() != ".pt")
    return Fail("FCPE source must retain the .pt extension", error);

  ScopedFD sourceDescriptor(
      open(source.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
  struct stat initialStatus {};
  if (!sourceDescriptor ||
      fstat(sourceDescriptor.Get(), &initialStatus) != 0 ||
      !S_ISREG(initialStatus.st_mode) || initialStatus.st_size <= 0 ||
      static_cast<uint64_t>(initialStatus.st_size) >
          kMaximumCheckpointBytes) {
    return Fail("FCPE checkpoint file status is invalid", error);
  }

  FCPECheckpointInfo checkpointInfo;
  if (!FCPEModelImporter{}.InspectCheckpoint(source, &checkpointInfo, error))
    return false;
  FCPEImportPlan plan;
  if (!FCPEModelPlanner{}.Build(checkpointInfo, options.importOptions, &plan,
                                error)) {
    return false;
  }
  struct stat pathStatus {};
  if (lstat(source.c_str(), &pathStatus) != 0 ||
      pathStatus.st_dev != initialStatus.st_dev ||
      pathStatus.st_ino != initialStatus.st_ino ||
      !SourceStatusMatches(sourceDescriptor.Get(), initialStatus, error)) {
    if (error && error->empty())
      *error = "FCPE checkpoint path changed during cache validation";
    return false;
  }
  if (!checkpointInfo.archiveValidated ||
      !checkpointInfo.pickleValidated ||
      !checkpointInfo.tensorStorageValidated ||
      !checkpointInfo.tensorContractVerified ||
      !checkpointInfo.architectureVerified ||
      checkpointInfo.archiveEntryCount != kExpectedEntryCount ||
      checkpointInfo.archiveStorageCount != kExpectedStorageCount ||
      checkpointInfo.tensors.size() != kExpectedStorageCount ||
      checkpointInfo.pythonExecuted ||
      checkpointInfo.pickleCallableExecuted ||
      plan.version != kFCPEImportPlanVersion ||
      plan.weights.size() != kExpectedStorageCount ||
      plan.sourceWeightBytes != checkpointInfo.archiveStorageBytes ||
      !plan.graphPlanned || !plan.graphCompiled ||
      !plan.schedulerPlanBuilt || plan.backendPrepareAttempted ||
      plan.backendPrepared || plan.executionReady) {
    return Fail("fresh FCPE import/plan contract is incomplete", error);
  }

  const uint64_t sourceFileBytes =
      static_cast<uint64_t>(initialStatus.st_size);
  StoredZipLayout zip;
  if (!ParseStoredZip(sourceDescriptor.Get(), sourceFileBytes, &zip, error))
    return false;
  if (zip.entries.size() != checkpointInfo.archiveEntryCount)
    return Fail("FCPE ZIP entry count changed after inspection", error);
  std::unordered_map<std::string, const StoredZipEntry *> entries;
  for (const auto &entry : zip.entries) {
    if (!entries.emplace(entry.name, &entry).second)
      return Fail("duplicate FCPE ZIP entry after inspection", error);
  }
  const std::string storagePrefix = checkpointInfo.archiveRoot + "data/";
  uint32_t localStorageEntryCount = 0;
  for (const auto &entry : zip.entries) {
    if (entry.name.starts_with(storagePrefix))
      ++localStorageEntryCount;
  }
  if (localStorageEntryCount != kExpectedStorageCount)
    return Fail("FCPE local ZIP storage count changed after inspection",
                error);

  ScopedFD rootDirectory =
      OpenDirectoryNoFollow(target, "canonical asset directory", error);
  struct stat rootDirectoryStatus {};
  if (!rootDirectory ||
      fstat(rootDirectory.Get(), &rootDirectoryStatus) != 0 ||
      !S_ISDIR(rootDirectoryStatus.st_mode)) {
    if (error && error->empty())
      *error = "cannot inspect FCPE canonical asset directory";
    return false;
  }
  std::set<std::string> rootNames;
  if (!DirectoryNames(rootDirectory.Get(), &rootNames, error) ||
      rootNames != std::set<std::string>{"manifest.json", "resources"}) {
    if (error && error->empty())
      *error = "FCPE canonical asset root entries do not match the schema";
    return false;
  }
  ScopedFD resourceDirectory(
      openat(rootDirectory.Get(), "resources",
             O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
  struct stat resourceDirectoryStatus {};
  if (!resourceDirectory ||
      fstat(resourceDirectory.Get(), &resourceDirectoryStatus) != 0 ||
      !S_ISDIR(resourceDirectoryStatus.st_mode)) {
    return Fail("FCPE resources must be a regular non-symlink directory",
                error);
  }
  std::string observedManifest;
  if (!ReadBoundedRegularAt(rootDirectory.Get(), "manifest.json",
                            kMaximumManifestBytes, &observedManifest, error)) {
    return false;
  }

  FCPEWeightCanonicalizationResult built;
  built.tensorContractVerified = checkpointInfo.tensorContractVerified;
  built.architectureVerified = checkpointInfo.architectureVerified;
  built.backendPrepareAttempted = false;
  built.backendPrepared = false;
  built.executionReady = false;
  built.pythonExecuted = false;
  built.pickleCallableExecuted = false;
  built.sourceFileBytes = sourceFileBytes;
  built.sourceWeightBytes = plan.sourceWeightBytes;
  built.directSPXTaskCount = plan.directSPXTaskCount;
  built.backendBlockedTaskCount = plan.backendBlockedTaskCount;
  built.fixedFrameCount = plan.fixedFrameCount;
  built.maximumFrameCount = plan.maximumFrameCount;
  built.fixedGraphOperatorCoverageComplete =
      plan.fixedFrameCount != 0 && plan.directSPXTaskCount == 58 &&
      plan.backendBlockedTaskCount == 0 &&
      plan.compileRequest.tasks.size() == 58;
  for (const auto &blocker : plan.blockers) {
    if (blocker.find("Float32 storages") == std::string::npos &&
        blocker.find("no Metal/MPSGraph Executor::Prepare") ==
            std::string::npos) {
      built.graphBlockers.push_back(blocker);
    }
  }
  if (!HashFile(sourceDescriptor.Get(), sourceFileBytes, &built.sourceSha256,
                error)) {
    return false;
  }

  uint64_t expectedCanonicalBytes = 0;
  std::unordered_set<std::string> usedEntries;
  std::unordered_set<uint32_t> resourceIndices;
  std::set<std::string> expectedResourceNames;
  built.resources.reserve(plan.weights.size());
  for (const auto &weight : plan.weights) {
    if (weight.sourceTensorIndex >= checkpointInfo.tensors.size() ||
        weight.resourceIndex >= plan.resources.size() ||
        !resourceIndices.insert(weight.resourceIndex).second) {
      return Fail("FCPE weight/resource plan index audit failed", error);
    }
    const auto &plannedResource = plan.resources[weight.resourceIndex];
    if (weight.sourceDataType != spx::TensorDataType::Float32 ||
        weight.executionDataType != spx::TensorDataType::Float16 ||
        !weight.requiresFP16Canonicalization ||
        plannedResource.bindlessIndex != weight.resourceIndex ||
        plannedResource.byteOffset != 0 || !plannedResource.persistent ||
        plannedResource.dataType != spx::TensorDataType::Float16 ||
        plannedResource.layout != spx::TensorLayout::Contiguous ||
        plannedResource.semantic != "fcpe.weight:" + weight.name ||
        plannedResource.byteSize != weight.canonicalBytes) {
      return Fail("FCPE weight/resource plan audit failed", error);
    }
    const auto &tensor = checkpointInfo.tensors[weight.sourceTensorIndex];
    uint64_t tensorElements = 1;
    std::vector<int64_t> exactShape;
    exactShape.reserve(tensor.shape.size());
    if (tensor.shape.empty())
      tensorElements = 1;
    for (uint64_t dimension : tensor.shape) {
      if (dimension == 0 ||
          dimension >
              static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) ||
          dimension >
              std::numeric_limits<uint64_t>::max() / tensorElements) {
        return Fail("FCPE tensor shape overflow during cache audit", error);
      }
      tensorElements *= dimension;
      exactShape.push_back(static_cast<int64_t>(dimension));
    }
    const std::vector<int64_t> executionShape =
        exactShape.empty() ? std::vector<int64_t>{1} : exactShape;
    std::vector<int64_t> expectedByteStrides;
    if (!ContiguousByteStrides(executionShape, 2, &expectedByteStrides))
      return Fail("FCPE execution resource stride overflow", error);
    if (tensor.name != weight.name ||
        tensor.dtype != RVCTensorDType::Float32 ||
        tensor.storageOffset != 0 ||
        tensor.storageElementCount != tensorElements ||
        tensor.stride != ContiguousElementStrides(tensor.shape) ||
        weight.shape != exactShape ||
        plannedResource.shape != executionShape ||
        plannedResource.byteStrides != expectedByteStrides ||
        weight.sourceBytes != tensorElements * 4 ||
        weight.canonicalBytes != tensorElements * 2 ||
        !usedEntries.insert(weight.sourceArchiveEntry).second ||
        !CheckedAdd(expectedCanonicalBytes, weight.canonicalBytes,
                    &expectedCanonicalBytes) ||
        expectedCanonicalBytes > kMaximumCanonicalBytes) {
      return Fail("FCPE owning storage/shape/stride contract mismatch",
                  error);
    }
    const auto entry = entries.find(weight.sourceArchiveEntry);
    if (entry == entries.end() ||
        entry->second->uncompressedBytes != weight.sourceBytes) {
      return Fail("FCPE planned storage entry is absent or wrong-sized",
                  error);
    }

    FCPECanonicalResource resource;
    resource.resourceIndex = weight.resourceIndex;
    resource.byteOffset = 0;
    resource.byteSize = weight.canonicalBytes;
    resource.dataType = weight.executionDataType;
    resource.tensorName = weight.name;
    resource.semantic = plannedResource.semantic;
    resource.shape = executionShape;
    resource.relativeFile = ResourceFilename(weight.resourceIndex);
    const std::filesystem::path relative(resource.relativeFile);
    if (relative.parent_path() != "resources" ||
        relative.filename().empty() ||
        !expectedResourceNames.insert(relative.filename().string()).second) {
      return Fail("FCPE deterministic resource path contract failed", error);
    }

    AssetWriter expectedWriter;
    expectedWriter.OpenHashOnly();
    if (!CanonicalizeStorage(sourceDescriptor.Get(), *entry->second, weight,
                             &expectedWriter, error) ||
        !expectedWriter.Finish(weight.canonicalBytes, &resource.sha256,
                               error)) {
      return false;
    }
    std::string cachedDigest;
    if (!HashRegularAt(resourceDirectory.Get(),
                       relative.filename().string(), resource.byteSize,
                       &cachedDigest, error) ||
        cachedDigest != resource.sha256) {
      if (error && error->empty())
        *error =
            "FCPE cached resource digest differs from regenerated source";
      return false;
    }
    if (!CheckedAdd(built.canonicalResourceBytes, resource.byteSize,
                    &built.canonicalResourceBytes)) {
      return Fail("FCPE cached resource byte accounting overflow", error);
    }
    built.resources.push_back(std::move(resource));
  }
  if (usedEntries.size() != kExpectedStorageCount ||
      resourceIndices.size() != kExpectedStorageCount ||
      built.resources.size() != kExpectedStorageCount ||
      expectedCanonicalBytes != plan.canonicalFP16WeightBytes ||
      built.canonicalResourceBytes != expectedCanonicalBytes) {
    return Fail("FCPE canonical cache resource accounting mismatch", error);
  }
  for (uint32_t index = 0; index < kExpectedStorageCount; ++index) {
    if (!resourceIndices.contains(index))
      return Fail("FCPE canonical resource index set is not contiguous",
                  error);
  }
  for (const auto &entry : zip.entries) {
    if (entry.name.starts_with(storagePrefix) &&
        !usedEntries.contains(entry.name)) {
      return Fail("FCPE ZIP contains an unbound storage entry", error);
    }
  }
  std::set<std::string> observedResourceNames;
  if (!DirectoryNames(resourceDirectory.Get(), &observedResourceNames, error) ||
      observedResourceNames != expectedResourceNames) {
    if (error && error->empty())
      *error = "FCPE cached resource directory entries do not match the plan";
    return false;
  }

  std::string finalDigest;
  if (!SourceStatusMatches(sourceDescriptor.Get(), initialStatus, error) ||
      !HashFile(sourceDescriptor.Get(), sourceFileBytes, &finalDigest, error) ||
      finalDigest != built.sourceSha256) {
    if (error && error->empty())
      *error = "FCPE checkpoint digest changed during cache validation";
    return false;
  }
  struct stat finalTargetStatus {};
  if (lstat(target.c_str(), &finalTargetStatus) != 0 ||
      !S_ISDIR(finalTargetStatus.st_mode) ||
      finalTargetStatus.st_dev != rootDirectoryStatus.st_dev ||
      finalTargetStatus.st_ino != rootDirectoryStatus.st_ino ||
      !FileStatusMatches(rootDirectory.Get(), rootDirectoryStatus,
                         "FCPE canonical asset directory", error) ||
      !FileStatusMatches(resourceDirectory.Get(), resourceDirectoryStatus,
                         "FCPE resource directory", error)) {
    if (error && error->empty())
      *error = "FCPE canonical asset path changed during cache validation";
    return false;
  }
  built.canonicalizationComplete = true;
  built.assetReadyForBackendPrepare =
      built.tensorContractVerified && built.architectureVerified &&
      built.fixedGraphOperatorCoverageComplete && built.graphBlockers.empty();
  built.outputDirectory = target;

  const std::string expectedManifest = BuildManifest(built, options);
  if (!ManifestMatchesExactly(observedManifest, expectedManifest, error))
    return false;
  *result = std::move(built);
  return true;
}

} // namespace

bool FCPEWeightCanonicalizer::Canonicalize(
    const std::filesystem::path &checkpoint,
    const FCPEWeightCanonicalizationOptions &options,
    const std::filesystem::path &destination,
    FCPEWeightCanonicalizationResult *result, std::string *error) const {
  if (error)
    error->clear();
  if (!result)
    return Fail("FCPE canonicalization result pointer is null", error);
  *result = {};
  try {
    return CanonicalizeImpl(checkpoint, options, destination, result, error);
  } catch (const std::bad_alloc &) {
    *result = {};
    return Fail("FCPE canonicalization exceeded bounded memory", error);
  } catch (const std::exception &) {
    *result = {};
    return Fail("FCPE canonicalization rejected after an exception", error);
  } catch (...) {
    *result = {};
    return Fail("FCPE canonicalization rejected after an unknown exception",
                error);
  }
}

bool FCPEWeightCanonicalizer::OpenExisting(
    const std::filesystem::path &checkpoint,
    const FCPEWeightCanonicalizationOptions &options,
    const std::filesystem::path &destination,
    FCPEWeightCanonicalizationResult *result, std::string *error) const {
  if (error)
    error->clear();
  if (!result)
    return Fail("FCPE cache-open result pointer is null", error);
  try {
    FCPEWeightCanonicalizationResult verified;
    if (!OpenExistingImpl(checkpoint, options, destination, &verified, error))
      return false;
    *result = std::move(verified);
    return true;
  } catch (const std::bad_alloc &) {
    return Fail("FCPE cache validation exceeded bounded memory", error);
  } catch (const std::exception &) {
    return Fail("FCPE cache validation rejected after an exception", error);
  } catch (...) {
    return Fail("FCPE cache validation rejected after an unknown exception",
                error);
  }
}

} // namespace auralis
