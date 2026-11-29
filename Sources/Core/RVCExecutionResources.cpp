#include "RVCExecutionResources.h"

#include <algorithm>
#include <filesystem>
#include <limits>
#include <map>
#include <new>
#include <optional>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace auralis {
namespace {

constexpr uint64_t kFNVOffset = 1469598103934665603ull;
constexpr uint64_t kFNVPrime = 1099511628211ull;
constexpr uint64_t kMaximumPreparedWeightBytes =
    2ull * 1024ull * 1024ull * 1024ull;
constexpr uint64_t kMaximumPreparedActivationBytes =
    2ull * 1024ull * 1024ull * 1024ull;
constexpr int64_t kMaximumResolvedDimension = 1ll << 24;

bool SetError(std::string *error, std::string message) {
  if (error)
    *error = std::move(message);
  return false;
}

bool CheckedAdd(uint64_t lhs, uint64_t rhs, uint64_t *result) {
  if (!result || rhs > std::numeric_limits<uint64_t>::max() - lhs)
    return false;
  *result = lhs + rhs;
  return true;
}

bool CheckedMultiply(uint64_t lhs, uint64_t rhs, uint64_t *result) {
  if (!result ||
      (lhs != 0 && rhs > std::numeric_limits<uint64_t>::max() / lhs)) {
    return false;
  }
  *result = lhs * rhs;
  return true;
}

uint64_t HashBytes(uint64_t hash, const void *bytes, size_t size) {
  const auto *data = static_cast<const uint8_t *>(bytes);
  for (size_t index = 0; index < size; ++index) {
    hash ^= data[index];
    hash *= kFNVPrime;
  }
  return hash;
}

uint64_t HashU64(uint64_t hash, uint64_t value) {
  for (uint32_t shift = 0; shift < 64u; shift += 8u) {
    const uint8_t byte = static_cast<uint8_t>(value >> shift);
    hash = HashBytes(hash, &byte, sizeof(byte));
  }
  return hash;
}

uint64_t HashString(uint64_t hash, std::string_view text) {
  hash = HashU64(hash, text.size());
  return HashBytes(hash, text.data(), text.size());
}

uint32_t DataTypeByteWidth(spx::TensorDataType dataType) {
  switch (dataType) {
  case spx::TensorDataType::Float16:
  case spx::TensorDataType::Int16:
  case spx::TensorDataType::UInt16:
    return 2u;
  case spx::TensorDataType::Float32:
  case spx::TensorDataType::Int32:
  case spx::TensorDataType::UInt32:
    return 4u;
  case spx::TensorDataType::Int64:
    return 8u;
  case spx::TensorDataType::Int8:
  case spx::TensorDataType::UInt8:
    return 1u;
  case spx::TensorDataType::Unknown:
  default:
    return 0u;
  }
}

spx::TensorDataType SPXDataType(RVCTensorDType dataType) {
  switch (dataType) {
  case RVCTensorDType::Float16:
    return spx::TensorDataType::Float16;
  case RVCTensorDType::Float32:
    return spx::TensorDataType::Float32;
  case RVCTensorDType::Int32:
    return spx::TensorDataType::Int32;
  case RVCTensorDType::Int64:
    return spx::TensorDataType::Int64;
  }
  return spx::TensorDataType::Unknown;
}

bool ContiguousByteLayout(const std::vector<int64_t> &shape,
                          spx::TensorDataType dataType,
                          std::vector<int64_t> *byteStrides,
                          uint64_t *byteSize) {
  if (!byteStrides || !byteSize || shape.empty())
    return false;
  const uint32_t elementBytes = DataTypeByteWidth(dataType);
  if (elementBytes == 0u)
    return false;
  byteStrides->assign(shape.size(), 0);
  uint64_t stride = elementBytes;
  for (size_t axis = shape.size(); axis > 0; --axis) {
    const int64_t dimension = shape[axis - 1u];
    if (dimension <= 0 ||
        stride > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
      return false;
    }
    (*byteStrides)[axis - 1u] = static_cast<int64_t>(stride);
    if (!CheckedMultiply(stride, static_cast<uint64_t>(dimension), &stride))
      return false;
  }
  *byteSize = stride;
  return true;
}

bool SameConfigValue(const RVCConfigValue &lhs, const RVCConfigValue &rhs) {
  if (lhs.kind != rhs.kind)
    return false;
  switch (lhs.kind) {
  case RVCConfigValue::Kind::Integer:
    return lhs.integer == rhs.integer;
  case RVCConfigValue::Kind::Boolean:
    return lhs.boolean == rhs.boolean;
  case RVCConfigValue::Kind::String:
    return lhs.string == rhs.string;
  case RVCConfigValue::Kind::List:
    if (lhs.list.size() != rhs.list.size())
      return false;
    for (size_t index = 0; index < lhs.list.size(); ++index) {
      if (!SameConfigValue(lhs.list[index], rhs.list[index]))
        return false;
    }
    return true;
  }
  return false;
}

bool SameModel(const RVCModelInfo &lhs, const RVCModelInfo &rhs) {
  if (lhs.name != rhs.name || lhs.version != rhs.version ||
      lhs.sampleRate != rhs.sampleRate ||
      lhs.contentDimensions != rhs.contentDimensions ||
      lhs.usesF0 != rhs.usesF0 ||
      lhs.hasRetrievalIndex != rhs.hasRetrievalIndex ||
      lhs.tensorStorageCount != rhs.tensorStorageCount ||
      lhs.tensorBytes != rhs.tensorBytes || lhs.config.size() != rhs.config.size() ||
      lhs.tensors.size() != rhs.tensors.size()) {
    return false;
  }
  for (size_t index = 0; index < lhs.config.size(); ++index) {
    if (!SameConfigValue(lhs.config[index], rhs.config[index]))
      return false;
  }
  for (size_t index = 0; index < lhs.tensors.size(); ++index) {
    const RVCTensorDescriptor &a = lhs.tensors[index];
    const RVCTensorDescriptor &b = rhs.tensors[index];
    if (a.name != b.name || a.storageKey != b.storageKey ||
        a.storageLocation != b.storageLocation || a.dtype != b.dtype ||
        a.storageElementCount != b.storageElementCount ||
        a.storageOffset != b.storageOffset || a.shape != b.shape ||
        a.stride != b.stride || a.requiresGrad != b.requiresGrad) {
      return false;
    }
  }
  return true;
}

bool SamePackageIndex(const AuralisPackageIndex &lhs,
                      const AuralisPackageIndex &rhs) {
  std::error_code error;
  const std::filesystem::path lhsRoot =
      std::filesystem::weakly_canonical(lhs.root, error);
  if (error)
    return false;
  const std::filesystem::path rhsRoot =
      std::filesystem::weakly_canonical(rhs.root, error);
  if (error || lhsRoot != rhsRoot || lhs.tensorBytes != rhs.tensorBytes ||
      lhs.tensors.size() != rhs.tensors.size() ||
      !SameModel(lhs.model, rhs.model)) {
    return false;
  }
  for (size_t index = 0; index < lhs.tensors.size(); ++index) {
    const AuralisPackageTensor &a = lhs.tensors[index];
    const AuralisPackageTensor &b = rhs.tensors[index];
    if (a.id != b.id || a.name != b.name ||
        a.relativeFile != b.relativeFile || a.dtype != b.dtype ||
        a.shape != b.shape || a.elementCount != b.elementCount ||
        a.byteCount != b.byteCount) {
      return false;
    }
  }
  return true;
}

bool SameAttribute(const spx::OpAttribute &lhs,
                   const spx::OpAttribute &rhs) {
  return lhs.name == rhs.name && lhs.kind == rhs.kind &&
         lhs.integerValue == rhs.integerValue &&
         lhs.floatValue == rhs.floatValue &&
         lhs.stringValue == rhs.stringValue &&
         lhs.integerList == rhs.integerList &&
         lhs.floatList == rhs.floatList;
}

bool SameResourceTemplate(const spx::ResourceRef &lhs,
                          const spx::ResourceRef &rhs) {
  return lhs.bindlessIndex == rhs.bindlessIndex &&
         lhs.byteOffset == rhs.byteOffset && lhs.byteSize == rhs.byteSize &&
         lhs.semantic == rhs.semantic && lhs.dataType == rhs.dataType &&
         lhs.layout == rhs.layout && lhs.shape == rhs.shape &&
         lhs.byteStrides == rhs.byteStrides &&
         lhs.persistent == rhs.persistent;
}

bool SameTaskTemplate(const spx::CompileTask &lhs,
                      const spx::CompileTask &rhs) {
  if (lhs.name != rhs.name || lhs.taskClass != rhs.taskClass ||
      lhs.preferredPrecision != rhs.preferredPrecision ||
      lhs.preferredBackend != rhs.preferredBackend ||
      lhs.fallbackBackend != rhs.fallbackBackend ||
      lhs.opFamily != rhs.opFamily || lhs.fusionGroup != rhs.fusionGroup ||
      lhs.allowSPXDispatch != rhs.allowSPXDispatch ||
      lhs.allowGraphCapture != rhs.allowGraphCapture ||
      lhs.allowImplicitSequentialDependency !=
          rhs.allowImplicitSequentialDependency ||
      lhs.inputs.size() != rhs.inputs.size() ||
      lhs.outputs.size() != rhs.outputs.size() ||
      lhs.dependencies != rhs.dependencies ||
      lhs.attributes.size() != rhs.attributes.size()) {
    return false;
  }
  for (size_t index = 0; index < lhs.inputs.size(); ++index) {
    if (!SameResourceTemplate(lhs.inputs[index], rhs.inputs[index]))
      return false;
  }
  for (size_t index = 0; index < lhs.outputs.size(); ++index) {
    if (!SameResourceTemplate(lhs.outputs[index], rhs.outputs[index]))
      return false;
  }
  for (size_t index = 0; index < lhs.attributes.size(); ++index) {
    if (!SameAttribute(lhs.attributes[index], rhs.attributes[index]))
      return false;
  }
  return true;
}

bool SameModelPlan(const RVCModelPlan &supplied,
                   const RVCModelPlan &canonical) {
  if (!supplied.loweringReady || supplied.executionResourcesBound ||
      supplied.realtimeShape != canonical.realtimeShape ||
      supplied.architecture.version != canonical.architecture.version ||
      supplied.architecture.sampleRateHz !=
          canonical.architecture.sampleRateHz ||
      supplied.architecture.contentDimensions !=
          canonical.architecture.contentDimensions ||
      supplied.architecture.usesF0 != canonical.architecture.usesF0 ||
      supplied.architecture.hopLength != canonical.architecture.hopLength ||
      supplied.parameterElements != canonical.parameterElements ||
      supplied.referencedParameterElements !=
          canonical.referencedParameterElements ||
      supplied.values.size() != canonical.values.size() ||
      supplied.operators.size() != canonical.operators.size() ||
      supplied.loweringRequest.graphName !=
          canonical.loweringRequest.graphName ||
      supplied.loweringRequest.forceSequentialWhenNoDependencies !=
          canonical.loweringRequest.forceSequentialWhenNoDependencies ||
      supplied.loweringRequest.tasks.size() !=
          canonical.loweringRequest.tasks.size()) {
    return false;
  }
  for (size_t index = 0; index < supplied.values.size(); ++index) {
    const RVCPlanValue &a = supplied.values[index];
    const RVCPlanValue &b = canonical.values[index];
    if (a.name != b.name || a.dataType != b.dataType ||
        a.shape != b.shape || a.modelInput != b.modelInput ||
        a.modelOutput != b.modelOutput) {
      return false;
    }
  }
  for (size_t index = 0; index < supplied.operators.size(); ++index) {
    const RVCPlanOperator &a = supplied.operators[index];
    const RVCPlanOperator &b = canonical.operators[index];
    if (a.index != b.index || a.name != b.name || a.module != b.module ||
        a.graphTemplateModuleTarget != b.graphTemplateModuleTarget ||
        a.opFamily != b.opFamily || a.inputs != b.inputs ||
        a.outputs != b.outputs || a.weights.size() != b.weights.size() ||
        a.attributes.size() != b.attributes.size()) {
      return false;
    }
    for (size_t weight = 0; weight < a.weights.size(); ++weight) {
      const RVCPlanWeight &wa = a.weights[weight];
      const RVCPlanWeight &wb = b.weights[weight];
      if (wa.sourceTensorIndex != wb.sourceTensorIndex ||
          wa.name != wb.name || wa.role != wb.role ||
          wa.graphTemplateTarget != wb.graphTemplateTarget) {
        return false;
      }
    }
    for (size_t attribute = 0; attribute < a.attributes.size(); ++attribute) {
      if (!SameAttribute(a.attributes[attribute], b.attributes[attribute]))
        return false;
    }
    if (!SameTaskTemplate(supplied.loweringRequest.tasks[index],
                          canonical.loweringRequest.tasks[index])) {
      return false;
    }
  }
  return true;
}

const spx::OpAttribute *FindAttribute(
    const std::vector<spx::OpAttribute> &attributes,
    std::string_view name) {
  const auto found = std::find_if(
      attributes.begin(), attributes.end(),
      [name](const spx::OpAttribute &attribute) {
        return attribute.name == name;
      });
  return found == attributes.end() ? nullptr : &*found;
}

int64_t IntegerAttribute(const RVCPlanOperator &operation,
                         std::string_view name, int64_t fallback) {
  const spx::OpAttribute *attribute =
      FindAttribute(operation.attributes, name);
  return attribute &&
                 attribute->kind == spx::AttributeValueKind::Integer
             ? attribute->integerValue
             : fallback;
}

const std::vector<int64_t> *IntegerListAttribute(
    const RVCPlanOperator &operation, std::string_view name) {
  const spx::OpAttribute *attribute =
      FindAttribute(operation.attributes, name);
  return attribute &&
                 attribute->kind == spx::AttributeValueKind::IntegerList
             ? &attribute->integerList
             : nullptr;
}

std::optional<size_t> DynamicAxis(const RVCPlanValue &value) {
  std::optional<size_t> result;
  for (size_t axis = 0; axis < value.shape.size(); ++axis) {
    if (value.shape[axis] != -1)
      continue;
    if (result)
      return std::nullopt;
    result = axis;
  }
  return result;
}

bool ResolveTemplateShape(const RVCPlanValue &value, int64_t dynamicExtent,
                          std::vector<int64_t> *shape) {
  if (!shape)
    return false;
  *shape = value.shape;
  size_t dynamicCount = 0;
  for (int64_t &dimension : *shape) {
    if (dimension == -1) {
      ++dynamicCount;
      dimension = dynamicExtent;
    }
    if (dimension <= 0 || dimension > kMaximumResolvedDimension)
      return false;
  }
  return dynamicCount <= 1u;
}

bool DynamicExtentForValue(
    const std::unordered_map<std::string, const RVCPlanValue *> &templates,
    const std::unordered_map<std::string, std::vector<int64_t>> &resolved,
    const std::string &name, int64_t *extent) {
  const auto templateValue = templates.find(name);
  const auto resolvedValue = resolved.find(name);
  if (templateValue == templates.end() || resolvedValue == resolved.end())
    return false;
  const std::optional<size_t> axis = DynamicAxis(*templateValue->second);
  if (!axis)
    return false;
  if (*axis >= resolvedValue->second.size())
    return false;
  *extent = resolvedValue->second[*axis];
  return *extent > 0;
}

bool KernelExtent(const RVCPlanOperator &operation,
                  const RVCModelInfo &model, int64_t *kernel) {
  if (!kernel)
    return false;
  const auto found = std::find_if(
      operation.weights.begin(), operation.weights.end(),
      [](const RVCPlanWeight &weight) {
        return weight.role == "weight" || weight.role == "weight_v";
      });
  if (found == operation.weights.end() ||
      found->sourceTensorIndex >= model.tensors.size()) {
    return false;
  }
  const RVCTensorDescriptor &tensor =
      model.tensors[found->sourceTensorIndex];
  if (tensor.shape.empty() ||
      tensor.shape.back() >
          static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
    return false;
  }
  *kernel = static_cast<int64_t>(tensor.shape.back());
  return *kernel > 0;
}

bool ConvolutionExtent(int64_t input, int64_t kernel, int64_t stride,
                       int64_t dilation, int64_t padding, int64_t *output) {
  if (!output || input <= 0 || kernel <= 0 || stride <= 0 ||
      dilation <= 0 || padding < 0)
    return false;
  const int64_t effective = dilation * (kernel - 1);
  if (effective < 0 ||
      input > std::numeric_limits<int64_t>::max() - 2 * padding ||
      input + 2 * padding <= effective) {
    return false;
  }
  *output = (input + 2 * padding - effective - 1) / stride + 1;
  return *output > 0;
}

bool TransposedConvolutionExtent(int64_t input, int64_t kernel,
                                 int64_t stride, int64_t dilation,
                                 int64_t padding, int64_t outputPadding,
                                 int64_t *output) {
  if (!output || input <= 0 || kernel <= 0 || stride <= 0 ||
      dilation <= 0 || padding < 0 || outputPadding < 0 ||
      outputPadding >= stride) {
    return false;
  }
  const uint64_t first =
      static_cast<uint64_t>(input - 1) * static_cast<uint64_t>(stride);
  const uint64_t effective =
      static_cast<uint64_t>(dilation) *
      static_cast<uint64_t>(kernel - 1);
  uint64_t value = 0;
  if (!CheckedAdd(first, effective, &value) ||
      !CheckedAdd(value, static_cast<uint64_t>(outputPadding + 1), &value) ||
      value <= static_cast<uint64_t>(2 * padding) ||
      value - static_cast<uint64_t>(2 * padding) >
          static_cast<uint64_t>(kMaximumResolvedDimension)) {
    return false;
  }
  *output = static_cast<int64_t>(
      value - static_cast<uint64_t>(2 * padding));
  return true;
}

bool ResolveOperationExtent(
    const RVCPlanOperator &operation, size_t outputIndex,
    const RVCModelInfo &model,
    const std::unordered_map<std::string, const RVCPlanValue *> &templates,
    const std::unordered_map<std::string, std::vector<int64_t>> &resolved,
    int64_t *extent, std::string *error) {
  if (!extent)
    return false;
  std::vector<int64_t> inputExtents;
  inputExtents.reserve(operation.inputs.size());
  for (const std::string &input : operation.inputs) {
    int64_t value = 0;
    if (DynamicExtentForValue(templates, resolved, input, &value))
      inputExtents.push_back(value);
  }
  if (inputExtents.empty()) {
    return SetError(error, "cannot resolve dynamic output without a dynamic "
                           "input: " +
                               operation.name);
  }
  int64_t value = inputExtents.front();

  if (operation.opFamily == "SequenceMask" && operation.inputs.size() > 1u) {
    int64_t sequenceExtent = 0;
    if (DynamicExtentForValue(templates, resolved, operation.inputs[1],
                              &sequenceExtent)) {
      value = sequenceExtent;
    }
  } else if (operation.opFamily == "Pad") {
    const RVCPlanValue *outputTemplate =
        templates.at(operation.outputs.at(outputIndex));
    const std::optional<size_t> axis = DynamicAxis(*outputTemplate);
    const std::vector<int64_t> *padding =
        IntegerListAttribute(operation, "padding");
    if (!axis || !padding)
      return SetError(error, "Pad dynamic extent metadata is incomplete");
    int64_t left = 0;
    int64_t right = 0;
    if (padding->size() == outputTemplate->shape.size() * 2u) {
      left = (*padding)[*axis * 2u];
      right = (*padding)[*axis * 2u + 1u];
    } else if (padding->size() == 2u &&
               *axis + 1u == outputTemplate->shape.size()) {
      left = (*padding)[0];
      right = (*padding)[1];
    } else {
      return SetError(error, "Pad extent list does not match output rank");
    }
    if (left < 0 || right < 0 ||
        value > std::numeric_limits<int64_t>::max() - left - right) {
      return SetError(error, "Pad dynamic extent overflows");
    }
    value += left + right;
  } else if (operation.opFamily == "Conv1D" ||
             operation.opFamily == "WeightNormConv1D") {
    int64_t kernel = 0;
    if (!KernelExtent(operation, model, &kernel) ||
        !ConvolutionExtent(
            value, kernel, IntegerAttribute(operation, "stride", 1),
            IntegerAttribute(operation, "dilation", 1),
            IntegerAttribute(operation, "padding", 0), &value)) {
      return SetError(error, "Conv1D dynamic extent is invalid: " +
                                 operation.name);
    }
  } else if (operation.opFamily == "ConvTranspose1D") {
    int64_t kernel = 0;
    if (!KernelExtent(operation, model, &kernel) ||
        !TransposedConvolutionExtent(
            value, kernel, IntegerAttribute(operation, "stride", 1),
            IntegerAttribute(operation, "dilation", 1),
            IntegerAttribute(operation, "padding", 0),
            IntegerAttribute(operation, "output_padding", 0), &value)) {
      return SetError(error, "ConvTranspose1D dynamic extent is invalid: " +
                                 operation.name);
    }
  } else if (operation.opFamily == "NSFSource") {
    const int64_t upsample =
        IntegerAttribute(operation, "upsample_factor", 0);
    if (upsample <= 0 ||
        value > kMaximumResolvedDimension / upsample) {
      return SetError(error, "NSF source extent is invalid");
    }
    value *= upsample;
    if (inputExtents.size() > 1u && inputExtents[1] != value) {
      return SetError(error,
                      "explicit NSF noise extent does not match audio rate");
    }
  } else if (operation.opFamily == "Interpolate1DLinear") {
    const int64_t size = IntegerAttribute(operation, "size", 0);
    if (size <= 0 || size > kMaximumResolvedDimension) {
      return SetError(error, "Interpolate1DLinear extent is invalid: " +
                                 operation.name);
    }
    value = size;
  } else if (operation.opFamily == "Slice") {
    const int64_t axis = IntegerAttribute(operation, "axis", -1);
    const int64_t start = IntegerAttribute(operation, "start", -1);
    const int64_t length = IntegerAttribute(operation, "length", -1);
    const RVCPlanValue *inputTemplate =
        templates.at(operation.inputs.front());
    const std::optional<size_t> dynamicAxis = DynamicAxis(*inputTemplate);
    if (dynamicAxis && axis == static_cast<int64_t>(*dynamicAxis)) {
      if (start < 0 || length <= 0 || start > value ||
          length > value - start) {
        return SetError(error, "Slice dynamic extent is out of bounds: " +
                                   operation.name);
      }
      value = length;
    }
  } else if (operation.opFamily == "Concat") {
    const int64_t axis = IntegerAttribute(operation, "axis", -1);
    const RVCPlanValue *outputTemplate =
        templates.at(operation.outputs.at(outputIndex));
    const std::optional<size_t> dynamicAxis = DynamicAxis(*outputTemplate);
    if (dynamicAxis && axis == static_cast<int64_t>(*dynamicAxis)) {
      value = 0;
      for (int64_t inputExtent : inputExtents) {
        if (inputExtent > kMaximumResolvedDimension - value)
          return SetError(error, "Concat dynamic extent overflows");
        value += inputExtent;
      }
    } else if (!std::all_of(inputExtents.begin(), inputExtents.end(),
                            [&](int64_t input) { return input == value; })) {
      return SetError(error, "Concat non-axis dynamic extents disagree");
    }
  } else if (operation.opFamily == "Split") {
    const int64_t axis = IntegerAttribute(operation, "axis", -1);
    const RVCPlanValue *inputTemplate =
        templates.at(operation.inputs.front());
    const std::optional<size_t> dynamicAxis = DynamicAxis(*inputTemplate);
    if (dynamicAxis && axis == static_cast<int64_t>(*dynamicAxis)) {
      const std::vector<int64_t> *sizes =
          IntegerListAttribute(operation, "sizes");
      if (!sizes || outputIndex >= sizes->size() ||
          (*sizes)[outputIndex] <= 0) {
        return SetError(error, "Split dynamic extent metadata is invalid");
      }
      value = (*sizes)[outputIndex];
    }
  } else if (inputExtents.size() > 1u &&
             !std::all_of(inputExtents.begin(), inputExtents.end(),
                          [&](int64_t input) { return input == value; })) {
    return SetError(error, "RVC operator dynamic extents disagree: " +
                               operation.name);
  }

  if (value <= 0 || value > kMaximumResolvedDimension)
    return SetError(error, "resolved RVC dimension is out of bounds");
  *extent = value;
  return true;
}

bool ResolveShapes(
    const RVCModelPlan &plan, const RVCModelInfo &model,
    const RVCRealtimeShape &realtimeShape,
    std::unordered_map<std::string, std::vector<int64_t>> *resolved,
    std::string *error) {
  if (!resolved || realtimeShape.encoderFrames == 0u ||
      realtimeShape.flowFrames == 0u ||
      realtimeShape.returnFrames == 0u ||
      realtimeShape.outputSamples == 0u) {
    return false;
  }
  resolved->clear();
  std::unordered_map<std::string, const RVCPlanValue *> templates;
  templates.reserve(plan.values.size());
  for (const RVCPlanValue &value : plan.values) {
    if (!templates.emplace(value.name, &value).second)
      return SetError(error, "duplicate RVC value during resource preparation");
    if (value.modelInput) {
      int64_t inputExtent = 1;
      const bool hasDynamicAxis = DynamicAxis(value).has_value();
      if (value.name == "phone" || value.name == "pitch" ||
          value.name == "pitchf") {
        inputExtent = realtimeShape.encoderFrames;
      } else if (value.name == "posterior_noise") {
        inputExtent = realtimeShape.flowFrames;
      } else if (value.name == "nsf_noise") {
        inputExtent = realtimeShape.baseOutputSamples;
      } else if (hasDynamicAxis) {
        return SetError(error, "unknown dynamic RVC model input: " +
                                   value.name);
      }
      std::vector<int64_t> shape;
      if (!ResolveTemplateShape(value, inputExtent, &shape))
        return SetError(error, "invalid RVC model input shape: " + value.name);
      resolved->emplace(value.name, std::move(shape));
    }
  }

  for (const RVCPlanOperator &operation : plan.operators) {
    for (const std::string &input : operation.inputs) {
      if (!resolved->contains(input)) {
        return SetError(error,
                        "RVC resource dependency has no resolved producer: " +
                            input);
      }
    }
    for (size_t outputIndex = 0; outputIndex < operation.outputs.size();
         ++outputIndex) {
      const std::string &output = operation.outputs[outputIndex];
      const auto value = templates.find(output);
      if (value == templates.end() || resolved->contains(output))
        return SetError(error, "invalid RVC output value: " + output);
      int64_t dynamicExtent = 1;
      if (DynamicAxis(*value->second) &&
          !ResolveOperationExtent(operation, outputIndex, model, templates,
                                  *resolved, &dynamicExtent, error)) {
        return false;
      }
      std::vector<int64_t> shape;
      if (!ResolveTemplateShape(*value->second, dynamicExtent, &shape))
        return SetError(error, "invalid resolved RVC shape: " + output);
      resolved->emplace(output, std::move(shape));
    }
  }
  if (resolved->size() != plan.values.size())
    return SetError(error, "not every RVC value received a concrete shape");
  return true;
}

bool ValidateWeight(const AuralisPackageIndex &package,
                    const RVCPlanWeight &weight,
                    const AuralisPackageTensor **tensor,
                    std::string *error) {
  if (!tensor || weight.sourceTensorIndex >= package.model.tensors.size() ||
      weight.sourceTensorIndex >= package.tensors.size()) {
    return SetError(error, "RVC weight source index is out of range");
  }
  const RVCTensorDescriptor &descriptor =
      package.model.tensors[weight.sourceTensorIndex];
  const AuralisPackageTensor &entry =
      package.tensors[weight.sourceTensorIndex];
  if (descriptor.name != weight.name || entry.name != weight.name ||
      entry.id != weight.sourceTensorIndex ||
      descriptor.dtype != entry.dtype || descriptor.shape != entry.shape ||
      descriptor.storageElementCount != entry.elementCount ||
      SPXDataType(entry.dtype) == spx::TensorDataType::Unknown) {
    return SetError(error,
                    "RVC plan/package weight identity mismatch: " +
                        weight.name);
  }
  uint64_t expectedBytes = 0;
  if (!CheckedMultiply(entry.elementCount, ByteWidth(entry.dtype),
                       &expectedBytes) ||
      expectedBytes != entry.byteCount) {
    return SetError(error,
                    "RVC plan/package weight byte mismatch: " + weight.name);
  }
  *tensor = &entry;
  return true;
}

spx::ResourceRef MakeResourceRef(const RVCPreparedResource &resource) {
  spx::ResourceRef result;
  result.bindlessIndex = resource.bindlessIndex;
  result.byteOffset = 0;
  result.byteSize = resource.byteSize;
  result.semantic = resource.semantic;
  result.dataType = resource.dataType;
  result.layout = resource.layout;
  result.shape = resource.shape;
  result.byteStrides = resource.byteStrides;
  result.persistent = resource.persistent;
  return result;
}

bool IsUnsupportedBoundary(const RVCPlanOperator &operation) {
  if (operation.opFamily == "RelativeSelfAttention" ||
      operation.opFamily == "NSFSource" ||
      operation.opFamily == "WeightNormConv1D" ||
      operation.opFamily == "RandomNormal" ||
      operation.opFamily == "SequenceMask" ||
      operation.opFamily == "FusedAddTanhSigmoid") {
    return true;
  }
  // RVC transposed convolutions retain weight_g/weight_v until the
  // model-prepare pass materializes a plain kernel.
  if (operation.opFamily == "ConvTranspose1D") {
    return std::any_of(
        operation.weights.begin(), operation.weights.end(),
        [](const RVCPlanWeight &weight) { return weight.role == "weight_v"; });
  }
  return false;
}

std::string UnsupportedFamilyName(const RVCPlanOperator &operation) {
  if (operation.opFamily == "ConvTranspose1D") {
    return "ConvTranspose1D(weight_norm_unmaterialized)";
  }
  return operation.opFamily;
}

bool ValidateBoundGraph(const spx::CompileRequest &request,
                        const spx::GraphIR &graph,
                        const std::vector<RVCPreparedResource> &resources,
                        std::string *error) {
  if (graph.ops.size() != request.tasks.size() || graph.ops.empty())
    return SetError(error, "SPX compiler returned an incomplete RVC graph");
  std::unordered_map<std::string, uint32_t> semanticToTensor;
  for (size_t tensorIndex = 0; tensorIndex < graph.tensors.size();
       ++tensorIndex) {
    const spx::TensorIR &tensor = graph.tensors[tensorIndex];
    if (tensor.resource.bindlessIndex == UINT32_MAX ||
        tensor.resource.bindlessIndex >= resources.size() ||
        tensor.resource.semantic.empty() ||
        tensor.shape.empty() ||
        std::any_of(tensor.shape.begin(), tensor.shape.end(),
                    [](int64_t dimension) { return dimension <= 0; })) {
      return SetError(error, "SPX compiler emitted an unbound RVC tensor");
    }
    const RVCPreparedResource &resource =
        resources[tensor.resource.bindlessIndex];
    if (resource.semantic != tensor.resource.semantic ||
        resource.shape != tensor.shape ||
        resource.byteStrides != tensor.byteStrides ||
        resource.byteSize != tensor.resource.byteSize) {
      return SetError(error, "SPX tensor/resource metadata diverged");
    }
    const auto [found, inserted] = semanticToTensor.emplace(
        tensor.resource.semantic, static_cast<uint32_t>(tensorIndex));
    if (!inserted && found->second != tensorIndex) {
      return SetError(error,
                      "producer/consumer resource did not alias one SPX tensor");
    }
  }

  for (const spx::OpIR &operation : graph.ops) {
    if (operation.inputBegin > graph.opInputs.size() ||
        operation.inputCount >
            graph.opInputs.size() - operation.inputBegin ||
        operation.outputBegin > graph.opOutputs.size() ||
        operation.outputCount >
            graph.opOutputs.size() - operation.outputBegin) {
      return SetError(error, "SPX graph tensor ranges are malformed");
    }
    for (uint32_t index = 0; index < operation.inputCount; ++index) {
      if (graph.opInputs[operation.inputBegin + index] >=
          graph.tensors.size()) {
        return SetError(error, "SPX graph input tensor is out of range");
      }
    }
    for (uint32_t index = 0; index < operation.outputCount; ++index) {
      if (graph.opOutputs[operation.outputBegin + index] >=
          graph.tensors.size()) {
        return SetError(error, "SPX graph output tensor is out of range");
      }
    }
  }
  return true;
}

uint64_t BuildFingerprint(const RVCExecutionResources &resources) {
  uint64_t hash = kFNVOffset;
  hash = HashString(hash, "stellaria.auralis.rvc.resources.v2");
  hash = HashU64(hash, resources.blockMilliseconds);
  hash = HashU64(hash, resources.realtimeShape.encoderFrames);
  hash = HashU64(hash, resources.realtimeShape.extraFrames);
  hash = HashU64(hash, resources.realtimeShape.blockFrames);
  hash = HashU64(hash, resources.realtimeShape.solaBufferFrames);
  hash = HashU64(hash, resources.realtimeShape.solaSearchFrames);
  hash = HashU64(hash, resources.realtimeShape.flowLookbackFrames);
  hash = HashU64(hash, resources.realtimeShape.synthesisFrames);
  hash = HashU64(hash, resources.contentFrames);
  hash = HashU64(hash, resources.flowFrames);
  hash = HashU64(hash, resources.returnFrames);
  hash = HashU64(hash, resources.synthesisFrames);
  hash = HashU64(hash, resources.emittedSamples);
  hash = HashU64(hash, resources.baseOutputSamples);
  hash = HashU64(hash, resources.outputSamples);
  for (const RVCPreparedResource &resource : resources.resources) {
    hash = HashU64(hash, resource.bindlessIndex);
    hash = HashU64(hash, static_cast<uint32_t>(resource.kind));
    hash = HashString(hash, resource.semantic);
    hash = HashString(hash, resource.name);
    hash = HashU64(hash, static_cast<uint32_t>(resource.dataType));
    hash = HashU64(hash, static_cast<uint32_t>(resource.layout));
    hash = HashU64(hash, resource.persistent);
    hash = HashU64(hash, resource.sourceTensorIndex);
    hash = HashU64(hash, resource.byteSize);
    for (int64_t dimension : resource.shape)
      hash = HashU64(hash, static_cast<uint64_t>(dimension));
    for (int64_t stride : resource.byteStrides)
      hash = HashU64(hash, static_cast<uint64_t>(stride));
    hash = HashBytes(hash, resource.initialData.data(),
                     resource.initialData.size());
  }
  hash = HashU64(hash, resources.executablePlan.planFingerprint);
  for (const spx::CompileTask &task : resources.compileRequest.tasks) {
    hash = HashString(hash, task.name);
    hash = HashString(hash, task.opFamily);
    for (const spx::ResourceRef &input : task.inputs)
      hash = HashU64(hash, input.bindlessIndex);
    for (const spx::ResourceRef &output : task.outputs)
      hash = HashU64(hash, output.bindlessIndex);
    for (uint32_t dependency : task.dependencies)
      hash = HashU64(hash, dependency);
  }
  return hash;
}

} // namespace

