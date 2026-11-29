#include "AuralisPackage.h"

#include "RVCRetrievalIndex.h"
#include "nlohmann/json.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <limits>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace auralis {
namespace {

struct MaterializedTensor {
    const RVCTensorDescriptor* descriptor = nullptr;
    std::string file;
    std::string outputDType;
    uint64_t elementCount = 0;
    uint64_t byteCount = 0;
};

std::string Escape(const std::string& value) {
    std::ostringstream out;
    for (unsigned char ch : value) {
        switch (ch) {
            case '"': out << "\\\""; break;
            case '\\': out << "\\\\"; break;
            case '\b': out << "\\b"; break;
            case '\f': out << "\\f"; break;
            case '\n': out << "\\n"; break;
            case '\r': out << "\\r"; break;
            case '\t': out << "\\t"; break;
            default:
                if (ch < 0x20) {
                    out << "\\u" << std::hex << std::setw(4) << std::setfill('0')
                        << static_cast<unsigned>(ch) << std::dec;
                } else {
                    out << ch;
                }
        }
    }
    return out.str();
}

std::string ReadText(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) return {};
    return {std::istreambuf_iterator<char>(stream),
            std::istreambuf_iterator<char>()};
}

bool CheckedMultiply(uint64_t a, uint64_t b, uint64_t* result) {
    if (!result || (a != 0 && b > std::numeric_limits<uint64_t>::max() / a)) {
        return false;
    }
    *result = a * b;
    return true;
}

uint32_t ReadU32(const uint8_t* bytes) {
    return static_cast<uint32_t>(bytes[0]) |
           (static_cast<uint32_t>(bytes[1]) << 8) |
           (static_cast<uint32_t>(bytes[2]) << 16) |
           (static_cast<uint32_t>(bytes[3]) << 24);
}

uint16_t FloatToHalf(uint32_t bits) {
    const uint32_t sign = (bits >> 16) & 0x8000u;
    const uint32_t exponent = (bits >> 23) & 0xffu;
    const uint32_t mantissa = bits & 0x7fffffu;

    if (exponent == 0xffu) {
        if (mantissa == 0) return static_cast<uint16_t>(sign | 0x7c00u);
        uint16_t payload = static_cast<uint16_t>(mantissa >> 13);
        if (payload == 0) payload = 1;
        return static_cast<uint16_t>(sign | 0x7c00u | payload);
    }

    int32_t halfExponent = static_cast<int32_t>(exponent) - 127 + 15;
    if (halfExponent >= 31) return static_cast<uint16_t>(sign | 0x7c00u);
    if (halfExponent <= 0) {
        if (halfExponent < -10) return static_cast<uint16_t>(sign);
        uint32_t subnormal = mantissa | 0x800000u;
        const uint32_t shift = static_cast<uint32_t>(14 - halfExponent);
        uint32_t rounded = subnormal >> shift;
        const uint32_t remainderMask = (1u << shift) - 1u;
        const uint32_t remainder = subnormal & remainderMask;
        const uint32_t halfway = 1u << (shift - 1u);
        if (remainder > halfway || (remainder == halfway && (rounded & 1u))) {
            ++rounded;
        }
        return static_cast<uint16_t>(sign | rounded);
    }

    uint32_t roundedMantissa = mantissa >> 13;
    const uint32_t remainder = mantissa & 0x1fffu;
    if (remainder > 0x1000u ||
        (remainder == 0x1000u && (roundedMantissa & 1u))) {
        ++roundedMantissa;
        if (roundedMantissa == 0x400u) {
            roundedMantissa = 0;
            ++halfExponent;
            if (halfExponent >= 31) {
                return static_cast<uint16_t>(sign | 0x7c00u);
            }
        }
    }
    return static_cast<uint16_t>(
        sign | (static_cast<uint32_t>(halfExponent) << 10) | roundedMantissa);
}

bool WriteBytes(const std::filesystem::path& path,
                const std::vector<uint8_t>& bytes,
                std::string* error) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream ||
        (!bytes.empty() &&
         !stream.write(reinterpret_cast<const char*>(bytes.data()),
                       static_cast<std::streamsize>(bytes.size())))) {
        if (error) *error = "cannot write package payload: " + path.filename().string();
        return false;
    }
    stream.flush();
    stream.close();
    if (!stream) {
        if (error) *error = "cannot finalize package payload: " + path.filename().string();
        return false;
    }
    return true;
}

bool FinishTextFile(std::ofstream* stream,
                    const char* description,
                    std::string* error) {
    if (!stream) return false;
    stream->flush();
    stream->close();
    if (*stream) return true;
    if (error) *error = std::string("cannot finalize ") + description;
    return false;
}

bool ValidIndex(const std::filesystem::path& path,
                uint32_t expectedDimensions,
                std::string* error) {
    RVCRetrievalIndex index;
    return index.Load(path, expectedDimensions, error);
}

uint64_t TensorElementCount(const RVCTensorDescriptor& tensor) {
    uint64_t count = 1;
    for (uint64_t dimension : tensor.shape) {
        if (dimension == 0 || !CheckedMultiply(count, dimension, &count)) return 0;
    }
    return count;
}

std::string NormalizedDType(const RVCTensorDescriptor& tensor) {
    switch (tensor.dtype) {
        case RVCTensorDType::Float16:
        case RVCTensorDType::Float32:
            return "float16";
        case RVCTensorDType::Int32:
            return "int32";
        case RVCTensorDType::Int64:
            return "int64";
    }
    return "unknown";
}

uint32_t NormalizedByteWidth(const RVCTensorDescriptor& tensor) {
    return tensor.dtype == RVCTensorDType::Float16 ||
                   tensor.dtype == RVCTensorDType::Float32
               ? 2u
               : ByteWidth(tensor.dtype);
}

