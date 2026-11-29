#include "RMVPEWeightCanonicalizer.h"
#include "nlohmann/json.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstring>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <sys/stat.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif
#include <filesystem>
#include <iterator>
#include <limits>
#include <set>
#include <sstream>
#include <string_view>
#include <unordered_set>
#include <vector>

#if defined(__APPLE__)
#include <sys/stdio.h>
#endif

#if defined(_WIN32)
typedef struct _stat64 RMVPEPlatformStat;
#endif

namespace auralis {
namespace {

constexpr size_t kStreamChunkBytes = 64 * 1024;
constexpr uint64_t kMaxCanonicalBytes = 2ull * 1024ull * 1024ull * 1024ull;
constexpr uint64_t kMaxManifestMetadataBytes = 2ull * 1024ull * 1024ull;
constexpr uint64_t kMaxManifestBytes = 2ull * 1024ull * 1024ull;

#if defined(_WIN32)
using PlatformStat = RMVPEPlatformStat;
constexpr int kInvalidDescriptor = -1;

int CloseDescriptor(int descriptor) { return _close(descriptor); }
int OpenReadOnly(const std::filesystem::path &path) {
  return _wopen(path.c_str(), _O_RDONLY | _O_BINARY | _O_NOINHERIT);
}
int OpenWriteExclusive(const std::filesystem::path &path) {
  return _wopen(path.c_str(), _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY |
                                   _O_NOINHERIT,
                _S_IREAD | _S_IWRITE);
}
int DuplicateDescriptor(int descriptor) { return _dup(descriptor); }
int DescriptorStatus(int descriptor, PlatformStat *status) {
  return _fstat64(descriptor, status);
}
bool IsRegular(const PlatformStat &status) {
  return (status.st_mode & _S_IFMT) == _S_IFREG;
}
int64_t StatusSize(const PlatformStat &status) { return status.st_size; }
bool StatusMatches(const PlatformStat &lhs, const PlatformStat &rhs) {
  return lhs.st_dev == rhs.st_dev && lhs.st_ino == rhs.st_ino &&
         lhs.st_mode == rhs.st_mode && lhs.st_size == rhs.st_size &&
         lhs.st_mtime == rhs.st_mtime && lhs.st_ctime == rhs.st_ctime;
}
int FlushDescriptor(int descriptor) { return _commit(descriptor); }
int64_t ReadDescriptorAt(int descriptor, void *bytes, size_t byteCount,
                         uint64_t offset) {
  if (offset > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) ||
      _lseeki64(descriptor, static_cast<int64_t>(offset), SEEK_SET) < 0) {
    return -1;
  }
  return _read(descriptor, bytes, static_cast<unsigned int>(byteCount));
}
int64_t WriteDescriptor(int descriptor, const void *bytes, size_t byteCount) {
  return _write(descriptor, bytes, static_cast<unsigned int>(byteCount));
}
int ProcessIdentifier() { return _getpid(); }
#else
using PlatformStat = struct stat;
constexpr int kInvalidDescriptor = -1;

int CloseDescriptor(int descriptor) { return close(descriptor); }
int OpenReadOnly(const std::filesystem::path &path) {
  return open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
}
int OpenWriteExclusive(const std::filesystem::path &path) {
  return open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC |
                                O_NOFOLLOW,
              0600);
}
int DuplicateDescriptor(int descriptor) {
  return fcntl(descriptor, F_DUPFD_CLOEXEC, 0);
}
int DescriptorStatus(int descriptor, PlatformStat *status) {
  return fstat(descriptor, status);
}
bool IsRegular(const PlatformStat &status) { return S_ISREG(status.st_mode); }
int64_t StatusSize(const PlatformStat &status) { return status.st_size; }
bool StatusMatches(const PlatformStat &lhs, const PlatformStat &rhs) {
  return lhs.st_dev == rhs.st_dev && lhs.st_ino == rhs.st_ino &&
         lhs.st_mode == rhs.st_mode && lhs.st_size == rhs.st_size &&
         lhs.st_mtimespec.tv_sec == rhs.st_mtimespec.tv_sec &&
         lhs.st_mtimespec.tv_nsec == rhs.st_mtimespec.tv_nsec &&
         lhs.st_ctimespec.tv_sec == rhs.st_ctimespec.tv_sec &&
         lhs.st_ctimespec.tv_nsec == rhs.st_ctimespec.tv_nsec;
}
int FlushDescriptor(int descriptor) { return fsync(descriptor); }
int64_t ReadDescriptorAt(int descriptor, void *bytes, size_t byteCount,
                         uint64_t offset) {
  if (offset > static_cast<uint64_t>(std::numeric_limits<off_t>::max()))
    return -1;
  return pread(descriptor, bytes, byteCount, static_cast<off_t>(offset));
}
int64_t WriteDescriptor(int descriptor, const void *bytes, size_t byteCount) {
  return write(descriptor, bytes, byteCount);
}
int ProcessIdentifier() { return getpid(); }
#endif

bool CheckedAdd(uint64_t lhs, uint64_t rhs, uint64_t *result) {
  if (!result || rhs > std::numeric_limits<uint64_t>::max() - lhs)
    return false;
  *result = lhs + rhs;
  return true;
}

class ScopedFD {
public:
  ScopedFD() = default;
  explicit ScopedFD(int fd) : m_fd(fd) {}
  ~ScopedFD() {
    if (m_fd >= 0)
      CloseDescriptor(m_fd);
  }
  ScopedFD(const ScopedFD &) = delete;
  ScopedFD &operator=(const ScopedFD &) = delete;
  ScopedFD(ScopedFD &&other) noexcept : m_fd(other.m_fd) {
    other.m_fd = -1;
  }
  ScopedFD &operator=(ScopedFD &&other) noexcept {
    if (this != &other) {
      if (m_fd >= 0)
        CloseDescriptor(m_fd);
      m_fd = other.m_fd;
      other.m_fd = -1;
    }
    return *this;
  }
  int Get() const { return m_fd; }
  explicit operator bool() const { return m_fd >= 0; }

private:
  int m_fd = kInvalidDescriptor;
};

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
      length[length.size() - 1 - index] =
          static_cast<uint8_t>(bitCount >> (index * 8));
    }
    Update(length.data(), length.size());

    constexpr char digits[] = "0123456789abcdef";
    std::string result(64, '0');
    for (size_t word = 0; word < m_state.size(); ++word) {
      for (size_t byte = 0; byte < 4; ++byte) {
        const uint8_t value =
            static_cast<uint8_t>(m_state[word] >> ((3 - byte) * 8));
        result[(word * 4 + byte) * 2] = digits[value >> 4];
        result[(word * 4 + byte) * 2 + 1] = digits[value & 15];
      }
    }
    return result;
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
      const uint32_t temp1 =
          h + s1 + choice + constants[index] + words[index];
      const uint32_t s0 =
          RotateRight(a, 2) ^ RotateRight(a, 13) ^ RotateRight(a, 22);
      const uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
      const uint32_t temp2 = s0 + majority;
      h = g;
      g = f;
      f = e;
      e = d + temp1;
      d = c;
      c = b;
      b = a;
      a = temp1 + temp2;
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

bool Fail(std::string message, std::string *error) {
  if (error)
    *error = std::move(message);
  return false;
}

