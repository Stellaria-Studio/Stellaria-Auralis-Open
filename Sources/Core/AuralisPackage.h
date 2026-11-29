#pragma once

#include "SafeRVCImporter.h"

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace auralis {

struct AuralisPackageTensor {
    uint32_t id = 0;
    std::string name;
    std::filesystem::path relativeFile;
    RVCTensorDType dtype = RVCTensorDType::Float16;
    std::vector<uint64_t> shape;
    uint64_t elementCount = 0;
    uint64_t byteCount = 0;
};

struct AuralisPackageIndex {
    std::filesystem::path root;
    RVCModelInfo model;
    uint64_t tensorBytes = 0;
    std::vector<AuralisPackageTensor> tensors;

    const AuralisPackageTensor* FindTensor(std::string_view name) const;
};

class AuralisPackageReader {
public:
    // Opens only the native, pickle-free package format. All JSON, tensor
    // counts, shapes, byte sizes and paths are bounded and cross-validated.
    bool Open(const std::filesystem::path& package,
              AuralisPackageIndex* index,
              std::string* error) const;
    bool ReadTensor(const AuralisPackageIndex& index,
                    std::string_view name,
                    std::vector<uint8_t>* bytes,
                    std::string* error) const;
};

class AuralisPackageCompiler {
public:
    bool Compile(const std::filesystem::path& checkpoint,
                 const std::filesystem::path& optionalIndex,
                 const std::filesystem::path& destination,
                 RVCModelInfo* modelInfo,
                 std::string* error);
};

} // namespace auralis