const char* FileExtension(const RVCTensorDescriptor& tensor) {
    switch (tensor.dtype) {
        case RVCTensorDType::Float16:
        case RVCTensorDType::Float32:
            return ".f16bin";
        case RVCTensorDType::Int32:
            return ".i32bin";
        case RVCTensorDType::Int64:
            return ".i64bin";
    }
    return ".bin";
}

bool Materialize(const RVCTensorDescriptor& tensor,
                 const std::vector<uint8_t>& storage,
                 std::vector<uint8_t>* output,
                 std::string* error) {
    if (!output) return false;
    uint64_t expectedStorageBytes = 0;
    if (!CheckedMultiply(tensor.storageElementCount, ByteWidth(tensor.dtype),
                         &expectedStorageBytes) ||
        expectedStorageBytes != storage.size()) {
        if (error) *error = "raw storage size mismatch while materializing " + tensor.name;
        return false;
    }

    const uint64_t elementCount = TensorElementCount(tensor);
    uint64_t outputBytes = 0;
    if (!CheckedMultiply(elementCount, NormalizedByteWidth(tensor), &outputBytes) ||
        outputBytes > std::numeric_limits<size_t>::max()) {
        if (error) *error = "materialized tensor size overflow: " + tensor.name;
        return false;
    }
    output->resize(static_cast<size_t>(outputBytes));
    if (elementCount == 0) return true;

    const uint32_t sourceWidth = ByteWidth(tensor.dtype);
    const uint32_t targetWidth = NormalizedByteWidth(tensor);
    for (uint64_t flat = 0; flat < elementCount; ++flat) {
        uint64_t remaining = flat;
        uint64_t sourceIndex = tensor.storageOffset;
        for (size_t dimension = tensor.shape.size(); dimension > 0; --dimension) {
            const size_t index = dimension - 1;
            const uint64_t coordinate = remaining % tensor.shape[index];
            remaining /= tensor.shape[index];
            sourceIndex += coordinate * tensor.stride[index];
        }
        if (sourceIndex >= tensor.storageElementCount) {
            if (error) *error = "tensor stride escaped storage during materialization";
            return false;
        }
        const uint8_t* source =
            storage.data() + static_cast<size_t>(sourceIndex * sourceWidth);
        uint8_t* target = output->data() + static_cast<size_t>(flat * targetWidth);
        if (tensor.dtype == RVCTensorDType::Float32) {
            const uint16_t half = FloatToHalf(ReadU32(source));
            target[0] = static_cast<uint8_t>(half & 0xffu);
            target[1] = static_cast<uint8_t>(half >> 8);
        } else {
            std::memcpy(target, source, targetWidth);
        }
    }
    return true;
}

void WriteUIntArray(std::ostream& stream, const std::vector<uint64_t>& values) {
    stream << "[";
    for (size_t i = 0; i < values.size(); ++i) {
        if (i != 0) stream << ", ";
        stream << values[i];
    }
    stream << "]";
}

void WriteConfigValue(std::ostream& stream, const RVCConfigValue& value) {
    switch (value.kind) {
        case RVCConfigValue::Kind::Integer:
            stream << value.integer;
            break;
        case RVCConfigValue::Kind::Boolean:
            stream << (value.boolean ? "true" : "false");
            break;
        case RVCConfigValue::Kind::String:
            stream << "\"" << Escape(value.string) << "\"";
            break;
        case RVCConfigValue::Kind::List:
            stream << "[";
            for (size_t i = 0; i < value.list.size(); ++i) {
                if (i != 0) stream << ", ";
                WriteConfigValue(stream, value.list[i]);
            }
            stream << "]";
            break;
    }
}

void WriteConfig(std::ostream& stream, const std::vector<RVCConfigValue>& config) {
    stream << "[";
    for (size_t i = 0; i < config.size(); ++i) {
        if (i != 0) stream << ", ";
        WriteConfigValue(stream, config[i]);
    }
    stream << "]";
}

uint32_t SampleRateHz(const std::string& sampleRate) {
    if (sampleRate == "32k") return 32000;
    if (sampleRate == "40k") return 40000;
    if (sampleRate == "48k") return 48000;
    return 0;
}

int64_t FileModificationTick(const std::filesystem::path& path,
                             std::error_code* error) {
    const auto value = std::filesystem::last_write_time(path, *error);
    return *error ? 0 : static_cast<int64_t>(value.time_since_epoch().count());
}

