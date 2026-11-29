#include "RVCCompositeLowerer.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <functional>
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
constexpr float kWeightNormEpsilon = 1.0e-12f;
constexpr uint32_t kMaximumLoweredTasks = 1u << 20;
constexpr uint32_t kMaximumLoweredResources = 1u << 21;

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
      (lhs != 0u && rhs > std::numeric_limits<uint64_t>::max() / lhs)) {
    return false;
  }
  *result = lhs * rhs;
  return true;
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

bool ContiguousLayout(const std::vector<int64_t> &shape,
                      spx::TensorDataType dataType,
                      std::vector<int64_t> *byteStrides, uint64_t *byteSize) {
  if (!byteStrides || !byteSize || shape.empty())
    return false;
  const uint32_t elementBytes = DataTypeByteWidth(dataType);
  if (elementBytes == 0u)
    return false;
  byteStrides->assign(shape.size(), 0);
  uint64_t stride = elementBytes;
  for (size_t axis = shape.size(); axis > 0u; --axis) {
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

bool ElementCount(const std::vector<int64_t> &shape, uint64_t *count) {
  if (!count || shape.empty())
    return false;
  uint64_t value = 1u;
  for (int64_t dimension : shape) {
    if (dimension <= 0 ||
        !CheckedMultiply(value, static_cast<uint64_t>(dimension), &value)) {
      return false;
    }
  }
  *count = value;
  return true;
}

std::string CanonicalFamily(std::string_view family) {
  std::string result;
  result.reserve(family.size());
  for (char character : family) {
    if ((character >= 'A' && character <= 'Z') ||
        (character >= 'a' && character <= 'z') ||
        (character >= '0' && character <= '9')) {
      result.push_back(character >= 'A' && character <= 'Z'
                           ? static_cast<char>(character - 'A' + 'a')
                           : character);
    }
  }
  return result;
}

bool EndsWith(std::string_view value, std::string_view suffix) {
  return value.size() >= suffix.size() &&
         value.substr(value.size() - suffix.size()) == suffix;
}

bool LooksLikeWeightG(const spx::ResourceRef &reference) {
  return EndsWith(reference.semantic, ".weight_g");
}

bool LooksLikeWeightV(const spx::ResourceRef &reference) {
  return EndsWith(reference.semantic, ".weight_v");
}

bool HasTrailingWeightNormPair(const spx::CompileTask &task) {
  return task.inputs.size() >= 3u &&
         LooksLikeWeightG(task.inputs[task.inputs.size() - 2u]) &&
         LooksLikeWeightV(task.inputs.back());
}

enum class TaskLoweringKind : uint8_t {
  PassThrough,
  ExplicitWeightNormMaterialize,
  WeightNormConv1D,
  WeightNormConvTranspose1D,
  FusedAddTanhSigmoid,
  RelativeSelfAttention,
  LinearInterpolation,
};

TaskLoweringKind ClassifyTask(const spx::CompileTask &task) {
  const std::string family = CanonicalFamily(task.opFamily);
  if (family == "weightnormmaterialize")
    return TaskLoweringKind::ExplicitWeightNormMaterialize;
  if (family == "weightnormconv1d")
    return TaskLoweringKind::WeightNormConv1D;
  if (family == "fusedaddtanhsigmoid")
    return TaskLoweringKind::FusedAddTanhSigmoid;
  if (family == "interpolate1dlinear")
    return TaskLoweringKind::LinearInterpolation;
  if (family == "relativeselfattention" && task.inputs.size() == 12u &&
      task.outputs.size() == 1u)
    return TaskLoweringKind::RelativeSelfAttention;
  if ((family == "convtranspose1d" || family == "deconv1d") &&
      HasTrailingWeightNormPair(task)) {
    return TaskLoweringKind::WeightNormConvTranspose1D;
  }
  return TaskLoweringKind::PassThrough;
}

bool SameResourceMetadata(const spx::ResourceRef &reference,
                          const RVCPreparedResource &resource) {
  return reference.bindlessIndex == resource.bindlessIndex &&
         reference.byteOffset == 0u &&
         reference.byteSize == resource.byteSize &&
         reference.semantic == resource.semantic &&
         reference.dataType == resource.dataType &&
         reference.layout == resource.layout &&
         reference.shape == resource.shape &&
         reference.byteStrides == resource.byteStrides &&
         reference.persistent == resource.persistent;
}

bool ValidateResource(const RVCPreparedResource &resource, size_t index,
                      std::string *error) {
  uint64_t expectedBytes = 0u;
  std::vector<int64_t> expectedStrides;
  if (resource.bindlessIndex != index || resource.bindlessIndex == UINT32_MAX ||
      resource.semantic.empty() || resource.name.empty() ||
      !ContiguousLayout(resource.shape, resource.dataType, &expectedStrides,
                        &expectedBytes) ||
      resource.layout != spx::TensorLayout::Contiguous ||
      resource.byteStrides != expectedStrides ||
      resource.byteSize != expectedBytes) {
    return SetError(error, "RVC composite source contains an invalid resource");
  }
  if (resource.persistent != 0u &&
      resource.initialData.size() != resource.byteSize) {
    return SetError(
        error,
        "persistent RVC composite source resource has no complete payload");
  }
  if (resource.persistent == 0u && !resource.initialData.empty()) {
    return SetError(error,
                    "activation RVC composite source unexpectedly owns bytes");
  }
  return true;
}

bool ValidateSource(const RVCExecutionResources &source,
                    std::vector<uint32_t> *inputUseCounts, std::string *error) {
  if (!inputUseCounts || source.resources.empty() ||
      source.compileRequest.tasks.empty() ||
      source.resources.size() > kMaximumLoweredResources ||
      source.compileRequest.tasks.size() > kMaximumLoweredTasks) {
    return SetError(error, "RVC composite source is empty or exceeds limits");
  }
  inputUseCounts->assign(source.resources.size(), 0u);
  std::unordered_set<std::string> semantics;
  semantics.reserve(source.resources.size());
  for (size_t index = 0; index < source.resources.size(); ++index) {
    const RVCPreparedResource &resource = source.resources[index];
    if (!ValidateResource(resource, index, error) ||
        !semantics.insert(resource.semantic).second) {
      return SetError(error,
                      "RVC composite source resource identity is ambiguous");
    }
  }
  for (size_t taskIndex = 0; taskIndex < source.compileRequest.tasks.size();
       ++taskIndex) {
    const spx::CompileTask &task = source.compileRequest.tasks[taskIndex];
    if (task.name.empty() || task.opFamily.empty() || task.outputs.empty()) {
      return SetError(error, "RVC composite source task is incomplete");
    }
    for (uint32_t dependency : task.dependencies) {
      if (dependency >= source.compileRequest.tasks.size() ||
          dependency == taskIndex) {
        return SetError(error,
                        "RVC composite source dependency is out of range");
      }
    }
    for (const spx::ResourceRef &input : task.inputs) {
      if (input.bindlessIndex >= source.resources.size() ||
          !SameResourceMetadata(input, source.resources[input.bindlessIndex])) {
        return SetError(error,
                        "RVC composite source input binding is inconsistent");
      }
      if ((*inputUseCounts)[input.bindlessIndex] ==
          std::numeric_limits<uint32_t>::max()) {
        return SetError(error, "RVC composite input use count overflow");
      }
      ++(*inputUseCounts)[input.bindlessIndex];
    }
    for (const spx::ResourceRef &output : task.outputs) {
      if (output.bindlessIndex >= source.resources.size() ||
          !SameResourceMetadata(output,
                                source.resources[output.bindlessIndex])) {
        return SetError(error,
                        "RVC composite source output binding is inconsistent");
      }
    }
  }
  return true;
}

uint16_t ReadU16(const uint8_t *bytes) {
  return static_cast<uint16_t>(bytes[0]) |
         static_cast<uint16_t>(static_cast<uint16_t>(bytes[1]) << 8u);
}

uint32_t ReadU32(const uint8_t *bytes) {
  return static_cast<uint32_t>(bytes[0]) |
         (static_cast<uint32_t>(bytes[1]) << 8u) |
         (static_cast<uint32_t>(bytes[2]) << 16u) |
         (static_cast<uint32_t>(bytes[3]) << 24u);
}

float HalfToFloat(uint16_t half) {
  const uint32_t sign = static_cast<uint32_t>(half & 0x8000u) << 16u;
  const uint32_t exponent = (half >> 10u) & 0x1fu;
  uint32_t mantissa = half & 0x03ffu;
  uint32_t bits = 0u;
  if (exponent == 0u) {
    if (mantissa == 0u) {
      bits = sign;
    } else {
      int32_t unbiasedExponent = -14;
      while ((mantissa & 0x0400u) == 0u) {
        mantissa <<= 1u;
        --unbiasedExponent;
      }
      mantissa &= 0x03ffu;
      bits = sign | (static_cast<uint32_t>(unbiasedExponent + 127) << 23u) |
             (mantissa << 13u);
    }
  } else if (exponent == 0x1fu) {
    bits = sign | 0x7f800000u | (mantissa << 13u);
  } else {
    bits = sign | ((exponent + 112u) << 23u) | (mantissa << 13u);
  }
  return std::bit_cast<float>(bits);
}

uint16_t FloatToHalf(float value) {
  const uint32_t bits = std::bit_cast<uint32_t>(value);
  const uint32_t sign = (bits >> 16u) & 0x8000u;
  const uint32_t exponent = (bits >> 23u) & 0xffu;
  const uint32_t mantissa = bits & 0x7fffffu;
  if (exponent == 0xffu) {
    if (mantissa == 0u)
      return static_cast<uint16_t>(sign | 0x7c00u);
    uint16_t payload = static_cast<uint16_t>(mantissa >> 13u);
    if (payload == 0u)
      payload = 1u;
    return static_cast<uint16_t>(sign | 0x7c00u | payload);
  }
  int32_t halfExponent = static_cast<int32_t>(exponent) - 127 + 15;
  if (halfExponent >= 31)
    return static_cast<uint16_t>(sign | 0x7c00u);
  if (halfExponent <= 0) {
    if (halfExponent < -10)
      return static_cast<uint16_t>(sign);
    const uint32_t subnormal = mantissa | 0x800000u;
    const uint32_t shift = static_cast<uint32_t>(14 - halfExponent);
    uint32_t rounded = subnormal >> shift;
    const uint32_t remainderMask = (1u << shift) - 1u;
    const uint32_t remainder = subnormal & remainderMask;
    const uint32_t halfway = 1u << (shift - 1u);
    if (remainder > halfway || (remainder == halfway && (rounded & 1u)))
      ++rounded;
    return static_cast<uint16_t>(sign | rounded);
  }
  uint32_t roundedMantissa = mantissa >> 13u;
  const uint32_t remainder = mantissa & 0x1fffu;
  if (remainder > 0x1000u || (remainder == 0x1000u && (roundedMantissa & 1u))) {
    ++roundedMantissa;
    if (roundedMantissa == 0x400u) {
      roundedMantissa = 0u;
      ++halfExponent;
      if (halfExponent >= 31)
        return static_cast<uint16_t>(sign | 0x7c00u);
    }
  }
  return static_cast<uint16_t>(
      sign | (static_cast<uint32_t>(halfExponent) << 10u) | roundedMantissa);
}

bool ReadFloatingElement(const RVCPreparedResource &resource, uint64_t index,
                         float *value) {
  if (!value)
    return false;
  if (resource.dataType == spx::TensorDataType::Float16) {
    const uint64_t offset = index * 2u;
    if (offset > resource.initialData.size() ||
        resource.initialData.size() - offset < 2u) {
      return false;
    }
    *value = HalfToFloat(ReadU16(resource.initialData.data() + offset));
    return true;
  }
  if (resource.dataType == spx::TensorDataType::Float32) {
    const uint64_t offset = index * 4u;
    if (offset > resource.initialData.size() ||
        resource.initialData.size() - offset < 4u) {
      return false;
    }
    *value =
        std::bit_cast<float>(ReadU32(resource.initialData.data() + offset));
    return true;
  }
  return false;
}

bool WriteFloatingElement(spx::TensorDataType dataType, uint64_t index,
                          float value, std::vector<uint8_t> *bytes) {
  if (!bytes || !std::isfinite(value))
    return false;
  if (dataType == spx::TensorDataType::Float16) {
    const uint64_t offset = index * 2u;
    if (offset > bytes->size() || bytes->size() - offset < 2u)
      return false;
    const uint16_t half = FloatToHalf(value);
    (*bytes)[offset] = static_cast<uint8_t>(half & 0xffu);
    (*bytes)[offset + 1u] = static_cast<uint8_t>(half >> 8u);
    return true;
  }
  if (dataType == spx::TensorDataType::Float32) {
    const uint64_t offset = index * 4u;
    if (offset > bytes->size() || bytes->size() - offset < 4u)
      return false;
    const uint32_t bits = std::bit_cast<uint32_t>(value);
    (*bytes)[offset] = static_cast<uint8_t>(bits & 0xffu);
    (*bytes)[offset + 1u] = static_cast<uint8_t>((bits >> 8u) & 0xffu);
    (*bytes)[offset + 2u] = static_cast<uint8_t>((bits >> 16u) & 0xffu);
    (*bytes)[offset + 3u] = static_cast<uint8_t>((bits >> 24u) & 0xffu);
    return true;
  }
  return false;
}

bool MaterializeWeightNormBytes(const RVCPreparedResource &weightG,
                                const RVCPreparedResource &weightV,
                                std::vector<uint8_t> *materialized,
                                std::string *error) {
  if (!materialized ||
      (weightV.dataType != spx::TensorDataType::Float16 &&
       weightV.dataType != spx::TensorDataType::Float32) ||
      weightG.dataType != weightV.dataType || weightV.shape.size() < 2u ||
      weightG.shape.size() != weightV.shape.size() ||
      weightG.shape[0] != weightV.shape[0] ||
      weightG.initialData.size() != weightG.byteSize ||
      weightV.initialData.size() != weightV.byteSize) {
    return SetError(error, "WeightNorm g/v metadata is invalid");
  }
  for (size_t axis = 1u; axis < weightG.shape.size(); ++axis) {
    if (weightG.shape[axis] != 1)
      return SetError(error, "WeightNorm g must be [channels,1,...]");
  }
  uint64_t vectorElements = 0u;
  uint64_t scaleElements = 0u;
  if (!ElementCount(weightV.shape, &vectorElements) ||
      !ElementCount(weightG.shape, &scaleElements) ||
      scaleElements != static_cast<uint64_t>(weightV.shape[0]) ||
      vectorElements % scaleElements != 0u) {
    return SetError(error, "WeightNorm g/v element counts disagree");
  }
  const uint64_t rowWidth = vectorElements / scaleElements;
  materialized->assign(static_cast<size_t>(weightV.byteSize), 0u);
  for (uint64_t channel = 0u; channel < scaleElements; ++channel) {
    float scale = 0.0f;
    if (!ReadFloatingElement(weightG, channel, &scale) ||
        !std::isfinite(scale)) {
      return SetError(error, "WeightNorm g contains a non-finite value");
    }
    float squaredNorm = 0.0f;
    const uint64_t base = channel * rowWidth;
    for (uint64_t column = 0u; column < rowWidth; ++column) {
      float value = 0.0f;
      if (!ReadFloatingElement(weightV, base + column, &value) ||
          !std::isfinite(value)) {
        return SetError(error, "WeightNorm v contains a non-finite value");
      }
      squaredNorm += value * value;
    }
    if (!std::isfinite(squaredNorm)) {
      return SetError(error, "WeightNorm squared norm overflowed");
    }
    const float denominator = std::sqrt(squaredNorm + kWeightNormEpsilon);
    if (!(denominator > 0.0f) || !std::isfinite(denominator))
      return SetError(error, "WeightNorm vector has no finite norm");
    const float multiplier = scale / denominator;
    if (!std::isfinite(multiplier))
      return SetError(error, "WeightNorm multiplier is non-finite");
    for (uint64_t column = 0u; column < rowWidth; ++column) {
      float value = 0.0f;
      if (!ReadFloatingElement(weightV, base + column, &value) ||
          !WriteFloatingElement(weightV.dataType, base + column,
                                value * multiplier, materialized)) {
        return SetError(error, "WeightNorm materialized value is invalid");
      }
    }
  }
  return true;
}

spx::ResourceRef MakeResourceRef(const RVCPreparedResource &resource) {
  spx::ResourceRef reference;
  reference.bindlessIndex = resource.bindlessIndex;
  reference.byteOffset = 0u;
  reference.byteSize = resource.byteSize;
  reference.semantic = resource.semantic;
  reference.dataType = resource.dataType;
  reference.layout = resource.layout;
  reference.shape = resource.shape;
  reference.byteStrides = resource.byteStrides;
  reference.persistent = resource.persistent;
  return reference;
}

uint64_t WeightNormPairKey(uint32_t g, uint32_t v) {
  return (static_cast<uint64_t>(g) << 32u) | static_cast<uint64_t>(v);
}

class StaticWeightMaterializer {
public:
  StaticWeightMaterializer(std::vector<RVCPreparedResource> *resources,
                           const std::vector<uint32_t> *inputUseCounts,
                           RVCCompositeLoweringCoverage *coverage,
                           std::string *error)
      : m_resources(resources), m_inputUseCounts(inputUseCounts),
        m_coverage(coverage), m_error(error) {}

  bool MaterializeToExisting(const spx::ResourceRef &gReference,
                             const spx::ResourceRef &vReference,
                             const spx::ResourceRef &outputReference,
                             spx::ResourceRef *materializedReference) {
    if (!materializedReference ||
        !ValidatePairReferences(gReference, vReference) ||
        outputReference.bindlessIndex >= m_resources->size()) {
      return SetError(m_error,
                      "explicit WeightNormMaterialize binding is invalid");
    }
    RVCPreparedResource &output = (*m_resources)[outputReference.bindlessIndex];
    const RVCPreparedResource &g = (*m_resources)[gReference.bindlessIndex];
    const RVCPreparedResource &v = (*m_resources)[vReference.bindlessIndex];
    if (output.shape != v.shape || output.dataType != v.dataType ||
        output.byteSize != v.byteSize) {
      return SetError(m_error,
                      "explicit WeightNormMaterialize output does not match v");
    }
    std::vector<uint8_t> bytes;
    if (!MaterializeWeightNormBytes(g, v, &bytes, m_error))
      return false;
    output.kind = RVCPreparedResourceKind::Weight;
    output.persistent = 1u;
    output.sourceTensorIndex = UINT32_MAX;
    output.initialData = std::move(bytes);
    *materializedReference = MakeResourceRef(output);
    m_cache[WeightNormPairKey(gReference.bindlessIndex,
                              vReference.bindlessIndex)] =
        *materializedReference;
    ++m_coverage->staticWeightNormMaterializations;
    return true;
  }

  bool MaterializeForConvolution(const spx::ResourceRef &gReference,
                                 const spx::ResourceRef &vReference,
                                 spx::ResourceRef *materializedReference) {
    if (!materializedReference ||
        !ValidatePairReferences(gReference, vReference)) {
      return SetError(m_error, "convolution WeightNorm binding is invalid");
    }
    const uint64_t key =
        WeightNormPairKey(gReference.bindlessIndex, vReference.bindlessIndex);
    const auto cached = m_cache.find(key);
    if (cached != m_cache.end()) {
      *materializedReference = cached->second;
      return true;
    }

    const RVCPreparedResource &g = (*m_resources)[gReference.bindlessIndex];
    const RVCPreparedResource &v = (*m_resources)[vReference.bindlessIndex];
    std::vector<uint8_t> bytes;
    if (!MaterializeWeightNormBytes(g, v, &bytes, m_error))
      return false;

    const std::string vectorName = v.name;
    const std::string semantic =
        "weight:materialized/" +
        (vectorName.empty() ? std::to_string(v.bindlessIndex) : vectorName);
    if (std::any_of(m_resources->begin(), m_resources->end(),
                    [&](const RVCPreparedResource &resource) {
                      return resource.semantic == semantic;
                    })) {
      return SetError(m_error,
                      "materialized WeightNorm semantic already exists");
    }

    uint32_t targetIndex = UINT32_MAX;
    if (v.bindlessIndex < m_inputUseCounts->size() &&
        (*m_inputUseCounts)[v.bindlessIndex] == 1u) {
      targetIndex = v.bindlessIndex;
    } else {
      if (m_resources->size() >= kMaximumLoweredResources)
        return SetError(m_error, "materialized WeightNorm resource overflow");
      targetIndex = static_cast<uint32_t>(m_resources->size());
      m_resources->push_back(v);
      (*m_resources)[targetIndex].bindlessIndex = targetIndex;
    }

    RVCPreparedResource &target = (*m_resources)[targetIndex];
    target.kind = RVCPreparedResourceKind::Weight;
    target.semantic = semantic;
    target.name = "materialized/" + vectorName;
    target.persistent = 1u;
    target.sourceTensorIndex = UINT32_MAX;
    target.initialData = std::move(bytes);
    *materializedReference = MakeResourceRef(target);
    m_cache.emplace(key, *materializedReference);
    ++m_coverage->staticWeightNormMaterializations;
    return true;
  }

private:
  bool ValidatePairReferences(const spx::ResourceRef &gReference,
                              const spx::ResourceRef &vReference) const {
    if (!m_resources || !m_inputUseCounts || !m_coverage ||
        gReference.bindlessIndex >= m_resources->size() ||
        vReference.bindlessIndex >= m_resources->size()) {
      return false;
    }
    const RVCPreparedResource &g = (*m_resources)[gReference.bindlessIndex];
    const RVCPreparedResource &v = (*m_resources)[vReference.bindlessIndex];
    return SameResourceMetadata(gReference, g) &&
           SameResourceMetadata(vReference, v) && g.persistent != 0u &&
           v.persistent != 0u;
  }

  std::vector<RVCPreparedResource> *m_resources = nullptr;
  const std::vector<uint32_t> *m_inputUseCounts = nullptr;
  RVCCompositeLoweringCoverage *m_coverage = nullptr;
  std::string *m_error = nullptr;
  std::unordered_map<uint64_t, spx::ResourceRef> m_cache;
};

bool RefreshReference(const std::vector<RVCPreparedResource> &resources,
                      spx::ResourceRef *reference, std::string *error) {
  if (!reference || reference->bindlessIndex >= resources.size())
    return SetError(error, "lowered RVC reference is out of range");
  *reference = MakeResourceRef(resources[reference->bindlessIndex]);
  return true;
}

bool RefreshTaskReferences(const std::vector<RVCPreparedResource> &resources,
                           spx::CompileTask *task, std::string *error) {
  if (!task)
    return false;
  for (spx::ResourceRef &input : task->inputs) {
    if (!RefreshReference(resources, &input, error))
      return false;
  }
  for (spx::ResourceRef &output : task->outputs) {
    if (!RefreshReference(resources, &output, error))
      return false;
  }
  return true;
}

spx::OpAttribute IntegerAttribute(std::string name, int64_t value) {
  spx::OpAttribute attribute;
  attribute.name = std::move(name);
  attribute.kind = spx::AttributeValueKind::Integer;
  attribute.integerValue = value;
  return attribute;
}

spx::OpAttribute IntegerListAttribute(std::string name,
                                      std::vector<int64_t> values) {
  spx::OpAttribute attribute;
  attribute.name = std::move(name);
  attribute.kind = spx::AttributeValueKind::IntegerList;
  attribute.integerList = std::move(values);
  return attribute;
}

spx::OpAttribute StringAttribute(std::string name, std::string value) {
  spx::OpAttribute attribute;
  attribute.name = std::move(name);
  attribute.kind = spx::AttributeValueKind::String;
  attribute.stringValue = std::move(value);
  return attribute;
}

void ConfigureTaskAccounting(spx::CompileTask *task) {
  if (!task)
    return;
  uint64_t persistentBytes = 0u;
  uint64_t workingSetBytes = 0u;
  for (const spx::ResourceRef &input : task->inputs) {
    if (input.persistent != 0u)
      CheckedAdd(persistentBytes, input.byteSize, &persistentBytes);
  }
  for (const spx::ResourceRef &output : task->outputs) {
    if (output.persistent == 0u)
      CheckedAdd(workingSetBytes, output.byteSize, &workingSetBytes);
  }
  task->analysisHints.persistentBytes = persistentBytes;
  task->analysisHints.workingSetBytes = workingSetBytes;
  task->analysisHints.homogeneousBatchKey = task->opFamily;
  task->estimatedOps = std::max<uint64_t>(1u, workingSetBytes / 2u);
}

bool BroadcastShape(const std::vector<int64_t> &lhs,
                    const std::vector<int64_t> &rhs,
                    std::vector<int64_t> *result) {
  if (!result || lhs.empty() || rhs.empty())
    return false;
  const size_t rank = std::max(lhs.size(), rhs.size());
  result->assign(rank, 1);
  for (size_t offset = 0u; offset < rank; ++offset) {
    const int64_t a = offset < lhs.size() ? lhs[lhs.size() - 1u - offset] : 1;
    const int64_t b = offset < rhs.size() ? rhs[rhs.size() - 1u - offset] : 1;
    if (a <= 0 || b <= 0 || (a != b && a != 1 && b != 1))
      return false;
    (*result)[rank - 1u - offset] = std::max(a, b);
  }
  return true;
}

std::optional<size_t> NormalizeAxis(int64_t axis, size_t rank) {
  if (rank == 0u)
    return std::nullopt;
  if (axis < 0)
    axis += static_cast<int64_t>(rank);
  if (axis < 0 || axis >= static_cast<int64_t>(rank))
    return std::nullopt;
  return static_cast<size_t>(axis);
}

RVCPreparedResource MakeActivationResource(uint32_t bindlessIndex,
                                           std::string semantic,
                                           std::string name,
                                           spx::TensorDataType dataType,
                                           const std::vector<int64_t> &shape) {
  RVCPreparedResource resource;
  resource.bindlessIndex = bindlessIndex;
  resource.kind = RVCPreparedResourceKind::Activation;
  resource.semantic = std::move(semantic);
  resource.name = std::move(name);
  resource.dataType = dataType;
  resource.layout = spx::TensorLayout::Contiguous;
  resource.shape = shape;
  ContiguousLayout(resource.shape, resource.dataType, &resource.byteStrides,
                   &resource.byteSize);
  return resource;
}

bool AppendActivation(std::vector<RVCPreparedResource> *resources,
                      const std::string &taskName, const std::string &suffix,
                      spx::TensorDataType dataType,
                      const std::vector<int64_t> &shape,
                      spx::ResourceRef *reference, std::string *error) {
  if (!resources || !reference ||
      resources->size() >= kMaximumLoweredResources) {
    return SetError(error, "fused-gate activation resource limit exceeded");
  }
  const std::string semantic = "activation:lowered/" + taskName + "/" + suffix;
  if (std::any_of(resources->begin(), resources->end(),
                  [&](const RVCPreparedResource &resource) {
                    return resource.semantic == semantic;
                  })) {
    return SetError(error, "fused-gate activation semantic is not unique");
  }
  RVCPreparedResource resource =
      MakeActivationResource(static_cast<uint32_t>(resources->size()), semantic,
                             taskName + "." + suffix, dataType, shape);
  if (resource.byteSize == 0u)
    return SetError(error, "fused-gate activation shape is invalid");
  resources->push_back(std::move(resource));
  *reference = MakeResourceRef(resources->back());
  return true;
}

spx::CompileTask DerivedTask(const spx::CompileTask &source, std::string suffix,
                             std::string family) {
  spx::CompileTask task = source;
  task.name += "." + suffix;
  task.opFamily = std::move(family);
  task.inputs.clear();
  task.outputs.clear();
  task.dependencies.clear();
  task.attributes.clear();
  task.allowImplicitSequentialDependency = 0u;
  task.fusionGroup += ".fused_gate_p1";
  return task;
}

// Interpolation is a sparse linear map of the final contiguous dimension.
// Reuse the existing audited Linear ABI rather than routing a shape-changing
// operation to the identity artifact. The dense representation is deliberately
// bounded; large windows need a separately qualified sampling implementation.
bool RewriteLinearInterpolation(
    const spx::CompileTask &source, const std::vector<uint32_t> &dependencies,
    std::vector<RVCPreparedResource> *resources, uint64_t *staticElements,
    spx::CompileTask *task,
    std::string *error) {
  if (!resources || !staticElements || !task || source.inputs.size() != 1 ||
      source.outputs.size() != 1 || source.attributes.size() != 3)
    return SetError(error, "linear interpolation signature is unsupported");
  const auto &input = source.inputs.front();
  const auto &output = source.outputs.front();
  if (input.dataType != spx::TensorDataType::Float16 ||
      output.dataType != spx::TensorDataType::Float16 ||
      input.shape.size() != 3 || output.shape.size() != 3 ||
      input.shape[0] != output.shape[0] || input.shape[1] != output.shape[1])
    return SetError(error, "linear interpolation requires matching FP16 NCT batch/channels");
  const int64_t inputFrames = input.shape[2], outputFrames = output.shape[2];
  int64_t align = -1;
  bool modeSeen = false, sizeSeen = false, alignSeen = false;
  for (const auto &attribute : source.attributes) {
    if (attribute.name == "mode" && !modeSeen &&
        attribute.kind == spx::AttributeValueKind::String &&
        attribute.stringValue == "linear") {
      modeSeen = true;
    } else if (attribute.name == "size" && !sizeSeen &&
               attribute.kind == spx::AttributeValueKind::Integer &&
               attribute.integerValue == outputFrames) {
      sizeSeen = true;
    } else if (attribute.name == "align_corners" && !alignSeen &&
               attribute.kind == spx::AttributeValueKind::Integer &&
               (attribute.integerValue == 0 || attribute.integerValue == 1)) {
      alignSeen = true;
      align = attribute.integerValue;
    } else {
      return SetError(error, "linear interpolation attributes are ambiguous or incompatible");
    }
  }
  if (!modeSeen || !sizeSeen || !alignSeen || inputFrames <= 0 || outputFrames <= 0)
    return SetError(error, "linear interpolation extent or mode is unavailable");
  *task = source;
  task->dependencies = dependencies;
  if (inputFrames == outputFrames)
    return RefreshTaskReferences(*resources, task, error);

  constexpr uint64_t maximumCoefficients = 64ull * 1024 * 1024;
  uint64_t count = 0, required = 0;
  if (!CheckedMultiply(uint64_t(inputFrames), uint64_t(outputFrames), &count) ||
      !CheckedAdd(count, uint64_t(outputFrames), &required) ||
      *staticElements > maximumCoefficients ||
      required > maximumCoefficients - *staticElements)
    return SetError(error, "linear interpolation exceeds the shared 128 MiB static coefficient/bias budget; no identity fallback");
  *staticElements += required;

  spx::ResourceRef weights, bias;
  if (!AppendActivation(resources, source.name, "linear_weights",
                        spx::TensorDataType::Float16, {outputFrames, inputFrames},
                        &weights, error) ||
      !AppendActivation(resources, source.name, "linear_bias",
                        spx::TensorDataType::Float16, {outputFrames}, &bias, error))
    return false;
  for (const auto &reference : {weights, bias}) {
    auto &resource = resources->at(reference.bindlessIndex);
    resource.kind = RVCPreparedResourceKind::Weight;
    resource.persistent = 1;
    resource.sourceTensorIndex = UINT32_MAX;
    resource.initialData.assign(size_t(resource.byteSize), 0);
  }
  auto &bytes = resources->at(weights.bindlessIndex).initialData;
  const auto put = [&](int64_t row, int64_t column, double value) {
    const uint16_t bits = FloatToHalf(float(value));
    const size_t offset = size_t(uint64_t(row) * uint64_t(inputFrames) + uint64_t(column)) * 2;
    bytes[offset] = uint8_t(bits);
    bytes[offset + 1] = uint8_t(bits >> 8);
  };
  for (int64_t out = 0; out < outputFrames; ++out) {
    const double position = align
        ? (outputFrames == 1 ? 0 : double(out) * double(inputFrames - 1) / double(outputFrames - 1))
        : (double(out) + .5) * double(inputFrames) / double(outputFrames) - .5;
    const double clamped = std::clamp(position, 0., double(inputFrames - 1));
    const int64_t left = int64_t(std::floor(clamped));
    const int64_t right = std::min(left + 1, inputFrames - 1);
    if (left == right) {
      put(out, left, 1);
    } else {
      const double fraction = clamped - double(left);
      put(out, left, 1 - fraction);
      put(out, right, fraction);
    }
  }
  weights = MakeResourceRef(resources->at(weights.bindlessIndex));
  bias = MakeResourceRef(resources->at(bias.bindlessIndex));
  task->opFamily = "Linear";
  task->inputs = {input, weights, bias};
  task->attributes = {IntegerAttribute("weight_layout_out_in", 1)};
  return RefreshTaskReferences(*resources, task, error);
}

bool RemapDependencies(const spx::CompileTask &source,
                       const std::vector<uint32_t> &oldFinalIndices,
                       std::vector<uint32_t> *dependencies,
                       std::string *error) {
  if (!dependencies)
    return false;
  dependencies->clear();
  std::unordered_set<uint32_t> unique;
  for (uint32_t dependency : source.dependencies) {
    if (dependency >= oldFinalIndices.size())
      return SetError(error, "lowered dependency source is out of range");
    const uint32_t lowered = oldFinalIndices[dependency];
    // A removed WeightNormMaterialize task has no runtime dependency: its
    // output was converted to a persistent resource during model load.
    if (lowered == UINT32_MAX)
      continue;
    if (unique.insert(lowered).second)
      dependencies->push_back(lowered);
  }
  return true;
}

bool RewriteWeightNormConvolution(
    const spx::CompileTask &source, bool transpose,
    StaticWeightMaterializer *materializer,
    const std::vector<RVCPreparedResource> &resources,
    const std::vector<uint32_t> &dependencies, spx::CompileTask *lowered,
    std::string *error) {
  if (!materializer || !lowered || !HasTrailingWeightNormPair(source) ||
      source.inputs.size() > 4u || source.outputs.size() != 1u) {
    return SetError(error, "WeightNorm convolution signature is invalid");
  }
  const size_t gIndex = source.inputs.size() - 2u;
  const size_t vIndex = source.inputs.size() - 1u;
  const size_t middleInputs = gIndex - 1u;
  if (middleInputs > 1u)
    return SetError(error, "WeightNorm convolution has extra inputs");

  spx::ResourceRef materializedWeight;
  if (!materializer->MaterializeForConvolution(
          source.inputs[gIndex], source.inputs[vIndex], &materializedWeight)) {
    return false;
  }

  *lowered = source;
  lowered->opFamily = transpose ? "ConvTranspose1D" : "Conv1D";
  lowered->dependencies = dependencies;
  lowered->inputs.clear();
  lowered->inputs.push_back(source.inputs.front());
  lowered->inputs.push_back(std::move(materializedWeight));
  if (middleInputs == 1u)
    lowered->inputs.push_back(source.inputs[1u]);
  lowered->attributes.push_back(
      IntegerAttribute("weight_norm_materialized", 1));
  lowered->attributes.push_back(IntegerAttribute("weight_norm_static", 1));
  if (!RefreshTaskReferences(resources, lowered, error))
    return false;
  ConfigureTaskAccounting(lowered);
  return true;
}

bool ValidateFusedGate(const spx::CompileTask &source,
                       std::string *error) {
  if (source.inputs.size() != 2u ||
      source.outputs.size() != 1u ||
      source.inputs[0].dataType != spx::TensorDataType::Float16 ||
      source.inputs[1].dataType != spx::TensorDataType::Float16 ||
      source.outputs[0].dataType != spx::TensorDataType::Float16) {
    return SetError(error, "FusedAddTanhSigmoid signature is invalid");
  }
  int64_t splitAxis = 1;
  for (const spx::OpAttribute &attribute : source.attributes) {
    if (attribute.name == "split_axis") {
      if (attribute.kind != spx::AttributeValueKind::Integer)
        return SetError(error, "fused-gate split axis is not an integer");
      splitAxis = attribute.integerValue;
    }
  }
  std::vector<int64_t> sumShape;
  if (!BroadcastShape(source.inputs[0].shape, source.inputs[1].shape,
                      &sumShape)) {
    return SetError(error, "fused-gate inputs are not broadcastable");
  }
  const std::optional<size_t> axis =
      NormalizeAxis(splitAxis, sumShape.size());
  if (!axis || sumShape[*axis] <= 0 ||
      (sumShape[*axis] & 1) != 0) {
    return SetError(error, "fused-gate split extent is not even");
  }
  sumShape[*axis] /= 2;
  if (source.outputs[0].shape != sumShape)
    return SetError(error, "fused-gate output shape does not match halves");
  return true;
}

bool ExpandFusedGate(const spx::CompileTask &source,
                     const std::vector<uint32_t> &sourceDependencies,
                     uint32_t firstTaskIndex,
                     std::vector<RVCPreparedResource> *resources,
                     std::vector<spx::CompileTask> *tasks, std::string *error) {
  if (!resources || !tasks || source.inputs.size() != 2u ||
      source.outputs.size() != 1u ||
      source.inputs[0].dataType != spx::TensorDataType::Float16 ||
      source.inputs[1].dataType != spx::TensorDataType::Float16 ||
      source.outputs[0].dataType != spx::TensorDataType::Float16) {
    return SetError(error, "FusedAddTanhSigmoid signature is invalid");
  }
  int64_t splitAxis = 1;
  for (const spx::OpAttribute &attribute : source.attributes) {
    if (attribute.name == "split_axis") {
      if (attribute.kind != spx::AttributeValueKind::Integer)
        return SetError(error, "fused-gate split axis is not an integer");
      splitAxis = attribute.integerValue;
    }
  }
  std::vector<int64_t> sumShape;
  if (!BroadcastShape(source.inputs[0].shape, source.inputs[1].shape,
                      &sumShape)) {
    return SetError(error, "fused-gate inputs are not broadcastable");
  }
  const std::optional<size_t> axis = NormalizeAxis(splitAxis, sumShape.size());
  if (!axis || sumShape[*axis] <= 0 || (sumShape[*axis] & 1) != 0) {
    return SetError(error, "fused-gate split extent is not even");
  }
  std::vector<int64_t> halfShape = sumShape;
  halfShape[*axis] /= 2;
  if (source.outputs[0].shape != halfShape)
    return SetError(error, "fused-gate output shape does not match halves");

  spx::ResourceRef sum;
  spx::ResourceRef tanhHalf;
  spx::ResourceRef sigmoidHalf;
  spx::ResourceRef tanhOutput;
  spx::ResourceRef sigmoidOutput;
  if (!AppendActivation(resources, source.name, "sum",
                        spx::TensorDataType::Float16, sumShape, &sum, error) ||
      !AppendActivation(resources, source.name, "tanh_half",
                        spx::TensorDataType::Float16, halfShape, &tanhHalf,
                        error) ||
      !AppendActivation(resources, source.name, "sigmoid_half",
                        spx::TensorDataType::Float16, halfShape, &sigmoidHalf,
                        error) ||
      !AppendActivation(resources, source.name, "tanh",
                        spx::TensorDataType::Float16, halfShape, &tanhOutput,
                        error) ||
      !AppendActivation(resources, source.name, "sigmoid",
                        spx::TensorDataType::Float16, halfShape, &sigmoidOutput,
                        error)) {
    return false;
  }

  spx::CompileTask add = DerivedTask(source, "add", "Add");
  add.inputs = source.inputs;
  add.outputs = {sum};
  add.dependencies = sourceDependencies;
  spx::CompileTask split = DerivedTask(source, "split", "Split");
  split.inputs = {sum};
  split.outputs = {tanhHalf, sigmoidHalf};
  split.dependencies = {firstTaskIndex};
  split.attributes = {
      IntegerAttribute("axis", static_cast<int64_t>(*axis)),
      IntegerListAttribute("sizes", {halfShape[*axis], halfShape[*axis]})};
  spx::CompileTask tanh = DerivedTask(source, "tanh", "Tanh");
  tanh.inputs = {tanhHalf};
  tanh.outputs = {tanhOutput};
  tanh.dependencies = {firstTaskIndex + 1u};
  spx::CompileTask sigmoid = DerivedTask(source, "sigmoid", "Sigmoid");
  sigmoid.inputs = {sigmoidHalf};
  sigmoid.outputs = {sigmoidOutput};
  sigmoid.dependencies = {firstTaskIndex + 1u};
  spx::CompileTask multiply = DerivedTask(source, "multiply", "Multiply");
  multiply.inputs = {tanhOutput, sigmoidOutput};
  multiply.outputs = source.outputs;
  multiply.dependencies = {firstTaskIndex + 2u, firstTaskIndex + 3u};

  std::vector<spx::CompileTask> generated{std::move(add), std::move(split),
                                          std::move(tanh), std::move(sigmoid),
                                          std::move(multiply)};
  for (spx::CompileTask &task : generated) {
    if (!RefreshTaskReferences(*resources, &task, error))
      return false;
    ConfigureTaskAccounting(&task);
    tasks->push_back(std::move(task));
  }
  return true;
}

bool ExpandRelativeSelfAttention(
    const spx::CompileTask &source,
    const std::vector<uint32_t> &sourceDependencies,
    uint32_t firstTaskIndex,
    std::vector<RVCPreparedResource> *resources,
    std::vector<spx::CompileTask> *tasks,
    std::string *error) {
  if (!resources || !tasks || source.inputs.size() != 12u ||
      source.outputs.size() != 1u ||
      source.inputs[0].dataType != spx::TensorDataType::Float16 ||
      source.inputs[0].shape.size() != 3u ||
      source.outputs[0].shape != source.inputs[0].shape) {
    return SetError(error, "RelativeSelfAttention signature is invalid");
  }
  const auto &shape = source.inputs[0].shape;
  spx::ResourceRef query;
  spx::ResourceRef key;
  spx::ResourceRef value;
  spx::ResourceRef context;
  if (!AppendActivation(resources, source.name, "query",
                        spx::TensorDataType::Float16, shape, &query, error) ||
      !AppendActivation(resources, source.name, "key",
                        spx::TensorDataType::Float16, shape, &key, error) ||
      !AppendActivation(resources, source.name, "value",
                        spx::TensorDataType::Float16, shape, &value, error) ||
      !AppendActivation(resources, source.name, "context",
                        spx::TensorDataType::Float16, shape, &context, error)) {
    return false;
  }

  const std::vector<spx::OpAttribute> convolutionAttributes{
      IntegerAttribute("stride", 1), IntegerAttribute("dilation", 1),
      IntegerAttribute("groups", 1), StringAttribute("layout", "NCT")};
  spx::CompileTask projectQuery =
      DerivedTask(source, "project_query", "Conv1D");
  projectQuery.inputs = {source.inputs[0], source.inputs[4], source.inputs[5]};
  projectQuery.outputs = {query};
  projectQuery.dependencies = sourceDependencies;
  projectQuery.attributes = convolutionAttributes;

  spx::CompileTask projectKey =
      DerivedTask(source, "project_key", "Conv1D");
  projectKey.inputs = {source.inputs[0], source.inputs[6], source.inputs[7]};
  projectKey.outputs = {key};
  projectKey.dependencies = sourceDependencies;
  projectKey.attributes = convolutionAttributes;

  spx::CompileTask projectValue =
      DerivedTask(source, "project_value", "Conv1D");
  projectValue.inputs = {source.inputs[0], source.inputs[8], source.inputs[9]};
  projectValue.outputs = {value};
  projectValue.dependencies = sourceDependencies;
  projectValue.attributes = convolutionAttributes;

  spx::CompileTask attentionCore =
      DerivedTask(source, "core", "RelativeSelfAttentionCore");
  attentionCore.inputs = {query, key, value, source.inputs[1],
                          source.inputs[2], source.inputs[3]};
  attentionCore.outputs = {context};
  attentionCore.dependencies = {firstTaskIndex, firstTaskIndex + 1u,
                                firstTaskIndex + 2u};
  attentionCore.attributes = source.attributes;

  spx::CompileTask projectOutput =
      DerivedTask(source, "project_output", "Conv1D");
  projectOutput.inputs = {context, source.inputs[10], source.inputs[11]};
  projectOutput.outputs = source.outputs;
  projectOutput.dependencies = {firstTaskIndex + 3u};
  projectOutput.attributes = convolutionAttributes;

  std::vector<spx::CompileTask> generated{
      std::move(projectQuery), std::move(projectKey),
      std::move(projectValue), std::move(attentionCore),
      std::move(projectOutput)};
  for (spx::CompileTask &task : generated) {
    task.fusionGroup = source.fusionGroup + ".attention_qkv_p2";
    if (!RefreshTaskReferences(*resources, &task, error)) return false;
    ConfigureTaskAccounting(&task);
    tasks->push_back(std::move(task));
  }
  return true;
}

bool ValidateAcyclicDependencies(const spx::CompileRequest &request,
                                 std::string *error) {
  std::vector<uint8_t> state(request.tasks.size(), 0u);
  std::function<bool(uint32_t)> visit = [&](uint32_t index) {
    if (state[index] == 2u)
      return true;
    if (state[index] == 1u)
      return false;
    state[index] = 1u;
    for (uint32_t dependency : request.tasks[index].dependencies) {
      if (dependency >= request.tasks.size() || !visit(dependency))
        return false;
    }
    state[index] = 2u;
    return true;
  };
  for (uint32_t index = 0u; index < request.tasks.size(); ++index) {
    if (!visit(index))
      return SetError(error, "lowered RVC dependency graph contains a cycle");
  }
  return true;
}

bool ValidateCompiledGraph(const spx::CompileRequest &request,
                           const std::vector<RVCPreparedResource> &resources,
                           const spx::GraphIR &graph, std::string *error) {
  if (graph.ops.size() != request.tasks.size() || graph.ops.empty())
    return SetError(error, "SPX compiler rejected the lowered RVC task set");
  for (const spx::TensorIR &tensor : graph.tensors) {
    if (tensor.resource.bindlessIndex >= resources.size() ||
        !SameResourceMetadata(tensor.resource,
                              resources[tensor.resource.bindlessIndex])) {
      return SetError(error,
                      "lowered SPX graph lost a prepared resource binding");
    }
  }
  for (const spx::OpIR &operation : graph.ops) {
    if (operation.inputBegin > graph.opInputs.size() ||
        operation.inputCount > graph.opInputs.size() - operation.inputBegin ||
        operation.outputBegin > graph.opOutputs.size() ||
        operation.outputCount >
            graph.opOutputs.size() - operation.outputBegin ||
        operation.dependencyBegin > graph.opDependencies.size() ||
        operation.dependencyCount >
            graph.opDependencies.size() - operation.dependencyBegin) {
      return SetError(error, "lowered SPX graph ranges are malformed");
    }
  }
  return true;
}

uint64_t HashBytes(uint64_t hash, const void *bytes, size_t size) {
  const auto *data = static_cast<const uint8_t *>(bytes);
  for (size_t index = 0u; index < size; ++index) {
    hash ^= data[index];
    hash *= kFNVPrime;
  }
  return hash;
}

uint64_t HashU64(uint64_t hash, uint64_t value) {
  for (uint32_t shift = 0u; shift < 64u; shift += 8u) {
    const uint8_t byte = static_cast<uint8_t>(value >> shift);
    hash = HashBytes(hash, &byte, 1u);
  }
  return hash;
}

uint64_t HashString(uint64_t hash, std::string_view text) {
  hash = HashU64(hash, text.size());
  return HashBytes(hash, text.data(), text.size());
}

uint64_t BuildFingerprint(const RVCCompositeLoweringResult &result) {
  uint64_t hash = kFNVOffset;
  hash = HashString(hash, "stellaria.auralis.rvc.composite-lowering.p1");
  for (const RVCPreparedResource &resource : result.resources) {
    hash = HashU64(hash, resource.bindlessIndex);
    hash = HashString(hash, resource.semantic);
    hash = HashU64(hash, static_cast<uint32_t>(resource.dataType));
    hash = HashU64(hash, resource.persistent);
    hash = HashU64(hash, resource.byteSize);
    for (int64_t dimension : resource.shape)
      hash = HashU64(hash, static_cast<uint64_t>(dimension));
    if (resource.sourceTensorIndex == UINT32_MAX) {
      hash = HashBytes(hash, resource.initialData.data(),
                       resource.initialData.size());
    }
  }
  for (const spx::CompileTask &task : result.compileRequest.tasks) {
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

bool IsRemainingComposite(std::string_view family) {
  const std::string canonical = CanonicalFamily(family);
  return canonical == "relativeselfattention" ||
         canonical == "relativeselfattentioncore" ||
         canonical == "nsfsource" ||
         canonical == "randomnormal";
}

bool IsPhaseOneFamily(std::string_view family) {
  const std::string canonical = CanonicalFamily(family);
  return canonical == "weightnormmaterialize" ||
         canonical == "weightnormconv1d";
}

} // namespace

const RVCPreparedResource *
RVCCompositeLoweringResult::FindResource(std::string_view semantic) const {
  const auto found =
      std::find_if(resources.begin(), resources.end(),
                   [semantic](const RVCPreparedResource &resource) {
                     return resource.semantic == semantic;
                   });
  return found == resources.end() ? nullptr : &*found;
}

bool RVCCompositeLowerer::Lower(const RVCExecutionResources &source,
                                RVCCompositeLoweringResult *result,
                                std::string *error) const {
  if (!result)
    return SetError(error, "RVC composite lowering destination is null");
  *result = {};
  if (error)
    error->clear();

  try {
    std::vector<uint32_t> inputUseCounts;
    if (!ValidateSource(source, &inputUseCounts, error))
      return false;

    RVCCompositeLoweringResult lowered;
    lowered.resources = source.resources;
    lowered.compileRequest = source.compileRequest;
    lowered.compileRequest.graphName += ".AuralisCompositeP1";
    lowered.compileRequest.tasks.clear();
    lowered.coverage.inputTaskCount =
        static_cast<uint32_t>(source.compileRequest.tasks.size());
    lowered.coverage.sourceBindingsValidated = true;

    std::vector<TaskLoweringKind> kinds;
    kinds.reserve(source.compileRequest.tasks.size());
    for (const spx::CompileTask &task : source.compileRequest.tasks)
      kinds.push_back(ClassifyTask(task));

    StaticWeightMaterializer materializer(&lowered.resources, &inputUseCounts,
                                          &lowered.coverage, error);

    // Explicit materialization nodes become persistent model-load resources
    // before task-index remapping. They are then removed from the runtime DAG.
    uint64_t interpolationStaticElements = 0;
    for (size_t index = 0u; index < kinds.size(); ++index) {
      if (kinds[index] != TaskLoweringKind::ExplicitWeightNormMaterialize) {
        continue;
      }
      const spx::CompileTask &task = source.compileRequest.tasks[index];
      if (task.inputs.size() != 2u || task.outputs.size() != 1u ||
          !task.dependencies.empty()) {
        return SetError(
            error, "explicit WeightNormMaterialize must have static g/v only");
      }
      spx::ResourceRef materializedReference;
      if (!materializer.MaterializeToExisting(task.inputs[0], task.inputs[1],
                                              task.outputs[0],
                                              &materializedReference)) {
        return false;
      }
      ++lowered.coverage.explicitWeightNormMaterializeTasksElided;
    }
    lowered.coverage.staticWeightsMaterialized = true;

    std::vector<uint32_t> finalIndices(kinds.size(), UINT32_MAX);
    uint64_t nextTask = 0u;
    for (size_t index = 0u; index < kinds.size(); ++index) {
      uint32_t expansion = 1u;
      if (kinds[index] == TaskLoweringKind::ExplicitWeightNormMaterialize) {
        expansion = 0u;
      } else if (kinds[index] == TaskLoweringKind::RelativeSelfAttention) {
        expansion = 5u;
      }
      if (nextTask + expansion > kMaximumLoweredTasks)
        return SetError(error, "RVC composite lowered task count overflow");
      if (expansion != 0u) {
        finalIndices[index] = static_cast<uint32_t>(nextTask + expansion - 1u);
      }
      nextTask += expansion;
    }
    lowered.compileRequest.tasks.reserve(static_cast<size_t>(nextTask));

    for (size_t index = 0u; index < kinds.size(); ++index) {
      const spx::CompileTask &sourceTask = source.compileRequest.tasks[index];
      if (kinds[index] == TaskLoweringKind::ExplicitWeightNormMaterialize) {
        continue;
      }
      std::vector<uint32_t> dependencies;
      if (!RemapDependencies(sourceTask, finalIndices, &dependencies, error))
        return false;

      switch (kinds[index]) {
      case TaskLoweringKind::LinearInterpolation: {
        spx::CompileTask task;
        if (!RewriteLinearInterpolation(sourceTask, dependencies,
                                        &lowered.resources,
                                        &interpolationStaticElements, &task, error))
          return false;
        ConfigureTaskAccounting(&task);
        lowered.compileRequest.tasks.push_back(std::move(task));
        break;
      }
      case TaskLoweringKind::WeightNormConv1D: {
        spx::CompileTask task;
        if (!RewriteWeightNormConvolution(sourceTask, false, &materializer,
                                          lowered.resources, dependencies,
                                          &task, error)) {
          return false;
        }
        lowered.compileRequest.tasks.push_back(std::move(task));
        ++lowered.coverage.weightNormConv1DTasksLowered;
        break;
      }
      case TaskLoweringKind::WeightNormConvTranspose1D: {
        spx::CompileTask task;
        if (!RewriteWeightNormConvolution(sourceTask, true, &materializer,
                                          lowered.resources, dependencies,
                                          &task, error)) {
          return false;
        }
        lowered.compileRequest.tasks.push_back(std::move(task));
        ++lowered.coverage.weightNormConvTranspose1DTasksLowered;
        break;
      }
      case TaskLoweringKind::FusedAddTanhSigmoid: {
        if (!ValidateFusedGate(sourceTask, error))
          return false;
        spx::CompileTask task = sourceTask;
        task.dependencies = std::move(dependencies);
        if (!RefreshTaskReferences(lowered.resources, &task, error))
          return false;
        ConfigureTaskAccounting(&task);
        lowered.compileRequest.tasks.push_back(std::move(task));
        ++lowered.coverage.fusedAddTanhSigmoidTasksLowered;
        break;
      }
      case TaskLoweringKind::RelativeSelfAttention: {
        const uint32_t firstTaskIndex =
            static_cast<uint32_t>(lowered.compileRequest.tasks.size());
        if (!ExpandRelativeSelfAttention(
                sourceTask, dependencies, firstTaskIndex,
                &lowered.resources, &lowered.compileRequest.tasks, error)) {
          return false;
        }
        ++lowered.coverage.relativeAttentionTasksLowered;
        lowered.coverage.generatedRelativeAttentionTasks += 5u;
        break;
      }
      case TaskLoweringKind::PassThrough: {
        spx::CompileTask task = sourceTask;
        task.dependencies = std::move(dependencies);
        if (!RefreshTaskReferences(lowered.resources, &task, error))
          return false;
        ConfigureTaskAccounting(&task);
        lowered.compileRequest.tasks.push_back(std::move(task));
        break;
      }
      case TaskLoweringKind::ExplicitWeightNormMaterialize:
        break;
      }
    }
    if (lowered.compileRequest.tasks.size() != nextTask)
      return SetError(error, "RVC composite task expansion count disagrees");
    lowered.coverage.outputTaskCount =
        static_cast<uint32_t>(lowered.compileRequest.tasks.size());
    lowered.coverage.dependenciesRewritten = true;

    if (!ValidateAcyclicDependencies(lowered.compileRequest, error))
      return false;
    std::set<std::string> remainingFamilies;
    for (const spx::CompileTask &task : lowered.compileRequest.tasks) {
      if (IsPhaseOneFamily(task.opFamily)) {
        return SetError(error, "phase-one composite survived RVC lowering");
      }
      if (IsRemainingComposite(task.opFamily)) {
        ++lowered.coverage.remainingCompositeBoundaries;
        remainingFamilies.insert(task.opFamily);
      }
    }
    lowered.coverage.remainingCompositeFamilies.assign(
        remainingFamilies.begin(), remainingFamilies.end());

    lowered.graph = spx::Compiler{}.Compile(lowered.compileRequest);
    if (!ValidateCompiledGraph(lowered.compileRequest, lowered.resources,
                               lowered.graph, error)) {
      return false;
    }
    lowered.coverage.graphCompiledAndValidated = true;
    lowered.coverage.executionReady = false;

    for (const RVCPreparedResource &resource : lowered.resources) {
      uint64_t *destination = resource.persistent != 0u
                                  ? &lowered.persistentWeightBytes
                                  : &lowered.activationBytes;
      if (!CheckedAdd(*destination, resource.byteSize, destination))
        return SetError(error, "lowered RVC resource accounting overflow");
    }
    lowered.deterministicFingerprint = BuildFingerprint(lowered);
    if (lowered.deterministicFingerprint == 0u)
      return SetError(error, "lowered RVC fingerprint is empty");

    *result = std::move(lowered);
    return true;
  } catch (const std::bad_alloc &) {
    return SetError(error, "RVC composite lowering exhausted memory");
  } catch (const std::exception &exception) {
    return SetError(error, std::string("RVC composite lowering failed: ") +
                               exception.what());
  }
}

} // namespace auralis
