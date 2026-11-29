#include "NeuralModelAssetInspector.h"

#include "SafeRVCImporter.h"
#include "ZipStoredArchive.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
#include <set>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace auralis {
namespace {

constexpr uint64_t kMaxAssetBytes = 4ull * 1024ull * 1024ull * 1024ull;
constexpr uint64_t kMaxArchiveBytes = 8ull * 1024ull * 1024ull * 1024ull;
constexpr uint64_t kMaxPickleBytes = 64ull * 1024ull * 1024ull;
constexpr uint64_t kMaxZipDirectoryBytes = 64ull * 1024ull * 1024ull;
constexpr uint64_t kMaxProtoStringBytes = 1ull * 1024ull * 1024ull;
constexpr uint64_t kMaxGraphNodes = 1ull << 20;
constexpr uint64_t kMaxGraphTensors = 1ull << 20;
constexpr uint64_t kMaxTensorRank = 32;
constexpr uint64_t kMaxTensorElements = 1ull << 36;

uint16_t U16(const uint8_t* bytes) {
    return static_cast<uint16_t>(
        bytes[0] | (static_cast<uint16_t>(bytes[1]) << 8));
}

uint32_t U32(const uint8_t* bytes) {
    return static_cast<uint32_t>(bytes[0]) |
           (static_cast<uint32_t>(bytes[1]) << 8) |
           (static_cast<uint32_t>(bytes[2]) << 16) |
           (static_cast<uint32_t>(bytes[3]) << 24);
}

bool CheckedAdd(uint64_t lhs, uint64_t rhs, uint64_t* result) {
    if (!result || rhs > std::numeric_limits<uint64_t>::max() - lhs) {
        return false;
    }
    *result = lhs + rhs;
    return true;
}

bool CheckedMultiply(uint64_t lhs, uint64_t rhs, uint64_t* result) {
    if (!result ||
        (lhs != 0 && rhs > std::numeric_limits<uint64_t>::max() / lhs)) {
        return false;
    }
    *result = lhs * rhs;
    return true;
}

std::string Lowercase(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char character) {
                       return static_cast<char>(std::tolower(character));
                   });
    return value;
}

bool SafeStorageKey(std::string_view key) {
    if (key.empty() || key.size() > 255) return false;
    return std::all_of(key.begin(), key.end(), [](unsigned char character) {
        return (character >= '0' && character <= '9') ||
               (character >= 'A' && character <= 'Z') ||
               (character >= 'a' && character <= 'z') ||
               character == '_' || character == '-' || character == '.';
    });
}

bool SafeMetadataString(std::string_view value) {
    if (value.size() > kMaxProtoStringBytes) return false;
    return std::none_of(value.begin(), value.end(),
                        [](unsigned char character) {
                            return character == 0;
                        });
}

bool ReadAt(std::ifstream& stream,
            uint64_t offset,
            void* destination,
            size_t byteCount) {
    if (offset > static_cast<uint64_t>(
                     std::numeric_limits<std::streamoff>::max()) ||
        byteCount >
            static_cast<size_t>(std::numeric_limits<std::streamsize>::max())) {
        return false;
    }
    stream.clear();
    stream.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!stream) return false;
    if (byteCount == 0) return true;
    stream.read(static_cast<char*>(destination),
                static_cast<std::streamsize>(byteCount));
    return static_cast<size_t>(stream.gcount()) == byteCount;
}

struct ArchiveExtent {
    uint64_t begin = 0;
    uint64_t end = 0;
};

bool PreflightZipDirectory(const std::filesystem::path& asset,
                           uint64_t* fileBytes,
                           uint64_t* directoryBegin,
                           std::string* error) {
    std::error_code fileError;
    const uint64_t size = std::filesystem::file_size(asset, fileError);
    if (fileError || size < 22 || size > kMaxAssetBytes) {
        if (error) *error = "PyTorch ZIP file size is outside safety limits";
        return false;
    }
    std::ifstream stream(asset, std::ios::binary);
    if (!stream) {
        if (error) *error = "cannot open PyTorch ZIP for preflight";
        return false;
    }
    const uint64_t tailBytes = std::min<uint64_t>(size, 65557);
    std::vector<uint8_t> tail(static_cast<size_t>(tailBytes));
    if (!ReadAt(stream, size - tailBytes, tail.data(), tail.size())) {
        if (error) *error = "cannot read PyTorch ZIP footer";
        return false;
    }
    size_t footer = std::numeric_limits<size_t>::max();
    for (size_t index = tail.size() - 22;; --index) {
        if (U32(tail.data() + index) == 0x06054b50u) {
            footer = index;
            break;
        }
        if (index == 0) break;
    }
    if (footer == std::numeric_limits<size_t>::max()) {
        if (error) *error = "PyTorch ZIP central directory is missing";
        return false;
    }
    const uint16_t disk = U16(tail.data() + footer + 4);
    const uint16_t directoryDisk = U16(tail.data() + footer + 6);
    const uint16_t diskEntries = U16(tail.data() + footer + 8);
    const uint16_t totalEntries = U16(tail.data() + footer + 10);
    const uint32_t directoryBytes = U32(tail.data() + footer + 12);
    const uint32_t directoryOffset = U32(tail.data() + footer + 16);
    const uint16_t commentBytes = U16(tail.data() + footer + 20);
    const uint64_t absoluteFooter = size - tailBytes + footer;
    uint64_t directoryEnd = 0;
    if (disk != 0 || directoryDisk != 0 || diskEntries != totalEntries ||
        totalEntries == 0 || directoryBytes > kMaxZipDirectoryBytes ||
        !CheckedAdd(directoryOffset, directoryBytes, &directoryEnd) ||
        directoryEnd > absoluteFooter ||
        footer + 22ull + commentBytes != tail.size()) {
        if (error) {
            *error =
                "multi-disk, ZIP64 or inconsistent PyTorch ZIP rejected";
        }
        return false;
    }
    *fileBytes = size;
    *directoryBegin = directoryOffset;
    return true;
}