bool ValidateExistingPathWithoutSymlinks(const std::filesystem::path &path,
                                         bool requireRegular,
                                         std::string *error) {
  std::error_code absoluteError;
  const auto absolute =
      std::filesystem::absolute(path, absoluteError).lexically_normal();
  if (absoluteError || absolute.empty())
    return Fail("cannot make path absolute: " + path.string(), error);
#if defined(_WIN32)
  auto cursor = absolute.root_path();
  for (const auto &component : absolute.relative_path()) {
    cursor /= component;
    const DWORD attributes = GetFileAttributesW(cursor.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES ||
        (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
      return Fail("symbolic link path component rejected: " + path.string(),
                  error);
    }
  }
#endif
  std::error_code statusError;
  const auto linkStatus =
      std::filesystem::symlink_status(absolute, statusError);
  if (statusError)
    return Fail("cannot inspect path: " + path.string(), error);
  if (std::filesystem::is_symlink(linkStatus))
    return Fail("symbolic link path rejected: " + path.string(), error);
  const auto canonical = std::filesystem::canonical(absolute, statusError);
  if (statusError || canonical.empty())
    return Fail("cannot canonicalize path: " + path.string(), error);
  // Requiring the lexical and canonical paths to match rejects symlinks in
  // every component, not only a symlink at the leaf.
  if (canonical != absolute)
    return Fail("symbolic link path component rejected: " + path.string(),
                error);
  const auto status = std::filesystem::status(canonical, statusError);
  if (statusError ||
      (requireRegular && !std::filesystem::is_regular_file(status))) {
    return Fail("source is not a regular file", error);
  }
  return true;
}

bool ValidateDestination(const std::filesystem::path &destination,
                         std::filesystem::path *absoluteDestination,
                         std::string *error) {
  if (!absoluteDestination || destination.filename().empty() ||
      destination.filename() == "." || destination.filename() == "..") {
    return Fail("canonical asset destination is invalid", error);
  }
  std::error_code absoluteError;
  const auto absolute =
      std::filesystem::absolute(destination, absoluteError).lexically_normal();
  if (absoluteError || absolute.empty())
    return Fail("cannot make canonical asset destination absolute", error);
  std::error_code existsError;
  if (std::filesystem::exists(absolute, existsError) ||
      std::filesystem::is_symlink(
          std::filesystem::symlink_status(absolute, existsError))) {
    return Fail("canonical asset destination already exists", error);
  }
  if (existsError &&
      existsError != std::errc::no_such_file_or_directory) {
    return Fail("cannot inspect canonical asset destination", error);
  }
  const auto parent = absolute.parent_path();
  if (parent.empty() ||
      !ValidateExistingPathWithoutSymlinks(parent, false, error)) {
    return false;
  }
  std::error_code statusError;
  if (!std::filesystem::is_directory(
          std::filesystem::status(parent, statusError)) ||
      statusError) {
    return Fail("canonical asset destination parent is not a directory",
                error);
  }
  const auto canonicalParent =
      std::filesystem::canonical(parent, statusError);
  if (statusError)
    return Fail("cannot canonicalize canonical asset parent", error);
  *absoluteDestination = canonicalParent / absolute.filename();
  return true;
}

ScopedFD OpenRegularNoFollow(const std::filesystem::path &path,
                             std::string *error) {
  const int fd = OpenReadOnly(path);
  if (fd < 0) {
    Fail("cannot securely open source file: " + path.string(), error);
    return {};
  }
  PlatformStat status {};
  if (DescriptorStatus(fd, &status) != 0 || !IsRegular(status)) {
    Fail("source file changed or is not regular: " + path.string(), error);
    CloseDescriptor(fd);
    return {};
  }
  return ScopedFD(fd);
}

bool PReadExact(int fd, uint64_t offset, void *bytes, size_t byteCount,
                std::string *error) {
  auto *destination = static_cast<uint8_t *>(bytes);
  while (byteCount != 0) {
    const int64_t readBytes =
        ReadDescriptorAt(fd, destination, byteCount, offset);
    if (readBytes <= 0)
      return Fail("source slice changed or became truncated", error);
    destination += readBytes;
    offset += static_cast<uint64_t>(readBytes);
    byteCount -= static_cast<size_t>(readBytes);
  }
  return true;
}

class AssetWriter {
public:
  bool Open(const std::filesystem::path &path, std::string *error) {
    m_fd = ScopedFD(OpenWriteExclusive(path));
    return m_fd ? true : Fail("cannot create canonical resource file", error);
  }

  void OpenHashOnly() { m_hashOnly = true; }

  bool Write(const void *bytes, size_t byteCount, std::string *error) {
    const auto *source = static_cast<const uint8_t *>(bytes);
    m_hash.Update(bytes, byteCount);
    if (byteCount > std::numeric_limits<uint64_t>::max() - m_bytes)
      return Fail("canonical resource byte count overflow", error);
    m_bytes += byteCount;
    if (m_hashOnly)
      return true;
    while (byteCount != 0) {
      const int64_t written = WriteDescriptor(m_fd.Get(), source, byteCount);
      if (written <= 0)
        return Fail("cannot write canonical resource file", error);
      source += written;
      byteCount -= static_cast<size_t>(written);
    }
    return true;
  }

  bool Finish(uint64_t expectedBytes, std::string *digest,
              std::string *error) {
    if (m_bytes != expectedBytes)
      return Fail("canonical resource size does not match import plan", error);
    if (!m_hashOnly && FlushDescriptor(m_fd.Get()) != 0)
      return Fail("cannot flush canonical resource file", error);
    if (digest)
      *digest = m_hash.FinishHex();
    return true;
  }

private:
  ScopedFD m_fd;
  SHA256 m_hash;
  uint64_t m_bytes = 0;
  bool m_hashOnly = false;
};

uint32_t SourceWidth(uint32_t onnxDataType) {
  switch (onnxDataType) {
  case 1:
  case 6:
  case 12:
    return 4;
  case 2:
  case 3:
  case 9:
    return 1;
  case 4:
  case 5:
  case 10:
    return 2;
  case 7:
    return 8;
  default:
    return 0;
  }
}

uint32_t ExecutionWidth(spx::TensorDataType type) {
  switch (type) {
  case spx::TensorDataType::Float16:
  case spx::TensorDataType::Int16:
  case spx::TensorDataType::UInt16:
    return 2;
  case spx::TensorDataType::Float32:
  case spx::TensorDataType::Int32:
  case spx::TensorDataType::UInt32:
    return 4;
  case spx::TensorDataType::Int64:
    return 8;
  case spx::TensorDataType::Int8:
  case spx::TensorDataType::UInt8:
    return 1;
  case spx::TensorDataType::Unknown:
    return 0;
  }
  return 0;
}

bool Float32BitsToFiniteHalf(uint32_t bits, uint16_t *half,
                             std::string *error) {
  const uint32_t sign = (bits >> 16) & 0x8000u;
  const uint32_t exponent = (bits >> 23) & 0xffu;
  uint32_t significand = bits & 0x7fffffu;
  if (exponent == 0xffu)
    return Fail("non-finite Float32 initializer value rejected", error);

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
      return Fail("Float32 initializer overflows finite Float16", error);
    rounded |= static_cast<uint32_t>(halfExponent) << 10;
  }
  const uint16_t value = static_cast<uint16_t>(sign | rounded);
  if ((value & 0x7c00u) == 0x7c00u)
    return Fail("canonical Float16 initializer became non-finite", error);
  *half = value;
  return true;
}

bool ValidateFiniteHalf(uint16_t value, std::string *error) {
  return (value & 0x7c00u) != 0x7c00u
             ? true
             : Fail("non-finite Float16 initializer value rejected", error);
}

bool EncodingMatchesType(uint32_t type, RMVPEOnnxDataEncoding encoding) {
  if (encoding == RMVPEOnnxDataEncoding::RawLittleEndian)
    return true;
  switch (type) {
  case 1:
    return encoding == RMVPEOnnxDataEncoding::PackedFloat32 ||
           encoding == RMVPEOnnxDataEncoding::ScalarFloat32;
  case 2:
  case 3:
  case 4:
  case 5:
  case 6:
  case 9:
  case 10:
    return encoding == RMVPEOnnxDataEncoding::PackedInt32Varint ||
           encoding == RMVPEOnnxDataEncoding::ScalarInt32Varint;
  case 7:
    return encoding == RMVPEOnnxDataEncoding::PackedInt64Varint ||
           encoding == RMVPEOnnxDataEncoding::ScalarInt64Varint;
  case 12:
    return encoding == RMVPEOnnxDataEncoding::PackedUInt64Varint ||
           encoding == RMVPEOnnxDataEncoding::ScalarUInt64Varint;
  default:
    return false;
  }
}

bool WriteLittleEndian(AssetWriter *writer, uint64_t value, uint32_t width,
                       std::string *error) {
  std::array<uint8_t, 8> bytes{};
  for (uint32_t index = 0; index < width; ++index)
    bytes[index] = static_cast<uint8_t>(value >> (index * 8));
  return writer->Write(bytes.data(), width, error);
}

bool DecodeCanonicalVarint(const uint8_t *bytes, size_t byteCount,
                           size_t *position, uint64_t *value,
                           std::string *error) {
  if (!position || !value)
    return Fail("invalid varint decoder state", error);
  const size_t begin = *position;
  uint64_t result = 0;
  for (uint32_t index = 0; index < 10 && *position < byteCount; ++index) {
    const uint8_t byte = bytes[(*position)++];
    if (index == 9 && byte > 1)
      return Fail("typed initializer varint overflows uint64", error);
    result |= static_cast<uint64_t>(byte & 0x7f) << (index * 7);
    if ((byte & 0x80u) == 0) {
      uint32_t minimumBytes = 1;
      for (uint64_t remaining = result; remaining >= 0x80;
           remaining >>= 7) {
        ++minimumBytes;
      }
      if (*position - begin != minimumBytes)
        return Fail("non-canonical typed initializer varint rejected", error);
      *value = result;
      return true;
    }
  }
  return Fail("truncated typed initializer varint", error);
}

bool WriteIntegerValue(AssetWriter *writer, uint32_t onnxType, uint64_t raw,
                       std::string *error) {
  const auto signedInt32 = [](uint64_t encoded,
                              int32_t *value) -> bool {
    const int32_t decoded =
        static_cast<int32_t>(static_cast<uint32_t>(encoded));
    const uint64_t canonical =
        decoded < 0 ? static_cast<uint64_t>(static_cast<int64_t>(decoded))
                    : static_cast<uint64_t>(decoded);
    if (encoded != canonical)
      return false;
    *value = decoded;
    return true;
  };
  switch (onnxType) {
  case 2:
    if (raw > std::numeric_limits<uint8_t>::max())
      return Fail("UINT8 typed initializer value is out of range", error);
    return WriteLittleEndian(writer, raw, 1, error);
  case 3: {
    int32_t value = 0;
    if (!signedInt32(raw, &value))
      return Fail("INT8 typed initializer encoding is invalid", error);
    if (value < std::numeric_limits<int8_t>::min() ||
        value > std::numeric_limits<int8_t>::max()) {
      return Fail("INT8 typed initializer value is out of range", error);
    }
    return WriteLittleEndian(writer, static_cast<uint8_t>(value), 1, error);
  }
  case 4:
    if (raw > std::numeric_limits<uint16_t>::max())
      return Fail("UINT16 typed initializer value is out of range", error);
    return WriteLittleEndian(writer, raw, 2, error);
  case 5: {
    int32_t value = 0;
    if (!signedInt32(raw, &value))
      return Fail("INT16 typed initializer encoding is invalid", error);
    if (value < std::numeric_limits<int16_t>::min() ||
        value > std::numeric_limits<int16_t>::max()) {
      return Fail("INT16 typed initializer value is out of range", error);
    }
    return WriteLittleEndian(writer, static_cast<uint16_t>(value), 2, error);
  }
  case 6: {
    int32_t value = 0;
    if (!signedInt32(raw, &value))
      return Fail("INT32 typed initializer encoding is invalid", error);
    return WriteLittleEndian(writer, static_cast<uint32_t>(value), 4, error);
  }
  case 7:
    return WriteLittleEndian(writer, raw, 8, error);
  case 9:
    if (raw > 1)
      return Fail("BOOL typed initializer value is not zero or one", error);
    return WriteLittleEndian(writer, raw, 1, error);
  case 10: {
    if (raw > std::numeric_limits<uint16_t>::max())
      return Fail("FLOAT16 typed initializer bits are out of range", error);
    const auto value = static_cast<uint16_t>(raw);
    if (!ValidateFiniteHalf(value, error))
      return false;
    return WriteLittleEndian(writer, value, 2, error);
  }
  case 12:
    if (raw > std::numeric_limits<uint32_t>::max())
      return Fail("UINT32 typed initializer value is out of range", error);
    return WriteLittleEndian(writer, raw, 4, error);
  default:
    return Fail("unsupported typed integer initializer data type", error);
  }
}

