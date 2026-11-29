#include "FCPEWeightCanonicalizer.h"

#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <process.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace auralis {
namespace {

constexpr uint64_t kMaximumCheckpointBytes = 512ull * 1024ull * 1024ull;
constexpr uint64_t kMaximumCanonicalBytes = 256ull * 1024ull * 1024ull;
constexpr uint32_t kExpectedEntryCount = 77u;
constexpr uint32_t kExpectedStorageCount = 73u;
constexpr qsizetype kChunkBytes = 64 * 1024;

bool Fail(std::string message, std::string *error) {
  if (error)
    *error = std::move(message);
  return false;
}

QString NativePath(const std::filesystem::path &path) {
  return QString::fromStdWString(path.wstring());
}

bool CheckedAdd(uint64_t lhs, uint64_t rhs, uint64_t *result) {
  if (!result || rhs > std::numeric_limits<uint64_t>::max() - lhs)
    return false;
  *result = lhs + rhs;
  return true;
}

uint16_t U16(const uint8_t *bytes) {
  return static_cast<uint16_t>(bytes[0]) |
         static_cast<uint16_t>(static_cast<uint16_t>(bytes[1]) << 8u);
}

uint32_t U32(const uint8_t *bytes) {
  return static_cast<uint32_t>(bytes[0]) |
         (static_cast<uint32_t>(bytes[1]) << 8u) |
         (static_cast<uint32_t>(bytes[2]) << 16u) |
         (static_cast<uint32_t>(bytes[3]) << 24u);
}

bool ReadExact(QFile *file, uint64_t offset, void *destination,
               size_t byteCount, std::string *error) {
  if (!file || !file->isOpen() || !destination ||
      offset > static_cast<uint64_t>(std::numeric_limits<qint64>::max()) ||
      byteCount > static_cast<size_t>(std::numeric_limits<qint64>::max()) ||
      !file->seek(static_cast<qint64>(offset))) {
    return Fail("FCPE source read range is invalid", error);
  }
  auto *output = static_cast<char *>(destination);
  size_t remaining = byteCount;
  while (remaining != 0u) {
    const qint64 count = file->read(
        output, static_cast<qint64>(std::min<size_t>(remaining, kChunkBytes)));
    if (count <= 0)
      return Fail("FCPE source changed or became truncated", error);
    output += count;
    remaining -= static_cast<size_t>(count);
  }
  return true;
}

bool HashFile(const std::filesystem::path &path, uint64_t expectedBytes,
              std::string *digest, std::string *error) {
  if (!digest)
    return Fail("FCPE SHA-256 destination is null", error);
  QFile file(NativePath(path));
  const QFileInfo info(file);
  if (!info.exists() || !info.isFile() || info.isSymLink() ||
      info.size() < 0 || static_cast<uint64_t>(info.size()) != expectedBytes ||
      !file.open(QIODevice::ReadOnly)) {
    return Fail("FCPE hash source is not the expected regular file", error);
  }
  QCryptographicHash hash(QCryptographicHash::Sha256);
  std::vector<char> buffer(static_cast<size_t>(kChunkBytes));
  uint64_t consumed = 0u;
  while (consumed < expectedBytes) {
    const qint64 wanted = static_cast<qint64>(std::min<uint64_t>(
        buffer.size(), expectedBytes - consumed));
    const qint64 count = file.read(buffer.data(), wanted);
    if (count != wanted)
      return Fail("FCPE hash source changed during validation", error);
    hash.addData(buffer.data(), count);
    consumed += static_cast<uint64_t>(count);
  }
  *digest = hash.result().toHex().toStdString();
  return true;
}

bool ValidateExistingPath(const std::filesystem::path &path,
                          bool requireRegular,
                          std::filesystem::path *canonical,
                          std::string *error) {
  std::error_code ec;
  const auto absolute = std::filesystem::absolute(path, ec).lexically_normal();
  if (ec || absolute.empty())
    return Fail("cannot make FCPE path absolute", error);
  for (auto cursor = absolute.root_path();
       cursor != absolute;) {
    const auto relative = absolute.lexically_relative(cursor);
    if (relative.empty())
      break;
    const auto next = cursor / *relative.begin();
    const auto status = std::filesystem::symlink_status(next, ec);
    if (ec || std::filesystem::is_symlink(status))
      return Fail("FCPE symbolic-link path component rejected", error);
    cursor = next;
  }
  const auto resolved = std::filesystem::canonical(absolute, ec);
  if (ec)
    return Fail("FCPE path cannot be canonicalized", error);
  const auto status = std::filesystem::status(resolved, ec);
  if (ec || (requireRegular && !std::filesystem::is_regular_file(status)))
    return Fail("FCPE source is not a regular file", error);
  if (canonical)
    *canonical = resolved;
  return true;
}

bool ValidateDestination(const std::filesystem::path &destination,
                         std::filesystem::path *canonical,
                         std::string *error) {
  if (!canonical || destination.filename().empty() ||
      destination.filename() == "." || destination.filename() == "..") {
    return Fail("FCPE canonical destination is invalid", error);
  }
  std::error_code ec;
  const auto absolute =
      std::filesystem::absolute(destination, ec).lexically_normal();
  if (ec || std::filesystem::exists(absolute, ec))
    return Fail("FCPE canonical destination already exists", error);
  std::filesystem::path parent;
  if (!ValidateExistingPath(absolute.parent_path(), false, &parent, error) ||
      !std::filesystem::is_directory(parent, ec)) {
    return Fail("FCPE destination parent is not a directory", error);
  }
  *canonical = parent / absolute.filename();
  return true;
}

bool SafeZipName(std::string_view name) {
  if (name.empty() || name.size() > 4096u || name.front() == '/' ||
      name.find('\\') != std::string_view::npos ||
      name.find('\0') != std::string_view::npos) {
    return false;
  }
  size_t begin = 0u;
  while (begin < name.size()) {
    const size_t end = name.find('/', begin);
    const auto component = name.substr(
        begin, end == std::string_view::npos ? name.size() - begin
                                             : end - begin);
    if (component.empty() || component == "." || component == "..")
      return false;
    if (end == std::string_view::npos)
      break;
    begin = end + 1u;
  }
  return true;
}

struct StoredEntry {
  std::string name;
  uint32_t crc32 = 0u;
  uint64_t dataOffset = 0u;
  uint64_t byteSize = 0u;
};

bool ParseStoredZip(QFile *file, uint64_t fileBytes,
                    std::unordered_map<std::string, StoredEntry> *entries,
                    std::string *error) {
  if (!file || !entries || fileBytes < 22u ||
      fileBytes > kMaximumCheckpointBytes) {
    return Fail("FCPE ZIP size is outside the safety limit", error);
  }
  entries->clear();
  const uint64_t tailBytes = std::min<uint64_t>(fileBytes, 65557u);
  std::vector<uint8_t> tail(static_cast<size_t>(tailBytes));
  if (!ReadExact(file, fileBytes - tailBytes, tail.data(), tail.size(), error))
    return false;
  size_t eocd = std::numeric_limits<size_t>::max();
  for (size_t candidate = tail.size() - 22u;; --candidate) {
    if (U32(tail.data() + candidate) == 0x06054b50u &&
        candidate + 22u + U16(tail.data() + candidate + 20u) == tail.size()) {
      eocd = candidate;
      break;
    }
    if (candidate == 0u)
      break;
  }
  if (eocd == std::numeric_limits<size_t>::max() ||
      U16(tail.data() + eocd + 4u) != 0u ||
      U16(tail.data() + eocd + 6u) != 0u ||
      U16(tail.data() + eocd + 8u) != U16(tail.data() + eocd + 10u)) {
    return Fail("FCPE ZIP directory contract rejected", error);
  }
  const uint32_t count = U16(tail.data() + eocd + 10u);
  const uint64_t directoryBytes = U32(tail.data() + eocd + 12u);
  const uint64_t directoryOffset = U32(tail.data() + eocd + 16u);
  uint64_t directoryEnd = 0u;
  const uint64_t absoluteEOCD = fileBytes - tailBytes + eocd;
  if (count != kExpectedEntryCount || directoryBytes > (16ull << 20u) ||
      !CheckedAdd(directoryOffset, directoryBytes, &directoryEnd) ||
      directoryEnd > absoluteEOCD) {
    return Fail("FCPE ZIP central-directory range rejected", error);
  }
  std::vector<uint8_t> directory(static_cast<size_t>(directoryBytes));
  if (!ReadExact(file, directoryOffset, directory.data(), directory.size(),
                 error)) {
    return false;
  }
  size_t cursor = 0u;
  std::vector<std::pair<uint64_t, uint64_t>> ranges;
  for (uint32_t index = 0u; index < count; ++index) {
    if (cursor + 46u > directory.size() ||
        U32(directory.data() + cursor) != 0x02014b50u)
      return Fail("invalid FCPE ZIP central entry", error);
    const uint16_t flags = U16(directory.data() + cursor + 8u);
    const uint16_t compression = U16(directory.data() + cursor + 10u);
    const uint32_t crc = U32(directory.data() + cursor + 16u);
    const uint32_t compressed = U32(directory.data() + cursor + 20u);
    const uint32_t uncompressed = U32(directory.data() + cursor + 24u);
    const uint16_t nameBytes = U16(directory.data() + cursor + 28u);
    const uint16_t extraBytes = U16(directory.data() + cursor + 30u);
    const uint16_t commentBytes = U16(directory.data() + cursor + 32u);
    const uint16_t disk = U16(directory.data() + cursor + 34u);
    const uint64_t localOffset = U32(directory.data() + cursor + 42u);
    const uint64_t recordBytes = 46ull + nameBytes + extraBytes + commentBytes;
    if (recordBytes > directory.size() - cursor || disk != 0u ||
        (flags & ~uint16_t{0x0808u}) != 0u || compression != 0u ||
        compressed != uncompressed) {
      return Fail("unsupported FCPE ZIP entry rejected", error);
    }
    const std::string name(
        reinterpret_cast<const char *>(directory.data() + cursor + 46u),
        nameBytes);
    if (!SafeZipName(name) || entries->contains(name))
      return Fail("unsafe or duplicate FCPE ZIP entry rejected", error);
    std::array<uint8_t, 30u> local{};
    if (!ReadExact(file, localOffset, local.data(), local.size(), error) ||
        U32(local.data()) != 0x04034b50u ||
        U16(local.data() + 6u) != flags ||
        U16(local.data() + 8u) != compression) {
      return Fail("FCPE ZIP local header mismatch", error);
    }
    const uint16_t localNameBytes = U16(local.data() + 26u);
    const uint16_t localExtraBytes = U16(local.data() + 28u);
    std::vector<uint8_t> localName(localNameBytes);
    if (!ReadExact(file, localOffset + 30u, localName.data(),
                   localName.size(), error) ||
        std::string_view(reinterpret_cast<const char *>(localName.data()),
                         localName.size()) != name) {
      return Fail("FCPE ZIP local name mismatch", error);
    }
    uint64_t dataOffset = 0u;
    uint64_t dataEnd = 0u;
    if (!CheckedAdd(localOffset, 30ull + localNameBytes + localExtraBytes,
                    &dataOffset) ||
        !CheckedAdd(dataOffset, uncompressed, &dataEnd) ||
        dataEnd > directoryOffset) {
      return Fail("FCPE ZIP stored-data range rejected", error);
    }
    uint64_t recordEnd = dataEnd;
    if ((flags & 0x0008u) != 0u) {
      std::array<uint8_t, 16u> descriptor{};
      if (!ReadExact(file, dataEnd, descriptor.data(), descriptor.size(),
                     error) ||
          U32(descriptor.data()) != 0x08074b50u ||
          U32(descriptor.data() + 4u) != crc ||
          U32(descriptor.data() + 8u) != compressed ||
          U32(descriptor.data() + 12u) != uncompressed) {
        return Fail("FCPE ZIP data descriptor mismatch", error);
      }
      recordEnd += descriptor.size();
    }
    entries->emplace(name, StoredEntry{name, crc, dataOffset, uncompressed});
    ranges.emplace_back(localOffset, recordEnd);
    cursor += static_cast<size_t>(recordBytes);
  }
  if (cursor != directory.size())
    return Fail("trailing FCPE ZIP central-directory bytes rejected", error);
  std::sort(ranges.begin(), ranges.end());
  for (size_t index = 0u; index < ranges.size(); ++index) {
    if (ranges[index].first >= ranges[index].second ||
        ranges[index].second > directoryOffset ||
        (index != 0u && ranges[index - 1u].second > ranges[index].first)) {
      return Fail("overlapping FCPE ZIP ranges rejected", error);
    }
  }
  return true;
}

bool Float32BitsToFiniteHalf(uint32_t bits, uint16_t *half,
                             std::string *error) {
  const uint32_t sign = (bits >> 16u) & 0x8000u;
  const uint32_t exponent = (bits >> 23u) & 0xffu;
  uint32_t significand = bits & 0x7fffffu;
  if (!half || exponent == 0xffu)
    return Fail("non-finite FCPE Float32 weight rejected", error);
  int32_t halfExponent = static_cast<int32_t>(exponent) - 112;
  uint32_t rounded = 0u;
  if (halfExponent <= 0) {
    if (halfExponent >= -10) {
      significand |= 0x800000u;
      const uint32_t shift = static_cast<uint32_t>(14 - halfExponent);
      rounded = significand >> shift;
      const uint32_t remainder = significand & ((uint32_t{1} << shift) - 1u);
      const uint32_t midpoint = uint32_t{1} << (shift - 1u);
      if (remainder > midpoint ||
          (remainder == midpoint && (rounded & 1u) != 0u))
        ++rounded;
    }
  } else {
    rounded = significand >> 13u;
    const uint32_t remainder = significand & 0x1fffu;
    if (remainder > 0x1000u ||
        (remainder == 0x1000u && (rounded & 1u) != 0u)) {
      ++rounded;
      if (rounded == 0x400u) {
        rounded = 0u;
        ++halfExponent;
      }
    }
    if (halfExponent >= 31)
      return Fail("FCPE Float32 weight overflows finite Float16", error);
    rounded |= static_cast<uint32_t>(halfExponent) << 10u;
  }
  *half = static_cast<uint16_t>(sign | rounded);
  return true;
}

class CRC32 {
public:
  void Update(const uint8_t *bytes, size_t count) {
    for (size_t index = 0u; index < count; ++index) {
      m_value ^= bytes[index];
      for (uint32_t bit = 0u; bit < 8u; ++bit)
        m_value = (m_value >> 1u) ^
                  (0xedb88320u & (0u - (m_value & 1u)));
    }
  }
  uint32_t Finish() const { return ~m_value; }
private:
  uint32_t m_value = 0xffffffffu;
};

bool CanonicalizeStorage(QFile *source, const StoredEntry &entry,
                         const FCPEWeightPlan &weight, QFile *destination,
                         std::string *sha256, std::string *error) {
  if (!sha256 || entry.byteSize != weight.sourceBytes ||
      entry.byteSize % 4u != 0u ||
      entry.byteSize / 2u != weight.canonicalBytes) {
    return Fail("FCPE storage size/dtype contract mismatch", error);
  }
  QCryptographicHash hash(QCryptographicHash::Sha256);
  CRC32 crc;
  std::vector<uint8_t> input(static_cast<size_t>(kChunkBytes));
  std::vector<uint8_t> output(static_cast<size_t>(kChunkBytes / 2));
  uint64_t offset = entry.dataOffset;
  uint64_t remaining = entry.byteSize;
  uint64_t emitted = 0u;
  while (remaining != 0u) {
    size_t count = static_cast<size_t>(
        std::min<uint64_t>(input.size(), remaining));
    count -= count % 4u;
    if (count == 0u ||
        !ReadExact(source, offset, input.data(), count, error)) {
      return count == 0u ? Fail("FCPE Float32 storage is misaligned", error)
                         : false;
    }
    crc.Update(input.data(), count);
    for (size_t in = 0u, out = 0u; in < count; in += 4u, out += 2u) {
      const uint32_t bits = U32(input.data() + in);
      uint16_t half = 0u;
      if (!Float32BitsToFiniteHalf(bits, &half, error))
        return false;
      output[out] = static_cast<uint8_t>(half);
      output[out + 1u] = static_cast<uint8_t>(half >> 8u);
    }
    const size_t outputBytes = count / 2u;
    hash.addData(reinterpret_cast<const char *>(output.data()),
                 static_cast<qsizetype>(outputBytes));
    if (destination &&
        destination->write(reinterpret_cast<const char *>(output.data()),
                           static_cast<qint64>(outputBytes)) !=
            static_cast<qint64>(outputBytes)) {
      return Fail("cannot write FCPE canonical resource", error);
    }
    emitted += outputBytes;
    offset += count;
    remaining -= count;
  }
  if (crc.Finish() != entry.crc32 || emitted != weight.canonicalBytes)
    return Fail("FCPE ZIP storage CRC or byte accounting mismatch", error);
  if (destination && !destination->flush())
    return Fail("cannot flush FCPE canonical resource", error);
  *sha256 = hash.result().toHex().toStdString();
  return true;
}

std::string ResourceFilename(uint32_t index) {
  std::ostringstream stream;
  stream << "resources/resource-";
  stream.width(8);
  stream.fill('0');
  stream << index << ".bin";
  return stream.str();
}

std::string JSONString(std::string_view value) {
  constexpr char digits[] = "0123456789abcdef";
  std::string result(1u, '"');
  for (const unsigned char byte : value) {
    if (byte == '"' || byte == '\\') {
      result.push_back('\\');
      result.push_back(static_cast<char>(byte));
    } else if (byte >= 0x20u && byte <= 0x7eu) {
      result.push_back(static_cast<char>(byte));
    } else {
      result += "\\u00";
      result.push_back(digits[byte >> 4u]);
      result.push_back(digits[byte & 15u]);
    }
  }
  result.push_back('"');
  return result;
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
  for (size_t index = 0u; index < result.resources.size(); ++index) {
    const auto &resource = result.resources[index];
    stream << "    {\"resourceIndex\": " << resource.resourceIndex
           << ", \"name\": " << JSONString(resource.tensorName)
           << ", \"semantic\": " << JSONString(resource.semantic)
           << ", \"file\": " << JSONString(resource.relativeFile)
           << ", \"offset\": " << resource.byteOffset
           << ", \"length\": " << resource.byteSize
           << ", \"dataType\": " << static_cast<uint32_t>(resource.dataType)
           << ", \"shape\": [";
    for (size_t dimension = 0u; dimension < resource.shape.size(); ++dimension) {
      if (dimension != 0u)
        stream << ", ";
      stream << resource.shape[dimension];
    }
    stream << "], \"sha256\": \"" << resource.sha256 << "\"}";
    if (index + 1u != result.resources.size())
      stream << ',';
    stream << '\n';
  }
  stream << "  ]\n}\n";
  return stream.str();
}

class TemporaryDirectoryGuard {
public:
  explicit TemporaryDirectoryGuard(std::filesystem::path path)
      : m_path(std::move(path)) {}
  ~TemporaryDirectoryGuard() {
    if (!m_committed) {
      std::error_code ignored;
      std::filesystem::remove_all(m_path, ignored);
    }
  }
  void Commit() { m_committed = true; }
private:
  std::filesystem::path m_path;
  bool m_committed = false;
};

bool BuildExpected(const std::filesystem::path &source,
                   const FCPEWeightCanonicalizationOptions &options,
                   const std::filesystem::path &outputDirectory,
                   bool writeFiles,
                   FCPEWeightCanonicalizationResult *result,
                   std::string *error) {
  if (!result || options.importOptions.fixedFrameCount == 0u)
    return Fail("FCPE canonicalization requires a fixed frame count", error);
  FCPEImportPlan plan;
  if (!FCPEModelImporter{}.Import(source, options.importOptions, &plan, error))
    return false;
  if (!plan.archiveValidated || !plan.restrictedPickleValidated ||
      !plan.tensorContractVerified || !plan.architectureVerified ||
      !plan.graphPlanned || !plan.graphCompiled ||
      !plan.schedulerPlanBuilt || plan.pythonExecuted ||
      plan.pickleCallableExecuted || plan.backendPrepareAttempted ||
      plan.backendPrepared || plan.executionReady ||
      plan.weights.size() != kExpectedStorageCount ||
      plan.compileRequest.tasks.size() != 58u ||
      plan.directSPXTaskCount != 58u || plan.backendBlockedTaskCount != 0u) {
    return Fail("fresh FCPE import/plan contract is incomplete", error);
  }
  const QFileInfo sourceInfo(NativePath(source));
  if (!sourceInfo.exists() || !sourceInfo.isFile() || sourceInfo.isSymLink() ||
      sourceInfo.size() <= 0 ||
      static_cast<uint64_t>(sourceInfo.size()) > kMaximumCheckpointBytes) {
    return Fail("FCPE checkpoint file status is invalid", error);
  }
  QFile sourceFile(NativePath(source));
  if (!sourceFile.open(QIODevice::ReadOnly))
    return Fail("cannot securely open FCPE checkpoint", error);
  const uint64_t sourceBytes = static_cast<uint64_t>(sourceInfo.size());
  std::unordered_map<std::string, StoredEntry> entries;
  if (!ParseStoredZip(&sourceFile, sourceBytes, &entries, error))
    return false;
  FCPEWeightCanonicalizationResult built;
  built.sourceFileBytes = sourceBytes;
  built.sourceWeightBytes = plan.sourceWeightBytes;
  built.directSPXTaskCount = plan.directSPXTaskCount;
  built.backendBlockedTaskCount = plan.backendBlockedTaskCount;
  built.fixedFrameCount = plan.fixedFrameCount;
  built.maximumFrameCount = plan.maximumFrameCount;
  built.tensorContractVerified = plan.tensorContractVerified;
  built.architectureVerified = plan.architectureVerified;
  built.fixedGraphOperatorCoverageComplete = true;
  built.outputDirectory = outputDirectory;
  for (const auto &blocker : plan.blockers) {
    if (blocker.find("Float32 storages") == std::string::npos &&
        blocker.find("no Metal/MPSGraph Executor::Prepare") ==
            std::string::npos) {
      built.graphBlockers.push_back(blocker);
    }
  }
  if (!HashFile(source, sourceBytes, &built.sourceSha256, error))
    return false;
  built.resources.reserve(plan.weights.size());
  std::unordered_set<std::string> usedEntries;
  uint64_t expectedBytes = 0u;
  for (const auto &weight : plan.weights) {
    if (weight.resourceIndex >= plan.resources.size() ||
        weight.sourceDataType != spx::TensorDataType::Float32 ||
        weight.executionDataType != spx::TensorDataType::Float16 ||
        !weight.requiresFP16Canonicalization ||
        !usedEntries.insert(weight.sourceArchiveEntry).second ||
        !CheckedAdd(expectedBytes, weight.canonicalBytes, &expectedBytes) ||
        expectedBytes > kMaximumCanonicalBytes) {
      return Fail("FCPE weight/resource plan audit failed", error);
    }
    const auto entry = entries.find(weight.sourceArchiveEntry);
    if (entry == entries.end())
      return Fail("FCPE storage entry is absent", error);
    FCPECanonicalResource resource;
    resource.resourceIndex = weight.resourceIndex;
    resource.byteSize = weight.canonicalBytes;
    resource.dataType = weight.executionDataType;
    resource.tensorName = weight.name;
    resource.semantic = plan.resources[weight.resourceIndex].semantic;
    resource.shape = weight.shape.empty() ? std::vector<int64_t>{1}
                                          : weight.shape;
    resource.relativeFile = ResourceFilename(weight.resourceIndex);
    QFile output;
    QFile *outputPointer = nullptr;
    if (writeFiles) {
      output.setFileName(NativePath(outputDirectory / resource.relativeFile));
      if (!output.open(QIODevice::WriteOnly | QIODevice::NewOnly))
        return Fail("cannot create FCPE canonical resource", error);
      outputPointer = &output;
    }
    if (!CanonicalizeStorage(&sourceFile, entry->second, weight, outputPointer,
                             &resource.sha256, error)) {
      return false;
    }
    if (writeFiles)
      output.close();
    built.canonicalResourceBytes += resource.byteSize;
    built.resources.push_back(std::move(resource));
  }
  if (usedEntries.size() != kExpectedStorageCount ||
      expectedBytes != plan.canonicalFP16WeightBytes ||
      built.canonicalResourceBytes != expectedBytes)
    return Fail("FCPE canonical resource accounting mismatch", error);
  std::string finalDigest;
  if (!HashFile(source, sourceBytes, &finalDigest, error) ||
      finalDigest != built.sourceSha256)
    return Fail("FCPE checkpoint changed during canonicalization", error);
  built.canonicalizationComplete = true;
  built.assetReadyForBackendPrepare = built.graphBlockers.empty();
  *result = std::move(built);
  return true;
}

bool WriteTextFile(const std::filesystem::path &path, std::string_view text,
                   std::string *error) {
  QFile file(NativePath(path));
  if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly) ||
      file.write(text.data(), static_cast<qint64>(text.size())) !=
          static_cast<qint64>(text.size()) ||
      !file.flush()) {
    return Fail("cannot write FCPE canonical manifest", error);
  }
  return true;
}