bool ValidateArchiveLocalEntry(std::ifstream& stream,
                               uint64_t fileBytes,
                               const ZipEntry& entry,
                               ArchiveExtent* extent,
                               std::string* error) {
    if (!extent) return false;
    std::array<uint8_t, 30> header{};
    if (!ReadAt(stream, entry.localHeaderOffset, header.data(), header.size()) ||
        U32(header.data()) != 0x04034b50u) {
        if (error) *error = "PyTorch ZIP has an invalid local header";
        return false;
    }
    const uint16_t flags = U16(header.data() + 6);
    const uint16_t compression = U16(header.data() + 8);
    const uint32_t localCRC = U32(header.data() + 14);
    const uint32_t localCompressed = U32(header.data() + 18);
    const uint32_t localUncompressed = U32(header.data() + 22);
    const uint16_t nameBytes = U16(header.data() + 26);
    const uint16_t extraBytes = U16(header.data() + 28);
    if ((flags & 0x1u) != 0 || compression != 0 ||
        compression != entry.compression ||
        entry.compressedSize != entry.uncompressedSize) {
        if (error) *error = "compressed or encrypted PyTorch ZIP entry rejected";
        return false;
    }
    uint64_t dataOffset = 0;
    if (!CheckedAdd(entry.localHeaderOffset, header.size(), &dataOffset) ||
        !CheckedAdd(dataOffset, nameBytes, &dataOffset) ||
        !CheckedAdd(dataOffset, extraBytes, &dataOffset)) {
        if (error) *error = "PyTorch ZIP local entry offset overflow";
        return false;
    }
    uint64_t dataEnd = 0;
    if (!CheckedAdd(dataOffset, entry.compressedSize, &dataEnd) ||
        dataEnd > fileBytes) {
        if (error) *error = "PyTorch ZIP payload is out of file bounds";
        return false;
    }
    std::string localName(nameBytes, '\0');
    if (!ReadAt(stream, entry.localHeaderOffset + header.size(),
                localName.data(), localName.size()) ||
        localName != entry.name) {
        if (error) *error = "PyTorch ZIP local and central names disagree";
        return false;
    }
    // Bit 3 permits the sizes and CRC to follow the payload in a data
    // descriptor.  Otherwise the local and central declarations must agree.
    if ((flags & 0x8u) == 0 &&
        (localCRC != entry.crc32 ||
         localCompressed != entry.compressedSize ||
         localUncompressed != entry.uncompressedSize)) {
        if (error) *error = "PyTorch ZIP local and central sizes disagree";
        return false;
    }
    extent->begin = entry.localHeaderOffset;
    extent->end = dataEnd;
    return true;
}

bool ConvertRestrictedTensors(
    const RVCModelInfo& decoded,
    const std::unordered_map<std::string, const ZipEntry*>& storageEntries,
    std::vector<NeuralTensorMetadata>* tensors,
    std::string* error) {
    if (!tensors) return false;
    tensors->clear();
    tensors->reserve(decoded.tensors.size());
    for (const RVCTensorDescriptor& tensor : decoded.tensors) {
        const auto storage = storageEntries.find(tensor.storageKey);
        uint64_t expectedStorageBytes = 0;
        if (storage == storageEntries.end() ||
            !CheckedMultiply(tensor.storageElementCount,
                             ByteWidth(tensor.dtype),
                             &expectedStorageBytes) ||
            storage->second->uncompressedSize != expectedStorageBytes) {
            if (error) {
                *error =
                    "restricted pickle tensor does not match its ZIP storage";
            }
            return false;
        }
        NeuralTensorMetadata metadata;
        metadata.name = tensor.name;
        metadata.elementType = static_cast<uint32_t>(tensor.dtype);
        metadata.elementTypeName = ToString(tensor.dtype);
        metadata.encodedDataBytes = expectedStorageBytes;
        metadata.initializer = true;
        metadata.shape.reserve(tensor.shape.size());
        uint64_t elementCount = 1;
        bool empty = false;
        for (uint64_t dimension : tensor.shape) {
            if (dimension >
                static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
                if (error) *error = "restricted tensor dimension is too large";
                return false;
            }
            metadata.shape.push_back(static_cast<int64_t>(dimension));
            empty = empty || dimension == 0;
            if (!CheckedMultiply(elementCount, dimension, &elementCount) ||
                elementCount > kMaxTensorElements) {
                if (error) *error = "restricted tensor shape exceeds safety limit";
                return false;
            }
        }
        metadata.elementCount = empty ? 0 : elementCount;
        tensors->push_back(std::move(metadata));
    }
    return true;
}

