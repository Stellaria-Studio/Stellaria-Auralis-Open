#pragma once

#include "RHI/Extensions/Stellaria SPX/Core/SPXCore.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace auralis {

constexpr uint32_t kRMVPEOnnxImportPlanVersion = 2;

// The importer keeps large TensorProto bodies in the source ONNX file.  A
// package compiler can read these verified ranges in small chunks and
// canonicalize them without retaining a second 345 MB copy in memory.
enum class RMVPEOnnxDataEncoding : uint8_t {
  RawLittleEndian,
  PackedFloat32,
  PackedInt32Varint,
  PackedInt64Varint,
  PackedFloat64,
  PackedUInt64Varint,
  ScalarFloat32,
  ScalarInt32Varint,
  ScalarInt64Varint,
  ScalarFloat64,
  ScalarUInt64Varint,
};

struct RMVPEOnnxDataSlice {
  // Empty means the ONNX file itself. External TensorProto data, when
  // present, is accepted only as a normalized sibling-relative path.
  std::string sourceRelativeFile;
  uint64_t fileOffset = 0;
  uint64_t byteLength = 0;
  uint64_t elementCount = 0;
  RMVPEOnnxDataEncoding encoding = RMVPEOnnxDataEncoding::RawLittleEndian;
};

enum class RMVPEOnnxCompileTimeValueKind : uint8_t {
  None,
  IntegerVector,
  ScalarFill,
};

struct RMVPEOnnxTensorPlan {
  std::string name;
  uint32_t onnxDataType = 0;
  spx::TensorDataType sourceDataType = spx::TensorDataType::Unknown;
  spx::TensorDataType executionDataType = spx::TensorDataType::Unknown;
  std::vector<int64_t> shape;
  std::vector<std::string> symbolicDimensions;
  uint64_t elementCount = 0;
  uint64_t encodedSourceBytes = 0;
  uint64_t canonicalExecutionBytes = 0;
  uint32_t resourceIndex = UINT32_MAX;
  bool graphInput = false;
  bool graphOutput = false;
  bool initializer = false;
  bool constantAttribute = false;
  bool intermediate = false;
  bool shapeKnown = false;
  bool dynamicShape = false;
  bool requiresCanonicalization = false;
  RMVPEOnnxCompileTimeValueKind compileTimeValueKind =
      RMVPEOnnxCompileTimeValueKind::None;
  // Shape-derived values are retained explicitly so package compilation does
  // not have to execute ONNX. ScalarFill references the already-validated
  // one-element TensorProto attribute; UINT32_MAX means ONNX's default
  // float32 zero.
  std::vector<int64_t> compileTimeIntegerValues;
  uint32_t compileTimeScalarTensorIndex = UINT32_MAX;
  std::vector<RMVPEOnnxDataSlice> sourceSlices;
};

enum class RMVPEOnnxAttributeKind : uint8_t {
  Integer,
  Float,
  String,
  IntegerList,
  FloatList,
  Tensor,
};

struct RMVPEOnnxAttribute {
  std::string name;
  RMVPEOnnxAttributeKind kind = RMVPEOnnxAttributeKind::Integer;
  int64_t integerValue = 0;
  double floatValue = 0.0;
  std::string stringValue;
  std::vector<int64_t> integerValues;
  std::vector<double> floatValues;
  uint32_t tensorIndex = UINT32_MAX;
};

enum class RMVPEOnnxLoweringDisposition : uint8_t {
  DirectSPX,
  CompileTimeResource,
  RequiresBackend,
  Unsupported,
};

struct RMVPEOnnxNodePlan {
  uint32_t onnxIndex = 0;
  std::string name;
  std::string domain;
  std::string opType;
  std::vector<std::string> inputs;
  std::vector<std::string> outputs;
  std::vector<RMVPEOnnxAttribute> attributes;
  std::vector<uint32_t> dependencies;
  std::string spxFamily;
  RMVPEOnnxLoweringDisposition disposition =
      RMVPEOnnxLoweringDisposition::Unsupported;
  std::string blocker;
  uint32_t compileTaskIndex = UINT32_MAX;
};