bool ReadTextFile(const std::filesystem::path &path, std::string *text,
                  std::string *error) {
  if (!text)
    return Fail("FCPE manifest destination is null", error);
  QFileInfo info(NativePath(path));
  if (!info.exists() || !info.isFile() || info.isSymLink() ||
      info.size() < 0 || info.size() > 512 * 1024)
    return Fail("FCPE manifest is not a bounded regular file", error);
  QFile file(info.absoluteFilePath());
  if (!file.open(QIODevice::ReadOnly))
    return Fail("cannot read FCPE manifest", error);
  const QByteArray bytes = file.readAll();
  if (bytes.size() != info.size())
    return Fail("FCPE manifest changed while reading", error);
  text->assign(bytes.constData(), static_cast<size_t>(bytes.size()));
  return true;
}

} // namespace

bool FCPEWeightCanonicalizer::Canonicalize(
    const std::filesystem::path &checkpoint,
    const FCPEWeightCanonicalizationOptions &options,
    const std::filesystem::path &destination,
    FCPEWeightCanonicalizationResult *result, std::string *error) const {
  if (!result)
    return Fail("FCPE canonicalization result is null", error);
  std::filesystem::path source;
  std::filesystem::path target;
  if (!ValidateExistingPath(checkpoint, true, &source, error) ||
      !ValidateDestination(destination, &target, error)) {
    return false;
  }
  if (source.extension() != ".pt")
    return Fail("FCPE source must retain the .pt extension", error);
  const auto nonce =
      std::chrono::steady_clock::now().time_since_epoch().count();
  const auto temporary = target.parent_path() /
      (".auralis-fcpe-weights-" + std::to_string(_getpid()) + "-" +
       std::to_string(nonce));
  std::error_code ec;
  if (!std::filesystem::create_directory(temporary, ec) || ec ||
      !std::filesystem::create_directory(temporary / "resources", ec) || ec) {
    return Fail("cannot create private FCPE canonicalization directory", error);
  }
  TemporaryDirectoryGuard guard(temporary);
  FCPEWeightCanonicalizationResult built;
  if (!BuildExpected(source, options, temporary, true, &built, error))
    return false;
  const std::string manifest = BuildManifest(built, options);
  if (!WriteTextFile(temporary / "manifest.json", manifest, error))
    return false;
  if (!MoveFileW(temporary.c_str(), target.c_str())) {
    const DWORD code = GetLastError();
    return Fail(code == ERROR_ALREADY_EXISTS || code == ERROR_FILE_EXISTS
                    ? "FCPE destination appeared during atomic commit"
                    : "cannot atomically commit FCPE canonical assets",
                error);
  }
  guard.Commit();
  built.outputDirectory = target;
  *result = std::move(built);
  if (error)
    error->clear();
  return true;
}