bool InspectPyTorchZip(const std::filesystem::path& asset,
                       NeuralModelAssetRole role,
                       NeuralModelAssetPlan* plan,
                       std::string* error) {
    uint64_t fileBytes = 0;
    uint64_t directoryBegin = 0;
    if (!PreflightZipDirectory(asset, &fileBytes, &directoryBegin, error)) {
        return false;
    }

    ZipStoredArchive archive;
    if (!archive.Open(asset, error)) return false;
    if (archive.Entries().empty()) {
        if (error) *error = "PyTorch ZIP is empty";
        return false;
    }

    std::ifstream stream(asset, std::ios::binary);
    if (!stream) {
        if (error) *error = "cannot reopen PyTorch ZIP for validation";
        return false;
    }

    std::unordered_set<std::string> names;
    std::vector<ArchiveExtent> extents;
    extents.reserve(archive.Entries().size());
    uint64_t declaredBytes = 0;
    for (const ZipEntry& entry : archive.Entries()) {
        if (!names.insert(entry.name).second) {
            if (error) *error = "duplicate PyTorch ZIP entry rejected";
            return false;
        }
        ArchiveExtent extent;
        if (!ValidateArchiveLocalEntry(stream, fileBytes, entry, &extent,
                                       error)) {
            return false;
        }
        if (extent.end > directoryBegin) {
            if (error) {
                *error =
                    "PyTorch ZIP local payload overlaps its central directory";
            }
            return false;
        }
        extents.push_back(extent);
        if (!CheckedAdd(declaredBytes, entry.uncompressedSize, &declaredBytes) ||
            declaredBytes > kMaxArchiveBytes) {
            if (error) *error = "PyTorch ZIP declared bytes exceed safety limit";
            return false;
        }
    }
    std::sort(extents.begin(), extents.end(),
              [](const ArchiveExtent& lhs, const ArchiveExtent& rhs) {
                  return lhs.begin < rhs.begin;
              });
    for (size_t index = 1; index < extents.size(); ++index) {
        if (extents[index].begin < extents[index - 1].end) {
            if (error) *error = "overlapping PyTorch ZIP payloads rejected";
            return false;
        }
    }

    const ZipEntry* pickleEntry = nullptr;
    for (const ZipEntry& entry : archive.Entries()) {
        constexpr std::string_view suffix = "/data.pkl";
        if (entry.name.size() >= suffix.size() &&
            entry.name.compare(entry.name.size() - suffix.size(),
                               suffix.size(), suffix) == 0) {
            if (pickleEntry) {
                if (error) *error = "multiple PyTorch data.pkl entries rejected";
                return false;
            }
            pickleEntry = &entry;
            plan->archiveRoot =
                entry.name.substr(0, entry.name.size() - suffix.size() + 1);
        }
    }
    if (!pickleEntry || pickleEntry->uncompressedSize == 0 ||
        pickleEntry->uncompressedSize > kMaxPickleBytes) {
        if (error) *error = "bounded PyTorch data.pkl entry is missing";
        return false;
    }

    const std::string storagePrefix = plan->archiveRoot + "data/";
    std::unordered_map<std::string, const ZipEntry*> storageEntries;
    for (const ZipEntry& entry : archive.Entries()) {
        if (!entry.name.starts_with(storagePrefix)) continue;
        const std::string key = entry.name.substr(storagePrefix.size());
        if (!SafeStorageKey(key) || key.find('/') != std::string::npos ||
            !storageEntries.emplace(key, &entry).second) {
            if (error) *error = "unsafe PyTorch tensor storage name rejected";
            return false;
        }
        if (!CheckedAdd(plan->archiveStorageBytes, entry.uncompressedSize,
                        &plan->archiveStorageBytes)) {
            if (error) *error = "PyTorch tensor storage byte count overflow";
            return false;
        }
    }
    if (storageEntries.empty()) {
        if (error) *error = "PyTorch ZIP has no tensor storage blobs";
        return false;
    }

    std::vector<uint8_t> pickle;
    if (!archive.Read(*pickleEntry, &pickle, error)) return false;
    plan->pickleBytes = pickle.size();
    if (pickle.size() >= 2 && pickle[0] == 0x80) {
        plan->pickleProtocol = pickle[1];
    }

    // This is a capability probe against the existing exact RVC whitelist. It
    // never executes a callable. A safe rejection still yields a useful
    // structural-only plan, but never tensor metadata or execution readiness.
    RVCModelInfo decoded;
    std::string restrictedError;
    SafeRVCImporter restrictedImporter;
    if (restrictedImporter.InspectPicklePayload(pickle, &decoded,
                                                &restrictedError)) {
        if (!ConvertRestrictedTensors(decoded, storageEntries, &plan->tensors,
                                      error)) {
            return false;
        }
        plan->pickleContract = RestrictedPickleContract::AcceptedRVCContract;
        plan->tensorMetadataValidated = true;
    } else {
        plan->pickleContract = RestrictedPickleContract::SafelyRejected;
        plan->restrictedPickleReason = std::move(restrictedError);
    }

    plan->format = NeuralModelAssetFormat::PyTorchZip;
    plan->archiveEntryCount =
        static_cast<uint32_t>(archive.Entries().size());
    plan->archiveStorageBlobCount =
        static_cast<uint32_t>(storageEntries.size());
    plan->structureValidated = true;
    plan->picklePayloadExecuted = false;
    plan->executionReady = false;
    if (role == NeuralModelAssetRole::ContentVecHuBERT) {
        plan->architectureLabel =
            "ContentVec/HuBERT PyTorch ZIP (caller role; pickle opaque)";
    } else {
        plan->architectureLabel =
            "RMVPE PyTorch ZIP (caller role; pickle opaque)";
    }
    plan->blockers.push_back(
        "PyTorch ZIP structure is validated, but this checkpoint's pickle "
        "contract is not a dedicated safe ContentVec/RMVPE schema");
    plan->blockers.push_back(
        "The current .auralis package schema binds RVC synthesis weights, not "
        "this auxiliary encoder/pitch asset");
    plan->blockers.push_back(
        "No BasicX/SP graph lowering or executable weight binding exists for "
        "this asset");
    return true;
}

class ProtoReader {
public:
    ProtoReader(std::ifstream* stream,
                uint64_t begin,
                uint64_t end,
                std::string* error)
        : m_stream(stream), m_position(begin), m_end(end), m_error(error) {}

    bool Empty() const { return m_position == m_end; }
    uint64_t Position() const { return m_position; }
    uint64_t End() const { return m_end; }
    std::ifstream* Stream() const { return m_stream; }
    std::string* Error() const { return m_error; }

    bool ReadVarint(uint64_t* value) {
        if (!value) return Fail("protobuf varint destination is null");
        uint64_t result = 0;
        for (uint32_t index = 0; index < 10; ++index) {
            uint8_t byte = 0;
            if (!ReadByte(&byte)) return false;
            if (index == 9 && (byte & 0xfeu) != 0) {
                return Fail("protobuf varint overflows uint64");
            }
            result |= static_cast<uint64_t>(byte & 0x7fu) << (index * 7);
            if ((byte & 0x80u) == 0) {
                *value = result;
                return true;
            }
        }
        return Fail("protobuf varint exceeds ten bytes");
    }