bool IsReusablePackage(const std::filesystem::path& destination,
                       const std::filesystem::path& checkpoint,
                       const std::filesystem::path& optionalIndex,
                       const RVCModelInfo& info) {
    if (!std::filesystem::is_directory(destination) ||
        !std::filesystem::is_regular_file(destination / "manifest.json") ||
        !std::filesystem::is_regular_file(destination / "graph.json") ||
        !std::filesystem::is_regular_file(destination / "tensors.json") ||
        !std::filesystem::is_regular_file(destination / "source-scan.json") ||
        !std::filesystem::is_directory(destination / "weights")) {
        return false;
    }

    std::error_code ec;
    const uint64_t checkpointBytes = std::filesystem::file_size(checkpoint, ec);
    if (ec) return false;
    const int64_t checkpointTick = FileModificationTick(checkpoint, &ec);
    if (ec) return false;
    uint64_t indexBytes = 0;
    int64_t indexTick = 0;
    if (!optionalIndex.empty()) {
        indexBytes = std::filesystem::file_size(optionalIndex, ec);
        if (ec) return false;
        indexTick = FileModificationTick(optionalIndex, &ec);
        if (ec || !std::filesystem::is_regular_file(
                       destination / "retrieval.index")) {
            return false;
        }
    } else if (std::filesystem::exists(destination / "retrieval.index")) {
        return false;
    }

    const std::string manifest = ReadText(destination / "manifest.json");
    const auto containsNumber = [&](const char* key, auto value) {
        std::ostringstream expected;
        expected << "\"" << key << "\": " << value;
        return manifest.find(expected.str()) != std::string::npos;
    };
    if (manifest.find("\"schema\": \"stellaria.auralis.model.v2\"") ==
            std::string::npos ||
        manifest.find("\"name\": \"" + Escape(info.name) + "\"") ==
            std::string::npos ||
        manifest.find("\"rvcVersion\": \"" + info.version + "\"") ==
            std::string::npos ||
        manifest.find("\"sampleRate\": \"" + info.sampleRate + "\"") ==
            std::string::npos ||
        !containsNumber("contentDimensions", info.contentDimensions) ||
        !containsNumber("tensorCount", info.tensors.size()) ||
        !containsNumber("sourceCheckpointBytes", checkpointBytes) ||
        !containsNumber("sourceCheckpointModificationTick", checkpointTick) ||
        !containsNumber("sourceIndexBytes", indexBytes) ||
        !containsNumber("sourceIndexModificationTick", indexTick)) {
        return false;
    }

    size_t weightCount = 0;
    for (const auto& entry :
         std::filesystem::directory_iterator(destination / "weights", ec)) {
        if (ec) return false;
        if (entry.is_regular_file()) ++weightCount;
    }
    return !ec && weightCount == info.tensors.size();
}

} // namespace