struct OpenSource {
  ScopedFD fd;
  uint64_t byteSize = 0;
  PlatformStat initialStatus {};
};

bool SourceStatusMatches(const OpenSource &source, std::string *error) {
  PlatformStat current {};
  if (DescriptorStatus(source.fd.Get(), &current) != 0 ||
      !StatusMatches(current, source.initialStatus)) {
    return Fail("source-slice file changed while it was being read", error);
  }
  return true;
}

bool OpenSliceSource(const std::filesystem::path &source,
                     const RMVPEOnnxDataSlice &slice, OpenSource *opened,
                     int validatedMainSourceFD, std::string *error) {
  if (!opened)
    return Fail("null source-slice state", error);
  if (slice.sourceRelativeFile.empty()) {
    const int duplicate = DuplicateDescriptor(validatedMainSourceFD);
    if (duplicate < 0)
      return Fail("cannot duplicate validated ONNX source descriptor", error);
    opened->fd = ScopedFD(duplicate);
  } else {
    const std::filesystem::path relative(slice.sourceRelativeFile);
    if (relative.empty() || relative.is_absolute() ||
        relative.lexically_normal() != relative ||
        std::any_of(relative.begin(), relative.end(), [](const auto &part) {
          return part == ".." || part == "." || part.empty();
        })) {
      return Fail("unsafe external source-slice path rejected", error);
    }
#if defined(_WIN32)
    const auto candidate = (source.parent_path() / relative).lexically_normal();
    std::error_code pathError;
    const auto sourceParent =
        std::filesystem::canonical(source.parent_path(), pathError);
    const auto canonicalCandidate =
        std::filesystem::canonical(candidate, pathError);
    const auto withinParent = canonicalCandidate.lexically_relative(sourceParent);
    if (pathError || canonicalCandidate.empty() || withinParent.empty() ||
        withinParent.is_absolute() ||
        std::any_of(withinParent.begin(), withinParent.end(),
                    [](const auto &part) { return part == ".."; }) ||
        !ValidateExistingPathWithoutSymlinks(candidate, true, error)) {
      return Fail("external source-slice symlink or path rejected", error);
    }
    opened->fd = ScopedFD(OpenReadOnly(canonicalCandidate));
#else
    ScopedFD directory(open(source.parent_path().c_str(),
                            O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    if (!directory)
      return Fail("cannot securely open ONNX source directory", error);
    size_t componentIndex = 0;
    const size_t componentCount =
        static_cast<size_t>(std::distance(relative.begin(), relative.end()));
    for (const auto &component : relative) {
      ++componentIndex;
      const bool final = componentIndex == componentCount;
      const int flags =
          O_RDONLY | O_CLOEXEC | O_NOFOLLOW |
          (final ? 0 : O_DIRECTORY);
      const int child = openat(directory.Get(), component.c_str(), flags);
      if (child < 0)
        return Fail("external source-slice symlink or path rejected", error);
      if (final) {
        opened->fd = ScopedFD(child);
      } else {
        directory = ScopedFD(child);
      }
    }
#endif
  }
  if (!opened->fd)
    return false;
  if (DescriptorStatus(opened->fd.Get(), &opened->initialStatus) != 0 ||
      StatusSize(opened->initialStatus) < 0 ||
      !IsRegular(opened->initialStatus)) {
    return Fail("cannot stat source-slice file", error);
  }
  opened->byteSize =
      static_cast<uint64_t>(StatusSize(opened->initialStatus));
  if (slice.fileOffset > opened->byteSize ||
      slice.byteLength > opened->byteSize - slice.fileOffset) {
    return Fail("source slice range changed after validation", error);
  }
  return true;
}

bool StreamRaw(const OpenSource &source, const RMVPEOnnxDataSlice &slice,
               const RMVPEOnnxTensorPlan &tensor, AssetWriter *writer,
               uint64_t *elementsWritten, std::string *error) {
  const uint32_t sourceWidth = SourceWidth(tensor.onnxDataType);
  if (sourceWidth == 0 || slice.byteLength % sourceWidth != 0 ||
      slice.elementCount != slice.byteLength / sourceWidth) {
    return Fail("raw initializer slice metadata is inconsistent", error);
  }
  const size_t chunkBytes =
      (kStreamChunkBytes / sourceWidth) * sourceWidth;
  std::vector<uint8_t> input(chunkBytes);
  std::vector<uint8_t> output(
      tensor.onnxDataType == 1 ? (chunkBytes / 4) * 2 : chunkBytes);
  uint64_t remaining = slice.byteLength;
  uint64_t offset = slice.fileOffset;
  while (remaining != 0) {
    const size_t count =
        static_cast<size_t>(std::min<uint64_t>(remaining, input.size()));
    if (!PReadExact(source.fd.Get(), offset, input.data(), count, error))
      return false;
    if (tensor.onnxDataType == 1) {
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
      if (!writer->Write(output.data(), (count / 4) * 2, error))
        return false;
    } else {
      if (tensor.onnxDataType == 10) {
        for (size_t index = 0; index < count; index += 2) {
          const uint16_t value =
              static_cast<uint16_t>(input[index]) |
              (static_cast<uint16_t>(input[index + 1]) << 8);
          if (!ValidateFiniteHalf(value, error))
            return false;
        }
      } else if (tensor.onnxDataType == 9 &&
                 std::any_of(input.begin(), input.begin() + count,
                             [](uint8_t value) { return value > 1; })) {
        return Fail("BOOL raw initializer value is not zero or one", error);
      }
      if (!writer->Write(input.data(), count, error))
        return false;
    }
    offset += count;
    remaining -= count;
  }
  if (!CheckedAdd(*elementsWritten, slice.elementCount, elementsWritten))
    return Fail("initializer element accounting overflow", error);
  return true;
}

bool StreamTyped(const OpenSource &source, const RMVPEOnnxDataSlice &slice,
                 const RMVPEOnnxTensorPlan &tensor, AssetWriter *writer,
                 uint64_t *elementsWritten, std::string *error) {
  if (slice.byteLength > kStreamChunkBytes &&
      slice.encoding != RMVPEOnnxDataEncoding::PackedFloat32) {
    // Varints may cross chunks. Read them through a fixed-size rolling buffer
    // below; no source slice is retained wholesale.
  }
  std::array<uint8_t, kStreamChunkBytes> buffer{};
  uint64_t offset = slice.fileOffset;
  uint64_t remaining = slice.byteLength;
  uint64_t localElements = 0;

  if (slice.encoding == RMVPEOnnxDataEncoding::PackedFloat32 ||
      slice.encoding == RMVPEOnnxDataEncoding::ScalarFloat32) {
    if (slice.byteLength % 4 != 0)
      return Fail("typed Float32 initializer is misaligned", error);
    while (remaining != 0) {
      size_t count =
          static_cast<size_t>(std::min<uint64_t>(remaining, buffer.size()));
      count -= count % 4;
      if (count == 0 ||
          !PReadExact(source.fd.Get(), offset, buffer.data(), count, error)) {
        return count == 0
                   ? Fail("typed Float32 chunk is invalid", error)
                   : false;
      }
      std::array<uint8_t, kStreamChunkBytes / 2> output{};
      for (size_t inputOffset = 0, outputOffset = 0; inputOffset < count;
           inputOffset += 4, outputOffset += 2) {
        const uint32_t bits =
            static_cast<uint32_t>(buffer[inputOffset]) |
            (static_cast<uint32_t>(buffer[inputOffset + 1]) << 8) |
            (static_cast<uint32_t>(buffer[inputOffset + 2]) << 16) |
            (static_cast<uint32_t>(buffer[inputOffset + 3]) << 24);
        uint16_t half = 0;
        if (!Float32BitsToFiniteHalf(bits, &half, error))
          return false;
        output[outputOffset] = static_cast<uint8_t>(half);
        output[outputOffset + 1] = static_cast<uint8_t>(half >> 8);
      }
      if (!writer->Write(output.data(), (count / 4) * 2, error))
        return false;
      localElements += count / 4;
      offset += count;
      remaining -= count;
    }
  } else {
    // A protobuf varint is at most ten bytes, so retain at most that partial
    // value between bounded reads.
    std::array<uint8_t, 10> partial{};
    size_t partialBytes = 0;
    while (remaining != 0) {
      const size_t count =
          static_cast<size_t>(std::min<uint64_t>(remaining, buffer.size()));
      if (!PReadExact(source.fd.Get(), offset, buffer.data(), count, error))
        return false;
      size_t position = 0;
      while (position < count) {
        if (partialBytes != 0) {
          while (position < count && partialBytes < partial.size()) {
            partial[partialBytes++] = buffer[position++];
            if ((partial[partialBytes - 1] & 0x80u) == 0)
              break;
          }
          if ((partial[partialBytes - 1] & 0x80u) != 0) {
            if (partialBytes == partial.size())
              return Fail("typed initializer varint exceeds ten bytes", error);
            continue;
          }
          size_t decodedBytes = 0;
          uint64_t value = 0;
          if (!DecodeCanonicalVarint(partial.data(), partialBytes,
                                     &decodedBytes, &value, error) ||
              decodedBytes != partialBytes ||
              !WriteIntegerValue(writer, tensor.onnxDataType, value, error)) {
            return false;
          }
          partialBytes = 0;
          ++localElements;
          continue;
        }

        const size_t begin = position;
        while (position < count && position - begin < 10 &&
               (buffer[position] & 0x80u) != 0) {
          ++position;
        }
        if (position < count && position - begin < 10) {
          ++position;
          size_t decoded = begin;
          uint64_t value = 0;
          if (!DecodeCanonicalVarint(buffer.data(), position, &decoded, &value,
                                     error) ||
              decoded != position ||
              !WriteIntegerValue(writer, tensor.onnxDataType, value, error)) {
            return false;
          }
          ++localElements;
        } else {
          const size_t bytes = position - begin;
          if (bytes >= partial.size())
            return Fail("typed initializer varint exceeds ten bytes", error);
          std::memcpy(partial.data(), buffer.data() + begin, bytes);
          partialBytes = bytes;
        }
      }
      offset += count;
      remaining -= count;
    }
    if (partialBytes != 0)
      return Fail("typed initializer ends in a partial varint", error);
  }

  if (localElements != slice.elementCount)
    return Fail("typed initializer element count changed after validation",
                error);
  if (!CheckedAdd(*elementsWritten, localElements, elementsWritten))
    return Fail("initializer element accounting overflow", error);
  return true;
}

bool StreamSourceTensor(const std::filesystem::path &source,
                        const RMVPEOnnxTensorPlan &tensor,
                        AssetWriter *writer, int validatedMainSourceFD,
                        std::string *error) {
  if (tensor.sourceSlices.empty() && tensor.elementCount != 0)
    return Fail("persistent source tensor has no validated data slice", error);
  uint64_t elementsWritten = 0;
  for (const auto &slice : tensor.sourceSlices) {
    if (!EncodingMatchesType(tensor.onnxDataType, slice.encoding))
      return Fail("typed initializer encoding does not match tensor dtype",
                  error);
    OpenSource opened;
    if (!OpenSliceSource(source, slice, &opened, validatedMainSourceFD, error))
      return false;
    const bool raw =
        slice.encoding == RMVPEOnnxDataEncoding::RawLittleEndian;
    if (!(raw ? StreamRaw(opened, slice, tensor, writer, &elementsWritten,
                          error)
              : StreamTyped(opened, slice, tensor, writer, &elementsWritten,
                            error))) {
      return false;
    }
    if (!SourceStatusMatches(opened, error))
      return false;
  }
  return elementsWritten == tensor.elementCount
             ? true
             : Fail("initializer source slices do not cover every element",
                    error);
}

bool WriteGeneratedInteger(const RMVPEOnnxTensorPlan &tensor,
                           AssetWriter *writer, std::string *error) {
  if (tensor.compileTimeIntegerValues.size() != tensor.elementCount)
    return Fail("generated integer resource element count is invalid", error);
  for (int64_t value : tensor.compileTimeIntegerValues) {
    switch (tensor.executionDataType) {
    case spx::TensorDataType::Int64:
      if (!WriteLittleEndian(writer, static_cast<uint64_t>(value), 8, error))
        return false;
      break;
    case spx::TensorDataType::Int32:
      if (value < std::numeric_limits<int32_t>::min() ||
          value > std::numeric_limits<int32_t>::max() ||
          !WriteLittleEndian(writer, static_cast<uint32_t>(value), 4, error)) {
        return Fail("generated Int32 resource value is out of range", error);
      }
      break;
    default:
      return Fail("generated integer resource has unsupported dtype", error);
    }
  }
  return true;
}

// Scalar fill attributes are always one element, so use a small dedicated
// decoder instead of materializing another resource file.
bool ReadCanonicalScalar(const std::filesystem::path &source,
                         const RMVPEOnnxTensorPlan &tensor,
                         std::vector<uint8_t> *bytes,
                         int validatedMainSourceFD, std::string *error) {
  if (!bytes || tensor.elementCount != 1 || tensor.sourceSlices.size() != 1)
    return Fail("ConstantOfShape scalar tensor is not exactly one element",
                error);
  const auto &slice = tensor.sourceSlices.front();
  if (!EncodingMatchesType(tensor.onnxDataType, slice.encoding))
    return Fail("ConstantOfShape scalar encoding does not match dtype", error);
  OpenSource opened;
  if (!OpenSliceSource(source, slice, &opened, validatedMainSourceFD, error))
    return false;

  const uint32_t sourceWidth = SourceWidth(tensor.onnxDataType);
  std::array<uint8_t, 10> input{};
  if (slice.byteLength > input.size() ||
      !PReadExact(opened.fd.Get(), slice.fileOffset, input.data(),
                  static_cast<size_t>(slice.byteLength), error)) {
    return false;
  }
  bytes->clear();
  if (tensor.onnxDataType == 1) {
    if (slice.byteLength != 4)
      return Fail("ConstantOfShape Float32 scalar is malformed", error);
    const uint32_t bits = static_cast<uint32_t>(input[0]) |
                          (static_cast<uint32_t>(input[1]) << 8) |
                          (static_cast<uint32_t>(input[2]) << 16) |
                          (static_cast<uint32_t>(input[3]) << 24);
    uint16_t half = 0;
    if (!Float32BitsToFiniteHalf(bits, &half, error))
      return false;
    bytes->push_back(static_cast<uint8_t>(half));
    bytes->push_back(static_cast<uint8_t>(half >> 8));
  } else if (slice.encoding == RMVPEOnnxDataEncoding::RawLittleEndian) {
    if (slice.byteLength != sourceWidth)
      return Fail("ConstantOfShape raw scalar is malformed", error);
    bytes->assign(input.begin(), input.begin() + sourceWidth);
    if (tensor.onnxDataType == 10) {
      const uint16_t half =
          static_cast<uint16_t>(input[0]) |
          (static_cast<uint16_t>(input[1]) << 8);
      if (!ValidateFiniteHalf(half, error))
        return false;
    } else if (tensor.onnxDataType == 9 && input[0] > 1) {
      return Fail("BOOL raw scalar is not zero or one", error);
    }
  } else {
    size_t position = 0;
    uint64_t value = 0;
    if (!DecodeCanonicalVarint(input.data(),
                               static_cast<size_t>(slice.byteLength),
                               &position, &value, error) ||
        position != slice.byteLength) {
      return false;
    }
    const uint32_t width = ExecutionWidth(tensor.executionDataType);
    switch (tensor.onnxDataType) {
    case 2:
      if (value > UINT8_MAX)
        return Fail("UINT8 scalar is out of range", error);
      break;
    case 4:
      if (value > UINT16_MAX)
        return Fail("UINT16 scalar is out of range", error);
      break;
    case 3: {
      const int32_t signedValue =
          static_cast<int32_t>(static_cast<uint32_t>(value));
      const uint64_t canonical =
          signedValue < 0
              ? static_cast<uint64_t>(static_cast<int64_t>(signedValue))
              : static_cast<uint64_t>(signedValue);
      if (value != canonical)
        return Fail("INT8 scalar encoding is invalid", error);
      if (signedValue < INT8_MIN || signedValue > INT8_MAX)
        return Fail("INT8 scalar is out of range", error);
      value = static_cast<uint8_t>(signedValue);
      break;
    }
    case 5: {
      const int32_t signedValue =
          static_cast<int32_t>(static_cast<uint32_t>(value));
      const uint64_t canonical =
          signedValue < 0
              ? static_cast<uint64_t>(static_cast<int64_t>(signedValue))
              : static_cast<uint64_t>(signedValue);
      if (value != canonical)
        return Fail("INT16 scalar encoding is invalid", error);
      if (signedValue < INT16_MIN || signedValue > INT16_MAX)
        return Fail("INT16 scalar is out of range", error);
      value = static_cast<uint16_t>(signedValue);
      break;
    }
    case 6: {
      const int32_t signedValue =
          static_cast<int32_t>(static_cast<uint32_t>(value));
      const uint64_t canonical =
          signedValue < 0
              ? static_cast<uint64_t>(static_cast<int64_t>(signedValue))
              : static_cast<uint64_t>(signedValue);
      if (value != canonical)
        return Fail("INT32 scalar encoding is invalid", error);
      value = static_cast<uint32_t>(signedValue);
      break;
    }
    case 7:
      break;
    case 9:
      if (value > 1)
        return Fail("BOOL scalar is not zero or one", error);
      break;
    case 10:
      if (value > UINT16_MAX)
        return Fail("FLOAT16 scalar bits are out of range", error);
      break;
    case 12:
      if (value > UINT32_MAX)
        return Fail("UINT32 scalar is out of range", error);
      break;
    default:
      return Fail("unsupported generated scalar dtype", error);
    }
    bytes->resize(width);
    for (uint32_t index = 0; index < width; ++index)
      (*bytes)[index] = static_cast<uint8_t>(value >> (index * 8));
    if (tensor.onnxDataType == 10) {
      const uint16_t half =
          static_cast<uint16_t>((*bytes)[0]) |
          (static_cast<uint16_t>((*bytes)[1]) << 8);
      if (!ValidateFiniteHalf(half, error))
        return false;
    }
  }
  if (!SourceStatusMatches(opened, error))
    return false;
  return bytes->size() == tensor.canonicalExecutionBytes
             ? true
             : Fail("ConstantOfShape scalar canonical width mismatch", error);
}

bool WriteGeneratedScalarFill(const std::filesystem::path &source,
                              const RMVPEOnnxImportPlan &plan,
                              const RMVPEOnnxTensorPlan &tensor,
                              AssetWriter *writer,
                              int validatedMainSourceFD,
                              std::string *error) {
  const uint32_t width = ExecutionWidth(tensor.executionDataType);
  if (width == 0)
    return Fail("generated scalar-fill resource has unknown dtype", error);
  std::vector<uint8_t> scalar(width, 0);
  if (tensor.compileTimeScalarTensorIndex != UINT32_MAX) {
    if (tensor.compileTimeScalarTensorIndex >= plan.tensors.size())
      return Fail("generated scalar-fill references an invalid tensor", error);
    const auto &sourceTensor =
        plan.tensors[tensor.compileTimeScalarTensorIndex];
    if (sourceTensor.executionDataType != tensor.executionDataType ||
        !ReadCanonicalScalar(source, sourceTensor, &scalar,
                             validatedMainSourceFD, error)) {
      return false;
    }
  }
  std::array<uint8_t, kStreamChunkBytes> chunk{};
  const size_t valuesPerChunk = chunk.size() / scalar.size();
  for (size_t index = 0; index < valuesPerChunk; ++index) {
    std::memcpy(chunk.data() + index * scalar.size(), scalar.data(),
                scalar.size());
  }
  uint64_t remaining = tensor.elementCount;
  while (remaining != 0) {
    const size_t values =
        static_cast<size_t>(std::min<uint64_t>(remaining, valuesPerChunk));
    if (!writer->Write(chunk.data(), values * scalar.size(), error))
      return false;
    remaining -= values;
  }
  return true;
}

std::string ResourceFilename(uint32_t index) {
  std::array<char, 32> buffer{};
  const auto converted =
      std::to_chars(buffer.data(), buffer.data() + buffer.size(), index);
  std::string digits(buffer.data(), converted.ptr);
  if (digits.size() < 8)
    digits.insert(digits.begin(), 8 - digits.size(), '0');
  return "resources/resource-" + digits + ".bin";
}

std::string BoolJSON(bool value) { return value ? "true" : "false"; }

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

std::string BuildManifest(
    const RMVPEWeightCanonicalizationResult &result,
    const RMVPEOnnxImportPlan &plan,
    const RMVPEWeightCanonicalizationOptions &options) {
  std::ostringstream stream;
  stream << "{\n"
         << "  \"format\": \"stellaria.auralis.rmvpe.weights\",\n"
         << "  \"version\": " << result.version << ",\n"
         << "  \"importPlanVersion\": " << plan.version << ",\n"
         << "  \"sourceBytes\": " << result.sourceFileBytes << ",\n"
         << "  \"sourceSha256\": \"" << result.sourceSha256 << "\",\n"
         << "  \"fixedInputShapeCount\": "
         << options.importOptions.fixedInputShapes.size() << ",\n"
         << "  \"fixedInputs\": [";
  for (size_t input = 0;
       input < options.importOptions.fixedInputShapes.size(); ++input) {
    const auto &fixed = options.importOptions.fixedInputShapes[input];
    if (input != 0)
      stream << ", ";
    stream << "{\"name\": " << JSONString(fixed.tensorName)
           << ", \"shape\": [";
    for (size_t dimension = 0; dimension < fixed.shape.size(); ++dimension) {
      if (dimension != 0)
        stream << ", ";
      stream << fixed.shape[dimension];
    }
    stream << "]}";
  }
  stream << "],\n"
         << "  \"rmvpeSignatureVerified\": "
         << BoolJSON(result.rmvpeSignatureVerified) << ",\n"
         << "  \"canonicalizationComplete\": "
         << BoolJSON(result.canonicalizationComplete) << ",\n"
         << "  \"graphBackendExecutionReady\": "
         << BoolJSON(result.graphBackendExecutionReady) << ",\n"
         << "  \"assetReadyForBackendPrepare\": "
         << BoolJSON(result.assetReadyForBackendPrepare) << ",\n"
         << "  \"backendPrepareAttempted\": "
         << BoolJSON(result.backendPrepareAttempted) << ",\n"
         << "  \"backendPrepared\": "
         << BoolJSON(result.backendPrepared) << ",\n"
         << "  \"executionReady\": " << BoolJSON(result.executionReady)
         << ",\n"
         << "  \"blockedNodeCount\": " << result.blockedNodeCount << ",\n"
         << "  \"unknownShapeTensorCount\": "
         << result.unknownShapeTensorCount << ",\n"
         << "  \"fp16CanonicalizationBytes\": "
         << result.fp16CanonicalizationBytes << ",\n"
         << "  \"canonicalResourceBytes\": "
         << result.canonicalResourceBytes << ",\n"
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
    stream << "]"
           << ", \"initializer\": " << BoolJSON(resource.initializer)
           << ", \"generatedAtCompileTime\": "
           << BoolJSON(resource.generatedAtCompileTime)
           << ", \"sha256\": \"" << resource.sha256 << "\"}";
    if (index + 1 != result.resources.size())
      stream << ',';
    stream << '\n';
  }
  stream << "  ]\n}\n";
  return stream.str();
}

bool HashFile(int fd, uint64_t byteSize, std::string *digest,
              std::string *error) {
  SHA256 hash;
  std::array<uint8_t, kStreamChunkBytes> bytes{};
  uint64_t offset = 0;
  while (offset < byteSize) {
    const size_t count =
        static_cast<size_t>(std::min<uint64_t>(bytes.size(), byteSize - offset));
    if (!PReadExact(fd, offset, bytes.data(), count, error))
      return false;
    hash.Update(bytes.data(), count);
    offset += count;
  }
  *digest = hash.FinishHex();
  return true;
}

bool WriteManifest(const std::filesystem::path &path,
                   const std::string &manifest, std::string *error) {
  AssetWriter writer;
  std::string ignoredDigest;
  return writer.Open(path, error) &&
         writer.Write(manifest.data(), manifest.size(), error) &&
         writer.Finish(manifest.size(), &ignoredDigest, error);
}

bool FileStatusMatches(int descriptor, const PlatformStat &initial,
                       std::string_view label, std::string *error) {
  PlatformStat current {};
  if (DescriptorStatus(descriptor, &current) != 0 ||
      !StatusMatches(current, initial)) {
    return Fail(std::string(label) + " changed while it was being verified",
                error);
  }
  return true;
}

bool ValidateExistingAssetDirectory(
    const std::filesystem::path &directory,
    std::filesystem::path *canonicalDirectory, std::string *error) {
  if (!canonicalDirectory ||
      !ValidateExistingPathWithoutSymlinks(directory, false, error)) {
    return false;
  }
  std::error_code absoluteError;
  const auto absolute =
      std::filesystem::absolute(directory, absoluteError).lexically_normal();
  std::error_code statusError;
  const auto canonical = std::filesystem::canonical(absolute, statusError);
  if (absoluteError || statusError || canonical != absolute ||
      !std::filesystem::is_directory(
          std::filesystem::status(canonical, statusError)) ||
      statusError) {
    return Fail("RMVPE canonical asset is not a regular directory", error);
  }
  *canonicalDirectory = canonical;
  return true;
}

#if !defined(_WIN32)
bool DirectoryNames(int descriptor, std::set<std::string> *names,
                    std::string *error) {
  if (!names)
    return Fail("RMVPE directory-name result is null", error);
  names->clear();
  const int duplicate = fcntl(descriptor, F_DUPFD_CLOEXEC, 0);
  if (duplicate < 0)
    return Fail("cannot duplicate RMVPE canonical directory", error);
  DIR *directory = fdopendir(duplicate);
  if (!directory) {
    close(duplicate);
    return Fail("cannot enumerate RMVPE canonical directory", error);
  }
  errno = 0;
  while (const dirent *entry = readdir(directory)) {
    const std::string name(entry->d_name);
    if (name == "." || name == "..")
      continue;
    if (!names->insert(name).second) {
      closedir(directory);
      return Fail("duplicate RMVPE canonical directory entry", error);
    }
    errno = 0;
  }
  const int enumerationError = errno;
  closedir(directory);
  return enumerationError == 0
             ? true
             : Fail("cannot completely enumerate RMVPE canonical directory",
                    error);
}
#endif

#if defined(_WIN32)
bool DirectoryNames(const std::filesystem::path &directory,
                    std::set<std::string> *names, std::string *error) {
  if (!names)
    return Fail("RMVPE directory-name result is null", error);
  names->clear();
  std::error_code iterationError;
  for (const auto &entry :
       std::filesystem::directory_iterator(directory, iterationError)) {
    if (iterationError || entry.is_symlink(iterationError) ||
        !names->insert(entry.path().filename().generic_string()).second) {
      return Fail("invalid RMVPE canonical directory entry", error);
    }
  }
  return iterationError
             ? Fail("cannot completely enumerate RMVPE canonical directory",
                    error)
             : true;
}

bool ReadBoundedRegularAt(const std::filesystem::path &directory,
                          const char *name, uint64_t maximumBytes,
                          std::string *text, std::string *error) {
  if (!text || !name)
    return Fail("RMVPE manifest output is null", error);
  const auto path = directory / name;
  std::error_code statusError;
  const auto status = std::filesystem::symlink_status(path, statusError);
  const auto bytes = std::filesystem::file_size(path, statusError);
  if (statusError || std::filesystem::is_symlink(status) ||
      !std::filesystem::is_regular_file(status) || bytes > maximumBytes)
    return Fail("RMVPE manifest must be a bounded regular non-symlink file",
                error);
  auto descriptor = OpenRegularNoFollow(path, error);
  if (!descriptor)
    return false;
  PlatformStat initial {};
  if (DescriptorStatus(descriptor.Get(), &initial) != 0 ||
      StatusSize(initial) < 0 || static_cast<uint64_t>(StatusSize(initial)) != bytes)
    return Fail("RMVPE manifest changed before reading", error);
  text->resize(static_cast<size_t>(bytes));
  if (!text->empty() &&
      !PReadExact(descriptor.Get(), 0, text->data(), text->size(), error))
    return false;
  return FileStatusMatches(descriptor.Get(), initial, "RMVPE manifest", error);
}

bool HashRegularAt(const std::filesystem::path &directory,
                   const std::string &name, uint64_t expectedBytes,
                   std::string *digest, std::string *error) {
  if (name.empty() || name == "." || name == ".." ||
      name.find('/') != std::string::npos ||
      name.find('\\') != std::string::npos)
    return Fail("unsafe RMVPE cached resource filename rejected", error);
  const auto path = directory / name;
  std::error_code statusError;
  const auto status = std::filesystem::symlink_status(path, statusError);
  const auto bytes = std::filesystem::file_size(path, statusError);
  if (statusError || std::filesystem::is_symlink(status) ||
      !std::filesystem::is_regular_file(status) || bytes != expectedBytes)
    return Fail("RMVPE cached resource size/type differs from source plan",
                error);
  auto descriptor = OpenRegularNoFollow(path, error);
  if (!descriptor)
    return false;
  PlatformStat initial {};
  if (DescriptorStatus(descriptor.Get(), &initial) != 0 ||
      !HashFile(descriptor.Get(), expectedBytes, digest, error))
    return false;
  return FileStatusMatches(descriptor.Get(), initial,
                           "RMVPE cached resource", error);
}
#endif

#if !defined(_WIN32)
bool ReadBoundedRegularAt(int directoryDescriptor, const char *name,
                          uint64_t maximumBytes, std::string *text,
                          std::string *error) {
  if (!text)
    return Fail("RMVPE manifest output is null", error);
  ScopedFD descriptor(openat(directoryDescriptor, name,
                             O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
  struct stat initial {};
  if (!descriptor || fstat(descriptor.Get(), &initial) != 0 ||
      !S_ISREG(initial.st_mode) || initial.st_size < 0 ||
      static_cast<uint64_t>(initial.st_size) > maximumBytes) {
    return Fail("RMVPE manifest must be a bounded regular non-symlink file",
                error);
  }
  text->resize(static_cast<size_t>(initial.st_size));
  if (!text->empty() &&
      !PReadExact(descriptor.Get(), 0, text->data(), text->size(), error)) {
    return false;
  }
  return FileStatusMatches(descriptor.Get(), initial, "RMVPE manifest", error);
}

bool HashRegularAt(int directoryDescriptor, const std::string &name,
                   uint64_t expectedBytes, std::string *digest,
                   std::string *error) {
  if (name.empty() || name == "." || name == ".." ||
      name.find('/') != std::string::npos ||
      name.find('\\') != std::string::npos) {
    return Fail("unsafe RMVPE cached resource filename rejected", error);
  }
  ScopedFD descriptor(openat(directoryDescriptor, name.c_str(),
                             O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
  struct stat initial {};
  if (!descriptor || fstat(descriptor.Get(), &initial) != 0 ||
      !S_ISREG(initial.st_mode) || initial.st_size < 0 ||
      static_cast<uint64_t>(initial.st_size) != expectedBytes) {
    return Fail("RMVPE cached resource size/type differs from source plan",
                error);
  }
  if (!HashFile(descriptor.Get(), expectedBytes, digest, error))
    return false;
  return FileStatusMatches(descriptor.Get(), initial,
                           "RMVPE cached resource", error);
}
#endif

bool ManifestMatchesExactly(std::string_view observed,
                            std::string_view expected, std::string *error) {
  try {
    const auto observedJSON = nlohmann::json::parse(observed);
    const auto expectedJSON = nlohmann::json::parse(expected);
    if (!observedJSON.is_object() || observedJSON != expectedJSON ||
        observed != expected) {
      return Fail(
          "RMVPE manifest does not exactly match the freshly rebuilt contract",
          error);
    }
  } catch (const nlohmann::json::exception &) {
    return Fail("malformed RMVPE canonical manifest rejected", error);
  }
  return true;
}

} // namespace

bool RMVPEWeightCanonicalizer::Canonicalize(
    const std::filesystem::path &source,
    const RMVPEWeightCanonicalizationOptions &options,
    const std::filesystem::path &destination,
    RMVPEWeightCanonicalizationResult *result, std::string *error) const {
  if (error)
    error->clear();
  if (!result)
    return Fail("canonicalization result pointer is null", error);
  *result = {};

  std::error_code sourcePathError;
  const auto absoluteSource =
      std::filesystem::absolute(source, sourcePathError).lexically_normal();
  if (sourcePathError || absoluteSource.empty())
    return Fail("cannot make RMVPE ONNX source path absolute", error);
  std::filesystem::path absoluteDestination;
  if (!ValidateExistingPathWithoutSymlinks(absoluteSource, true, error) ||
      !ValidateDestination(destination, &absoluteDestination, error)) {
    return false;
  }

  RMVPEOnnxImportPlan plan;
  RMVPEOnnxImporter importer;
  if (!importer.Import(absoluteSource, options.importOptions, &plan, error))
    return false;
  if (plan.version != kRMVPEOnnxImportPlanVersion ||
      !plan.protobufValidated || !plan.graphValidated ||
      !plan.initializerRangesValidated || plan.pythonExecuted ||
      plan.onnxRuntimeExecuted) {
    return Fail("fresh RMVPE ONNX validation did not produce a safe plan",
                error);
  }
  if (options.requireRMVPESignature && !plan.rmvpeSignatureVerified)
    return Fail("ONNX source does not match the audited RMVPE signature",
                error);

  auto sourceFD = OpenRegularNoFollow(absoluteSource, error);
  if (!sourceFD)
    return false;
  PlatformStat sourceStatus {};
  if (DescriptorStatus(sourceFD.Get(), &sourceStatus) != 0 ||
      StatusSize(sourceStatus) < 0 ||
      static_cast<uint64_t>(StatusSize(sourceStatus)) != plan.sourceFileBytes) {
    return Fail("RMVPE ONNX source changed after validation", error);
  }

  RMVPEWeightCanonicalizationResult built;
  built.rmvpeSignatureVerified = plan.rmvpeSignatureVerified;
  built.sourceFileBytes = plan.sourceFileBytes;
  built.fp16CanonicalizationBytes =
      plan.fp16CanonicalizationTargetBytes;
  built.blockedNodeCount = plan.blockedNodeCount;
  built.unknownShapeTensorCount = plan.unknownShapeTensorCount;
  for (const auto &blocker : plan.blockers) {
    if (!blocker.starts_with("persistent Float32 tensors must be streamed"))
      built.graphBlockers.push_back(blocker);
  }
  built.graphBackendExecutionReady =
      plan.blockedNodeCount == 0 && plan.unknownShapeTensorCount == 0;
  if (!HashFile(sourceFD.Get(), plan.sourceFileBytes, &built.sourceSha256,
                error)) {
    return false;
  }

  uint64_t expectedBytes = 0;
  uint64_t manifestMetadataBytes = 0;
  for (const auto &tensor : plan.tensors) {
    const bool persistent =
        tensor.initializer ||
        tensor.compileTimeValueKind != RMVPEOnnxCompileTimeValueKind::None;
    if (!persistent)
      continue;
    if (tensor.resourceIndex >= plan.resources.size() ||
        plan.resources[tensor.resourceIndex].bindlessIndex !=
            tensor.resourceIndex ||
        !plan.resources[tensor.resourceIndex].persistent ||
        tensor.executionDataType == spx::TensorDataType::Unknown ||
        ExecutionWidth(tensor.executionDataType) == 0 ||
        tensor.canonicalExecutionBytes !=
            plan.resources[tensor.resourceIndex].byteSize) {
      return Fail("persistent resource metadata failed canonicalization audit",
                  error);
    }
    if (!CheckedAdd(expectedBytes, tensor.canonicalExecutionBytes,
                    &expectedBytes) ||
        expectedBytes > kMaxCanonicalBytes) {
      return Fail("canonical RMVPE asset exceeds the safety limit", error);
    }
    uint64_t shapeBytes = 0;
    if (tensor.shape.size() >
            std::numeric_limits<uint64_t>::max() / sizeof(int64_t) ||
        !CheckedAdd(manifestMetadataBytes, tensor.name.size(),
                    &manifestMetadataBytes) ||
        !CheckedAdd(manifestMetadataBytes,
                    tensor.shape.size() * sizeof(int64_t), &shapeBytes)) {
      return Fail("canonical manifest metadata accounting overflow", error);
    }
    manifestMetadataBytes = shapeBytes;
    if (manifestMetadataBytes > kMaxManifestMetadataBytes)
      return Fail("canonical manifest metadata exceeds the safety limit",
                  error);
  }

  const auto parent = absoluteDestination.parent_path();
  const auto nonce =
      std::chrono::steady_clock::now().time_since_epoch().count();
  const auto temp =
      parent / (".auralis-rmvpe-weights-" +
                std::to_string(ProcessIdentifier()) + "-" +
                std::to_string(nonce));
  std::error_code createError;
  if (!std::filesystem::create_directory(temp, createError) || createError)
    return Fail("cannot create private canonicalization directory", error);
#if !defined(_WIN32)
  if (chmod(temp.c_str(), 0700) != 0) {
    std::error_code removeError;
    std::filesystem::remove(temp, removeError);
    return Fail("cannot secure private canonicalization directory", error);
  }
#endif
  const auto cleanup = [&] {
    std::error_code removeError;
    std::filesystem::remove_all(temp, removeError);
  };
  if (!std::filesystem::create_directory(temp / "resources", createError) ||
      createError) {
    cleanup();
    return Fail("cannot create canonical resource directory", error);
  }
#if !defined(_WIN32)
  if (chmod((temp / "resources").c_str(), 0700) != 0) {
    cleanup();
    return Fail("cannot secure canonical resource directory", error);
  }
#endif

  bool compiled = true;
  for (const auto &tensor : plan.tensors) {
    const bool generated =
        tensor.compileTimeValueKind != RMVPEOnnxCompileTimeValueKind::None;
    if (!tensor.initializer && !generated)
      continue;

    RMVPECanonicalResource resource;
    resource.resourceIndex = tensor.resourceIndex;
    resource.byteOffset = 0;
    resource.byteSize = tensor.canonicalExecutionBytes;
    resource.dataType = tensor.executionDataType;
    resource.generatedAtCompileTime = generated;
    resource.initializer = tensor.initializer;
    resource.tensorName = tensor.name;
    resource.semantic =
        plan.resources[tensor.resourceIndex].semantic;
    resource.shape = tensor.shapeKnown && tensor.shape.empty()
                         ? std::vector<int64_t>{1}
                         : tensor.shape;
    resource.relativeFile = ResourceFilename(tensor.resourceIndex);
    AssetWriter writer;
    if (!writer.Open(temp / resource.relativeFile, error)) {
      compiled = false;
      break;
    }
    if (tensor.compileTimeValueKind ==
        RMVPEOnnxCompileTimeValueKind::IntegerVector) {
      compiled = WriteGeneratedInteger(tensor, &writer, error);
    } else if (tensor.compileTimeValueKind ==
               RMVPEOnnxCompileTimeValueKind::ScalarFill) {
      compiled =
          WriteGeneratedScalarFill(absoluteSource, plan, tensor, &writer,
                                   sourceFD.Get(), error);
    } else {
      compiled =
          StreamSourceTensor(absoluteSource, tensor, &writer, sourceFD.Get(),
                             error);
    }
    if (!compiled ||
        !writer.Finish(tensor.canonicalExecutionBytes, &resource.sha256,
                       error) ||
        !CheckedAdd(built.canonicalResourceBytes, resource.byteSize,
                    &built.canonicalResourceBytes)) {
      compiled = false;
      break;
    }
    built.resources.push_back(std::move(resource));
  }
  if (!compiled || built.canonicalResourceBytes != expectedBytes) {
    cleanup();
    if (compiled)
      Fail("canonical resource total does not match fresh import plan", error);
    return false;
  }

  std::string finalSourceDigest;
  PlatformStat finalSourceStatus {};
  if (DescriptorStatus(sourceFD.Get(), &finalSourceStatus) != 0 ||
      StatusSize(finalSourceStatus) < 0 ||
      static_cast<uint64_t>(StatusSize(finalSourceStatus)) !=
          plan.sourceFileBytes ||
      !StatusMatches(sourceStatus, finalSourceStatus) ||
      !HashFile(sourceFD.Get(), plan.sourceFileBytes, &finalSourceDigest,
                error) ||
      finalSourceDigest != built.sourceSha256) {
    cleanup();
    if (error && error->empty())
      *error = "RMVPE ONNX source changed during canonicalization";
    return false;
  }

  built.canonicalizationComplete = true;
  built.assetReadyForBackendPrepare =
      built.canonicalizationComplete && built.graphBackendExecutionReady &&
      built.rmvpeSignatureVerified;
  built.backendPrepareAttempted = false;
  built.backendPrepared = false;
  built.executionReady = false;
  const std::string manifest = BuildManifest(built, plan, options);
  if (!WriteManifest(temp / "manifest.json", manifest, error)) {
    cleanup();
    return false;
  }

#if defined(_WIN32)
  if (!MoveFileW(temp.c_str(), absoluteDestination.c_str())) {
    const DWORD code = GetLastError();
    cleanup();
    return Fail(code == ERROR_ALREADY_EXISTS || code == ERROR_FILE_EXISTS
                    ? "canonical asset destination appeared during commit"
                    : "cannot atomically install canonical asset directory",
                error);
  }
#else
  ScopedFD resourceDirectory(open((temp / "resources").c_str(),
                                  O_RDONLY | O_DIRECTORY | O_CLOEXEC |
                                      O_NOFOLLOW));
  if (!resourceDirectory || fsync(resourceDirectory.Get()) != 0) {
    cleanup();
    return Fail("cannot flush canonical resource directory", error);
  }
  ScopedFD tempDirectory(
      open(temp.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
  if (!tempDirectory || fsync(tempDirectory.Get()) != 0) {
    cleanup();
    return Fail("cannot flush canonical asset directory", error);
  }

#if defined(__APPLE__)
  if (renamex_np(temp.c_str(), absoluteDestination.c_str(), RENAME_EXCL) != 0) {
    cleanup();
    return Fail(errno == EEXIST
                    ? "canonical asset destination appeared during commit"
                    : "cannot atomically install canonical asset directory",
                error);
  }
#else
#error "Auralis RMVPE canonical assets require macOS atomic renamex_np"
#endif

  ScopedFD parentDirectory(
      open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
  if (parentDirectory)
    (void)fsync(parentDirectory.Get());
#endif

  built.outputDirectory = absoluteDestination;
  *result = std::move(built);
  return true;
}

bool RMVPEWeightCanonicalizer::OpenExisting(
    const std::filesystem::path &source,
    const RMVPEWeightCanonicalizationOptions &options,
    const std::filesystem::path &destination,
    RMVPEWeightCanonicalizationResult *result, std::string *error) const {
  if (error)
    error->clear();
  if (!result)
    return Fail("RMVPE cache-open result pointer is null", error);

  try {
    std::error_code sourcePathError;
    const auto absoluteSource =
        std::filesystem::absolute(source, sourcePathError).lexically_normal();
    std::filesystem::path absoluteDestination;
    if (sourcePathError || absoluteSource.empty())
      return Fail("cannot make RMVPE ONNX source path absolute", error);
    if (!ValidateExistingPathWithoutSymlinks(absoluteSource, true, error) ||
        !ValidateExistingAssetDirectory(destination, &absoluteDestination,
                                        error)) {
      return false;
    }

    RMVPEOnnxImportPlan plan;
    if (!RMVPEOnnxImporter{}.Import(absoluteSource, options.importOptions,
                                    &plan, error)) {
      return false;
    }
    if (plan.version != kRMVPEOnnxImportPlanVersion ||
        !plan.protobufValidated || !plan.graphValidated ||
        !plan.initializerRangesValidated || plan.pythonExecuted ||
        plan.onnxRuntimeExecuted) {
      return Fail("fresh RMVPE ONNX validation did not produce a safe plan",
                  error);
    }
    if (options.requireRMVPESignature && !plan.rmvpeSignatureVerified)
      return Fail("ONNX source does not match the audited RMVPE signature",
                  error);

    auto sourceFD = OpenRegularNoFollow(absoluteSource, error);
    if (!sourceFD)
      return false;
    PlatformStat sourceStatus {};
    if (DescriptorStatus(sourceFD.Get(), &sourceStatus) != 0 ||
        StatusSize(sourceStatus) < 0 ||
        static_cast<uint64_t>(StatusSize(sourceStatus)) !=
            plan.sourceFileBytes) {
      return Fail("RMVPE ONNX source changed after validation", error);
    }

#if defined(_WIN32)
    const auto resourcesPath = absoluteDestination / "resources";
    std::set<std::string> rootNames;
    if (!DirectoryNames(absoluteDestination, &rootNames, error) ||
        rootNames != std::set<std::string>{"manifest.json", "resources"}) {
      if (error && error->empty())
        *error = "RMVPE canonical asset root entries do not match the schema";
      return false;
    }
    std::error_code resourceStatusError;
    const auto resourceStatus =
        std::filesystem::symlink_status(resourcesPath, resourceStatusError);
    if (resourceStatusError || std::filesystem::is_symlink(resourceStatus) ||
        !std::filesystem::is_directory(resourceStatus)) {
      return Fail("RMVPE resources must be a regular non-symlink directory",
                  error);
    }
    std::string observedManifest;
    if (!ReadBoundedRegularAt(absoluteDestination, "manifest.json",
                              kMaxManifestBytes, &observedManifest, error)) {
      return false;
    }
#else
    ScopedFD rootDirectory(
        open(absoluteDestination.c_str(),
             O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    struct stat rootStatus {};
    if (!rootDirectory ||
        fstat(rootDirectory.Get(), &rootStatus) != 0 ||
        !S_ISDIR(rootStatus.st_mode)) {
      return Fail("cannot securely open RMVPE canonical asset directory",
                  error);
    }
    std::set<std::string> rootNames;
    if (!DirectoryNames(rootDirectory.Get(), &rootNames, error) ||
        rootNames != std::set<std::string>{"manifest.json", "resources"}) {
      if (error && error->empty())
        *error = "RMVPE canonical asset root entries do not match the schema";
      return false;
    }
    ScopedFD resourceDirectory(
        openat(rootDirectory.Get(), "resources",
               O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    struct stat resourceDirectoryStatus {};
    if (!resourceDirectory ||
        fstat(resourceDirectory.Get(), &resourceDirectoryStatus) != 0 ||
        !S_ISDIR(resourceDirectoryStatus.st_mode)) {
      return Fail("RMVPE resources must be a regular non-symlink directory",
                  error);
    }
    std::string observedManifest;
    if (!ReadBoundedRegularAt(rootDirectory.Get(), "manifest.json",
                              kMaxManifestBytes, &observedManifest, error)) {
      return false;
    }
#endif

    RMVPEWeightCanonicalizationResult built;
    built.rmvpeSignatureVerified = plan.rmvpeSignatureVerified;
    built.sourceFileBytes = plan.sourceFileBytes;
    built.fp16CanonicalizationBytes =
        plan.fp16CanonicalizationTargetBytes;
    built.blockedNodeCount = plan.blockedNodeCount;
    built.unknownShapeTensorCount = plan.unknownShapeTensorCount;
    for (const auto &blocker : plan.blockers) {
      if (!blocker.starts_with(
              "persistent Float32 tensors must be streamed")) {
        built.graphBlockers.push_back(blocker);
      }
    }
    built.graphBackendExecutionReady =
        plan.blockedNodeCount == 0 && plan.unknownShapeTensorCount == 0;
    if (!HashFile(sourceFD.Get(), plan.sourceFileBytes, &built.sourceSha256,
                  error)) {
      return false;
    }

    uint64_t expectedBytes = 0;
    uint64_t manifestMetadataBytes = 0;
    std::unordered_set<uint32_t> resourceIndices;
    std::set<std::string> expectedResourceNames;
    for (const auto &tensor : plan.tensors) {
      const bool generated =
          tensor.compileTimeValueKind !=
          RMVPEOnnxCompileTimeValueKind::None;
      const bool persistent = tensor.initializer || generated;
      if (!persistent)
        continue;
      if (tensor.resourceIndex >= plan.resources.size() ||
          !resourceIndices.insert(tensor.resourceIndex).second ||
          plan.resources[tensor.resourceIndex].bindlessIndex !=
              tensor.resourceIndex ||
          !plan.resources[tensor.resourceIndex].persistent ||
          tensor.executionDataType == spx::TensorDataType::Unknown ||
          ExecutionWidth(tensor.executionDataType) == 0 ||
          tensor.canonicalExecutionBytes !=
              plan.resources[tensor.resourceIndex].byteSize) {
        return Fail(
            "persistent resource metadata failed RMVPE cache audit", error);
      }
      if (!CheckedAdd(expectedBytes, tensor.canonicalExecutionBytes,
                      &expectedBytes) ||
          expectedBytes > kMaxCanonicalBytes) {
        return Fail("canonical RMVPE asset exceeds the safety limit", error);
      }
      uint64_t shapeBytes = 0;
      if (tensor.shape.size() >
              std::numeric_limits<uint64_t>::max() / sizeof(int64_t) ||
          !CheckedAdd(manifestMetadataBytes, tensor.name.size(),
                      &manifestMetadataBytes) ||
          !CheckedAdd(manifestMetadataBytes,
                      tensor.shape.size() * sizeof(int64_t), &shapeBytes)) {
        return Fail("canonical manifest metadata accounting overflow", error);
      }
      manifestMetadataBytes = shapeBytes;
      if (manifestMetadataBytes > kMaxManifestMetadataBytes)
        return Fail("canonical manifest metadata exceeds the safety limit",
                    error);

      RMVPECanonicalResource resource;
      resource.resourceIndex = tensor.resourceIndex;
      resource.byteOffset = 0;
      resource.byteSize = tensor.canonicalExecutionBytes;
      resource.dataType = tensor.executionDataType;
      resource.generatedAtCompileTime = generated;
      resource.initializer = tensor.initializer;
      resource.tensorName = tensor.name;
      resource.semantic = plan.resources[tensor.resourceIndex].semantic;
      resource.shape = tensor.shapeKnown && tensor.shape.empty()
                           ? std::vector<int64_t>{1}
                           : tensor.shape;
      resource.relativeFile = ResourceFilename(tensor.resourceIndex);
      const std::filesystem::path relative(resource.relativeFile);
      if (relative.parent_path() != "resources" ||
          relative.filename().empty() ||
          !expectedResourceNames.insert(relative.filename().string()).second) {
        return Fail("RMVPE deterministic resource path contract failed",
                    error);
      }

      AssetWriter expectedWriter;
      expectedWriter.OpenHashOnly();
      bool regenerated = false;
      if (tensor.compileTimeValueKind ==
          RMVPEOnnxCompileTimeValueKind::IntegerVector) {
        regenerated =
            WriteGeneratedInteger(tensor, &expectedWriter, error);
      } else if (tensor.compileTimeValueKind ==
                 RMVPEOnnxCompileTimeValueKind::ScalarFill) {
        regenerated =
            WriteGeneratedScalarFill(absoluteSource, plan, tensor,
                                     &expectedWriter, sourceFD.Get(), error);
      } else {
        regenerated =
            StreamSourceTensor(absoluteSource, tensor, &expectedWriter,
                               sourceFD.Get(), error);
      }
      if (!regenerated ||
          !expectedWriter.Finish(tensor.canonicalExecutionBytes,
                                 &resource.sha256, error)) {
        return false;
      }

      std::string cachedDigest;
#if defined(_WIN32)
      if (!HashRegularAt(resourcesPath,
#else
      if (!HashRegularAt(resourceDirectory.Get(),
#endif
                         relative.filename().string(), resource.byteSize,
                         &cachedDigest, error) ||
          cachedDigest != resource.sha256) {
        if (error && error->empty())
          *error =
              "RMVPE cached resource digest differs from regenerated source";
        return false;
      }
      if (!CheckedAdd(built.canonicalResourceBytes, resource.byteSize,
                      &built.canonicalResourceBytes)) {
        return Fail("RMVPE cached resource byte accounting overflow", error);
      }
      built.resources.push_back(std::move(resource));
    }
    if (built.canonicalResourceBytes != expectedBytes ||
        built.resources.size() != resourceIndices.size()) {
      return Fail("RMVPE canonical cache resource accounting mismatch",
                  error);
    }
    std::set<std::string> observedResourceNames;
#if defined(_WIN32)
    if (!DirectoryNames(resourcesPath, &observedResourceNames,
#else
    if (!DirectoryNames(resourceDirectory.Get(), &observedResourceNames,
#endif
                        error) ||
        observedResourceNames != expectedResourceNames) {
      if (error && error->empty())
        *error =
            "RMVPE cached resource directory entries do not match the plan";
      return false;
    }

    std::string finalSourceDigest;
    if (!FileStatusMatches(sourceFD.Get(), sourceStatus,
                           "RMVPE ONNX source", error) ||
        !HashFile(sourceFD.Get(), plan.sourceFileBytes, &finalSourceDigest,
                  error) ||
        finalSourceDigest != built.sourceSha256) {
      if (error && error->empty())
        *error = "RMVPE ONNX source digest changed during cache validation";
      return false;
    }
#if defined(_WIN32)
    if (!ValidateExistingPathWithoutSymlinks(absoluteDestination, false,
                                             error) ||
        !ValidateExistingPathWithoutSymlinks(resourcesPath, false, error)) {
      if (error && error->empty())
        *error = "RMVPE canonical asset path changed during cache validation";
      return false;
    }
#else
    struct stat finalDestinationStatus {};
    if (lstat(absoluteDestination.c_str(), &finalDestinationStatus) != 0 ||
        !S_ISDIR(finalDestinationStatus.st_mode) ||
        finalDestinationStatus.st_dev != rootStatus.st_dev ||
        finalDestinationStatus.st_ino != rootStatus.st_ino ||
        !FileStatusMatches(rootDirectory.Get(), rootStatus,
                           "RMVPE canonical asset directory", error) ||
        !FileStatusMatches(resourceDirectory.Get(),
                           resourceDirectoryStatus,
                           "RMVPE resource directory", error)) {
      if (error && error->empty())
        *error =
            "RMVPE canonical asset path changed during cache validation";
      return false;
    }
#endif

    built.canonicalizationComplete = true;
    built.assetReadyForBackendPrepare =
        built.canonicalizationComplete && built.graphBackendExecutionReady &&
        built.rmvpeSignatureVerified;
    built.backendPrepareAttempted = false;
    built.backendPrepared = false;
    built.executionReady = false;
    built.outputDirectory = absoluteDestination;

    const std::string expectedManifest = BuildManifest(built, plan, options);
    if (!ManifestMatchesExactly(observedManifest, expectedManifest, error))
      return false;
    *result = std::move(built);
    return true;
  } catch (const std::bad_alloc &) {
    return Fail("RMVPE cache validation exceeded bounded memory", error);
  } catch (const std::exception &) {
    return Fail("RMVPE cache validation rejected after an exception", error);
  } catch (...) {
    return Fail("RMVPE cache validation rejected after an unknown exception",
                error);
  }
}

} // namespace auralis