    bool ReadTag(uint32_t* field, uint8_t* wire) {
        uint64_t tag = 0;
        if (!ReadVarint(&tag)) return false;
        const uint64_t field64 = tag >> 3;
        const uint8_t wireValue = static_cast<uint8_t>(tag & 0x7u);
        if (field64 == 0 || field64 > 0x1fffffffu ||
            (wireValue != 0 && wireValue != 1 && wireValue != 2 &&
             wireValue != 5)) {
            return Fail("invalid protobuf field tag or wire type");
        }
        *field = static_cast<uint32_t>(field64);
        *wire = wireValue;
        return true;
    }

    bool ReadLengthRange(uint64_t* begin, uint64_t* end) {
        uint64_t length = 0;
        if (!ReadVarint(&length) || length > m_end - m_position) {
            return Fail("protobuf length-delimited field is out of bounds");
        }
        *begin = m_position;
        *end = m_position + length;
        return Skip(length);
    }

    bool ReadString(std::string* value) {
        uint64_t begin = 0;
        uint64_t end = 0;
        if (!ReadLengthRange(&begin, &end)) return false;
        const uint64_t length = end - begin;
        if (length > kMaxProtoStringBytes ||
            length > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
            return Fail("protobuf metadata string exceeds safety limit");
        }
        value->assign(static_cast<size_t>(length), '\0');
        if (!ReadAt(*m_stream, begin, value->data(), value->size()) ||
            !SafeMetadataString(*value)) {
            return Fail("protobuf metadata string is invalid");
        }
        return true;
    }

    bool SkipField(uint8_t wire) {
        switch (wire) {
            case 0: {
                uint64_t ignored = 0;
                return ReadVarint(&ignored);
            }
            case 1:
                return Skip(8);
            case 2: {
                uint64_t begin = 0;
                uint64_t end = 0;
                return ReadLengthRange(&begin, &end);
            }
            case 5:
                return Skip(4);
            default:
                return Fail("unsupported protobuf wire type");
        }
    }

private:
    bool ReadByte(uint8_t* byte) {
        if (m_position >= m_end) {
            return Fail("truncated protobuf field");
        }
        if (m_position < m_bufferBegin ||
            m_position >= m_bufferBegin + m_bufferSize) {
            m_bufferBegin = m_position;
            m_bufferSize = static_cast<size_t>(
                std::min<uint64_t>(m_buffer.size(), m_end - m_position));
            if (!ReadAt(*m_stream, m_bufferBegin, m_buffer.data(),
                        m_bufferSize)) {
                return Fail("cannot read protobuf bytes");
            }
        }
        *byte = m_buffer[static_cast<size_t>(m_position - m_bufferBegin)];
        ++m_position;
        return true;
    }

    bool Skip(uint64_t byteCount) {
        if (byteCount > m_end - m_position) {
            return Fail("protobuf field skip is out of bounds");
        }
        m_position += byteCount;
        return true;
    }

    bool Fail(const char* message) {
        if (m_error) *m_error = message;
        return false;
    }

    std::ifstream* m_stream = nullptr;
    uint64_t m_position = 0;
    uint64_t m_end = 0;
    std::string* m_error = nullptr;
    std::array<uint8_t, 4096> m_buffer{};
    uint64_t m_bufferBegin = std::numeric_limits<uint64_t>::max();
    size_t m_bufferSize = 0;
};

bool ExpectWire(uint8_t actual,
                uint8_t expected,
                std::string* error,
                const char* fieldName) {
    if (actual == expected) return true;
    if (error) *error = std::string("ONNX ") + fieldName +
                        " uses the wrong protobuf wire type";
    return false;
}

bool OpenChild(ProtoReader* parent,
               uint64_t* begin,
               uint64_t* end,
               ProtoReader* child) {
    if (!parent || !begin || !end || !child ||
        !parent->ReadLengthRange(begin, end)) {
        return false;
    }
    *child = ProtoReader(parent->Stream(), *begin, *end, parent->Error());
    return true;
}

uint32_t ONNXElementByteWidth(uint32_t type) {
    switch (type) {
        case 1: return 4;   // FLOAT
        case 2: return 1;   // UINT8
        case 3: return 1;   // INT8
        case 4: return 2;   // UINT16
        case 5: return 2;   // INT16
        case 6: return 4;   // INT32
        case 7: return 8;   // INT64
        case 9: return 1;   // BOOL
        case 10: return 2;  // FLOAT16
        case 11: return 8;  // DOUBLE
        case 12: return 4;  // UINT32
        case 13: return 8;  // UINT64
        case 14: return 8;  // COMPLEX64
        case 15: return 16; // COMPLEX128
        case 16: return 2;  // BFLOAT16
        case 17:            // FLOAT8E4M3FN
        case 18:            // FLOAT8E4M3FNUZ
        case 19:            // FLOAT8E5M2
        case 20:            // FLOAT8E5M2FNUZ
        case 21:            // UINT4
        case 22:            // INT4
        case 23:            // FLOAT4E2M1
            return 1;
        default:
            return 0;
    }
}

const char* ONNXElementTypeName(uint32_t type) {
    switch (type) {
        case 0: return "undefined";
        case 1: return "float32";
        case 2: return "uint8";
        case 3: return "int8";
        case 4: return "uint16";
        case 5: return "int16";
        case 6: return "int32";
        case 7: return "int64";
        case 8: return "string";
        case 9: return "bool";
        case 10: return "float16";
        case 11: return "float64";
        case 12: return "uint32";
        case 13: return "uint64";
        case 14: return "complex64";
        case 15: return "complex128";
        case 16: return "bfloat16";
        case 17: return "float8e4m3fn";
        case 18: return "float8e4m3fnuz";
        case 19: return "float8e5m2";
        case 20: return "float8e5m2fnuz";
        case 21: return "uint4";
        case 22: return "int4";
        case 23: return "float4e2m1";
        default: return "unknown";
    }
}

bool ParsePackedVarints(ProtoReader* reader,
                        std::vector<int64_t>* values,
                        uint64_t maximumItems,
                        std::string* error) {
    while (!reader->Empty()) {
        uint64_t value = 0;
        if (!reader->ReadVarint(&value) ||
            value > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) ||
            values->size() >= maximumItems) {
            if (error && error->empty()) {
                *error = "ONNX packed integer field exceeds safety limits";
            }
            return false;
        }
        values->push_back(static_cast<int64_t>(value));
    }
    return true;
}