bool AuralisPackageCompiler::Compile(const std::filesystem::path& checkpoint,
                                     const std::filesystem::path& optionalIndex,
                                     const std::filesystem::path& destination,
                                     RVCModelInfo* modelInfo,
                                     std::string* error) {
    SafeRVCImporter importer;
    RVCModelInfo info;
    if (!importer.Inspect(checkpoint, &info, error)) return false;
    if (!optionalIndex.empty() &&
        (!std::filesystem::is_regular_file(optionalIndex) ||
         !ValidIndex(optionalIndex, info.contentDimensions, error))) {
        if (error && error->empty()) {
            *error = "unknown or malformed FAISS .index rejected";
        }
        return false;
    }
    info.hasRetrievalIndex = !optionalIndex.empty();

    std::error_code ec;
    if (destination.extension() != ".auralis") {
        if (error) *error = "package destination must use the .auralis extension";
        return false;
    }
    bool replaceExisting = false;
    if (std::filesystem::exists(destination)) {
        AuralisPackageIndex cachedPackage;
        std::string cacheValidationError;
        if (IsReusablePackage(
                destination, checkpoint, optionalIndex, info) &&
            AuralisPackageReader{}.Open(
                destination, &cachedPackage, &cacheValidationError)) {
            if (modelInfo) *modelInfo = info;
            return true;
        }
        replaceExisting = true;
    }
    const std::filesystem::path packageDestination = replaceExisting
        ? destination.parent_path() /
              (destination.stem().string() + ".rebuild.auralis")
        : destination;
    if (replaceExisting) {
        // This path is compiler-owned and contains only an interrupted rebuild.
        std::filesystem::remove_all(packageDestination, ec);
        ec.clear();
    }
    std::filesystem::create_directories(packageDestination / "weights", ec);
    if (ec) {
        if (error) *error = "cannot create .auralis package";
        return false;
    }
    const auto cleanup = [&]() {
        std::filesystem::remove_all(packageDestination, ec);
    };

    std::unordered_map<std::string, const ZipEntry*> storageEntries;
    for (const ZipEntry& entry : importer.Archive().Entries()) {
        const size_t marker = entry.name.rfind("/data/");
        if (marker == std::string::npos || entry.name.empty() ||
            entry.name.back() == '/') {
            continue;
        }
        storageEntries.emplace(entry.name.substr(marker + 6), &entry);
    }

    std::vector<MaterializedTensor> materialized;
    materialized.reserve(info.tensors.size());
    uint64_t materializedBytes = 0;
    for (size_t tensorIndex = 0; tensorIndex < info.tensors.size(); ++tensorIndex) {
        const RVCTensorDescriptor& tensor = info.tensors[tensorIndex];
        const auto found = storageEntries.find(tensor.storageKey);
        if (found == storageEntries.end()) {
            if (error) *error = "tensor storage disappeared during package compilation";
            cleanup();
            return false;
        }
        std::vector<uint8_t> rawStorage;
        std::vector<uint8_t> contiguous;
        if (!importer.Archive().Read(*found->second, &rawStorage, error) ||
            !Materialize(tensor, rawStorage, &contiguous, error)) {
            cleanup();
            return false;
        }

        std::ostringstream fileName;
        fileName << std::setw(4) << std::setfill('0') << tensorIndex
                 << FileExtension(tensor);
        if (!WriteBytes(packageDestination / "weights" / fileName.str(),
                        contiguous, error)) {
            cleanup();
            return false;
        }
        if (contiguous.size() >
            std::numeric_limits<uint64_t>::max() - materializedBytes) {
            if (error) *error = "materialized package byte count overflow";
            cleanup();
            return false;
        }
        materializedBytes += contiguous.size();
        materialized.push_back({
            &tensor,
            std::string("weights/") + fileName.str(),
            NormalizedDType(tensor),
            TensorElementCount(tensor),
            static_cast<uint64_t>(contiguous.size()),
        });
    }

    const ZipEntry* pickle = importer.Archive().FindSuffix("/data.pkl");
    if (!pickle) {
        if (error) *error = "scanned checkpoint lost its pickle metadata entry";
        cleanup();
        return false;
    }
    if (!optionalIndex.empty()) {
        std::filesystem::copy_file(
            optionalIndex,
            packageDestination / "retrieval.index",
            std::filesystem::copy_options::none, ec);
        if (ec) {
            if (error) *error = "cannot copy retrieval index";
            cleanup();
            return false;
        }
    }

    std::ofstream tensors(
        packageDestination / "tensors.json", std::ios::trunc);
    tensors << "{\n"
            << "  \"schema\": \"stellaria.auralis.tensors.v1\",\n"
            << "  \"tensorCount\": " << materialized.size() << ",\n"
            << "  \"tensors\": [\n";
    for (size_t i = 0; i < materialized.size(); ++i) {
        const MaterializedTensor& item = materialized[i];
        const RVCTensorDescriptor& tensor = *item.descriptor;
        tensors << "    {\"id\": " << i
                << ", \"name\": \"" << Escape(tensor.name)
                << "\", \"file\": \"" << item.file
                << "\", \"dtype\": \"" << item.outputDType
                << "\", \"sourceDtype\": \"" << ToString(tensor.dtype)
                << "\", \"sourceStorageKey\": \"" << Escape(tensor.storageKey)
                << "\", \"sourceStorageLocation\": \""
                << Escape(tensor.storageLocation)
                << "\", \"sourceStorageElements\": " << tensor.storageElementCount
                << ", \"sourceOffset\": " << tensor.storageOffset
                << ", \"shape\": ";
        WriteUIntArray(tensors, tensor.shape);
        tensors << ", \"sourceStride\": ";
        WriteUIntArray(tensors, tensor.stride);
        tensors << ", \"requiresGrad\": "
                << (tensor.requiresGrad ? "true" : "false")
                << ", \"elements\": " << item.elementCount
                << ", \"bytes\": " << item.byteCount << "}";
        if (i + 1 != materialized.size()) tensors << ",";
        tensors << "\n";
    }
    tensors << "  ]\n}\n";
    if (!FinishTextFile(&tensors, "package tensor index", error)) {
        cleanup();
        return false;
    }

    // The compiled package never carries the source pickle payload.  This
    // evidence file records what the whitelist VM accepted without leaving a
    // Python serialization stream for a future consumer to execute by mistake.
    std::ofstream scanEvidence(packageDestination / "source-scan.json",
                               std::ios::trunc);
    scanEvidence << "{\n"
                 << "  \"schema\": \"stellaria.auralis.source-scan.v1\",\n"
                 << "  \"sourceFormat\": \"pytorch-zip-pickle-protocol2\",\n"
                 << "  \"pickleEntry\": \"" << Escape(pickle->name) << "\",\n"
                 << "  \"pickleBytes\": " << pickle->uncompressedSize << ",\n"
                 << "  \"picklePayloadIncluded\": false,\n"
                 << "  \"pythonCallableExecution\": false,\n"
                 << "  \"approvedGlobals\": [";
    for (size_t i = 0; i < info.globals.size(); ++i) {
        if (i != 0) scanEvidence << ", ";
        scanEvidence << "\"" << Escape(info.globals[i]) << "\"";
    }
    scanEvidence << "],\n"
                 << "  \"tensorCount\": " << materialized.size() << "\n"
                 << "}\n";
    if (!FinishTextFile(
            &scanEvidence, "package source-scan evidence", error)) {
        cleanup();
        return false;
    }

    std::ofstream manifest(
        packageDestination / "manifest.json", std::ios::trunc);
    const uint64_t checkpointBytes =
        std::filesystem::file_size(checkpoint, ec);
    if (ec) {
        if (error) *error = "cannot stat source checkpoint";
        cleanup();
        return false;
    }
    const int64_t checkpointTick = FileModificationTick(checkpoint, &ec);
    if (ec) {
        if (error) *error = "cannot read source checkpoint modification time";
        cleanup();
        return false;
    }
    uint64_t indexBytes = 0;
    int64_t indexTick = 0;
    if (!optionalIndex.empty()) {
        indexBytes = std::filesystem::file_size(optionalIndex, ec);
        if (ec) {
            if (error) *error = "cannot stat source retrieval index";
            cleanup();
            return false;
        }
        indexTick = FileModificationTick(optionalIndex, &ec);
        if (ec) {
            if (error) *error =
                "cannot read source retrieval index modification time";
            cleanup();
            return false;
        }
    }
    manifest << "{\n"
             << "  \"schema\": \"stellaria.auralis.model.v2\",\n"
             << "  \"name\": \"" << Escape(info.name) << "\",\n"
             << "  \"sourceFormat\": \"rvc-pth-protocol2-scanned\",\n"
             << "  \"rvcVersion\": \"" << info.version << "\",\n"
             << "  \"sampleRate\": \"" << info.sampleRate << "\",\n"
             << "  \"sampleRateHz\": " << SampleRateHz(info.sampleRate) << ",\n"
             << "  \"contentDimensions\": " << info.contentDimensions << ",\n"
             << "  \"usesF0\": " << (info.usesF0 ? "true" : "false") << ",\n"
             << "  \"weights\": {\"format\": \"typed-contiguous-v1\", "
                "\"floatingPoint\": \"fp16\", \"integers\": \"preserved\", "
                "\"tensorIndex\": \"tensors.json\", \"tensorCount\": "
             << materialized.size() << ", \"bytes\": " << materializedBytes
             << ", \"sourceStorageCount\": " << info.tensorStorageCount << "},\n"
             << "  \"sourceScanEvidence\": \"source-scan.json\",\n"
             << "  \"sourcePickleIncluded\": false,\n"
             << "  \"sourcePickleExecutable\": false,\n"
             << "  \"sourceCheckpointBytes\": " << checkpointBytes << ",\n"
             << "  \"sourceCheckpointModificationTick\": "
             << checkpointTick << ",\n"
             << "  \"sourceIndexBytes\": " << indexBytes << ",\n"
             << "  \"sourceIndexModificationTick\": " << indexTick << ",\n"
             << "  \"hasRetrievalIndex\": "
             << (!optionalIndex.empty() ? "true" : "false") << ",\n"
             << "  \"sp12Asset\": false,\n"
             << "  \"defaultBackend\": \"spx-native-metal-fp16\",\n"
             << "  \"correctnessBackend\": \"mpsgraph.fp16.baseline\",\n"
             << "  \"license\": {\"redistributionConfirmed\": false, "
                "\"source\": \"user-import\"}\n"
             << "}\n";
    if (!FinishTextFile(&manifest, "package manifest", error)) {
        cleanup();
        return false;
    }

    std::ofstream graph(
        packageDestination / "graph.json", std::ios::trunc);
    graph << "{\n"
          << "  \"schema\": \"stellaria.auralis.rvc-graph.v2\",\n"
          << "  \"rvc\": {\"version\": \"" << info.version
          << "\", \"sampleRate\": \"" << info.sampleRate
          << "\", \"sampleRateHz\": " << SampleRateHz(info.sampleRate)
          << ", \"usesF0\": " << (info.usesF0 ? "true" : "false")
          << ", \"contentDimensions\": " << info.contentDimensions
          << ", \"config\": ";
    WriteConfig(graph, info.config);
    graph << "},\n"
          << "  \"contentFrameContract\": {\"sourceRateHz\": 16000, "
             "\"sourceSamples\": 960, \"contentFrames\": 2, "
             "\"appendFrames\": 3, \"retrievalFrames\": 3, "
             "\"interpolatedFrames\": 6},\n"
          << "  \"interfaces\": {\n"
          << "    \"inputs\": [\n"
          << "      {\"name\": \"phone\", \"dtype\": \"float16\", "
             "\"shape\": [1, \"contentFrames\", " << info.contentDimensions << "]},\n"
          << "      {\"name\": \"length\", \"dtype\": \"int64\", \"shape\": [1]},\n"
          << "      {\"name\": \"pitch\", \"dtype\": \"int64\", "
             "\"shape\": [1, \"interpolatedFrames\"], \"required\": "
          << (info.usesF0 ? "true" : "false") << "},\n"
          << "      {\"name\": \"pitchf\", \"dtype\": \"float32\", "
             "\"shape\": [1, \"interpolatedFrames\"], \"required\": "
          << (info.usesF0 ? "true" : "false") << "},\n"
          << "      {\"name\": \"sid\", \"dtype\": \"int64\", \"shape\": [1]}\n"
          << "    ],\n"
          << "    \"outputs\": [{\"name\": \"audio\", \"dtype\": \"float32\", "
             "\"sampleRateHz\": " << SampleRateHz(info.sampleRate) << "}]\n"
          << "  },\n"
          << "  \"pipeline\": [\"contentvec\", \"pitch\", \"retrieval\", "
             "\"rvc-vits-nsf\", \"sola\"],\n"
          << "  \"floatingPrecision\": \"fp16\",\n"
          << "  \"fallback\": \"mpsgraph.fp16.baseline\"\n"
          << "}\n";
    if (!FinishTextFile(&graph, "package graph", error)) {
        cleanup();
        return false;
    }

    if (replaceExisting) {
        const std::filesystem::path backup =
            destination.parent_path() /
            (destination.stem().string() + ".previous.auralis");
        std::filesystem::remove_all(backup, ec);
        ec.clear();
        std::filesystem::rename(destination, backup, ec);
        if (ec) {
            if (error) *error = "cannot stage stale .auralis cache for replacement";
            cleanup();
            return false;
        }
        std::filesystem::rename(packageDestination, destination, ec);
        if (ec) {
            std::error_code restoreError;
            std::filesystem::rename(backup, destination, restoreError);
            if (error) *error = "cannot atomically install rebuilt .auralis cache";
            cleanup();
            return false;
        }
        std::filesystem::remove_all(backup, ec);
    }

    if (modelInfo) *modelInfo = info;
    return true;
}