const RVCPreparedResource *
RVCExecutionResources::FindResource(std::string_view semantic) const {
  const auto found = std::find_if(
      resources.begin(), resources.end(),
      [semantic](const RVCPreparedResource &resource) {
        return resource.semantic == semantic;
      });
  return found == resources.end() ? nullptr : &*found;
}

bool RVCExecutionResourcePreparer::Prepare(
    const AuralisPackageIndex &package, const RVCModelPlan &modelPlan,
    RVCExecutionResources *resources, std::string *error) const {
  return Prepare(package, modelPlan, RVCExecutionPrepareOptions{}, resources,
                 error);
}

bool RVCExecutionResourcePreparer::Prepare(
    const AuralisPackageIndex &package, const RVCModelPlan &modelPlan,
    const RVCExecutionPrepareOptions &options,
    RVCExecutionResources *resources, std::string *error) const {
  if (!resources)
    return SetError(error, "RVC execution resource destination is null");
  *resources = {};
  if (error)
    error->clear();

  try {
    AuralisPackageReader reader;
    AuralisPackageIndex canonicalPackage;
    if (!reader.Open(package.root, &canonicalPackage, error))
      return false;
    if (!SamePackageIndex(package, canonicalPackage)) {
      return SetError(error,
                      "supplied .auralis package index failed revalidation");
    }
    resources->coverage.packageIndexRevalidated = true;

    RVCModelPlan canonicalPlan;
    std::string plannerError;
    if (!RVCModelPlanner{}.Build(canonicalPackage.model, options.realtimeShape,
                                 &canonicalPlan, &plannerError)) {
      return SetError(error, "cannot rebuild canonical RVC plan: " +
                                 plannerError);
    }
    if (!SameModelPlan(modelPlan, canonicalPlan)) {
      return SetError(error,
                      "supplied RVC model plan is not canonical for package");
    }

    RVCRealtimeShape resolvedRealtimeShape;
    if (!ResolveRVCRealtimeShape(options.realtimeShape,
                                 canonicalPlan.architecture.hopLength,
                                 &resolvedRealtimeShape, error)) {
      return false;
    }
    resources->realtimeShape = options.realtimeShape;
    resources->blockMilliseconds = resolvedRealtimeShape.blockMilliseconds;
    resources->contentFrames = resolvedRealtimeShape.encoderFrames;
    resources->flowFrames = resolvedRealtimeShape.flowFrames;
    resources->returnFrames = resolvedRealtimeShape.returnFrames;
    resources->synthesisFrames = resolvedRealtimeShape.synthesisFrames;
    resources->emittedSamples = resolvedRealtimeShape.emittedSamples;
    resources->baseOutputSamples =
        resolvedRealtimeShape.baseOutputSamples;
    resources->outputSamples = resolvedRealtimeShape.outputSamples;

    std::unordered_map<std::string, std::vector<int64_t>> resolvedShapes;
    if (!ResolveShapes(canonicalPlan, canonicalPackage.model,
                       resolvedRealtimeShape, &resolvedShapes, error)) {
      return false;
    }
    const auto audioShape = resolvedShapes.find("audio");
    if (audioShape == resolvedShapes.end() || audioShape->second.size() != 3u ||
        audioShape->second[2] != resources->outputSamples) {
      return SetError(error,
                      "resolved RVC audio output does not match return tail");
    }
    resources->coverage.dynamicShapesResolved = true;

    resources->resources.reserve(canonicalPlan.values.size() +
                                 canonicalPackage.tensors.size());
    std::unordered_map<std::string, uint32_t> semanticIndices;
    semanticIndices.reserve(canonicalPlan.values.size() +
                            canonicalPackage.tensors.size());

    for (const RVCPlanValue &value : canonicalPlan.values) {
      RVCPreparedResource resource;
      resource.bindlessIndex =
          static_cast<uint32_t>(resources->resources.size());
      resource.kind =
          value.modelInput
              ? RVCPreparedResourceKind::ModelInput
              : (value.modelOutput ? RVCPreparedResourceKind::ModelOutput
                                   : RVCPreparedResourceKind::Activation);
      resource.semantic = "activation:" + value.name;
      resource.name = value.name;
      resource.dataType = value.dataType;
      resource.layout = spx::TensorLayout::Contiguous;
      resource.shape = resolvedShapes.at(value.name);
      if (!ContiguousByteLayout(resource.shape, resource.dataType,
                                &resource.byteStrides,
                                &resource.byteSize) ||
          !CheckedAdd(resources->activationBytes, resource.byteSize,
                      &resources->activationBytes) ||
          resources->activationBytes > kMaximumPreparedActivationBytes ||
          !semanticIndices
               .emplace(resource.semantic, resource.bindlessIndex)
               .second) {
        return SetError(error,
                        "RVC activation resource exceeds safety contract");
      }
      resources->resources.push_back(std::move(resource));
    }

    std::vector<RVCPlanWeight> weights;
    weights.reserve(canonicalPackage.tensors.size());
    for (const RVCPlanOperator &operation : canonicalPlan.operators) {
      weights.insert(weights.end(), operation.weights.begin(),
                     operation.weights.end());
    }
    std::sort(weights.begin(), weights.end(),
              [](const RVCPlanWeight &lhs, const RVCPlanWeight &rhs) {
                return lhs.name < rhs.name;
              });
    if (weights.size() != canonicalPackage.tensors.size())
      return SetError(error, "RVC plan does not reference every package weight");

    std::vector<bool> sourceIndices(canonicalPackage.tensors.size(), false);
    for (const RVCPlanWeight &weight : weights) {
      const AuralisPackageTensor *tensor = nullptr;
      if (!ValidateWeight(canonicalPackage, weight, &tensor, error))
        return false;
      if (sourceIndices[weight.sourceTensorIndex])
        return SetError(error, "RVC package weight was prepared twice: " +
                                   weight.name);
      sourceIndices[weight.sourceTensorIndex] = true;

      RVCPreparedResource resource;
      resource.bindlessIndex =
          static_cast<uint32_t>(resources->resources.size());
      resource.kind = RVCPreparedResourceKind::Weight;
      resource.semantic = "weight:" + weight.name;
      resource.name = weight.name;
      resource.dataType = SPXDataType(tensor->dtype);
      resource.layout = spx::TensorLayout::Contiguous;
      resource.persistent = 1u;
      resource.sourceTensorIndex = weight.sourceTensorIndex;
      resource.shape.reserve(tensor->shape.size());
      for (uint64_t dimension : tensor->shape) {
        if (dimension == 0u ||
            dimension >
                static_cast<uint64_t>(kMaximumResolvedDimension)) {
          return SetError(error, "RVC weight dimension exceeds SPX limit");
        }
        resource.shape.push_back(static_cast<int64_t>(dimension));
      }
      if (!ContiguousByteLayout(resource.shape, resource.dataType,
                                &resource.byteStrides,
                                &resource.byteSize) ||
          resource.byteSize != tensor->byteCount ||
          !CheckedAdd(resources->persistentWeightBytes, resource.byteSize,
                      &resources->persistentWeightBytes) ||
          resources->persistentWeightBytes > kMaximumPreparedWeightBytes ||
          !semanticIndices
               .emplace(resource.semantic, resource.bindlessIndex)
               .second ||
          !reader.ReadTensor(canonicalPackage, tensor->name,
                             &resource.initialData, error) ||
          resource.initialData.size() != resource.byteSize) {
        return SetError(error,
                        "RVC weight payload failed preparation: " +
                            weight.name);
      }
      resources->resources.push_back(std::move(resource));
    }
    if (!std::all_of(sourceIndices.begin(), sourceIndices.end(),
                     [](bool used) { return used; })) {
      return SetError(error, "RVC package contains an unprepared weight");
    }
    resources->coverage.weightsLoadedAndVerified = true;

    resources->compileRequest = canonicalPlan.loweringRequest;
    for (spx::CompileTask &task : resources->compileRequest.tasks) {
      uint64_t persistentBytes = 0;
      uint64_t workingSetBytes = 0;
      auto bind = [&](spx::ResourceRef *reference,
                      bool output) -> bool {
        if (!reference)
          return false;
        const auto found = semanticIndices.find(reference->semantic);
        if (found == semanticIndices.end() ||
            found->second >= resources->resources.size())
          return false;
        const RVCPreparedResource &resource =
            resources->resources[found->second];
        *reference = MakeResourceRef(resource);
        if (resource.persistent) {
          return CheckedAdd(persistentBytes, resource.byteSize,
                            &persistentBytes);
        }
        // Count outputs plus model inputs as the task-local live set; repeated
        // activation inputs are not persistent.
        if (output ||
            resource.kind == RVCPreparedResourceKind::ModelInput) {
          return CheckedAdd(workingSetBytes, resource.byteSize,
                            &workingSetBytes);
        }
        return true;
      };
      for (spx::ResourceRef &input : task.inputs) {
        if (!bind(&input, false))
          return SetError(error, "cannot bind RVC task input resource");
      }
      for (spx::ResourceRef &output : task.outputs) {
        if (!bind(&output, true))
          return SetError(error, "cannot bind RVC task output resource");
      }
      task.analysisHints.persistentBytes = persistentBytes;
      task.analysisHints.workingSetBytes = workingSetBytes;
      task.analysisHints.weightVersion =
          canonicalPackage.model.name + ":" +
          canonicalPackage.model.version;
      task.timingHints.periodMs =
          static_cast<float>(resources->blockMilliseconds);
      // Keep admission's quality fallback at the M2+ hard gate. The 90 ms
      // M4-class target is measured independently and must not make the
      // compatibility/correctness path truncate on a valid slower device.
      task.timingHints.deadlineMs = 130.0f;
      task.timingHints.maxQueueDelayMs = 4.0f;
      task.timingHints.maxJitterMs = 2.0f;
      task.timingHints.maxInFlight = 2u;
      task.frameBudgetMs = 90.0f;
      task.estimatedOps = std::max<uint64_t>(1u, workingSetBytes / 2u);
    }
    resources->coverage.compileRequestBound = true;

    spx::Compiler compiler;
    resources->graph = compiler.Compile(resources->compileRequest);
    if (!ValidateBoundGraph(resources->compileRequest, resources->graph,
                            resources->resources, error)) {
      return false;
    }
    resources->coverage.graphCompiled = true;

    spx::ScheduleRequest schedule;
    schedule.graph = resources->graph;
    schedule.frameBudgetMs = 90.0f;
    schedule.maxWorkingSetBytes =
        resources->activationBytes + resources->persistentWeightBytes;
    schedule.preferGraphCapture = 1u;
    resources->executablePlan = spx::Scheduler{}.BuildPlan(schedule);
    if (resources->executablePlan.valid == 0u ||
        resources->executablePlan.nodes.size() !=
            resources->graph.ops.size() ||
        resources->executablePlan.topologicalOrder.size() !=
            resources->graph.ops.size()) {
      return SetError(error, "SPX scheduler rejected bound RVC graph: " +
                                 resources->executablePlan.diagnosticSummary);
    }
    resources->coverage.schedulerPlanBuilt = true;

    resources->coverage.totalOperatorBoundaries =
        static_cast<uint32_t>(canonicalPlan.operators.size());
    std::set<std::string> unsupported;
    for (const RVCPlanOperator &operation : canonicalPlan.operators) {
      if (IsUnsupportedBoundary(operation)) {
        ++resources->coverage.unsupportedOperatorBoundaries;
        unsupported.insert(UnsupportedFamilyName(operation));
      } else {
        ++resources->coverage.directOperatorBoundaries;
      }
    }
    resources->coverage.unsupportedOperatorFamilies.assign(
        unsupported.begin(), unsupported.end());
    resources->coverage.backendPrepareAttempted = false;
    resources->coverage.backendPrepared = false;
    resources->coverage.executionReady = false;

    resources->deterministicFingerprint = BuildFingerprint(*resources);

    // Scheduler validity proves DAG/scheduling integrity only. Seal this
    // resource-only plan so Executor cannot mistake it for a backend-prepared
    // executable while composite/random boundaries remain.
    resources->executablePlan.valid = 0u;
    std::ostringstream diagnostic;
    diagnostic
        << "resource_bound=yes scheduler_plan_built=yes backend_prepare=no "
        << "execution_ready=no unsupported_boundaries="
        << resources->coverage.unsupportedOperatorBoundaries;
    if (!resources->coverage.unsupportedOperatorFamilies.empty()) {
      diagnostic << " families=";
      for (size_t index = 0;
           index < resources->coverage.unsupportedOperatorFamilies.size();
           ++index) {
        if (index)
          diagnostic << ',';
        diagnostic
            << resources->coverage.unsupportedOperatorFamilies[index];
      }
    }
    resources->executablePlan.diagnosticSummary = diagnostic.str();
    return true;
  } catch (const std::bad_alloc &) {
    return SetError(error, "RVC resource preparation exhausted memory");
  } catch (const std::exception &exception) {
    return SetError(error, std::string("RVC resource preparation failed: ") +
                               exception.what());
  }
}

} // namespace auralis
