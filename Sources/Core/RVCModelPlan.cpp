#include "RVCModelPlan.h"

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <set>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace auralis {
namespace {

using Shape = std::vector<int64_t>;

constexpr uint64_t kMaxParameterElements = 1ull << 36;
constexpr uint32_t kStandardFlowCount = 4;
constexpr uint32_t kStandardFlowLayers = 3;
constexpr uint32_t kStandardFlowKernel = 5;
constexpr uint32_t kMaximumRealtimeFrames = 4096u;
constexpr uint32_t kMaximumRealtimeSamples = 1u << 24;

bool SetError(std::string *error, std::string message) {
  if (error)
    *error = std::move(message);
  return false;
}

bool CheckedMultiply(uint64_t left, uint64_t right, uint64_t *result) {
  if (!result ||
      (left != 0 && right > std::numeric_limits<uint64_t>::max() / left)) {
    return false;
  }
  *result = left * right;
  return true;
}

bool CheckedAdd(uint64_t left, uint64_t right, uint64_t *result) {
  if (!result || right > std::numeric_limits<uint64_t>::max() - left) {
    return false;
  }
  *result = left + right;
  return true;
}

uint32_t SampleRateHz(const std::string &sampleRate) {
  if (sampleRate == "32k")
    return 32000;
  if (sampleRate == "40k")
    return 40000;
  if (sampleRate == "48k")
    return 48000;
  return 0;
}

bool ConfigInteger(const RVCModelInfo &model, size_t index, uint32_t minimum,
                   uint32_t maximum, uint32_t *value, std::string *error) {
  if (!value || index >= model.config.size() ||
      model.config[index].kind != RVCConfigValue::Kind::Integer ||
      model.config[index].integer < static_cast<int64_t>(minimum) ||
      model.config[index].integer > static_cast<int64_t>(maximum)) {
    std::ostringstream message;
    message << "RVC config[" << index << "] is not an integer in [" << minimum
            << ", " << maximum << "]";
    return SetError(error, message.str());
  }
  *value = static_cast<uint32_t>(model.config[index].integer);
  return true;
}

bool ConfigString(const RVCModelInfo &model, size_t index, std::string *value,
                  std::string *error) {
  if (!value || index >= model.config.size() ||
      model.config[index].kind != RVCConfigValue::Kind::String ||
      model.config[index].string.empty()) {
    std::ostringstream message;
    message << "RVC config[" << index << "] is not a non-empty string";
    return SetError(error, message.str());
  }
  *value = model.config[index].string;
  return true;
}

bool ConfigSampleRate(const RVCModelInfo &model, size_t index, uint32_t *value,
                      std::string *error) {
  if (!value || index >= model.config.size()) {
    return SetError(error, "RVC sample-rate config field is missing");
  }
  const RVCConfigValue &config = model.config[index];
  if (config.kind == RVCConfigValue::Kind::Integer &&
      (config.integer == 32000 || config.integer == 40000 ||
       config.integer == 48000)) {
    *value = static_cast<uint32_t>(config.integer);
    return true;
  }
  if (config.kind == RVCConfigValue::Kind::String) {
    *value = SampleRateHz(config.string);
    if (*value != 0)
      return true;
  }
  return SetError(error, "RVC sample-rate config must be 32k/40k/48k or Hz");
}

bool ConfigIntegerList(const RVCConfigValue &config, uint32_t minimum,
                       uint32_t maximum, size_t maximumItems,
                       std::vector<uint32_t> *values, std::string_view label,
                       std::string *error) {
  if (!values || config.kind != RVCConfigValue::Kind::List ||
      config.list.empty() || config.list.size() > maximumItems) {
    return SetError(error,
                    std::string(label) + " is not a bounded integer list");
  }
  values->clear();
  values->reserve(config.list.size());
  for (const RVCConfigValue &item : config.list) {
    if (item.kind != RVCConfigValue::Kind::Integer ||
        item.integer < static_cast<int64_t>(minimum) ||
        item.integer > static_cast<int64_t>(maximum)) {
      return SetError(error,
                      std::string(label) + " contains an out-of-range value");
    }
    values->push_back(static_cast<uint32_t>(item.integer));
  }
  return true;
}

bool ConfigNestedIntegerList(const RVCConfigValue &config,
                             size_t maximumOuterItems, size_t maximumInnerItems,
                             std::vector<std::vector<uint32_t>> *values,
                             std::string_view label, std::string *error) {
  if (!values || config.kind != RVCConfigValue::Kind::List ||
      config.list.empty() || config.list.size() > maximumOuterItems) {
    return SetError(error,
                    std::string(label) + " is not a bounded nested list");
  }
  values->clear();
  values->reserve(config.list.size());
  for (const RVCConfigValue &item : config.list) {
    std::vector<uint32_t> inner;
    if (!ConfigIntegerList(item, 1, 4096, maximumInnerItems, &inner, label,
                           error)) {
      return false;
    }
    values->push_back(std::move(inner));
  }
  return true;
}

spx::TensorDataType SPXDType(RVCTensorDType dtype) {
  switch (dtype) {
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

spx::OpAttribute IntegerAttribute(std::string name, int64_t value) {
  spx::OpAttribute attribute;
  attribute.name = std::move(name);
  attribute.kind = spx::AttributeValueKind::Integer;
  attribute.integerValue = value;
  return attribute;
}

spx::OpAttribute FloatAttribute(std::string name, double value) {
  spx::OpAttribute attribute;
  attribute.name = std::move(name);
  attribute.kind = spx::AttributeValueKind::Float;
  attribute.floatValue = value;
  return attribute;
}

spx::OpAttribute StringAttribute(std::string name, std::string value) {
  spx::OpAttribute attribute;
  attribute.name = std::move(name);
  attribute.kind = spx::AttributeValueKind::String;
  attribute.stringValue = std::move(value);
  return attribute;
}

spx::OpAttribute IntegersAttribute(std::string name,
                                   std::vector<int64_t> values) {
  spx::OpAttribute attribute;
  attribute.name = std::move(name);
  attribute.kind = spx::AttributeValueKind::IntegerList;
  attribute.integerList = std::move(values);
  return attribute;
}

struct OutputSpec {
  std::string name;
  spx::TensorDataType dataType = spx::TensorDataType::Float16;
  Shape shape;
  bool modelOutput = false;
};

class WeightTable {
public:
  WeightTable(const RVCModelInfo &model, RVCModelPlan *plan, std::string *error)
      : m_model(model), m_plan(plan), m_error(error),
        m_used(model.tensors.size(), false) {}

  bool Initialize() {
    if (!m_plan)
      return SetError(m_error, "RVC plan destination is null");
    for (size_t index = 0; index < m_model.tensors.size(); ++index) {
      const RVCTensorDescriptor &tensor = m_model.tensors[index];
      if (tensor.name.empty() || tensor.name.size() > 4096 ||
          !m_indices.emplace(tensor.name, static_cast<uint32_t>(index))
               .second) {
        return SetError(m_error, "duplicate or empty RVC tensor name rejected");
      }
      if (tensor.dtype != RVCTensorDType::Float16 &&
          tensor.dtype != RVCTensorDType::Float32) {
        return SetError(m_error, "non-floating model parameter rejected: " +
                                     tensor.name);
      }
      if (tensor.shape.empty() || tensor.shape.size() > 4 ||
          tensor.shape.size() != tensor.stride.size()) {
        return SetError(m_error,
                        "invalid parameter rank/stride: " + tensor.name);
      }
      uint64_t elements = 1;
      for (uint64_t dimension : tensor.shape) {
        if (dimension == 0 ||
            !CheckedMultiply(elements, dimension, &elements) ||
            elements > kMaxParameterElements) {
          return SetError(m_error, "invalid parameter extent: " + tensor.name);
        }
      }
      if (!CheckedAdd(m_plan->parameterElements, elements,
                      &m_plan->parameterElements) ||
          m_plan->parameterElements > kMaxParameterElements) {
        return SetError(m_error, "RVC parameter count exceeds safety limit");
      }
    }
    return !m_model.tensors.empty() ||
           SetError(m_error, "RVC model contains no tensors");
  }

  bool Consume(const std::string &name, const Shape &expected, std::string role,
               RVCPlanWeight *weight) {
    const auto found = m_indices.find(name);
    if (found == m_indices.end()) {
      return SetError(m_error, "required RVC weight is missing: " + name);
    }
    const uint32_t index = found->second;
    if (m_used[index]) {
      return SetError(m_error, "RVC weight was bound more than once: " + name);
    }
    const RVCTensorDescriptor &tensor = m_model.tensors[index];
    if (tensor.shape.size() != expected.size()) {
      return ShapeError(name, expected, tensor.shape);
    }
    for (size_t dimension = 0; dimension < expected.size(); ++dimension) {
      if (expected[dimension] >= 0 &&
          tensor.shape[dimension] !=
              static_cast<uint64_t>(expected[dimension])) {
        return ShapeError(name, expected, tensor.shape);
      }
    }
    uint64_t elements = 1;
    for (uint64_t dimension : tensor.shape) {
      if (!CheckedMultiply(elements, dimension, &elements)) {
        return SetError(m_error, "RVC weight size overflow: " + name);
      }
    }
    if (!CheckedAdd(m_plan->referencedParameterElements, elements,
                    &m_plan->referencedParameterElements)) {
      return SetError(m_error, "referenced parameter count overflow");
    }
    m_used[index] = true;
    if (weight) {
      weight->sourceTensorIndex = index;
      weight->name = name;
      weight->role = std::move(role);
      weight->graphTemplateTarget = "model." + name;
    }
    return true;
  }

  const RVCTensorDescriptor *Find(const std::string &name) const {
    const auto found = m_indices.find(name);
    return found == m_indices.end() ? nullptr : &m_model.tensors[found->second];
  }

  bool Finish() const {
    for (size_t index = 0; index < m_used.size(); ++index) {
      if (!m_used[index]) {
        return SetError(m_error, "unknown or unconsumed RVC weight rejected: " +
                                     m_model.tensors[index].name);
      }
    }
    if (m_plan->parameterElements != m_plan->referencedParameterElements) {
      return SetError(m_error, "RVC parameter accounting mismatch");
    }
    return true;
  }

  const RVCTensorDescriptor &At(uint32_t index) const {
    return m_model.tensors.at(index);
  }

private:
  bool ShapeError(const std::string &name, const Shape &expected,
                  const std::vector<uint64_t> &actual) const {
    std::ostringstream message;
    message << "RVC weight shape mismatch for " << name << ": expected [";
    for (size_t i = 0; i < expected.size(); ++i) {
      if (i)
        message << ',';
      if (expected[i] < 0)
        message << '*';
      else
        message << expected[i];
    }
    message << "], found [";
    for (size_t i = 0; i < actual.size(); ++i) {
      if (i)
        message << ',';
      message << actual[i];
    }
    message << ']';
    return SetError(m_error, message.str());
  }

  const RVCModelInfo &m_model;
  RVCModelPlan *m_plan = nullptr;
  std::string *m_error = nullptr;
  std::unordered_map<std::string, uint32_t> m_indices;
  std::vector<bool> m_used;
};

class PlanBuilder {
public:
  PlanBuilder(RVCModelPlan *plan, WeightTable *weights, std::string *error)
      : m_plan(plan), m_weights(weights), m_error(error) {
    if (m_plan) {
      m_plan->loweringRequest.graphName = "Auralis.RVC.OperatorGraph";
      m_plan->loweringRequest.forceSequentialWhenNoDependencies = 0;
    }
  }

  bool DeclareInput(std::string name, spx::TensorDataType dataType,
                    Shape shape) {
    return DeclareValue(
        OutputSpec{std::move(name), dataType, std::move(shape), false}, true);
  }

  bool Add(std::string name, std::string module, std::string family,
           std::vector<std::string> inputs, std::vector<OutputSpec> outputs,
           std::vector<RVCPlanWeight> weights = {},
           std::vector<spx::OpAttribute> attributes = {},
           std::initializer_list<const char *> expandedRequirements = {}) {
    if (!m_plan || !m_weights) {
      return SetError(m_error, "RVC plan builder is not initialized");
    }
    for (const std::string &input : inputs) {
      if (!m_valueIndices.contains(input)) {
        return SetError(m_error,
                        "RVC operator input has no producer: " + input);
      }
    }
    for (const OutputSpec &output : outputs) {
      if (!DeclareValue(output, false))
        return false;
    }

    RVCPlanOperator operation;
    operation.index = static_cast<uint32_t>(m_plan->operators.size());
    operation.name = std::move(name);
    operation.module = std::move(module);
    operation.graphTemplateModuleTarget = "model." + operation.module;
    operation.opFamily = std::move(family);
    operation.inputs = std::move(inputs);
    operation.weights = std::move(weights);
    operation.attributes = std::move(attributes);
    operation.outputs.reserve(outputs.size());
    for (const OutputSpec &output : outputs) {
      operation.outputs.push_back(output.name);
    }

    spx::CompileTask task;
    task.name = operation.name;
    task.taskClass = spx::TaskClass::AudioInference;
    task.preferredPrecision = spx::PrecisionFormat::FP16;
    task.preferredBackend = spx::QuantBackendKind::SpxNative;
    task.fallbackBackend = spx::QuantBackendKind::MPSGraphBaseline;
    task.opFamily = operation.opFamily;
    task.fusionGroup = operation.module;
    task.latencyClass = 3;
    task.allowSPXDispatch = 1;
    task.allowGraphCapture = 1;
    task.allowImplicitSequentialDependency = 0;
    task.attributes = operation.attributes;
    task.analysisHints.structure = spx::AlgorithmStructure::StreamingPipeline;
    task.analysisHints.batchable = 1;
    task.analysisHints.reentrant = 1;
    task.analysisHints.maxBatchSize = 8;
    // RuntimeAdmissionController aggregates every same-key node in a ready
    // wave. The fixed-context realtime graph peaks at width 17, so a pool of
    // 32 admits one complete wave while still bounding aggregate work across
    // shared sessions.
    task.analysisHints.maxConcurrency = 32;
    task.analysisHints.modelKey = "auralis.rvc";
    task.analysisHints.homogeneousBatchKey = operation.opFamily;
    task.analysisHints.concurrencyKey = "auralis.rvc.operator";
    task.timingHints.serviceClass = spx::ServiceClass::Realtime;
    // No lower-quality RVC synthesis plan is prepared yet. RunLate makes the
    // 90/130 ms targets useful to BasicX feedback without misrepresenting a
    // control-plane request to select another plan as a failed GPU execution.
    task.timingHints.deadlineAction = spx::DeadlineAction::RunLate;
    task.timingHints.periodMs = 10.0f;
    // 90 ms remains the M4-class optimization target; deadline fallback uses
    // the product's M2+ hard bound so valid slower devices are not truncated.
    task.timingHints.deadlineMs = 130.0f;
    task.timingHints.maxQueueDelayMs = 5.0f;
    task.timingHints.maxJitterMs = 2.0f;
    task.timingHints.priority = 3;

    std::set<uint32_t> dependencies;
    for (const std::string &input : operation.inputs) {
      task.inputs.push_back(ValueResource(input));
      const auto producer = m_producers.find(input);
      if (producer != m_producers.end())
        dependencies.insert(producer->second);
    }
    for (const RVCPlanWeight &weight : operation.weights) {
      task.inputs.push_back(WeightResource(weight));
    }
    for (const std::string &output : operation.outputs) {
      task.outputs.push_back(ValueResource(output));
      m_producers[output] = operation.index;
    }
    task.dependencies.assign(dependencies.begin(), dependencies.end());

    ++m_plan->operatorCoverageHistogram[operation.opFamily];
    m_requirements.insert(operation.opFamily);
    for (const char *requirement : expandedRequirements) {
      if (requirement && requirement[0] != '\0') {
        m_requirements.insert(requirement);
      }
    }
    m_plan->operators.push_back(std::move(operation));
    m_plan->loweringRequest.tasks.push_back(std::move(task));
    return true;
  }

  void FinishRequirements() {
    m_plan->requiredSPXOperators.assign(m_requirements.begin(),
                                        m_requirements.end());
  }

private:
  bool DeclareValue(const OutputSpec &output, bool modelInput) {
    if (output.name.empty() || output.shape.empty() ||
        output.shape.size() > 4 ||
        output.dataType == spx::TensorDataType::Unknown ||
        m_valueIndices.contains(output.name)) {
      return SetError(m_error, "invalid or duplicate RVC symbolic value: " +
                                   output.name);
    }
    for (int64_t dimension : output.shape) {
      if (dimension == 0 || dimension < -1) {
        return SetError(m_error,
                        "invalid RVC symbolic dimension: " + output.name);
      }
    }
    RVCPlanValue value;
    value.name = output.name;
    value.dataType = output.dataType;
    value.shape = output.shape;
    value.modelInput = modelInput;
    value.modelOutput = output.modelOutput;
    m_valueIndices.emplace(value.name,
                           static_cast<uint32_t>(m_plan->values.size()));
    m_plan->values.push_back(std::move(value));
    return true;
  }

  spx::ResourceRef ValueResource(const std::string &name) const {
    const RVCPlanValue &value = m_plan->values.at(m_valueIndices.at(name));
    spx::ResourceRef resource;
    resource.semantic = "activation:" + name;
    resource.dataType = value.dataType;
    resource.layout = spx::TensorLayout::Contiguous;
    resource.shape = value.shape;
    return resource;
  }

  spx::ResourceRef WeightResource(const RVCPlanWeight &weight) const {
    const RVCTensorDescriptor &tensor = m_weights->At(weight.sourceTensorIndex);
    spx::ResourceRef resource;
    resource.semantic = "weight:" + weight.name;
    resource.dataType = SPXDType(tensor.dtype);
    resource.layout = spx::TensorLayout::Contiguous;
    resource.persistent = 1;
    resource.shape.reserve(tensor.shape.size());
    uint64_t elements = 1;
    for (uint64_t dimension : tensor.shape) {
      resource.shape.push_back(static_cast<int64_t>(dimension));
      CheckedMultiply(elements, dimension, &elements);
    }
    CheckedMultiply(elements, ByteWidth(tensor.dtype), &resource.byteSize);
    return resource;
  }

  RVCModelPlan *m_plan = nullptr;
  WeightTable *m_weights = nullptr;
  std::string *m_error = nullptr;
  std::unordered_map<std::string, uint32_t> m_valueIndices;
  std::unordered_map<std::string, uint32_t> m_producers;
  std::set<std::string> m_requirements;
};

bool Consume(WeightTable *weights, const std::string &name, const Shape &shape,
             const char *role, std::vector<RVCPlanWeight> *result) {
  if (!weights || !result)
    return false;
  RVCPlanWeight weight;
  if (!weights->Consume(name, shape, role ? role : "", &weight))
    return false;
  result->push_back(std::move(weight));
  return true;
}

bool ConsumeConv(WeightTable *weights, const std::string &base,
                 int64_t outputChannels, int64_t inputChannels, int64_t kernel,
                 bool bias, std::vector<RVCPlanWeight> *result) {
  return Consume(weights, base + ".weight",
                 {outputChannels, inputChannels, kernel}, "weight", result) &&
         (!bias ||
          Consume(weights, base + ".bias", {outputChannels}, "bias", result));
}

bool ConsumeLinear(WeightTable *weights, const std::string &base,
                   int64_t outputChannels, int64_t inputChannels, bool bias,
                   std::vector<RVCPlanWeight> *result) {
  return Consume(weights, base + ".weight", {outputChannels, inputChannels},
                 "weight", result) &&
         (!bias ||
          Consume(weights, base + ".bias", {outputChannels}, "bias", result));
}

bool ConsumeWeightNormConv(WeightTable *weights, const std::string &base,
                           int64_t outputChannels, int64_t inputChannels,
                           int64_t kernel, bool transpose,
                           std::vector<RVCPlanWeight> *result) {
  const Shape weightShape = transpose
                                ? Shape{inputChannels, outputChannels, kernel}
                                : Shape{outputChannels, inputChannels, kernel};
  const int64_t normalizationChannels =
      transpose ? inputChannels : outputChannels;
  const int64_t biasChannels = outputChannels;
  return Consume(weights, base + ".bias", {biasChannels}, "bias", result) &&
         Consume(weights, base + ".weight_g", {normalizationChannels, 1, 1},
                 "weight_g", result) &&
         Consume(weights, base + ".weight_v", weightShape, "weight_v", result);
}

bool ParseArchitecture(const RVCModelInfo &model,
                       RVCArchitecturePlan *architecture, std::string *error) {
  if (!architecture)
    return SetError(error, "RVC architecture destination is null");
  if (model.version != "v1" && model.version != "v2") {
    return SetError(error, "RVC planner accepts only v1/v2 architecture");
  }
  const uint32_t expectedContent = model.version == "v1" ? 256u : 768u;
  if (model.contentDimensions != expectedContent) {
    return SetError(error, "RVC version/content dimension contract mismatch");
  }
  const uint32_t sampleRateHz = SampleRateHz(model.sampleRate);
  if (sampleRateHz == 0) {
    return SetError(error, "RVC planner accepts only 32k/40k/48k models");
  }
  if (model.config.size() != 18) {
    return SetError(error,
                    "standard RVC config must contain exactly 18 fields");
  }

  RVCArchitecturePlan parsed;
  parsed.version = model.version;
  parsed.sampleRateHz = sampleRateHz;
  parsed.contentDimensions = expectedContent;
  parsed.usesF0 = model.usesF0;

  uint32_t specChannels = 0;
  uint32_t segmentSize = 0;
  uint32_t dropout = 0;
  uint32_t configuredSpeakerCount = 0;
  uint32_t configuredSampleRate = 0;
  if (!ConfigInteger(model, 0, 2, 65536, &specChannels, error) ||
      !ConfigInteger(model, 1, 1, 65536, &segmentSize, error) ||
      !ConfigInteger(model, 2, 2, 8192, &parsed.interChannels, error) ||
      !ConfigInteger(model, 3, 2, 8192, &parsed.hiddenChannels, error) ||
      !ConfigInteger(model, 4, 2, 32768, &parsed.filterChannels, error) ||
      !ConfigInteger(model, 5, 1, 128, &parsed.attentionHeads, error) ||
      !ConfigInteger(model, 6, 1, 128, &parsed.encoderLayers, error) ||
      !ConfigInteger(model, 7, 1, 255, &parsed.encoderKernelSize, error) ||
      !ConfigInteger(model, 8, 0, 0, &dropout, error) ||
      !ConfigString(model, 9, &parsed.residualBlockType, error) ||
      !ConfigInteger(model, 13, 2, 32768, &parsed.upsampleInitialChannels,
                     error) ||
      !ConfigInteger(model, 15, 1, 1u << 20, &configuredSpeakerCount, error) ||
      !ConfigInteger(model, 16, 1, 8192, &parsed.speakerEmbeddingChannels,
                     error) ||
      !ConfigSampleRate(model, 17, &configuredSampleRate, error)) {
    return false;
  }
  (void)specChannels;
  (void)segmentSize;
  (void)dropout;
  if (configuredSampleRate != sampleRateHz) {
    return SetError(error,
                    "RVC config sample rate disagrees with checkpoint root");
  }
  if (parsed.hiddenChannels % parsed.attentionHeads != 0 ||
      parsed.interChannels % 2 != 0) {
    return SetError(error, "RVC attention/flow channel divisibility failed");
  }
  if (parsed.residualBlockType != "1" && parsed.residualBlockType != "2") {
    return SetError(error, "unsupported RVC residual block type");
  }
  if (!ConfigIntegerList(model.config[10], 1, 4096, 16,
                         &parsed.residualKernelSizes, "residual kernel sizes",
                         error) ||
      !ConfigNestedIntegerList(model.config[11], 16, 16,
                               &parsed.residualDilations,
                               "residual dilation sizes", error) ||
      !ConfigIntegerList(model.config[12], 1, 4096, 16, &parsed.upsampleRates,
                         "upsample rates", error) ||
      !ConfigIntegerList(model.config[14], 1, 8192, 16,
                         &parsed.upsampleKernelSizes, "upsample kernel sizes",
                         error)) {
    return false;
  }
  if (parsed.residualKernelSizes.size() != parsed.residualDilations.size() ||
      parsed.upsampleRates.size() != parsed.upsampleKernelSizes.size()) {
    return SetError(error,
                    "RVC residual/upsample config list lengths disagree");
  }
  const size_t requiredResidualLayers =
      parsed.residualBlockType == "1" ? 3u : 2u;
  for (size_t index = 0; index < parsed.residualKernelSizes.size(); ++index) {
    if ((parsed.residualKernelSizes[index] & 1u) == 0 ||
        parsed.residualDilations[index].size() != requiredResidualLayers) {
      return SetError(error,
                      "RVC residual kernel/dilation topology is invalid");
    }
  }

  uint64_t hopLength = 1;
  for (size_t index = 0; index < parsed.upsampleRates.size(); ++index) {
    const uint32_t rate = parsed.upsampleRates[index];
    const uint32_t kernel = parsed.upsampleKernelSizes[index];
    if (kernel < rate || ((kernel - rate) & 1u) != 0 ||
        !CheckedMultiply(hopLength, rate, &hopLength) || hopLength > 8192) {
      return SetError(error, "RVC upsample topology is invalid");
    }
  }
  if (hopLength != sampleRateHz / 100u) {
    return SetError(error, "RVC upsample product does not match 100 Hz frames");
  }
  parsed.hopLength = static_cast<uint32_t>(hopLength);
  parsed.flowCount = kStandardFlowCount;
  parsed.flowLayers = kStandardFlowLayers;
  parsed.speakerCount = configuredSpeakerCount;
  *architecture = std::move(parsed);
  return true;
}

} // namespace

RVCRealtimeShapeSpec RVCRealtimeShapeSpec::WindowsRealtimeDefault() {
  return {};
}

RVCRealtimeShapeSpec
RVCRealtimeShapeSpec::LegacyBlockOnly60Milliseconds() {
  RVCRealtimeShapeSpec spec;
  spec.encoderFrames = 6u;
  spec.extraFrames = 0u;
  spec.blockFrames = 6u;
  spec.solaBufferFrames = 0u;
  spec.solaSearchFrames = 0u;
  spec.flowLookbackFrames = 0u;
  spec.synthesisFrames = 6u;
  return spec;
}

bool ResolveRVCFormantSpecialization(
    float formantSemitones,
    uint32_t sampleRateHz,
    uint32_t returnFrames,
    RVCFormantSpecialization *specialization,
    std::string *error) {
  if (!specialization)
    return SetError(error, "RVC formant specialization destination is null");
  *specialization = {};
  if (!std::isfinite(formantSemitones) || formantSemitones < -12.0f ||
      formantSemitones > 12.0f ||
      (sampleRateHz != 32000u && sampleRateHz != 40000u &&
       sampleRateHz != 48000u) ||
      returnFrames == 0u || returnFrames > kMaximumRealtimeFrames) {
    return SetError(error, "RVC formant specialization is out of bounds");
  }
  const double factor =
      std::pow(2.0, static_cast<double>(formantSemitones) / 12.0);
  const double synthesisValue =
      std::ceil(static_cast<double>(returnFrames) * factor);
  const double resampleValue =
      std::floor(factor * static_cast<double>(sampleRateHz) / 100.0);
  if (!std::isfinite(factor) || factor < 0.5 || factor > 2.0 ||
      synthesisValue < 1.0 ||
      synthesisValue > static_cast<double>(kMaximumRealtimeFrames) ||
      resampleValue < 1.0 ||
      resampleValue >
          static_cast<double>(std::numeric_limits<uint32_t>::max())) {
    return SetError(error, "RVC formant specialization extent is invalid");
  }
  specialization->factor = factor;
  specialization->synthesisFrames =
      static_cast<uint32_t>(synthesisValue);
  specialization->resampleInputSamplesPerFrame =
      static_cast<uint32_t>(resampleValue);
  return true;
}

RVCFormantTransition ClassifyRVCFormantTransition(
    uint32_t preparedSynthesisFrames,
    uint32_t requestedSynthesisFrames,
    bool running) noexcept {
  if (preparedSynthesisFrames == 0u ||
      preparedSynthesisFrames > kMaximumRealtimeFrames ||
      requestedSynthesisFrames == 0u ||
      requestedSynthesisFrames > kMaximumRealtimeFrames) {
    return RVCFormantTransition::Invalid;
  }
  if (preparedSynthesisFrames == requestedSynthesisFrames)
    return RVCFormantTransition::RealtimeUpdate;
  return running ? RVCFormantTransition::RejectWhileRunning
                 : RVCFormantTransition::ReprepareRequired;
}

bool ResolveRVCRealtimeShape(const RVCRealtimeShapeSpec &spec,
                             uint32_t hopLength,
                             RVCRealtimeShape *shape,
                             std::string *error) {
  if (!shape)
    return SetError(error, "RVC realtime shape destination is null");
  *shape = {};
  if (spec.encoderFrames == 0u ||
      spec.encoderFrames > kMaximumRealtimeFrames ||
      spec.extraFrames >= spec.encoderFrames ||
      spec.blockFrames == 0u ||
      spec.blockFrames > kMaximumRealtimeFrames ||
      spec.solaSearchFrames > spec.blockFrames ||
      spec.flowLookbackFrames > kMaximumRealtimeFrames ||
      spec.synthesisFrames == 0u ||
      spec.synthesisFrames > kMaximumRealtimeFrames ||
      hopLength == 0u || hopLength > 8192u) {
    return SetError(error, "RVC realtime frame contract is out of bounds");
  }

  uint64_t returnFrames = spec.blockFrames;
  if (!CheckedAdd(returnFrames, spec.solaBufferFrames, &returnFrames) ||
      !CheckedAdd(returnFrames, spec.solaSearchFrames, &returnFrames) ||
      returnFrames == 0u || returnFrames > kMaximumRealtimeFrames) {
    return SetError(error, "RVC realtime return-frame count overflows");
  }
  uint64_t tailEnd = 0u;
  if (!CheckedAdd(spec.extraFrames, returnFrames, &tailEnd) ||
      tailEnd > spec.encoderFrames) {
    return SetError(
        error,
        "RVC pitch/decoder tail exceeds the fixed encoder frame extent");
  }

  const uint32_t flowHead =
      spec.extraFrames > spec.flowLookbackFrames
          ? spec.extraFrames - spec.flowLookbackFrames
          : 0u;
  const uint32_t flowFrames = spec.encoderFrames - flowHead;
  const uint32_t decoderHead = spec.extraFrames - flowHead;
  if (decoderHead > flowFrames ||
      returnFrames > static_cast<uint64_t>(flowFrames - decoderHead)) {
    return SetError(error, "RVC flow/decoder tail contract is contradictory");
  }

  uint64_t baseOutputSamples = 0u;
  uint64_t outputSamples = 0u;
  uint64_t emittedSamples = 0u;
  uint64_t blockMilliseconds = 0u;
  if (!CheckedMultiply(returnFrames, hopLength, &baseOutputSamples) ||
      !CheckedMultiply(spec.synthesisFrames, hopLength, &outputSamples) ||
      !CheckedMultiply(spec.blockFrames, hopLength, &emittedSamples) ||
      !CheckedMultiply(spec.blockFrames, 10u, &blockMilliseconds) ||
      baseOutputSamples == 0u ||
      baseOutputSamples > kMaximumRealtimeSamples ||
      outputSamples == 0u || outputSamples > kMaximumRealtimeSamples ||
      emittedSamples == 0u || emittedSamples > kMaximumRealtimeSamples ||
      blockMilliseconds > std::numeric_limits<uint32_t>::max()) {
    return SetError(error, "RVC realtime sample extent overflows");
  }

  shape->encoderFrames = spec.encoderFrames;
  shape->skipHeadFrames = spec.extraFrames;
  shape->returnFrames = static_cast<uint32_t>(returnFrames);
  shape->synthesisFrames = spec.synthesisFrames;
  shape->flowHeadFrames = flowHead;
  shape->flowFrames = flowFrames;
  shape->decoderHeadFrames = decoderHead;
  shape->decoderFrames = spec.synthesisFrames;
  shape->blockMilliseconds = static_cast<uint32_t>(blockMilliseconds);
  shape->baseOutputSamples = static_cast<uint32_t>(baseOutputSamples);
  shape->outputSamples = static_cast<uint32_t>(outputSamples);
  shape->emittedSamples = static_cast<uint32_t>(emittedSamples);
  return true;
}

bool ResolveWindowsRVCRealtimeShapeSpec(
    uint32_t blockMilliseconds,
    uint32_t crossfadeMilliseconds,
    uint32_t extraMilliseconds,
    float formantSemitones,
    uint32_t sampleRateHz,
    RVCRealtimeShapeSpec *spec,
    RVCFormantSpecialization *formant,
    std::string *error) {
  if (!spec || !formant)
    return SetError(error, "Windows realtime shape destination is null");
  *spec = {};
  *formant = {};
  if (blockMilliseconds < 20u || blockMilliseconds > 1500u ||
      crossfadeMilliseconds < 10u || crossfadeMilliseconds > 150u ||
      extraMilliseconds < 50u || extraMilliseconds > 5000u ||
      blockMilliseconds % 10u != 0u ||
      crossfadeMilliseconds % 10u != 0u ||
      extraMilliseconds % 10u != 0u) {
    return SetError(
        error,
        "Windows realtime controls must use the supported 10 ms ranges");
  }

  const uint32_t blockFrames = blockMilliseconds / 10u;
  const uint32_t crossfadeFrames = crossfadeMilliseconds / 10u;
  const uint32_t extraFrames = extraMilliseconds / 10u;
  const uint32_t solaBufferFrames =
      std::min<uint32_t>(crossfadeFrames, 4u);
  constexpr uint32_t solaSearchFrames = 1u;
  uint64_t encoderFrames = extraFrames;
  if (!CheckedAdd(encoderFrames, crossfadeFrames, &encoderFrames) ||
      !CheckedAdd(encoderFrames, solaSearchFrames, &encoderFrames) ||
      !CheckedAdd(encoderFrames, blockFrames, &encoderFrames) ||
      encoderFrames > kMaximumRealtimeFrames) {
    return SetError(error, "Windows realtime history extent overflows");
  }
  uint64_t returnFrames = blockFrames;
  if (!CheckedAdd(returnFrames, solaBufferFrames, &returnFrames) ||
      !CheckedAdd(returnFrames, solaSearchFrames, &returnFrames) ||
      returnFrames > kMaximumRealtimeFrames) {
    return SetError(error, "Windows realtime return extent overflows");
  }
  if (!ResolveRVCFormantSpecialization(
          formantSemitones, sampleRateHz,
          static_cast<uint32_t>(returnFrames), formant, error)) {
    return false;
  }

  RVCRealtimeShapeSpec resolved;
  resolved.encoderFrames = static_cast<uint32_t>(encoderFrames);
  resolved.extraFrames = extraFrames;
  resolved.blockFrames = blockFrames;
  resolved.solaBufferFrames = solaBufferFrames;
  resolved.solaSearchFrames = solaSearchFrames;
  resolved.flowLookbackFrames = 24u;
  resolved.synthesisFrames = formant->synthesisFrames;
  RVCRealtimeShape validated;
  if (!ResolveRVCRealtimeShape(
          resolved, sampleRateHz / 100u, &validated, error)) {
    return false;
  }
  *spec = resolved;
  return true;
}

bool RVCModelPlanner::Build(const RVCModelInfo &model, RVCModelPlan *plan,
                            std::string *error) const {
  return Build(model, RVCRealtimeShapeSpec::WindowsRealtimeDefault(), plan,
               error);
}

bool RVCModelPlanner::Build(const RVCModelInfo &model,
                            const RVCRealtimeShapeSpec &realtimeShape,
                            RVCModelPlan *plan,
                            std::string *error) const {
  if (!plan)
    return SetError(error, "RVC plan destination is null");
  *plan = {};
  if (error)
    error->clear();
  if (!ParseArchitecture(model, &plan->architecture, error))
    return false;
  RVCRealtimeShape resolvedRealtimeShape;
  if (!ResolveRVCRealtimeShape(realtimeShape, plan->architecture.hopLength,
                               &resolvedRealtimeShape, error)) {
    return false;
  }
  plan->realtimeShape = realtimeShape;

  WeightTable weights(model, plan, error);
  if (!weights.Initialize())
    return false;
  PlanBuilder builder(plan, &weights, error);

  // The remainder of Build constructs and validates the exact inference
  // operator topology. It is intentionally kept in this translation unit so
  // no importer or engine path can bypass full weight consumption.
  const RVCArchitecturePlan &architecture = plan->architecture;
  const int64_t contentChannels = architecture.contentDimensions;
  const int64_t hiddenChannels = architecture.hiddenChannels;
  const int64_t interChannels = architecture.interChannels;
  const int64_t filterChannels = architecture.filterChannels;
  const int64_t ginChannels = architecture.speakerEmbeddingChannels;
  const int64_t halfChannels = interChannels / 2;
  const Shape phoneShape{1, -1, contentChannels};
  const Shape hiddenNTC{1, -1, hiddenChannels};
  const Shape hiddenNCT{1, hiddenChannels, -1};
  const Shape interNCT{1, interChannels, -1};
  const Shape maskShape{1, 1, -1};

  if (!builder.DeclareInput("phone", spx::TensorDataType::Float16,
                            phoneShape) ||
      !builder.DeclareInput("length", spx::TensorDataType::Int64, {1}) ||
      !builder.DeclareInput("sid", spx::TensorDataType::Int64, {1}) ||
      !builder.DeclareInput("posterior_noise",
                            spx::TensorDataType::Float16, interNCT)) {
    return false;
  }
  if (architecture.usesF0 &&
      (!builder.DeclareInput("pitch", spx::TensorDataType::Int64, {1, -1}) ||
       !builder.DeclareInput("pitchf", spx::TensorDataType::Float32,
                             {1, -1}) ||
       !builder.DeclareInput("nsf_noise",
                             spx::TensorDataType::Float16, {1, -1, 1}))) {
    return false;
  }

  const RVCTensorDescriptor *speakerTensor = weights.Find("emb_g.weight");
  if (!speakerTensor || speakerTensor->shape.size() != 2 ||
      speakerTensor->shape[0] == 0 || speakerTensor->shape[0] > (1u << 20) ||
      speakerTensor->shape[1] != architecture.speakerEmbeddingChannels) {
    return SetError(error, "speaker embedding table shape is invalid");
  }
  plan->architecture.speakerCount =
      static_cast<uint32_t>(speakerTensor->shape[0]);
  std::vector<RVCPlanWeight> speakerWeights;
  if (!Consume(&weights, "emb_g.weight", {-1, ginChannels}, "embedding_table",
               &speakerWeights) ||
      !builder.Add(
          "speaker.embedding", "emb_g", "Embedding", {"sid"},
          {{"speaker.g", spx::TensorDataType::Float16, {1, ginChannels, 1}}},
          std::move(speakerWeights), {IntegerAttribute("axis", 0)},
          {"Gather", "Reshape"})) {
    return false;
  }

  std::vector<RVCPlanWeight> phoneWeights;
  if (!ConsumeLinear(&weights, "enc_p.emb_phone", hiddenChannels,
                     contentChannels, true, &phoneWeights) ||
      !builder.Add(
          "text.phone_linear", "enc_p.emb_phone", "Linear", {"phone"},
          {{"text.phone_embedding", spx::TensorDataType::Float16, hiddenNTC}},
          std::move(phoneWeights),
          {IntegerAttribute("weight_layout_out_in", 1)}, {"MatMul", "Add"})) {
    return false;
  }
  std::string textNTC = "text.phone_embedding";
  if (architecture.usesF0) {
    std::vector<RVCPlanWeight> pitchWeights;
    if (!Consume(&weights, "enc_p.emb_pitch.weight", {256, hiddenChannels},
                 "embedding_table", &pitchWeights) ||
        !builder.Add("text.pitch_embedding", "enc_p.emb_pitch", "Embedding",
                     {"pitch"},
                     {{"text.pitch_embedding.value",
                       spx::TensorDataType::Float16, hiddenNTC}},
                     std::move(pitchWeights), {IntegerAttribute("axis", 0)},
                     {"Gather"}) ||
        !builder.Add(
            "text.phone_pitch_add", "enc_p", "Add",
            {textNTC, "text.pitch_embedding.value"},
            {{"text.phone_pitch", spx::TensorDataType::Float16, hiddenNTC}})) {
      return false;
    }
    textNTC = "text.phone_pitch";
  } else if (weights.Find("enc_p.emb_pitch.weight")) {
    return SetError(error,
                    "non-F0 RVC model unexpectedly contains pitch embedding");
  }

  if (!builder.Add(
          "text.embedding_scale", "enc_p", "Multiply", {textNTC},
          {{"text.scaled_embedding", spx::TensorDataType::Float16, hiddenNTC}},
          {},
          {FloatAttribute("scalar",
                          std::sqrt(static_cast<double>(hiddenChannels)))}) ||
      !builder.Add("text.embedding_activation", "enc_p", "LeakyReLU",
                   {"text.scaled_embedding"},
                   {{"text.activated_embedding", spx::TensorDataType::Float16,
                     hiddenNTC}},
                   {}, {FloatAttribute("negative_slope", 0.1)}) ||
      !builder.Add(
          "text.embedding_transpose", "enc_p", "Transpose",
          {"text.activated_embedding"},
          {{"text.encoder_input", spx::TensorDataType::Float16, hiddenNCT}}, {},
          {IntegersAttribute("permutation", {0, 2, 1})}) ||
      !builder.Add("text.sequence_mask", "enc_p", "SequenceMask",
                   {"length", "text.encoder_input"},
                   {{"text.mask", spx::TensorDataType::Float16, maskShape}}, {},
                   {}, {"Range", "Compare", "Cast", "Unsqueeze"}) ||
      !builder.Add(
          "text.mask_input", "enc_p", "Multiply",
          {"text.encoder_input", "text.mask"},
          {{"text.layer_input.0", spx::TensorDataType::Float16, hiddenNCT}})) {
    return false;
  }

  for (uint32_t layer = 0; layer < architecture.encoderLayers; ++layer) {
    const std::string layerText = std::to_string(layer);
    const std::string attentionBase = "enc_p.encoder.attn_layers." + layerText;
    const int64_t headChannels = hiddenChannels / architecture.attentionHeads;
    std::vector<RVCPlanWeight> attentionWeights;
    if (!Consume(&weights, attentionBase + ".emb_rel_k", {1, 21, headChannels},
                 "relative_key", &attentionWeights) ||
        !Consume(&weights, attentionBase + ".emb_rel_v", {1, 21, headChannels},
                 "relative_value", &attentionWeights) ||
        !ConsumeConv(&weights, attentionBase + ".conv_q", hiddenChannels,
                     hiddenChannels, 1, true, &attentionWeights) ||
        !ConsumeConv(&weights, attentionBase + ".conv_k", hiddenChannels,
                     hiddenChannels, 1, true, &attentionWeights) ||
        !ConsumeConv(&weights, attentionBase + ".conv_v", hiddenChannels,
                     hiddenChannels, 1, true, &attentionWeights) ||
        !ConsumeConv(&weights, attentionBase + ".conv_o", hiddenChannels,
                     hiddenChannels, 1, true, &attentionWeights)) {
      return false;
    }
    const std::string layerInput = "text.layer_input." + layerText;
    const std::string attentionOutput = "text.attention." + layerText;
    const std::string attentionResidual =
        "text.attention_residual." + layerText;
    const std::string norm1 = "text.norm1." + layerText;
    if (!builder.Add(
            "text.attention." + layerText, attentionBase,
            "RelativeSelfAttention", {layerInput, "text.mask"},
            {{attentionOutput, spx::TensorDataType::Float16, hiddenNCT}},
            std::move(attentionWeights),
            {IntegerAttribute("heads", architecture.attentionHeads),
             IntegerAttribute("window_size", 10),
             IntegerAttribute("heads_share_relative_embedding", 1)},
            {"Conv1D", "Reshape", "Transpose", "MatMul", "Scale", "Add", "Pad",
             "Slice", "Softmax", "Multiply"}) ||
        !builder.Add(
            "text.attention_residual." + layerText, "enc_p.encoder", "Add",
            {layerInput, attentionOutput},
            {{attentionResidual, spx::TensorDataType::Float16, hiddenNCT}})) {
      return false;
    }
    std::vector<RVCPlanWeight> norm1Weights;
    const std::string norm1Base = "enc_p.encoder.norm_layers_1." + layerText;
    if (!Consume(&weights, norm1Base + ".gamma", {hiddenChannels}, "scale",
                 &norm1Weights) ||
        !Consume(&weights, norm1Base + ".beta", {hiddenChannels}, "bias",
                 &norm1Weights) ||
        !builder.Add(
            "text.norm1." + layerText, norm1Base, "LayerNorm",
            {attentionResidual},
            {{norm1, spx::TensorDataType::Float16, hiddenNCT}},
            std::move(norm1Weights),
            {IntegerAttribute("axis", 1), FloatAttribute("epsilon", 1.0e-5)})) {
      return false;
    }

    const std::string ffnBase = "enc_p.encoder.ffn_layers." + layerText;
    const std::string ffnPad1 = "text.ffn_pad1." + layerText;
    const std::string ffnHidden = "text.ffn_hidden." + layerText;
    const std::string ffnActivated = "text.ffn_activated." + layerText;
    const std::string ffnPad2 = "text.ffn_pad2." + layerText;
    const std::string ffnOutput = "text.ffn_output." + layerText;
    const uint32_t leftPadding = (architecture.encoderKernelSize - 1u) / 2u;
    const uint32_t rightPadding = architecture.encoderKernelSize / 2u;
    if (!builder.Add(
            "text.ffn_pad1." + layerText, ffnBase, "Pad", {norm1},
            {{ffnPad1, spx::TensorDataType::Float16, hiddenNCT}}, {},
            {IntegersAttribute("padding",
                               {0, 0, 0, 0, static_cast<int64_t>(leftPadding),
                                static_cast<int64_t>(rightPadding)}),
             StringAttribute("mode", "constant")})) {
      return false;
    }
    std::vector<RVCPlanWeight> ffn1Weights;
    if (!ConsumeConv(&weights, ffnBase + ".conv_1", filterChannels,
                     hiddenChannels, architecture.encoderKernelSize, true,
                     &ffn1Weights) ||
        !builder.Add("text.ffn_conv1." + layerText, ffnBase + ".conv_1",
                     "Conv1D", {ffnPad1},
                     {{ffnHidden,
                       spx::TensorDataType::Float16,
                       {1, filterChannels, -1}}},
                     std::move(ffn1Weights),
                     {IntegerAttribute("stride", 1),
                      IntegerAttribute("dilation", 1),
                      IntegerAttribute("groups", 1),
                      StringAttribute("layout", "NCT")})) {
      return false;
    }
    if (!builder.Add("text.ffn_relu." + layerText, ffnBase, "ReLU", {ffnHidden},
                     {{ffnActivated,
                       spx::TensorDataType::Float16,
                       {1, filterChannels, -1}}}) ||
        !builder.Add(
            "text.ffn_pad2." + layerText, ffnBase, "Pad", {ffnActivated},
            {{ffnPad2, spx::TensorDataType::Float16, {1, filterChannels, -1}}},
            {},
            {IntegersAttribute("padding",
                               {0, 0, 0, 0, static_cast<int64_t>(leftPadding),
                                static_cast<int64_t>(rightPadding)}),
             StringAttribute("mode", "constant")})) {
      return false;
    }
    std::vector<RVCPlanWeight> ffn2Weights;
    if (!ConsumeConv(&weights, ffnBase + ".conv_2", hiddenChannels,
                     filterChannels, architecture.encoderKernelSize, true,
                     &ffn2Weights) ||
        !builder.Add(
            "text.ffn_conv2." + layerText, ffnBase + ".conv_2", "Conv1D",
            {ffnPad2}, {{ffnOutput, spx::TensorDataType::Float16, hiddenNCT}},
            std::move(ffn2Weights),
            {IntegerAttribute("stride", 1), IntegerAttribute("dilation", 1),
             IntegerAttribute("groups", 1),
             StringAttribute("layout", "NCT")})) {
      return false;
    }
    const std::string ffnMasked = "text.ffn_masked." + layerText;
    const std::string ffnResidual = "text.ffn_residual." + layerText;
    const std::string nextLayer =
        "text.layer_input." + std::to_string(layer + 1u);
    if (!builder.Add("text.ffn_mask." + layerText, ffnBase, "Multiply",
                     {ffnOutput, "text.mask"},
                     {{ffnMasked, spx::TensorDataType::Float16, hiddenNCT}}) ||
        !builder.Add(
            "text.ffn_residual." + layerText, "enc_p.encoder", "Add",
            {norm1, ffnMasked},
            {{ffnResidual, spx::TensorDataType::Float16, hiddenNCT}})) {
      return false;
    }
    std::vector<RVCPlanWeight> norm2Weights;
    const std::string norm2Base = "enc_p.encoder.norm_layers_2." + layerText;
    if (!Consume(&weights, norm2Base + ".gamma", {hiddenChannels}, "scale",
                 &norm2Weights) ||
        !Consume(&weights, norm2Base + ".beta", {hiddenChannels}, "bias",
                 &norm2Weights) ||
        !builder.Add(
            "text.norm2." + layerText, norm2Base, "LayerNorm", {ffnResidual},
            {{nextLayer, spx::TensorDataType::Float16, hiddenNCT}},
            std::move(norm2Weights),
            {IntegerAttribute("axis", 1), FloatAttribute("epsilon", 1.0e-5)})) {
      return false;
    }
  }

  const std::string finalEncoderLayer =
      "text.layer_input." + std::to_string(architecture.encoderLayers);
  const std::string flowEncoderInput = "text.flow_tail";
  const std::string flowMask = "text.flow_mask";
  if (!builder.Add(
          "text.flow_tail_slice", "enc_p", "Slice", {finalEncoderLayer},
          {{flowEncoderInput, spx::TensorDataType::Float16, hiddenNCT}}, {},
          {IntegerAttribute("axis", 2),
           IntegerAttribute("start", resolvedRealtimeShape.flowHeadFrames),
           IntegerAttribute("length", resolvedRealtimeShape.flowFrames)}) ||
      !builder.Add(
          "text.flow_mask_slice", "enc_p", "Slice", {"text.mask"},
          {{flowMask, spx::TensorDataType::Float16, maskShape}}, {},
          {IntegerAttribute("axis", 2),
           IntegerAttribute("start", resolvedRealtimeShape.flowHeadFrames),
           IntegerAttribute("length", resolvedRealtimeShape.flowFrames)})) {
    return false;
  }
  std::vector<RVCPlanWeight> projectionWeights;
  if (!ConsumeConv(&weights, "enc_p.proj", interChannels * 2, hiddenChannels, 1,
                   true, &projectionWeights) ||
      !builder.Add(
          "text.posterior_projection", "enc_p.proj", "Conv1D",
          {flowEncoderInput},
          {{"text.stats",
            spx::TensorDataType::Float16,
            {1, interChannels * 2, -1}}},
          std::move(projectionWeights),
          {IntegerAttribute("stride", 1), IntegerAttribute("dilation", 1),
           IntegerAttribute("groups", 1), StringAttribute("layout", "NCT")}) ||
      !builder.Add("text.posterior_mask", "enc_p", "Multiply",
                   {"text.stats", flowMask},
                   {{"text.masked_stats",
                     spx::TensorDataType::Float16,
                     {1, interChannels * 2, -1}}}) ||
      !builder.Add(
          "text.posterior_split", "enc_p", "Split", {"text.masked_stats"},
          {{"text.mean", spx::TensorDataType::Float16, interNCT},
           {"text.log_scale", spx::TensorDataType::Float16, interNCT}},
          {},
          {IntegerAttribute("axis", 1),
           IntegersAttribute("sizes", {interChannels, interChannels})}) ||
      !builder.Add("text.posterior_exp", "enc_p", "Exp", {"text.log_scale"},
                   {{"text.scale", spx::TensorDataType::Float16, interNCT}}) ||
      !builder.Add("text.posterior_noise", "enc_p", "Identity",
                   {"posterior_noise"},
                   {{"text.noise", spx::TensorDataType::Float16, interNCT}}, {},
                   {StringAttribute("source", "explicit_model_input")}) ||
      !builder.Add(
          "text.posterior_scale_noise", "enc_p", "Multiply",
          {"text.scale", "text.noise"},
          {{"text.scaled_noise", spx::TensorDataType::Float16, interNCT}}, {},
          {FloatAttribute("rhs_scalar", 0.66666)}) ||
      !builder.Add(
          "text.posterior_add", "enc_p", "Add",
          {"text.mean", "text.scaled_noise"},
          {{"text.sample_unmasked", spx::TensorDataType::Float16, interNCT}}) ||
      !builder.Add("text.posterior_sample", "enc_p", "Multiply",
                   {"text.sample_unmasked", flowMask},
                   {{"flow.input", spx::TensorDataType::Float16, interNCT}})) {
    return false;
  }

  std::string flowCurrent = "flow.input";
  for (int32_t flow = static_cast<int32_t>(architecture.flowCount) - 1;
       flow >= 0; --flow) {
    const std::string flowText = std::to_string(flow);
    const std::string moduleIndex = std::to_string(flow * 2);
    const std::string moduleBase = "flow.flows." + moduleIndex;
    const std::string flipOutput = "flow." + flowText + ".flipped";
    if (!builder.Add("flow.flip." + flowText,
                     "flow.flows." + std::to_string(flow * 2 + 1), "Flip",
                     {flowCurrent},
                     {{flipOutput, spx::TensorDataType::Float16, interNCT}}, {},
                     {IntegerAttribute("axis", 1)}, {"Reverse"})) {
      return false;
    }

    const std::string x0 = "flow." + flowText + ".x0";
    const std::string x1 = "flow." + flowText + ".x1";
    if (!builder.Add(
            "flow.split." + flowText, moduleBase, "Split", {flipOutput},
            {{x0, spx::TensorDataType::Float16, {1, halfChannels, -1}},
             {x1, spx::TensorDataType::Float16, {1, halfChannels, -1}}},
            {},
            {IntegerAttribute("axis", 1),
             IntegersAttribute("sizes", {halfChannels, halfChannels})})) {
      return false;
    }

    std::vector<RVCPlanWeight> preWeights;
    const std::string preOutput = "flow." + flowText + ".pre";
    if (!ConsumeConv(&weights, moduleBase + ".pre", hiddenChannels,
                     halfChannels, 1, true, &preWeights) ||
        !builder.Add(
            "flow.pre." + flowText, moduleBase + ".pre", "Conv1D", {x0},
            {{preOutput, spx::TensorDataType::Float16, hiddenNCT}},
            std::move(preWeights),
            {IntegerAttribute("stride", 1), IntegerAttribute("dilation", 1),
             IntegerAttribute("groups", 1),
             StringAttribute("layout", "NCT")}) ||
        !builder.Add("flow.pre_mask." + flowText, moduleBase, "Multiply",
                     {preOutput, flowMask},
                     {{"flow." + flowText + ".wn_input",
                       spx::TensorDataType::Float16, hiddenNCT}})) {
      return false;
    }

    const int64_t conditioningChannels =
        hiddenChannels * 2 * architecture.flowLayers;
    std::vector<RVCPlanWeight> conditionWeights;
    if (!ConsumeWeightNormConv(&weights, moduleBase + ".enc.cond_layer",
                               conditioningChannels, ginChannels, 1, false,
                               &conditionWeights) ||
        !builder.Add(
            "flow.condition." + flowText, moduleBase + ".enc.cond_layer",
            "WeightNormConv1D", {"speaker.g"},
            {{"flow." + flowText + ".condition",
              spx::TensorDataType::Float16,
              {1, conditioningChannels, 1}}},
            std::move(conditionWeights),
            {IntegerAttribute("stride", 1), IntegerAttribute("dilation", 1),
             IntegerAttribute("groups", 1), StringAttribute("layout", "NCT")},
            {"WeightNormMaterialize", "Conv1D"})) {
      return false;
    }

    std::string wnState = "flow." + flowText + ".wn_input";
    std::string skipState;
    for (uint32_t layer = 0; layer < architecture.flowLayers; ++layer) {
      const std::string layerText = std::to_string(layer);
      const std::string wnBase = moduleBase + ".enc";
      const std::string inBase = wnBase + ".in_layers." + layerText;
      const std::string inOutput =
          "flow." + flowText + ".wn." + layerText + ".in";
      std::vector<RVCPlanWeight> inWeights;
      if (!ConsumeWeightNormConv(&weights, inBase, hiddenChannels * 2,
                                 hiddenChannels, kStandardFlowKernel, false,
                                 &inWeights) ||
          !builder.Add(
              "flow.wn_in." + flowText + "." + layerText, inBase,
              "WeightNormConv1D", {wnState},
              {{inOutput,
                spx::TensorDataType::Float16,
                {1, hiddenChannels * 2, -1}}},
              std::move(inWeights),
              {IntegerAttribute("stride", 1), IntegerAttribute("dilation", 1),
               IntegerAttribute("padding", (kStandardFlowKernel - 1) / 2),
               IntegerAttribute("groups", 1), StringAttribute("layout", "NCT")},
              {"WeightNormMaterialize", "Conv1D"})) {
        return false;
      }
      const std::string conditionSlice =
          "flow." + flowText + ".wn." + layerText + ".condition";
      if (!builder.Add("flow.condition_slice." + flowText + "." + layerText,
                       wnBase, "Slice", {"flow." + flowText + ".condition"},
                       {{conditionSlice,
                         spx::TensorDataType::Float16,
                         {1, hiddenChannels * 2, 1}}},
                       {},
                       {IntegerAttribute("axis", 1),
                        IntegerAttribute("start", layer * hiddenChannels * 2),
                        IntegerAttribute("length", hiddenChannels * 2)})) {
        return false;
      }
      const std::string acts =
          "flow." + flowText + ".wn." + layerText + ".acts";
      if (!builder.Add("flow.fused_gate." + flowText + "." + layerText, wnBase,
                       "FusedAddTanhSigmoid", {inOutput, conditionSlice},
                       {{acts, spx::TensorDataType::Float16, hiddenNCT}}, {},
                       {IntegerAttribute("split_axis", 1)},
                       {"Add", "Split", "Tanh", "Sigmoid", "Multiply"})) {
        return false;
      }

      const bool finalLayer = layer + 1u == architecture.flowLayers;
      const int64_t resSkipChannels =
          finalLayer ? hiddenChannels : hiddenChannels * 2;
      const std::string resSkipBase = wnBase + ".res_skip_layers." + layerText;
      const std::string resSkipOutput =
          "flow." + flowText + ".wn." + layerText + ".res_skip";
      std::vector<RVCPlanWeight> resSkipWeights;
      if (!ConsumeWeightNormConv(&weights, resSkipBase, resSkipChannels,
                                 hiddenChannels, 1, false, &resSkipWeights) ||
          !builder.Add(
              "flow.res_skip." + flowText + "." + layerText, resSkipBase,
              "WeightNormConv1D", {acts},
              {{resSkipOutput,
                spx::TensorDataType::Float16,
                {1, resSkipChannels, -1}}},
              std::move(resSkipWeights),
              {IntegerAttribute("stride", 1), IntegerAttribute("dilation", 1),
               IntegerAttribute("groups", 1), StringAttribute("layout", "NCT")},
              {"WeightNormMaterialize", "Conv1D"})) {
        return false;
      }

      std::string layerSkip = resSkipOutput;
      if (!finalLayer) {
        const std::string residual =
            "flow." + flowText + ".wn." + layerText + ".residual";
        layerSkip = "flow." + flowText + ".wn." + layerText + ".skip";
        if (!builder.Add("flow.res_skip_split." + flowText + "." + layerText,
                         wnBase, "Split", {resSkipOutput},
                         {{residual, spx::TensorDataType::Float16, hiddenNCT},
                          {layerSkip, spx::TensorDataType::Float16, hiddenNCT}},
                         {},
                         {IntegerAttribute("axis", 1),
                          IntegersAttribute(
                              "sizes", {hiddenChannels, hiddenChannels})}) ||
            !builder.Add(
                "flow.residual_add." + flowText + "." + layerText, wnBase,
                "Add", {wnState, residual},
                {{"flow." + flowText + ".wn." + layerText + ".state_unmasked",
                  spx::TensorDataType::Float16, hiddenNCT}}) ||
            !builder.Add(
                "flow.residual_mask." + flowText + "." + layerText, wnBase,
                "Multiply",
                {"flow." + flowText + ".wn." + layerText + ".state_unmasked",
                 flowMask},
                {{"flow." + flowText + ".wn." + layerText + ".state",
                  spx::TensorDataType::Float16, hiddenNCT}})) {
          return false;
        }
        wnState = "flow." + flowText + ".wn." + layerText + ".state";
      }
      if (skipState.empty()) {
        skipState = layerSkip;
      } else {
        const std::string accumulated =
            "flow." + flowText + ".wn." + layerText + ".skip_accumulated";
        if (!builder.Add(
                "flow.skip_add." + flowText + "." + layerText, wnBase, "Add",
                {skipState, layerSkip},
                {{accumulated, spx::TensorDataType::Float16, hiddenNCT}})) {
          return false;
        }
        skipState = accumulated;
      }
    }

    const std::string couplingMean = "flow." + flowText + ".mean";
    std::vector<RVCPlanWeight> postWeights;
    if (!ConsumeConv(&weights, moduleBase + ".post", halfChannels,
                     hiddenChannels, 1, true, &postWeights) ||
        !builder.Add("flow.post." + flowText, moduleBase + ".post", "Conv1D",
                     {skipState},
                     {{couplingMean,
                       spx::TensorDataType::Float16,
                       {1, halfChannels, -1}}},
                     std::move(postWeights),
                     {IntegerAttribute("stride", 1),
                      IntegerAttribute("dilation", 1),
                      IntegerAttribute("groups", 1),
                      StringAttribute("layout", "NCT")}) ||
        !builder.Add("flow.reverse_subtract." + flowText, moduleBase,
                     "Subtract", {x1, couplingMean},
                     {{"flow." + flowText + ".x1_unmasked",
                       spx::TensorDataType::Float16,
                       {1, halfChannels, -1}}}) ||
        !builder.Add("flow.reverse_mask." + flowText, moduleBase, "Multiply",
                     {"flow." + flowText + ".x1_unmasked", flowMask},
                     {{"flow." + flowText + ".x1_reversed",
                       spx::TensorDataType::Float16,
                       {1, halfChannels, -1}}}) ||
        !builder.Add("flow.concat." + flowText, moduleBase, "Concat",
                     {x0, "flow." + flowText + ".x1_reversed"},
                     {{"flow.output." + flowText, spx::TensorDataType::Float16,
                       interNCT}},
                     {}, {IntegerAttribute("axis", 1)})) {
      return false;
    }
    flowCurrent = "flow.output." + flowText;
  }

  const std::string decoderLatentUnmasked = "decoder.latent_tail_unmasked";
  const std::string decoderMask = "decoder.mask_tail";
  const std::string decoderLatent = "decoder.latent_tail";
  const std::string decoderLatentResampled = "decoder.latent_resampled";
  if (!builder.Add(
          "decoder.latent_tail_slice", "dec", "Slice", {flowCurrent},
          {{decoderLatentUnmasked, spx::TensorDataType::Float16, interNCT}}, {},
          {IntegerAttribute("axis", 2),
           IntegerAttribute("start", resolvedRealtimeShape.decoderHeadFrames),
           IntegerAttribute("length", resolvedRealtimeShape.returnFrames)}) ||
      !builder.Add(
          "decoder.mask_tail_slice", "dec", "Slice", {flowMask},
          {{decoderMask, spx::TensorDataType::Float16, maskShape}}, {},
          {IntegerAttribute("axis", 2),
           IntegerAttribute("start", resolvedRealtimeShape.decoderHeadFrames),
           IntegerAttribute("length", resolvedRealtimeShape.returnFrames)}) ||
      !builder.Add("decoder.latent_mask", "dec", "Multiply",
                   {decoderLatentUnmasked, decoderMask},
                   {{decoderLatent, spx::TensorDataType::Float16, interNCT}}) ||
      !builder.Add(
          "decoder.latent_interpolate", "dec", "Interpolate1DLinear",
          {decoderLatent},
          {{decoderLatentResampled, spx::TensorDataType::Float16, interNCT}},
          {},
          {StringAttribute("mode", "linear"),
           IntegerAttribute("size", resolvedRealtimeShape.synthesisFrames),
           IntegerAttribute("align_corners", 0)})) {
    return false;
  }
  flowCurrent = decoderLatentResampled;

  std::string harmonicSource;
  if (architecture.usesF0) {
    const std::string decoderPitch = "decoder.pitchf_tail";
    if (!builder.Add(
            "decoder.pitchf_tail_slice", "dec", "Slice", {"pitchf"},
            {{decoderPitch, spx::TensorDataType::Float32, {1, -1}}}, {},
            {IntegerAttribute("axis", 1),
             IntegerAttribute("start", resolvedRealtimeShape.skipHeadFrames),
             IntegerAttribute("length", resolvedRealtimeShape.returnFrames)})) {
      return false;
    }
    std::vector<RVCPlanWeight> sourceWeights;
    const std::string rawHarmonicSource = "decoder.harmonic_source_raw";
    if (!ConsumeLinear(&weights, "dec.m_source.l_linear", 1, 1, true,
                       &sourceWeights) ||
        !builder.Add(
            "decoder.nsf_source", "dec.m_source", "NSFSource",
            {decoderPitch, "nsf_noise"},
            {{rawHarmonicSource,
              spx::TensorDataType::Float16,
              {1, 1, -1}}},
            std::move(sourceWeights),
            {IntegerAttribute("sample_rate", architecture.sampleRateHz),
             IntegerAttribute("upsample_factor", architecture.hopLength),
             FloatAttribute("sine_amplitude", 0.1),
             FloatAttribute("noise_standard_deviation", 0.003)},
            {"Unsqueeze", "Multiply", "Modulo", "CumulativeSum", "Interpolate",
             "Subtract", "Compare", "Sin", "Select", "Linear",
             "Tanh", "Transpose"}) ||
        !builder.Add(
            "decoder.harmonic_interpolate", "dec.m_source",
            "Interpolate1DLinear", {rawHarmonicSource},
            {{"decoder.harmonic_source", spx::TensorDataType::Float16,
              {1, 1, -1}}},
            {},
            {StringAttribute("mode", "linear"),
             IntegerAttribute("size", resolvedRealtimeShape.outputSamples),
             IntegerAttribute("align_corners", 0)})) {
      return false;
    }
    harmonicSource = "decoder.harmonic_source";
  } else if (weights.Find("dec.m_source.l_linear.weight") ||
             weights.Find("dec.m_source.l_linear.bias")) {
    return SetError(error, "non-F0 RVC model unexpectedly contains NSF source");
  }

  const int64_t initialChannels = architecture.upsampleInitialChannels;
  std::vector<RVCPlanWeight> decoderPreWeights;
  if (!ConsumeConv(&weights, "dec.conv_pre", initialChannels, interChannels, 7,
                   true, &decoderPreWeights) ||
      !builder.Add(
          "decoder.conv_pre", "dec.conv_pre", "Conv1D", {flowCurrent},
          {{"decoder.pre",
            spx::TensorDataType::Float16,
            {1, initialChannels, -1}}},
          std::move(decoderPreWeights),
          {IntegerAttribute("stride", 1), IntegerAttribute("dilation", 1),
           IntegerAttribute("padding", 3), IntegerAttribute("groups", 1),
           StringAttribute("layout", "NCT")})) {
    return false;
  }
  std::vector<RVCPlanWeight> decoderConditionWeights;
  if (!ConsumeConv(&weights, "dec.cond", initialChannels, ginChannels, 1, true,
                   &decoderConditionWeights) ||
      !builder.Add(
          "decoder.condition", "dec.cond", "Conv1D", {"speaker.g"},
          {{"decoder.condition.value",
            spx::TensorDataType::Float16,
            {1, initialChannels, 1}}},
          std::move(decoderConditionWeights),
          {IntegerAttribute("stride", 1), IntegerAttribute("dilation", 1),
           IntegerAttribute("groups", 1), StringAttribute("layout", "NCT")}) ||
      !builder.Add("decoder.condition_add", "dec", "Add",
                   {"decoder.pre", "decoder.condition.value"},
                   {{"decoder.stage_input.0",
                     spx::TensorDataType::Float16,
                     {1, initialChannels, -1}}})) {
    return false;
  }

  for (size_t stage = 0; stage < architecture.upsampleRates.size(); ++stage) {
    const std::string stageText = std::to_string(stage);
    if (stage >= 31 || initialChannels % (int64_t{1} << stage) != 0 ||
        initialChannels % (int64_t{1} << (stage + 1u)) != 0) {
      return SetError(error, "decoder channel pyramid is not integral");
    }
    const int64_t stageInputChannels = initialChannels / (int64_t{1} << stage);
    const int64_t stageOutputChannels =
        initialChannels / (int64_t{1} << (stage + 1u));
    const uint32_t upsampleRate = architecture.upsampleRates[stage];
    const uint32_t upsampleKernel = architecture.upsampleKernelSizes[stage];

    const std::string activated = "decoder.stage." + stageText + ".activated";
    if (!builder.Add("decoder.leaky_relu." + stageText, "dec", "LeakyReLU",
                     {"decoder.stage_input." + stageText},
                     {{activated,
                       spx::TensorDataType::Float16,
                       {1, stageInputChannels, -1}}},
                     {}, {FloatAttribute("negative_slope", 0.1)})) {
      return false;
    }
    std::vector<RVCPlanWeight> upsampleWeights;
    const std::string upsampleBase = "dec.ups." + stageText;
    const std::string upsampled = "decoder.stage." + stageText + ".upsampled";
    if (!ConsumeWeightNormConv(&weights, upsampleBase, stageOutputChannels,
                               stageInputChannels, upsampleKernel, true,
                               &upsampleWeights) ||
        !builder.Add(
            "decoder.upsample." + stageText, upsampleBase, "ConvTranspose1D",
            {activated},
            {{upsampled,
              spx::TensorDataType::Float16,
              {1, stageOutputChannels, -1}}},
            std::move(upsampleWeights),
            {IntegerAttribute("stride", upsampleRate),
             IntegerAttribute("dilation", 1),
             IntegerAttribute("padding", (upsampleKernel - upsampleRate) / 2u),
             IntegerAttribute("output_padding", 0),
             IntegerAttribute("groups", 1),
             IntegerAttribute("pytorch_weight_layout_iok", 1),
             StringAttribute("layout", "NCT")},
            {"WeightNormMaterialize"})) {
      return false;
    }

    std::string residualInput = upsampled;
    if (architecture.usesF0) {
      uint64_t sourceStride = 1;
      for (size_t remaining = stage + 1u;
           remaining < architecture.upsampleRates.size(); ++remaining) {
        if (!CheckedMultiply(sourceStride,
                             architecture.upsampleRates[remaining],
                             &sourceStride) ||
            sourceStride > 8192) {
          return SetError(error, "NSF source stride overflow");
        }
      }
      const int64_t noiseKernel = stage + 1u < architecture.upsampleRates.size()
                                      ? static_cast<int64_t>(sourceStride * 2u)
                                      : 1;
      const int64_t noiseStride = stage + 1u < architecture.upsampleRates.size()
                                      ? static_cast<int64_t>(sourceStride)
                                      : 1;
      const int64_t noisePadding =
          stage + 1u < architecture.upsampleRates.size()
              ? static_cast<int64_t>(sourceStride / 2u)
              : 0;
      std::vector<RVCPlanWeight> noiseWeights;
      const std::string noiseBase = "dec.noise_convs." + stageText;
      const std::string noiseOutput = "decoder.stage." + stageText + ".source";
      residualInput = "decoder.stage." + stageText + ".with_source";
      if (!ConsumeConv(&weights, noiseBase, stageOutputChannels, 1, noiseKernel,
                       true, &noiseWeights) ||
          !builder.Add("decoder.source_conv." + stageText, noiseBase, "Conv1D",
                       {harmonicSource},
                       {{noiseOutput,
                         spx::TensorDataType::Float16,
                         {1, stageOutputChannels, -1}}},
                       std::move(noiseWeights),
                       {IntegerAttribute("stride", noiseStride),
                        IntegerAttribute("dilation", 1),
                        IntegerAttribute("padding", noisePadding),
                        IntegerAttribute("groups", 1),
                        StringAttribute("layout", "NCT")}) ||
          !builder.Add("decoder.source_add." + stageText, "dec", "Add",
                       {upsampled, noiseOutput},
                       {{residualInput,
                         spx::TensorDataType::Float16,
                         {1, stageOutputChannels, -1}}})) {
        return false;
      }
    } else if (weights.Find("dec.noise_convs." + stageText + ".weight") ||
               weights.Find("dec.noise_convs." + stageText + ".bias")) {
      return SetError(error,
                      "non-F0 RVC model unexpectedly contains NSF noise conv");
    }

    std::vector<std::string> residualBranches;
    residualBranches.reserve(architecture.residualKernelSizes.size());
    for (size_t kernelIndex = 0;
         kernelIndex < architecture.residualKernelSizes.size(); ++kernelIndex) {
      const size_t blockIndex =
          stage * architecture.residualKernelSizes.size() + kernelIndex;
      const std::string blockText = std::to_string(blockIndex);
      const std::string blockBase = "dec.resblocks." + blockText;
      const int64_t kernel = architecture.residualKernelSizes[kernelIndex];
      std::string branchState = residualInput;

      const auto &dilations = architecture.residualDilations[kernelIndex];
      for (size_t dilationIndex = 0; dilationIndex < dilations.size();
           ++dilationIndex) {
        const std::string dilationText = std::to_string(dilationIndex);
        const std::string prefix =
            "decoder.resblock." + blockText + "." + dilationText;
        const std::string activated1 = prefix + ".activated1";
        if (!builder.Add(prefix + ".leaky_relu1", blockBase, "LeakyReLU",
                         {branchState},
                         {{activated1,
                           spx::TensorDataType::Float16,
                           {1, stageOutputChannels, -1}}},
                         {}, {FloatAttribute("negative_slope", 0.1)})) {
          return false;
        }

        if (architecture.residualBlockType == "1") {
          const std::string conv1Base = blockBase + ".convs1." + dilationText;
          const std::string conv1Output = prefix + ".conv1";
          std::vector<RVCPlanWeight> conv1Weights;
          const int64_t dilation = dilations[dilationIndex];
          if (!ConsumeWeightNormConv(&weights, conv1Base, stageOutputChannels,
                                     stageOutputChannels, kernel, false,
                                     &conv1Weights) ||
              !builder.Add(prefix + ".conv1", conv1Base, "WeightNormConv1D",
                           {activated1},
                           {{conv1Output,
                             spx::TensorDataType::Float16,
                             {1, stageOutputChannels, -1}}},
                           std::move(conv1Weights),
                           {IntegerAttribute("stride", 1),
                            IntegerAttribute("dilation", dilation),
                            IntegerAttribute(
                                "padding", (kernel * dilation - dilation) / 2),
                            IntegerAttribute("groups", 1),
                            StringAttribute("layout", "NCT")},
                           {"WeightNormMaterialize", "Conv1D"})) {
            return false;
          }
          const std::string activated2 = prefix + ".activated2";
          if (!builder.Add(prefix + ".leaky_relu2", blockBase, "LeakyReLU",
                           {conv1Output},
                           {{activated2,
                             spx::TensorDataType::Float16,
                             {1, stageOutputChannels, -1}}},
                           {}, {FloatAttribute("negative_slope", 0.1)})) {
            return false;
          }
          const std::string conv2Base = blockBase + ".convs2." + dilationText;
          const std::string convOutput = prefix + ".conv2";
          std::vector<RVCPlanWeight> conv2Weights;
          if (!ConsumeWeightNormConv(&weights, conv2Base, stageOutputChannels,
                                     stageOutputChannels, kernel, false,
                                     &conv2Weights) ||
              !builder.Add(prefix + ".conv2", conv2Base, "WeightNormConv1D",
                           {activated2},
                           {{convOutput,
                             spx::TensorDataType::Float16,
                             {1, stageOutputChannels, -1}}},
                           std::move(conv2Weights),
                           {IntegerAttribute("stride", 1),
                            IntegerAttribute("dilation", 1),
                            IntegerAttribute("padding", (kernel - 1) / 2),
                            IntegerAttribute("groups", 1),
                            StringAttribute("layout", "NCT")},
                           {"WeightNormMaterialize", "Conv1D"}) ||
              !builder.Add(prefix + ".residual_add", blockBase, "Add",
                           {branchState, convOutput},
                           {{prefix + ".state",
                             spx::TensorDataType::Float16,
                             {1, stageOutputChannels, -1}}})) {
            return false;
          }
        } else {
          const std::string convBase = blockBase + ".convs." + dilationText;
          const std::string convOutput = prefix + ".conv";
          std::vector<RVCPlanWeight> convWeights;
          const int64_t dilation = dilations[dilationIndex];
          if (!ConsumeWeightNormConv(&weights, convBase, stageOutputChannels,
                                     stageOutputChannels, kernel, false,
                                     &convWeights) ||
              !builder.Add(prefix + ".conv", convBase, "WeightNormConv1D",
                           {activated1},
                           {{convOutput,
                             spx::TensorDataType::Float16,
                             {1, stageOutputChannels, -1}}},
                           std::move(convWeights),
                           {IntegerAttribute("stride", 1),
                            IntegerAttribute("dilation", dilation),
                            IntegerAttribute(
                                "padding", (kernel * dilation - dilation) / 2),
                            IntegerAttribute("groups", 1),
                            StringAttribute("layout", "NCT")},
                           {"WeightNormMaterialize", "Conv1D"}) ||
              !builder.Add(prefix + ".residual_add", blockBase, "Add",
                           {branchState, convOutput},
                           {{prefix + ".state",
                             spx::TensorDataType::Float16,
                             {1, stageOutputChannels, -1}}})) {
            return false;
          }
        }
        branchState = prefix + ".state";
      }
      residualBranches.push_back(std::move(branchState));
    }

    std::string branchSum = residualBranches.front();
    for (size_t branch = 1; branch < residualBranches.size(); ++branch) {
      const std::string accumulated = "decoder.stage." + stageText +
                                      ".branch_sum." + std::to_string(branch);
      if (!builder.Add("decoder.branch_add." + stageText + "." +
                           std::to_string(branch),
                       "dec", "Add", {branchSum, residualBranches[branch]},
                       {{accumulated,
                         spx::TensorDataType::Float16,
                         {1, stageOutputChannels, -1}}})) {
        return false;
      }
      branchSum = accumulated;
    }
    const std::string stageOutput =
        "decoder.stage_input." + std::to_string(stage + 1u);
    if (!builder.Add(
            "decoder.branch_average." + stageText, "dec", "Divide", {branchSum},
            {{stageOutput,
              spx::TensorDataType::Float16,
              {1, stageOutputChannels, -1}}},
            {},
            {FloatAttribute("rhs_scalar",
                            static_cast<double>(
                                architecture.residualKernelSizes.size()))})) {
      return false;
    }
  }

  const int64_t finalChannels =
      initialChannels / (int64_t{1} << architecture.upsampleRates.size());
  const std::string finalStage =
      "decoder.stage_input." +
      std::to_string(architecture.upsampleRates.size());
  if (!builder.Add("decoder.final_activation", "dec", "LeakyReLU", {finalStage},
                   {{"decoder.final_activated",
                     spx::TensorDataType::Float16,
                     {1, finalChannels, -1}}},
                   {}, {FloatAttribute("negative_slope", 0.1)})) {
    return false;
  }
  std::vector<RVCPlanWeight> postWeights;
  if (!ConsumeConv(&weights, "dec.conv_post", 1, finalChannels, 7, false,
                   &postWeights) ||
      !builder.Add(
          "decoder.conv_post", "dec.conv_post", "Conv1D",
          {"decoder.final_activated"},
          {{"decoder.waveform_half", spx::TensorDataType::Float16, {1, 1, -1}}},
          std::move(postWeights),
          {IntegerAttribute("stride", 1), IntegerAttribute("dilation", 1),
           IntegerAttribute("padding", 3), IntegerAttribute("groups", 1),
           StringAttribute("layout", "NCT")}) ||
      !builder.Add("decoder.tanh", "dec", "Tanh", {"decoder.waveform_half"},
                   {{"decoder.waveform_bounded",
                     spx::TensorDataType::Float16,
                     {1, 1, -1}}}) ||
      !builder.Add(
          "decoder.output_cast", "dec", "Cast", {"decoder.waveform_bounded"},
          {{"audio", spx::TensorDataType::Float32, {1, 1, -1}, true}}, {},
          {IntegerAttribute(
              "destination_dtype",
              static_cast<int64_t>(spx::TensorDataType::Float32))})) {
    return false;
  }

  if (!weights.Finish())
    return false;
  builder.FinishRequirements();
  if (plan->operators.empty() ||
      plan->operators.size() != plan->loweringRequest.tasks.size()) {
    return SetError(error, "RVC lowering task count is inconsistent");
  }
  plan->loweringReady = true;
  plan->executionResourcesBound = false;
  return true;
}

} // namespace auralis