namespace {

constexpr uint64_t kMaximumManifestBytes = 1024u * 1024u;
constexpr uint64_t kMaximumTensorIndexBytes = 8u * 1024u * 1024u;
constexpr uint64_t kMaximumGraphBytes = 8u * 1024u * 1024u;
constexpr uint64_t kMaximumTensorBytes = 4ull * 1024ull * 1024ull * 1024ull;
constexpr uint64_t kMaximumPackageTensorBytes =
    16ull * 1024ull * 1024ull * 1024ull;
constexpr size_t kMaximumTensorCount = 10000u;
constexpr size_t kMaximumTensorRank = 8u;
constexpr size_t kMaximumConfigDepth = 8u;
constexpr size_t kMaximumConfigItems = 256u;

using Json = nlohmann::json;

bool ReadBoundedText(const std::filesystem::path& path,
                     uint64_t maximumBytes,
                     std::string* text,
                     std::string* error) {
    if (!text) return false;
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    if (ec || std::filesystem::is_symlink(status) ||
        !std::filesystem::is_regular_file(status)) {
        if (error) *error = "package metadata must be a regular non-symlink file";
        return false;
    }
    const uint64_t byteCount = std::filesystem::file_size(path, ec);
    if (ec || byteCount > maximumBytes ||
        byteCount > static_cast<uint64_t>(
                        std::numeric_limits<std::streamsize>::max())) {
        if (error) *error = "package metadata exceeds its safety bound";
        return false;
    }
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        if (error) *error = "cannot open package metadata";
        return false;
    }
    text->resize(static_cast<size_t>(byteCount));
    if (byteCount != 0 &&
        !stream.read(text->data(), static_cast<std::streamsize>(byteCount))) {
        if (error) *error = "cannot read complete package metadata";
        return false;
    }
    return true;
}