struct RMVPEOnnxOperatorCoverage {
  std::string domain;
  std::string opType;
  std::string spxFamily;
  uint64_t nodeCount = 0;
  uint64_t directSPXCount = 0;
  uint64_t compileTimeResourceCount = 0;
  uint64_t blockedCount = 0;
  std::string blocker;
};

struct RMVPEOnnxOpset {
  std::string domain;
  uint64_t version = 0;
};

struct RMVPEOnnxFixedTensorShape {
  std::string tensorName;
  std::vector<int64_t> shape;
};

struct RMVPEOnnxImportOptions {
  // The caller must provide every formerly-dynamic dimension explicitly.
  // Shapes are checked against the ONNX graph-input annotation before any
  // compile-time folding. No default frame count is guessed.
  std::vector<RMVPEOnnxFixedTensorShape> fixedInputShapes;
};

// This is a compile-input plan, not a claim that the graph is dispatchable.
// compileRequest retains the exact ONNX DAG and BasicX/SP scheduling semantics,
// while executionReady stays false until every blocker is implemented and
// dynamic shapes have been specialized.
struct RMVPEOnnxImportPlan {
  uint32_t version = kRMVPEOnnxImportPlanVersion;
  bool protobufValidated = false;
  bool graphValidated = false;
  bool rmvpeSignatureVerified = false;
  bool initializerRangesValidated = false;
  bool externalDataUsed = false;
  bool pythonExecuted = false;
  bool onnxRuntimeExecuted = false;
  bool executionReady = false;

  uint64_t sourceFileBytes = 0;
  uint64_t irVersion = 0;
  std::string producerName;
  std::string producerVersion;
  std::string graphName;
  std::vector<RMVPEOnnxOpset> opsets;

  std::vector<RMVPEOnnxTensorPlan> tensors;
  std::vector<RMVPEOnnxNodePlan> nodes;
  std::vector<RMVPEOnnxOperatorCoverage> operatorCoverage;
  std::vector<spx::ResourceRef> resources;
  spx::CompileRequest compileRequest;

  // initializerCount is GraphProto.initializer count. The element/byte totals
  // below include both graph initializers and TensorProto-valued Constant
  // nodes because both become persistent resources.
  uint64_t initializerCount = 0;
  uint64_t initializerElementCount = 0;
  uint64_t initializerEncodedBytes = 0;
  uint64_t canonicalPersistentBytes = 0;
  uint64_t fp16CanonicalizationSourceBytes = 0;
  uint64_t fp16CanonicalizationTargetBytes = 0;
  // "Direct lowerable" means an audited ONNX semantic mapping and an existing
  // SPX backend family. It does not override dynamic-shape/canonical-weight
  // blockers and therefore does not imply executionReady.
  uint64_t directLowerableNodeCount = 0;
  uint64_t compileTimeResourceNodeCount = 0;
  uint64_t generatedCompileTimeTensorCount = 0;
  uint64_t generatedCompileTimeElementCount = 0;
  uint64_t generatedCompileTimeBytes = 0;
  uint64_t fixedInputShapeCount = 0;
  uint64_t blockedNodeCount = 0;
  uint64_t unknownShapeTensorCount = 0;
  std::vector<std::string> blockers;
};

const char *ToString(RMVPEOnnxDataEncoding encoding);
const char *ToString(RMVPEOnnxLoweringDisposition disposition);

class RMVPEOnnxImporter {
public:
  // Parses ONNX protobuf wire data directly using bounded file ranges.  It
  // never invokes Python, ONNX Runtime, generated protobuf code, dlopen or a
  // deserialized callable.
  bool Import(const std::filesystem::path &source, RMVPEOnnxImportPlan *plan,
              std::string *error) const;

  bool Import(const std::filesystem::path &source,
              const RMVPEOnnxImportOptions &options,
              RMVPEOnnxImportPlan *plan, std::string *error) const;
};

} // namespace auralis