bool ParseDimension(ProtoReader* reader,
                    int64_t* dimension,
                    std::string* parameter,
                    std::string* error) {
    bool hasValue = false;
    bool hasParameter = false;
    while (!reader->Empty()) {
        uint32_t field = 0;
        uint8_t wire = 0;
        if (!reader->ReadTag(&field, &wire)) return false;
        if (field == 1) {
            if (!ExpectWire(wire, 0, error, "shape dimension") ||
                hasValue || hasParameter) {
                if (error && error->empty()) {
                    *error = "ONNX shape dimension has multiple alternatives";
                }
                return false;
            }
            uint64_t value = 0;
            if (!reader->ReadVarint(&value) ||
                value >
                    static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
                if (error) *error = "ONNX shape dimension is invalid";
                return false;
            }
            *dimension = static_cast<int64_t>(value);
            hasValue = true;
        } else if (field == 2) {
            if (!ExpectWire(wire, 2, error, "shape parameter") ||
                hasValue || hasParameter || !reader->ReadString(parameter)) {
                if (error && error->empty()) {
                    *error = "ONNX shape parameter is invalid";
                }
                return false;
            }
            *dimension = -1;
            hasParameter = true;
        } else if (!reader->SkipField(wire)) {
            return false;
        }
    }
    if (!hasValue && !hasParameter) {
        *dimension = -1;
    }
    return true;
}

bool ParseTensorShape(ProtoReader* reader,
                      NeuralTensorMetadata* tensor,
                      std::string* error) {
    while (!reader->Empty()) {
        uint32_t field = 0;
        uint8_t wire = 0;
        if (!reader->ReadTag(&field, &wire)) return false;
        if (field == 1) {
            if (!ExpectWire(wire, 2, error, "shape dimension") ||
                tensor->shape.size() >= kMaxTensorRank) {
                if (error && error->empty()) {
                    *error = "ONNX tensor rank exceeds safety limit";
                }
                return false;
            }
            uint64_t begin = 0;
            uint64_t end = 0;
            ProtoReader child(nullptr, 0, 0, nullptr);
            if (!OpenChild(reader, &begin, &end, &child)) return false;
            int64_t dimension = -1;
            std::string parameter;
            if (!ParseDimension(&child, &dimension, &parameter, error)) {
                return false;
            }
            tensor->shape.push_back(dimension);
            tensor->dimensionParameters.push_back(std::move(parameter));
        } else if (!reader->SkipField(wire)) {
            return false;
        }
    }
    return true;
}

bool ParseTensorType(ProtoReader* reader,
                     NeuralTensorMetadata* tensor,
                     std::string* error) {
    while (!reader->Empty()) {
        uint32_t field = 0;
        uint8_t wire = 0;
        if (!reader->ReadTag(&field, &wire)) return false;
        if (field == 1) {
            if (!ExpectWire(wire, 0, error, "tensor element type")) {
                return false;
            }
            uint64_t type = 0;
            if (!reader->ReadVarint(&type) ||
                type > std::numeric_limits<uint32_t>::max()) {
                if (error) *error = "ONNX tensor element type is invalid";
                return false;
            }
            tensor->elementType = static_cast<uint32_t>(type);
            tensor->elementTypeName = ONNXElementTypeName(tensor->elementType);
        } else if (field == 2) {
            if (!ExpectWire(wire, 2, error, "tensor shape")) return false;
            uint64_t begin = 0;
            uint64_t end = 0;
            ProtoReader child(nullptr, 0, 0, nullptr);
            if (!OpenChild(reader, &begin, &end, &child) ||
                !ParseTensorShape(&child, tensor, error)) {
                return false;
            }
        } else if (!reader->SkipField(wire)) {
            return false;
        }
    }
    return true;
}

bool ParseType(ProtoReader* reader,
               NeuralTensorMetadata* tensor,
               std::string* error) {
    bool foundTensor = false;
    while (!reader->Empty()) {
        uint32_t field = 0;
        uint8_t wire = 0;
        if (!reader->ReadTag(&field, &wire)) return false;
        if (field == 1) {
            if (!ExpectWire(wire, 2, error, "tensor type") || foundTensor) {
                if (error && error->empty()) {
                    *error = "ONNX value has duplicate tensor types";
                }
                return false;
            }
            uint64_t begin = 0;
            uint64_t end = 0;
            ProtoReader child(nullptr, 0, 0, nullptr);
            if (!OpenChild(reader, &begin, &end, &child) ||
                !ParseTensorType(&child, tensor, error)) {
                return false;
            }
            foundTensor = true;
        } else if (!reader->SkipField(wire)) {
            return false;
        }
    }
    return foundTensor;
}

bool ComputeShapeElements(NeuralTensorMetadata* tensor,
                          bool allowDynamic,
                          std::string* error) {
    uint64_t count = 1;
    bool empty = false;
    bool dynamic = false;
    for (int64_t dimension : tensor->shape) {
        if (dimension < 0) {
            dynamic = true;
            continue;
        }
        empty = empty || dimension == 0;
        if (!CheckedMultiply(count, static_cast<uint64_t>(dimension), &count) ||
            count > kMaxTensorElements) {
            if (error) *error = "ONNX tensor shape exceeds safety limit";
            return false;
        }
    }
    if (dynamic && !allowDynamic) {
        if (error) *error = "ONNX initializer has a dynamic dimension";
        return false;
    }
    tensor->elementCount = dynamic ? 0 : (empty ? 0 : count);
    return true;
}