bool ParseJsonFile(const std::filesystem::path& path,
                   uint64_t maximumBytes,
                   Json* document,
                   std::string* error) {
    if (!document) return false;
    std::string text;
    if (!ReadBoundedText(path, maximumBytes, &text, error)) return false;
    try {
        *document = Json::parse(text);
    } catch (const Json::exception& exception) {
        if (error) {
            *error = std::string("malformed package JSON rejected: ") +
                     exception.what();
        }
        return false;
    }
    if (!document->is_object()) {
        if (error) *error = "package metadata root must be an object";
        return false;
    }
    return true;
}

bool ParseConfigValue(const Json& source,
                      size_t depth,
                      RVCConfigValue* value,
                      std::string* error) {
    if (!value || depth > kMaximumConfigDepth) {
        if (error) *error = "RVC config nesting exceeds its safety bound";
        return false;
    }
    if (source.is_boolean()) {
        value->kind = RVCConfigValue::Kind::Boolean;
        value->boolean = source.get<bool>();
        return true;
    }
    if (source.is_number_integer()) {
        value->kind = RVCConfigValue::Kind::Integer;
        value->integer = source.get<int64_t>();
        return true;
    }
    if (source.is_string()) {
        value->kind = RVCConfigValue::Kind::String;
        value->string = source.get<std::string>();
        if (value->string.size() > 1024u) {
            if (error) *error = "RVC config string exceeds its safety bound";
            return false;
        }
        return true;
    }
    if (source.is_array() && source.size() <= kMaximumConfigItems) {
        value->kind = RVCConfigValue::Kind::List;
        value->list.reserve(source.size());
        for (const Json& item : source) {
            RVCConfigValue child;
            if (!ParseConfigValue(item, depth + 1u, &child, error)) {
                return false;
            }
            value->list.push_back(std::move(child));
        }
        return true;
    }
    if (error) *error = "unsupported value in RVC config rejected";
    return false;
}

bool ParseDType(std::string_view name, RVCTensorDType* dtype) {
    if (!dtype) return false;
    if (name == "float16") {
        *dtype = RVCTensorDType::Float16;
        return true;
    }
    if (name == "int32") {
        *dtype = RVCTensorDType::Int32;
        return true;
    }
    if (name == "int64") {
        *dtype = RVCTensorDType::Int64;
        return true;
    }
    return false;
}

bool ParseShape(const Json& source,
                std::vector<uint64_t>* shape,
                uint64_t* elementCount,
                std::string* error) {
    if (!shape || !elementCount || !source.is_array() ||
        source.empty() || source.size() > kMaximumTensorRank) {
        if (error) *error = "tensor shape rank is invalid";
        return false;
    }
    shape->clear();
    shape->reserve(source.size());
    uint64_t count = 1;
    for (const Json& dimensionValue : source) {
        if (!dimensionValue.is_number_integer()) {
            if (error) *error = "tensor shape dimension is not an integer";
            return false;
        }
        const int64_t signedDimension = dimensionValue.get<int64_t>();
        if (signedDimension <= 0) {
            if (error) *error = "zero or negative tensor dimension rejected";
            return false;
        }
        const uint64_t dimension = static_cast<uint64_t>(signedDimension);
        if (!CheckedMultiply(count, dimension, &count)) {
            if (error) *error = "tensor element count overflow";
            return false;
        }
        shape->push_back(dimension);
    }
    *elementCount = count;
    return true;
}

bool SafeWeightPath(const std::filesystem::path& relative) {
    if (relative.empty() || relative.is_absolute() ||
        relative != relative.lexically_normal()) {
        return false;
    }
    auto component = relative.begin();
    if (component == relative.end() || *component != "weights") return false;
    ++component;
    if (component == relative.end() || *component == "." ||
        *component == ".." || component->empty()) {
        return false;
    }
    ++component;
    return component == relative.end();
}

bool ResolveWeightFile(const std::filesystem::path& root,
                       const std::filesystem::path& relative,
                       std::filesystem::path* resolved,
                       std::string* error) {
    if (!resolved || !SafeWeightPath(relative)) {
        if (error) *error = "tensor path escaped the package weights directory";
        return false;
    }
    std::error_code ec;
    const std::filesystem::path canonicalRoot =
        std::filesystem::canonical(root, ec);
    if (ec) {
        if (error) *error = "cannot resolve package root";
        return false;
    }
    const auto weightsStatus =
        std::filesystem::symlink_status(root / "weights", ec);
    if (ec || std::filesystem::is_symlink(weightsStatus) ||
        !std::filesystem::is_directory(weightsStatus)) {
        if (error) *error = "package weights must be a non-symlink directory";
        return false;
    }
    const std::filesystem::path candidate = root / relative;
    const auto fileStatus = std::filesystem::symlink_status(candidate, ec);
    if (ec || std::filesystem::is_symlink(fileStatus) ||
        !std::filesystem::is_regular_file(fileStatus)) {
        if (error) *error = "tensor payload must be a regular non-symlink file";
        return false;
    }
    const std::filesystem::path canonicalFile =
        std::filesystem::canonical(candidate, ec);
    if (ec || canonicalFile.parent_path() != canonicalRoot / "weights") {
        if (error) *error = "tensor payload resolved outside package";
        return false;
    }
    *resolved = canonicalFile;
    return true;
}

std::vector<uint64_t> ContiguousStride(
    const std::vector<uint64_t>& shape) {
    std::vector<uint64_t> stride(shape.size(), 1u);
    uint64_t value = 1;
    for (size_t index = shape.size(); index > 0; --index) {
        stride[index - 1u] = value;
        value *= shape[index - 1u];
    }
    return stride;
}

