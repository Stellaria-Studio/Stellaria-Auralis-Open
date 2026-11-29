#pragma once

#include "ZipStoredArchive.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace auralis {

enum class RVCTensorDType : uint8_t {
    Float16,
    Float32,
    Int32,
    Int64,
};

const char* ToString(RVCTensorDType dtype);
uint32_t ByteWidth(RVCTensorDType dtype);

struct RVCTensorDescriptor {
    std::string name;
    std::string storageKey;
    std::string storageLocation;
    RVCTensorDType dtype = RVCTensorDType::Float16;
    uint64_t storageElementCount = 0;
    uint64_t storageOffset = 0;
    std::vector<uint64_t> shape;
    std::vector<uint64_t> stride;
    bool requiresGrad = false;
};

struct RVCConfigValue {
    enum class Kind : uint8_t {
        Integer,
        Boolean,
        String,
        List,
    };

    Kind kind = Kind::Integer;
    int64_t integer = 0;
    bool boolean = false;
    std::string string;
    std::vector<RVCConfigValue> list;
};

struct RVCModelInfo {
    std::string name;
    std::string version;
    std::string sampleRate;
    std::vector<RVCConfigValue> config;
    uint32_t contentDimensions = 0;
    bool usesF0 = false;
    bool hasRetrievalIndex = false;
    uint32_t tensorStorageCount = 0;
    uint64_t tensorBytes = 0;
    std::vector<RVCTensorDescriptor> tensors;
    std::vector<std::string> globals;
};

class SafeRVCImporter {
public:
    bool Inspect(const std::filesystem::path& checkpoint,
                 RVCModelInfo* info,
                 std::string* error);
    const ZipStoredArchive& Archive() const { return m_archive; }

    // Exposed for deterministic fuzz/unit testing. This performs the same
    // protocol-2 whitelist reconstruction as Inspect(), but cannot validate
    // referenced ZIP storage payloads.
    bool InspectPicklePayload(const std::vector<uint8_t>& pickle,
                              RVCModelInfo* info,
                              std::string* error) const;

private:
    bool ScanPickle(const std::vector<uint8_t>& pickle,
                    RVCModelInfo* info,
                    std::string* error) const;
    ZipStoredArchive m_archive;
};

} // namespace auralis