bool ParseValueInfo(ProtoReader* reader,
                    bool input,
                    NeuralTensorMetadata* tensor,
                    std::string* error) {
    bool hasType = false;
    while (!reader->Empty()) {
        uint32_t field = 0;
        uint8_t wire = 0;
        if (!reader->ReadTag(&field, &wire)) return false;
        if (field == 1) {
            if (!ExpectWire(wire, 2, error, "value name") ||
                !reader->ReadString(&tensor->name)) {
                return false;
            }
        } else if (field == 2) {
            if (!ExpectWire(wire, 2, error, "value type")) return false;
            uint64_t begin = 0;
            uint64_t end = 0;
            ProtoReader child(nullptr, 0, 0, nullptr);
            if (!OpenChild(reader, &begin, &end, &child) ||
                !ParseType(&child, tensor, error)) {
                return false;
            }
            hasType = true;
        } else if (!reader->SkipField(wire)) {
            return false;
        }
    }
    if (tensor->name.empty() || !hasType || tensor->elementType == 0 ||
        !ComputeShapeElements(tensor, true, error)) {
        if (error && error->empty()) {
            *error = "ONNX graph value lacks a typed name";
        }
        return false;
    }
    tensor->graphInput = input;
    tensor->graphOutput = !input;
    return true;
}

bool ParseTensor(ProtoReader* reader,
                 NeuralTensorMetadata* tensor,
                 std::string* error) {
    uint64_t rawBytes = 0;
    bool hasRawData = false;
    bool hasInlineTypedData = false;
    bool hasExternalData = false;
    std::vector<int64_t> dimensions;
    while (!reader->Empty()) {
        uint32_t field = 0;
        uint8_t wire = 0;
        if (!reader->ReadTag(&field, &wire)) return false;
        if (field == 1) {
            if (wire == 0) {
                uint64_t value = 0;
                if (!reader->ReadVarint(&value) ||
                    value > static_cast<uint64_t>(
                                std::numeric_limits<int64_t>::max()) ||
                    dimensions.size() >= kMaxTensorRank) {
                    if (error) *error = "ONNX tensor dimension is invalid";
                    return false;
                }
                dimensions.push_back(static_cast<int64_t>(value));
            } else if (wire == 2) {
                uint64_t begin = 0;
                uint64_t end = 0;
                ProtoReader child(nullptr, 0, 0, nullptr);
                if (!OpenChild(reader, &begin, &end, &child) ||
                    !ParsePackedVarints(&child, &dimensions, kMaxTensorRank,
                                        error)) {
                    return false;
                }
            } else {
                return ExpectWire(wire, 0, error, "initializer dimensions");
            }
        } else if (field == 2) {
            if (!ExpectWire(wire, 0, error, "initializer element type")) {
                return false;
            }
            uint64_t value = 0;
            if (!reader->ReadVarint(&value) ||
                value > std::numeric_limits<uint32_t>::max()) {
                if (error) *error = "ONNX initializer element type is invalid";
                return false;
            }
            tensor->elementType = static_cast<uint32_t>(value);
            tensor->elementTypeName = ONNXElementTypeName(tensor->elementType);
        } else if (field == 8) {
            if (!ExpectWire(wire, 2, error, "initializer name") ||
                !reader->ReadString(&tensor->name)) {
                return false;
            }
        } else if (field == 9) {
            if (!ExpectWire(wire, 2, error, "initializer raw data") ||
                hasRawData) {
                if (error && error->empty()) {
                    *error = "ONNX initializer has duplicate raw data";
                }
                return false;
            }
            uint64_t begin = 0;
            uint64_t end = 0;
            if (!reader->ReadLengthRange(&begin, &end)) return false;
            rawBytes = end - begin;
            hasRawData = true;
        } else if (field == 13) {
            if (!ExpectWire(wire, 2, error, "initializer external data")) {
                return false;
            }
            uint64_t begin = 0;
            uint64_t end = 0;
            if (!reader->ReadLengthRange(&begin, &end)) return false;
            hasExternalData = true;
        } else if (field == 14) {
            if (!ExpectWire(wire, 0, error, "initializer data location")) {
                return false;
            }
            uint64_t value = 0;
            if (!reader->ReadVarint(&value)) return false;
            hasExternalData = hasExternalData || value == 1;
        } else if (field == 4 || field == 5 || field == 6 || field == 7 ||
                   field == 10 || field == 11) {
            // Typed TensorProto payloads are metadata-only here. Their wire
            // representation is still bounded by the enclosing message.
            hasInlineTypedData = true;
            if (!reader->SkipField(wire)) return false;
        } else if (!reader->SkipField(wire)) {
            return false;
        }
    }
    tensor->shape = std::move(dimensions);
    tensor->dimensionParameters.resize(tensor->shape.size());
    tensor->initializer = true;
    tensor->hasExternalData = hasExternalData;
    tensor->encodedDataBytes = rawBytes;
    if (tensor->name.empty() || tensor->elementType == 0 ||
        std::string_view(tensor->elementTypeName) == "unknown" ||
        !ComputeShapeElements(tensor, false, error)) {
        if (error && error->empty()) {
            *error = "ONNX initializer lacks safe typed metadata";
        }
        return false;
    }
    if (hasRawData) {
        const uint32_t byteWidth = ONNXElementByteWidth(tensor->elementType);
        uint64_t expectedBytes = 0;
        if (byteWidth == 0 ||
            !CheckedMultiply(tensor->elementCount, byteWidth, &expectedBytes) ||
            expectedBytes != rawBytes) {
            if (error) {
                *error =
                    "ONNX initializer raw byte count does not match its shape";
            }
            return false;
        }
    }
    if (hasRawData && hasInlineTypedData) {
        if (error) {
            *error = "ONNX initializer mixes raw and typed tensor payloads";
        }
        return false;
    }
    if (tensor->elementCount != 0 && !hasRawData && !hasInlineTypedData &&
        !hasExternalData) {
        if (error) *error = "ONNX initializer has no tensor payload";
        return false;
    }
    return true;
}

