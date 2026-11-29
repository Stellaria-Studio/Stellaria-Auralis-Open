#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace auralis {

// The role is supplied by the product pipeline.  It is deliberately kept
// separate from roleVerified: a filename or caller-selected role is not proof
// of a checkpoint's architecture.
enum class NeuralModelAssetRole : uint8_t {
    ContentVecHuBERT,
    RMVPE,
};

enum class NeuralModelAssetFormat : uint8_t {
    PyTorchZip,
    ONNX,
};

enum class RestrictedPickleContract : uint8_t {
    NotApplicable,
    AcceptedRVCContract,
    SafelyRejected,
};

struct NeuralTensorMetadata {
    std::string name;
    uint32_t elementType = 0;
    std::string elementTypeName;
    std::vector<int64_t> shape;
    std::vector<std::string> dimensionParameters;
    uint64_t elementCount = 0;
    uint64_t encodedDataBytes = 0;
    bool initializer = false;
    bool graphInput = false;
    bool graphOutput = false;
    bool hasExternalData = false;
};

struct NeuralOperatorSummary {
    std::string domain;
    std::string opType;
    uint64_t count = 0;
};

struct NeuralOpsetMetadata {
    std::string domain;
    uint64_t version = 0;
};

// A read-only, non-executable plan.  structureValidated means only that the
// container and bounded metadata have passed validation.  executionReady is
// intentionally false until a future BasicX/SP graph importer validates,
// lowers and binds every tensor and operator.
struct NeuralModelAssetPlan {
    NeuralModelAssetRole role = NeuralModelAssetRole::ContentVecHuBERT;
    NeuralModelAssetFormat format = NeuralModelAssetFormat::PyTorchZip;
    RestrictedPickleContract pickleContract =
        RestrictedPickleContract::NotApplicable;

    bool structureValidated = false;
    bool roleVerified = false;
    bool tensorMetadataValidated = false;
    bool picklePayloadExecuted = false;
    bool auralisPackageReady = false;
    bool executionReady = false;

    std::string architectureLabel;
    std::string archiveRoot;
    uint32_t archiveEntryCount = 0;
    uint32_t archiveStorageBlobCount = 0;
    uint64_t archiveStorageBytes = 0;
    uint64_t pickleBytes = 0;
    uint32_t pickleProtocol = 0;
    std::string restrictedPickleReason;

    uint64_t onnxIRVersion = 0;
    std::string producerName;
    std::string producerVersion;
    std::string graphName;
    uint64_t graphNodeCount = 0;
    uint64_t graphInitializerCount = 0;
    bool usesExternalTensorData = false;

    std::vector<NeuralOpsetMetadata> opsets;
    std::vector<NeuralOperatorSummary> operators;
    std::vector<NeuralTensorMetadata> tensors;
    std::vector<std::string> blockers;
};

const char* ToString(NeuralModelAssetRole role);
const char* ToString(NeuralModelAssetFormat format);
const char* ToString(RestrictedPickleContract contract);

class NeuralModelAssetInspector {
public:
    // This function never calls Python, torch, ONNX Runtime, dlopen or a
    // deserialized callable.  PyTorch metadata is offered only to the existing
    // restricted protocol-2 PickleVM; ONNX is parsed as bounded protobuf wire
    // data while large initializer payloads are skipped, not materialized.
    bool Inspect(const std::filesystem::path& asset,
                 NeuralModelAssetRole role,
                 NeuralModelAssetPlan* plan,
                 std::string* error) const;
};

} // namespace auralis