bool ReadBooleanFalse(const Json& document, const char* key) {
    const auto found = document.find(key);
    return found != document.end() && found->is_boolean() &&
           !found->get<bool>();
}

} // namespace

const AuralisPackageTensor* AuralisPackageIndex::FindTensor(
    std::string_view name) const {
    const auto found = std::find_if(
        tensors.begin(), tensors.end(),
        [&](const AuralisPackageTensor& tensor) {
            return tensor.name == name;
        });
    return found == tensors.end() ? nullptr : &*found;
}

bool AuralisPackageReader::Open(const std::filesystem::path& package,
                                AuralisPackageIndex* index,
                                std::string* error) const {
    if (!index || package.extension() != ".auralis") {
        if (error) *error = "package reader requires a .auralis directory";
        return false;
    }
    std::error_code ec;
    const auto rootStatus = std::filesystem::symlink_status(package, ec);
    if (ec || std::filesystem::is_symlink(rootStatus) ||
        !std::filesystem::is_directory(rootStatus)) {
        if (error) *error = ".auralis root must be a non-symlink directory";
        return false;
    }

    Json manifest;
    Json tensorDocument;
    Json graph;
    if (!ParseJsonFile(
            package / "manifest.json", kMaximumManifestBytes,
            &manifest, error) ||
        !ParseJsonFile(
            package / "tensors.json", kMaximumTensorIndexBytes,
            &tensorDocument, error) ||
        !ParseJsonFile(
            package / "graph.json", kMaximumGraphBytes, &graph, error)) {
        return false;
    }

    try {
        if (manifest.at("schema") != "stellaria.auralis.model.v2" ||
            tensorDocument.at("schema") !=
                "stellaria.auralis.tensors.v1" ||
            graph.at("schema") != "stellaria.auralis.rvc-graph.v2" ||
            !ReadBooleanFalse(manifest, "sourcePickleIncluded") ||
            !ReadBooleanFalse(manifest, "sourcePickleExecutable")) {
            if (error) {
                *error =
                    "unknown or executable .auralis package metadata rejected";
            }
            return false;
        }

        const Json& tensors = tensorDocument.at("tensors");
        if (!tensors.is_array() || tensors.empty() ||
            tensors.size() > kMaximumTensorCount ||
            tensorDocument.at("tensorCount").get<uint64_t>() !=
                tensors.size()) {
            if (error) *error = "package tensor count is invalid";
            return false;
        }
        const Json& weights = manifest.at("weights");
        if (!weights.is_object() ||
            weights.at("format") != "typed-contiguous-v1" ||
            weights.at("floatingPoint") != "fp16" ||
            weights.at("integers") != "preserved" ||
            weights.at("tensorCount").get<uint64_t>() != tensors.size()) {
            if (error) *error = "package weight contract is invalid";
            return false;
        }

        AuralisPackageIndex parsed;
        parsed.root = std::filesystem::canonical(package, ec);
        if (ec) {
            if (error) *error = "cannot canonicalize package root";
            return false;
        }
        parsed.model.name = manifest.at("name").get<std::string>();
        parsed.model.version =
            manifest.at("rvcVersion").get<std::string>();
        parsed.model.sampleRate =
            manifest.at("sampleRate").get<std::string>();
        parsed.model.contentDimensions =
            manifest.at("contentDimensions").get<uint32_t>();
        parsed.model.usesF0 = manifest.at("usesF0").get<bool>();
        parsed.model.hasRetrievalIndex =
            manifest.at("hasRetrievalIndex").get<bool>();
        parsed.model.tensorStorageCount =
            weights.at("sourceStorageCount").get<uint32_t>();
        if (parsed.model.name.empty() || parsed.model.name.size() > 1024u ||
            (parsed.model.version != "v1" &&
             parsed.model.version != "v2") ||
            (parsed.model.sampleRate != "32k" &&
             parsed.model.sampleRate != "40k" &&
             parsed.model.sampleRate != "48k") ||
            (parsed.model.contentDimensions != 256u &&
             parsed.model.contentDimensions != 768u)) {
            if (error) *error = "package model identity is unsupported";
            return false;
        }

        const Json& rvc = graph.at("rvc");
        if (!rvc.is_object() ||
            rvc.at("version") != parsed.model.version ||
            rvc.at("sampleRate") != parsed.model.sampleRate ||
            rvc.at("contentDimensions").get<uint32_t>() !=
                parsed.model.contentDimensions ||
            rvc.at("usesF0").get<bool>() != parsed.model.usesF0 ||
            rvc.at("sampleRateHz").get<uint32_t>() !=
                SampleRateHz(parsed.model.sampleRate)) {
            if (error) *error = "manifest and RVC graph disagree";
            return false;
        }
        const Json& config = rvc.at("config");
        if (!config.is_array() || config.empty() ||
            config.size() > kMaximumConfigItems) {
            if (error) *error = "package RVC config is invalid";
            return false;
        }
        parsed.model.config.reserve(config.size());
        for (const Json& configValue : config) {
            RVCConfigValue value;
            if (!ParseConfigValue(configValue, 0u, &value, error)) {
                return false;
            }
            parsed.model.config.push_back(std::move(value));
        }

        std::unordered_set<std::string> names;
        std::set<std::filesystem::path> files;
        parsed.tensors.reserve(tensors.size());
        parsed.model.tensors.reserve(tensors.size());
        for (size_t tensorIndex = 0; tensorIndex < tensors.size();
             ++tensorIndex) {
            const Json& item = tensors.at(tensorIndex);
            if (!item.is_object() ||
                item.at("id").get<uint64_t>() != tensorIndex) {
                if (error) *error = "tensor IDs must be contiguous";
                return false;
            }
            AuralisPackageTensor tensor;
            tensor.id = static_cast<uint32_t>(tensorIndex);
            tensor.name = item.at("name").get<std::string>();
            tensor.relativeFile =
                std::filesystem::path(item.at("file").get<std::string>());
            const std::string dtypeName =
                item.at("dtype").get<std::string>();
            if (tensor.name.empty() || tensor.name.size() > 4096u ||
                !names.insert(tensor.name).second ||
                !files.insert(tensor.relativeFile).second ||
                !ParseDType(dtypeName, &tensor.dtype) ||
                !ParseShape(item.at("shape"), &tensor.shape,
                            &tensor.elementCount, error)) {
                if (error && error->empty()) {
                    *error = "duplicate or malformed tensor entry rejected";
                }
                return false;
            }
            uint64_t expectedBytes = 0;
            if (!CheckedMultiply(
                    tensor.elementCount, ByteWidth(tensor.dtype),
                    &expectedBytes) ||
                expectedBytes > kMaximumTensorBytes ||
                item.at("elements").get<uint64_t>() !=
                    tensor.elementCount ||
                item.at("bytes").get<uint64_t>() != expectedBytes) {
                if (error) *error = "tensor byte contract is invalid";
                return false;
            }
            tensor.byteCount = expectedBytes;
            std::filesystem::path payload;
            if (!ResolveWeightFile(
                    parsed.root, tensor.relativeFile, &payload, error)) {
                return false;
            }
            const uint64_t actualBytes =
                std::filesystem::file_size(payload, ec);
            if (ec || actualBytes != tensor.byteCount ||
                tensor.byteCount >
                    kMaximumPackageTensorBytes - parsed.tensorBytes) {
                if (error) *error = "tensor payload size mismatch";
                return false;
            }
            parsed.tensorBytes += tensor.byteCount;

            RVCTensorDescriptor descriptor;
            descriptor.name = tensor.name;
            descriptor.storageKey = tensor.relativeFile.string();
            descriptor.storageLocation = "auralis-package";
            descriptor.dtype = tensor.dtype;
            descriptor.storageElementCount = tensor.elementCount;
            descriptor.storageOffset = 0;
            descriptor.shape = tensor.shape;
            descriptor.stride = ContiguousStride(tensor.shape);
            descriptor.requiresGrad = false;
            parsed.model.tensors.push_back(std::move(descriptor));
            parsed.tensors.push_back(std::move(tensor));
        }
        if (weights.at("bytes").get<uint64_t>() != parsed.tensorBytes) {
            if (error) *error = "manifest tensor byte total is incorrect";
            return false;
        }
        parsed.model.tensorBytes = parsed.tensorBytes;

        size_t payloadFileCount = 0;
        for (const auto& entry :
             std::filesystem::directory_iterator(parsed.root / "weights", ec)) {
            if (ec) {
                if (error) *error = "cannot enumerate package weights";
                return false;
            }
            const auto status = entry.symlink_status(ec);
            if (ec || std::filesystem::is_symlink(status) ||
                !std::filesystem::is_regular_file(status)) {
                if (error) *error = "unexpected item in package weights";
                return false;
            }
            ++payloadFileCount;
        }
        if (payloadFileCount != parsed.tensors.size()) {
            if (error) *error = "package contains unindexed tensor payloads";
            return false;
        }

        const std::filesystem::path retrieval =
            parsed.root / "retrieval.index";
        if (parsed.model.hasRetrievalIndex) {
            const auto retrievalStatus =
                std::filesystem::symlink_status(retrieval, ec);
            if (ec || std::filesystem::is_symlink(retrievalStatus) ||
                !std::filesystem::is_regular_file(retrievalStatus) ||
                !ValidIndex(retrieval, parsed.model.contentDimensions,
                            error)) {
                if (error && error->empty()) {
                    *error = "package retrieval index is malformed";
                }
                return false;
            }
        } else if (std::filesystem::exists(retrieval)) {
            if (error) *error = "unindexed retrieval payload rejected";
            return false;
        }

        *index = std::move(parsed);
        return true;
    } catch (const Json::exception& exception) {
        if (error) {
            *error = std::string("package metadata type mismatch rejected: ") +
                     exception.what();
        }
        return false;
    } catch (const std::filesystem::filesystem_error& exception) {
        if (error) {
            *error = std::string("package filesystem validation failed: ") +
                     exception.what();
        }
        return false;
    }
}

bool AuralisPackageReader::ReadTensor(
    const AuralisPackageIndex& index,
    std::string_view name,
    std::vector<uint8_t>* bytes,
    std::string* error) const {
    if (!bytes) return false;
    const AuralisPackageTensor* tensor = index.FindTensor(name);
    if (!tensor) {
        if (error) *error = "package tensor not found";
        return false;
    }
    std::filesystem::path payload;
    if (!ResolveWeightFile(
            index.root, tensor->relativeFile, &payload, error)) {
        return false;
    }
    std::ifstream stream(payload, std::ios::binary);
    if (!stream || tensor->byteCount >
                       static_cast<uint64_t>(
                           std::numeric_limits<std::streamsize>::max())) {
        if (error) *error = "cannot open package tensor payload";
        return false;
    }
    bytes->resize(static_cast<size_t>(tensor->byteCount));
    if (tensor->byteCount != 0 &&
        !stream.read(
            reinterpret_cast<char*>(bytes->data()),
            static_cast<std::streamsize>(tensor->byteCount))) {
        bytes->clear();
        if (error) *error = "cannot read complete package tensor payload";
        return false;
    }
    return true;
}

} // namespace auralis