bool ParseNode(ProtoReader* reader,
               std::string* domain,
               std::string* opType,
               std::string* error) {
    while (!reader->Empty()) {
        uint32_t field = 0;
        uint8_t wire = 0;
        if (!reader->ReadTag(&field, &wire)) return false;
        if (field == 4) {
            if (!ExpectWire(wire, 2, error, "node op_type") ||
                !reader->ReadString(opType)) {
                return false;
            }
        } else if (field == 7) {
            if (!ExpectWire(wire, 2, error, "node domain") ||
                !reader->ReadString(domain)) {
                return false;
            }
        } else if (!reader->SkipField(wire)) {
            return false;
        }
    }
    if (opType->empty()) {
        if (error) *error = "ONNX node has no op_type";
        return false;
    }
    return true;
}

bool ParseOpset(ProtoReader* reader,
                NeuralOpsetMetadata* opset,
                std::string* error) {
    bool hasVersion = false;
    while (!reader->Empty()) {
        uint32_t field = 0;
        uint8_t wire = 0;
        if (!reader->ReadTag(&field, &wire)) return false;
        if (field == 1) {
            if (!ExpectWire(wire, 2, error, "opset domain") ||
                !reader->ReadString(&opset->domain)) {
                return false;
            }
        } else if (field == 2) {
            if (!ExpectWire(wire, 0, error, "opset version") ||
                !reader->ReadVarint(&opset->version)) {
                return false;
            }
            hasVersion = true;
        } else if (!reader->SkipField(wire)) {
            return false;
        }
    }
    if (!hasVersion) {
        if (error) *error = "ONNX opset import has no version";
        return false;
    }
    return true;
}

bool ParseGraph(ProtoReader* reader,
                NeuralModelAssetPlan* plan,
                std::string* error) {
    std::map<std::pair<std::string, std::string>, uint64_t> histogram;
    std::unordered_set<std::string> initializerNames;
    std::unordered_set<std::string> inputNames;
    std::unordered_set<std::string> outputNames;
    while (!reader->Empty()) {
        uint32_t field = 0;
        uint8_t wire = 0;
        if (!reader->ReadTag(&field, &wire)) return false;
        if (field == 1) {
            if (!ExpectWire(wire, 2, error, "graph node") ||
                plan->graphNodeCount >= kMaxGraphNodes) {
                if (error && error->empty()) {
                    *error = "ONNX graph node count exceeds safety limit";
                }
                return false;
            }
            uint64_t begin = 0;
            uint64_t end = 0;
            ProtoReader child(nullptr, 0, 0, nullptr);
            std::string domain;
            std::string opType;
            if (!OpenChild(reader, &begin, &end, &child) ||
                !ParseNode(&child, &domain, &opType, error)) {
                return false;
            }
            ++histogram[{domain, opType}];
            ++plan->graphNodeCount;
        } else if (field == 2) {
            if (!ExpectWire(wire, 2, error, "graph name") ||
                !reader->ReadString(&plan->graphName)) {
                return false;
            }
        } else if (field == 5) {
            if (!ExpectWire(wire, 2, error, "graph initializer") ||
                plan->tensors.size() >= kMaxGraphTensors) {
                if (error && error->empty()) {
                    *error = "ONNX graph tensor count exceeds safety limit";
                }
                return false;
            }
            uint64_t begin = 0;
            uint64_t end = 0;
            ProtoReader child(nullptr, 0, 0, nullptr);
            NeuralTensorMetadata tensor;
            if (!OpenChild(reader, &begin, &end, &child) ||
                !ParseTensor(&child, &tensor, error) ||
                !initializerNames.insert(tensor.name).second) {
                if (error && error->empty()) {
                    *error = "duplicate ONNX initializer name rejected";
                }
                return false;
            }
            plan->usesExternalTensorData =
                plan->usesExternalTensorData || tensor.hasExternalData;
            plan->tensors.push_back(std::move(tensor));
            ++plan->graphInitializerCount;
        } else if (field == 11 || field == 12) {
            if (!ExpectWire(wire, 2, error, "graph input/output") ||
                plan->tensors.size() >= kMaxGraphTensors) {
                if (error && error->empty()) {
                    *error = "ONNX graph tensor count exceeds safety limit";
                }
                return false;
            }
            uint64_t begin = 0;
            uint64_t end = 0;
            ProtoReader child(nullptr, 0, 0, nullptr);
            NeuralTensorMetadata tensor;
            const bool input = field == 11;
            auto& names = input ? inputNames : outputNames;
            if (!OpenChild(reader, &begin, &end, &child) ||
                !ParseValueInfo(&child, input, &tensor, error) ||
                !names.insert(tensor.name).second) {
                if (error && error->empty()) {
                    *error = "duplicate ONNX graph input/output name rejected";
                }
                return false;
            }
            plan->tensors.push_back(std::move(tensor));
        } else if (!reader->SkipField(wire)) {
            return false;
        }
    }
    if (plan->graphNodeCount == 0 || inputNames.empty() || outputNames.empty()) {
        if (error) *error = "ONNX graph has no executable node/input/output shape";
        return false;
    }
    plan->operators.reserve(histogram.size());
    for (const auto& [key, count] : histogram) {
        plan->operators.push_back({key.first, key.second, count});
    }
    return true;
}