bool FCPEWeightCanonicalizer::OpenExisting(
    const std::filesystem::path &checkpoint,
    const FCPEWeightCanonicalizationOptions &options,
    const std::filesystem::path &destination,
    FCPEWeightCanonicalizationResult *result, std::string *error) const {
  if (!result)
    return Fail("FCPE cache-open result is null", error);
  std::filesystem::path source;
  std::filesystem::path target;
  if (!ValidateExistingPath(checkpoint, true, &source, error) ||
      !ValidateExistingPath(destination, false, &target, error)) {
    return false;
  }
  std::error_code ec;
  if (!std::filesystem::is_directory(target, ec))
    return Fail("FCPE canonical asset is not a directory", error);
  std::set<std::string> rootNames;
  for (const auto &entry : std::filesystem::directory_iterator(target, ec)) {
    if (ec || entry.is_symlink(ec))
      return Fail("FCPE canonical asset contains a symbolic link", error);
    rootNames.insert(entry.path().filename().generic_string());
  }
  if (ec || rootNames != std::set<std::string>{"manifest.json", "resources"})
    return Fail("FCPE canonical asset root entries do not match the schema",
                error);
  const auto resourcesDirectory = target / "resources";
  QFileInfo resourcesInfo(NativePath(resourcesDirectory));
  if (!resourcesInfo.exists() || !resourcesInfo.isDir() ||
      resourcesInfo.isSymLink())
    return Fail("FCPE resource directory is invalid", error);
  FCPEWeightCanonicalizationResult built;
  if (!BuildExpected(source, options, target, false, &built, error))
    return false;
  std::set<std::string> expectedResourceNames;
  for (const auto &resource : built.resources) {
    const auto resourcePath = target / resource.relativeFile;
    expectedResourceNames.insert(resourcePath.filename().generic_string());
    QFileInfo info(NativePath(resourcePath));
    if (!info.exists() || !info.isFile() || info.isSymLink() ||
        info.size() < 0 ||
        static_cast<uint64_t>(info.size()) != resource.byteSize) {
      return Fail("FCPE cached resource size/type differs from source plan",
                  error);
    }
    std::string digest;
    if (!HashFile(resourcePath, resource.byteSize, &digest, error) ||
        digest != resource.sha256)
      return Fail("FCPE cached resource digest differs from source", error);
  }
  std::set<std::string> observedResourceNames;
  for (const auto &entry :
       std::filesystem::directory_iterator(resourcesDirectory, ec)) {
    if (ec || entry.is_symlink(ec) || !entry.is_regular_file(ec))
      return Fail("FCPE resource directory contains an invalid entry", error);
    observedResourceNames.insert(entry.path().filename().generic_string());
  }
  if (ec || observedResourceNames != expectedResourceNames)
    return Fail("FCPE cached resource entries do not match the plan", error);
  std::string observedManifest;
  if (!ReadTextFile(target / "manifest.json", &observedManifest, error))
    return false;
  const std::string expectedManifest = BuildManifest(built, options);
  if (observedManifest != expectedManifest)
    return Fail("FCPE manifest does not exactly match the rebuilt contract",
                error);
  *result = std::move(built);
  if (error)
    error->clear();
  return true;
}

} // namespace auralis