bool ParseModel(ProtoReader* reader,
                NeuralModelAssetPlan* plan,
                std::string* error) {
    bool hasIRVersion = false;
    bool hasGraph = false;
    std::set<std::string> opsetDomains;
    while (!reader->Empty()) {
        uint32_t field = 0;
        uint8_t wire = 0;
        if (!reader->ReadTag(&field, &wire)) return false;
        if (field == 1) {
            if (!ExpectWire(wire, 0, error, "IR version") ||
                !reader->ReadVarint(&plan->onnxIRVersion)) {
                return false;
            }
            hasIRVersion = true;
        } else if (field == 2) {
            if (!ExpectWire(wire, 2, error, "producer name") ||
                !reader->ReadString(&plan->producerName)) {
                return false;
            }
        } else if (field == 3) {
            if (!ExpectWire(wire, 2, error, "producer version") ||
                !reader->ReadString(&plan->producerVersion)) {
                return false;
            }
        } else if (field == 7) {
            if (!ExpectWire(wire, 2, error, "graph") || hasGraph) {
                if (error && error->empty()) {
                    *error = "ONNX model has duplicate graph fields";
                }
                return false;
            }
            uint64_t begin = 0;
            uint64_t end = 0;
            ProtoReader child(nullptr, 0, 0, nullptr);
            if (!OpenChild(reader, &begin, &end, &child) ||
                !ParseGraph(&child, plan, error)) {
                return false;
            }
            hasGraph = true;
        } else if (field == 8) {
            if (!ExpectWire(wire, 2, error, "opset import")) return false;
            uint64_t begin = 0;
            uint64_t end = 0;
            ProtoReader child(nullptr, 0, 0, nullptr);
            NeuralOpsetMetadata opset;
            if (!OpenChild(reader, &begin, &end, &child) ||
                !ParseOpset(&child, &opset, error) ||
                !opsetDomains.insert(opset.domain).second) {
                if (error && error->empty()) {
                    *error = "duplicate ONNX opset domain rejected";
                }
                return false;
            }
            plan->opsets.push_back(std::move(opset));
        } else if (!reader->SkipField(wire)) {
            return false;
        }
    }
    if (!hasIRVersion || plan->onnxIRVersion == 0 || !hasGraph ||
        plan->opsets.empty()) {
        if (error) *error = "ONNX model lacks IR, graph or opset metadata";
        return false;
    }
    return true;
}

bool InspectONNX(const std::filesystem::path& asset,
                 NeuralModelAssetRole role,
                 NeuralModelAssetPlan* plan,
                 std::string* error) {
    std::error_code fileError;
    const uint64_t fileBytes = std::filesystem::file_size(asset, fileError);
    if (fileError || fileBytes == 0 || fileBytes > kMaxAssetBytes) {
        if (error) *error = "ONNX file size is outside safety limits";
        return false;
    }
    std::ifstream stream(asset, std::ios::binary);
    if (!stream) {
        if (error) *error = "cannot open ONNX asset";
        return false;
    }
    ProtoReader reader(&stream, 0, fileBytes, error);
    if (!ParseModel(&reader, plan, error) || !reader.Empty()) {
        if (error && error->empty()) {
            *error = "ONNX parser did not consume the complete model";
        }
        return false;
    }

    plan->format = NeuralModelAssetFormat::ONNX;
    plan->pickleContract = RestrictedPickleContract::NotApplicable;
    plan->structureValidated = true;
    plan->tensorMetadataValidated = true;
    plan->picklePayloadExecuted = false;
    plan->executionReady = false;
    if (role == NeuralModelAssetRole::RMVPE) {
        plan->architectureLabel =
            "RMVPE ONNX graph (structure and tensor metadata validated)";
        // The role is verified only by a conservative graph signature, never
        // by the filename. RMVPE exports include recurrent and convolutional
        // stages; this still does not establish numerical equivalence.
        bool hasConv = false;
        bool hasRecurrent = false;
        for (const NeuralOperatorSummary& op : plan->operators) {
            hasConv = hasConv || op.opType == "Conv";
            hasRecurrent = hasRecurrent || op.opType == "GRU" ||
                           op.opType == "LSTM";
        }
        plan->roleVerified = hasConv && hasRecurrent;
    } else {
        plan->architectureLabel =
            "ContentVec/HuBERT ONNX graph (structure and tensor metadata "
            "validated)";
        bool hasAttention = false;
        bool hasMatMul = false;
        for (const NeuralOperatorSummary& op : plan->operators) {
            hasAttention = hasAttention || op.opType == "Attention";
            hasMatMul = hasMatMul || op.opType == "MatMul";
        }
        plan->roleVerified = hasAttention || hasMatMul;
    }
    if (plan->usesExternalTensorData) {
        plan->blockers.push_back(
            "ONNX references external tensor data; no external payload is "
            "trusted or bound by this inspection");
    }
    plan->blockers.push_back(
        "The current .auralis package schema has no versioned auxiliary "
        "ContentVec/RMVPE graph section");
    plan->blockers.push_back(
        "ONNX metadata is validated, but BasicX/SP operator lowering and "
        "backend weight binding are not implemented");
    plan->blockers.push_back(
        "Numerical parity against the source model has not been established");
    return true;
}

} // namespace

const char* ToString(NeuralModelAssetRole role) {
    switch (role) {
        case NeuralModelAssetRole::ContentVecHuBERT:
            return "contentvec-hubert";
        case NeuralModelAssetRole::RMVPE:
            return "rmvpe";
    }
    return "unknown";
}

const char* ToString(NeuralModelAssetFormat format) {
    switch (format) {
        case NeuralModelAssetFormat::PyTorchZip:
            return "pytorch-zip";
        case NeuralModelAssetFormat::ONNX:
            return "onnx";
    }
    return "unknown";
}

const char* ToString(RestrictedPickleContract contract) {
    switch (contract) {
        case RestrictedPickleContract::NotApplicable:
            return "not-applicable";
        case RestrictedPickleContract::AcceptedRVCContract:
            return "accepted-rvc-contract";
        case RestrictedPickleContract::SafelyRejected:
            return "safely-rejected";
    }
    return "unknown";
}

bool NeuralModelAssetInspector::Inspect(
    const std::filesystem::path& asset,
    NeuralModelAssetRole role,
    NeuralModelAssetPlan* plan,
    std::string* error) const {
    if (!plan) {
        if (error) *error = "neural model asset plan destination is null";
        return false;
    }
    *plan = {};
    plan->role = role;
    if (error) error->clear();

    std::error_code statusError;
    if (!std::filesystem::is_regular_file(asset, statusError) || statusError) {
        if (error) *error = "neural model asset is not a regular file";
        return false;
    }
    const std::string extension = Lowercase(asset.extension().string());
    if (extension == ".pt" || extension == ".pth") {
        return InspectPyTorchZip(asset, role, plan, error);
    }
    if (extension == ".onnx") {
        return InspectONNX(asset, role, plan, error);
    }
    if (error) {
        *error =
            "only PyTorch ZIP .pt/.pth and protobuf .onnx assets are inspected";
    }
    return false;
}

} // namespace auralis
