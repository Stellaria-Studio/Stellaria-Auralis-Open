#include "NeuralFrontendSessions.h"

#include "ZipStoredArchive.h"

#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <limits>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace auralis {
namespace basicx = Stellaria::BasicX;
namespace {

using FileSlice = basicx::TensorFileSliceSource;

struct InitialSource {
  std::optional<FileSlice> file;
  std::vector<uint8_t> bytes;
};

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

std::string AbsolutePath(const std::filesystem::path &path,
                         std::string *error) {
  std::error_code filesystemError;
  std::filesystem::path absolute =
      std::filesystem::absolute(path, filesystemError).lexically_normal();
  if (filesystemError || !absolute.is_absolute()) {
    SetError(error, "cannot resolve an absolute neural resource path");
    return {};
  }
  return absolute.string();
}

uint32_t UpdateCRC32(uint32_t crc, const uint8_t *bytes, size_t count) {
  static const std::array<uint32_t, 256> table = [] {
    std::array<uint32_t, 256> values{};
    for (uint32_t index = 0; index < values.size(); ++index) {
      uint32_t value = index;
      for (uint32_t bit = 0; bit < 8; ++bit)
        value = (value >> 1u) ^ ((value & 1u) ? 0xedb88320u : 0u);
      values[index] = value;
    }
    return values;
  }();
  for (size_t index = 0; index < count; ++index)
    crc = table[(crc ^ bytes[index]) & 0xffu] ^ (crc >> 8u);
  return crc;
}

bool HashFileSlice(const std::filesystem::path &path, uint64_t offset,
                   uint64_t length, std::string *sha256, uint32_t *crc32,
                   std::string *error) {
  if ((!sha256 && !crc32) || length == 0u ||
      offset > std::numeric_limits<uint64_t>::max() - length ||
      offset > static_cast<uint64_t>(std::numeric_limits<qint64>::max()) ||
      offset + length >
          static_cast<uint64_t>(std::numeric_limits<qint64>::max())) {
    return SetError(error, "neural resource hash range is invalid");
  }
  const QString nativePath = QString::fromStdWString(path.wstring());
  const QFileInfo info(nativePath);
  if (!info.exists() || !info.isFile() || info.isSymLink() ||
      info.size() < 0 ||
      offset + length > static_cast<uint64_t>(info.size())) {
    return SetError(error, "neural resource hash range leaves its file");
  }
  QFile file(nativePath);
  if (!file.open(QIODevice::ReadOnly) ||
      !file.seek(static_cast<qint64>(offset))) {
    return SetError(error, "cannot open verified neural resource");
  }
  QCryptographicHash hash(QCryptographicHash::Sha256);
  uint32_t crc = 0xffffffffu;
  // Model preparation runs on a libdispatch worker whose stack is typically
  // only 512 KiB.  Keeping the 1 MiB streaming buffer on that stack crashes
  // real App launches before HuBERT can finish preparing.  The buffer is
  // preparation-only (never used from the Core Audio callback), so owning it
  // on the heap preserves the bounded streaming/hash contract without
  // consuming the worker stack.
  std::vector<uint8_t> buffer(1024u * 1024u);
  uint64_t consumed = 0u;
  while (consumed < length) {
    const size_t chunk = static_cast<size_t>(
        std::min<uint64_t>(buffer.size(), length - consumed));
    const qint64 received = file.read(
        reinterpret_cast<char *>(buffer.data()), static_cast<qint64>(chunk));
    if (received <= 0 || static_cast<size_t>(received) != chunk) {
      return SetError(error, "neural resource hash read was incomplete");
    }
    if (sha256)
      hash.addData(reinterpret_cast<const char *>(buffer.data()),
                   static_cast<qsizetype>(chunk));
    if (crc32)
      crc = UpdateCRC32(crc, buffer.data(), chunk);
    consumed += chunk;
  }
  if (sha256)
    *sha256 = hash.result().toHex().toStdString();
  if (crc32)
    *crc32 = crc ^ 0xffffffffu;
  if (error)
    error->clear();
  return true;
}

bool ReadFileSlice(const FileSlice &source, std::vector<uint8_t> *bytes,
                   std::string *error) {
  if (!bytes || source.path.empty() || source.length == 0u ||
      source.length >
          static_cast<uint64_t>(std::numeric_limits<size_t>::max()) ||
      source.offset >
          std::numeric_limits<uint64_t>::max() - source.length ||
      source.offset >
          static_cast<uint64_t>(std::numeric_limits<qint64>::max()) ||
      source.offset + source.length >
          static_cast<uint64_t>(std::numeric_limits<qint64>::max())) {
    return SetError(error, "neural resource read range is invalid");
  }
  const QString nativePath = QString::fromStdWString(
      std::filesystem::path(source.path).wstring());
  const QFileInfo info(nativePath);
  if (!info.exists() || !info.isFile() || info.isSymLink() ||
      info.size() < 0 || source.offset + source.length >
          static_cast<uint64_t>(info.size())) {
    return SetError(error, "neural resource read range leaves its file");
  }
  QFile file(nativePath);
  if (!file.open(QIODevice::ReadOnly) ||
      !file.seek(static_cast<qint64>(source.offset))) {
    return SetError(error, "cannot open verified neural resource");
  }
  bytes->assign(static_cast<size_t>(source.length), 0u);
  size_t consumed = 0u;
  while (consumed < bytes->size()) {
    const size_t chunk =
        std::min<size_t>(1024u * 1024u, bytes->size() - consumed);
    const qint64 received = file.read(
        reinterpret_cast<char *>(bytes->data() + consumed),
        static_cast<qint64>(chunk));
    if (received <= 0 || static_cast<size_t>(received) != chunk) {
      bytes->clear();
      return SetError(error, "neural resource read was incomplete");
    }
    consumed += chunk;
  }
  if (error)
    error->clear();
  return true;
}

bool VerifyCanonicalSource(const std::filesystem::path &path,
                           uint64_t expectedBytes,
                           const std::string &expectedSHA256,
                           std::string *error) {
  std::error_code filesystemError;
  const uint64_t bytes = std::filesystem::file_size(path, filesystemError);
  if (filesystemError || bytes == 0u || bytes != expectedBytes ||
      expectedSHA256.size() != 64u) {
    return SetError(error, "canonical neural source identity is invalid");
  }
  std::string digest;
  if (!HashFileSlice(path, 0u, bytes, &digest, nullptr, error))
    return false;
  if (digest != expectedSHA256) {
    return SetError(error,
                    "canonical neural source SHA-256 no longer matches");
  }
  return true;
}

bool SameResource(const spx::ResourceRef &lhs,
                  const spx::ResourceRef &rhs) {
  return lhs.bindlessIndex == rhs.bindlessIndex &&
         lhs.byteOffset == rhs.byteOffset && lhs.byteSize == rhs.byteSize &&
         lhs.semantic == rhs.semantic && lhs.dataType == rhs.dataType &&
         lhs.layout == rhs.layout && lhs.shape == rhs.shape &&
         lhs.byteStrides == rhs.byteStrides &&
         lhs.persistent == rhs.persistent;
}

bool ValidateTaskResource(const spx::ResourceRef &taskResource,
                          const std::vector<spx::ResourceRef> &resources,
                          std::string_view taskName, std::string *error) {
  if (taskResource.bindlessIndex >= resources.size()) {
    return SetError(error, std::string(taskName) +
                               ": resource index is out of range");
  }
  const spx::ResourceRef &canonical =
      resources[taskResource.bindlessIndex];
  if (!SameResource(taskResource, canonical)) {
    return SetError(error, std::string(taskName) + ": resource " +
                               canonical.semantic +
                               " metadata diverges from the resource table");
  }
  return true;
}

basicx::TensorResourceKind
ClassifyResource(uint32_t index, const spx::ResourceRef &resource,
                 const std::vector<uint8_t> &produced,
                 const std::vector<uint8_t> &consumed,
                 std::string_view inputSemantic,
                 std::string_view outputSemantic) {
  if (resource.persistent != 0u)
    return produced[index] ? basicx::TensorResourceKind::Constant
                           : basicx::TensorResourceKind::Weight;
  if (resource.semantic == inputSemantic)
    return basicx::TensorResourceKind::Input;
  if (resource.semantic == outputSemantic)
    return basicx::TensorResourceKind::Output;
  return basicx::TensorResourceKind::Activation;
}

bool BuildStrictPackage(
    NeuralFrontendKind kind, const spx::CompileRequest &request,
    const spx::GraphIR *importedGraph,
    const std::vector<spx::ResourceRef> &resources,
    std::unordered_map<uint32_t, InitialSource> initialSources,
    const std::unordered_map<uint32_t, std::string> &resourceNames,
    uint32_t canonicalResourceCount,
    std::string_view inputSemantic, std::string_view outputSemantic,
    basicx::TensorSessionPackage *package,
    NeuralFrontendPackageSummary *summary, std::string *error) {
  if (!package || !summary)
    return SetError(error, "neural frontend package destination is null");
  *package = {};
  *summary = {};
  if (request.tasks.empty() || resources.empty())
    return SetError(error, "neural frontend fixed graph is empty");

  std::unordered_set<std::string> semantics;
  semantics.reserve(resources.size());
  std::vector<uint8_t> produced(resources.size(), 0u);
  std::vector<uint8_t> consumed(resources.size(), 0u);
  for (uint32_t index = 0u; index < resources.size(); ++index) {
    const spx::ResourceRef &resource = resources[index];
    if (resource.bindlessIndex != index || resource.byteOffset != 0u ||
        resource.semantic.empty() || resource.byteSize == 0u ||
        resource.dataType == spx::TensorDataType::Unknown ||
        resource.shape.empty()) {
      return SetError(error,
                      "neural frontend resource table is not canonical");
    }
    if (!semantics.insert(resource.semantic).second) {
      return SetError(error, "duplicate neural resource semantic rejected: " +
                                 resource.semantic);
    }
  }

  for (const spx::CompileTask &task : request.tasks) {
    for (const spx::ResourceRef &input : task.inputs) {
      if (!ValidateTaskResource(input, resources, task.name, error))
        return false;
      consumed[input.bindlessIndex] = 1u;
    }
    for (const spx::ResourceRef &output : task.outputs) {
      if (!ValidateTaskResource(output, resources, task.name, error))
        return false;
      if (produced[output.bindlessIndex]) {
        return SetError(error, task.name +
                                   ": multiple producers target one resource");
      }
      produced[output.bindlessIndex] = 1u;
    }
  }

  package->abiVersion = basicx::kBasicXTensorSessionAbiVersion;
  package->compileRequest = request;
  package->validatedGraph = spx::Compiler{}.Compile(package->compileRequest);
  if (package->validatedGraph.abi.version != spx::kSPXIRVersion ||
      package->validatedGraph.ops.size() != request.tasks.size()) {
    return SetError(error,
                    "SPX rejected the fixed neural frontend compile request");
  }
  if (importedGraph &&
      (importedGraph->abi.version != package->validatedGraph.abi.version ||
       importedGraph->ops.size() != package->validatedGraph.ops.size())) {
    return SetError(error,
                    "fresh neural frontend graph differs from import planning");
  }

  std::vector<uint32_t> inputIndices;
  std::vector<uint32_t> outputIndices;
  package->resources.reserve(resources.size());
  uint64_t totalBytes = 0u;
  uint64_t persistentBytes = 0u;
  uint32_t persistentCount = 0u;
  for (uint32_t index = 0u; index < resources.size(); ++index) {
    const spx::ResourceRef &resource = resources[index];
    basicx::TensorResourceDescriptor descriptor;
    descriptor.bindlessIndex = index;
    descriptor.kind =
        ClassifyResource(index, resource, produced, consumed,
                         inputSemantic, outputSemantic);
    descriptor.semantic = resource.semantic;
    const auto name = resourceNames.find(index);
    descriptor.name =
        name == resourceNames.end() ? resource.semantic : name->second;
    descriptor.dataType = resource.dataType;
    descriptor.layout = resource.layout;
    descriptor.shape = resource.shape;
    descriptor.byteStrides = resource.byteStrides;
    descriptor.byteSize = resource.byteSize;
    descriptor.persistent = resource.persistent;

    if (resource.persistent != 0u) {
      const auto source = initialSources.find(index);
      if (source == initialSources.end() ||
          source->second.file.has_value() ==
              !source->second.bytes.empty()) {
        return SetError(error, resource.semantic +
                                   ": persistent initial source is missing or "
                                   "ambiguous");
      }
      descriptor.initialFileSlice = std::move(source->second.file);
      descriptor.initialData = std::move(source->second.bytes);
      if (descriptor.initialFileSlice &&
          descriptor.initialFileSlice->length != resource.byteSize) {
        return SetError(error, resource.semantic +
                                   ": file slice size does not match tensor");
      }
      if (!descriptor.initialData.empty() &&
          descriptor.initialData.size() != resource.byteSize) {
        return SetError(error, resource.semantic +
                                   ": inline bytes do not match tensor");
      }
      if (!CheckedAdd(persistentBytes, resource.byteSize,
                      &persistentBytes)) {
        return SetError(error, "persistent frontend bytes overflow");
      }
      ++persistentCount;
      initialSources.erase(source);
    } else if (initialSources.contains(index)) {
      return SetError(error, resource.semantic +
                                 ": non-persistent resource has initial bytes");
    }
    if (!CheckedAdd(totalBytes, resource.byteSize, &totalBytes))
      return SetError(error, "total frontend resource bytes overflow");

    if (descriptor.kind == basicx::TensorResourceKind::Input)
      inputIndices.push_back(index);
    if (descriptor.kind == basicx::TensorResourceKind::Output)
      outputIndices.push_back(index);
    package->resources.push_back(std::move(descriptor));
  }
  if (!initialSources.empty())
    return SetError(error, "one or more neural initial sources are unbound");
  if (inputIndices.size() != 1u || outputIndices.size() != 1u) {
    return SetError(error,
                    "neural frontend requires exactly one external input and "
                    "one terminal output");
  }
  if (produced[inputIndices.front()] || !consumed[inputIndices.front()] ||
      !produced[outputIndices.front()] || consumed[outputIndices.front()]) {
    return SetError(error,
                    "neural frontend external input/output graph roles are "
                    "inconsistent");
  }

  package->persistentByteCount = persistentBytes;
  package->validated = 1u;

  const auto &input = package->resources[inputIndices.front()];
  const auto &output = package->resources[outputIndices.front()];
  summary->kind = kind;
  summary->nodeCount = static_cast<uint32_t>(request.tasks.size());
  summary->resourceCount = static_cast<uint32_t>(resources.size());
  summary->canonicalResourceCount = canonicalResourceCount;
  summary->persistentResourceCount = persistentCount;
  summary->generatedPersistentResourceCount =
      persistentCount >= canonicalResourceCount
          ? persistentCount - canonicalResourceCount
          : 0u;
  summary->persistentBytes = persistentBytes;
  summary->totalResourceBytes = totalBytes;
  summary->inputSemantic = input.semantic;
  summary->outputSemantic = output.semantic;
  summary->inputDataType = input.dataType;
  summary->outputDataType = output.dataType;
  summary->inputShape = input.shape;
  summary->outputShape = output.shape;
  summary->inputBytes = input.byteSize;
  summary->outputBytes = output.byteSize;
  if (error)
    error->clear();
  return true;
}

bool StripFixedPlannerAttributes(
    spx::CompileRequest *request,
    const std::vector<std::pair<std::string, int64_t>> &expected,
    std::string *error) {
  if (!request || expected.empty())
    return SetError(error, "fixed planner attribute contract is empty");
  for (spx::CompileTask &task : request->tasks) {
    for (const auto &[name, value] : expected) {
      uint32_t matches = 0u;
      for (const spx::OpAttribute &attribute : task.attributes) {
        if (attribute.name != name)
          continue;
        if (attribute.kind != spx::AttributeValueKind::Integer ||
            attribute.integerValue != value) {
          return SetError(
              error, task.name + ": fixed planner attribute changed");
        }
        ++matches;
      }
      if (matches != 1u) {
        return SetError(
            error, task.name + ": fixed planner attribute is missing or "
                               "duplicated");
      }
    }
    std::erase_if(task.attributes, [&](const spx::OpAttribute &attribute) {
      return std::any_of(
          expected.begin(), expected.end(),
          [&](const auto &item) { return item.first == attribute.name; });
    });
  }
  return true;
}

bool NormalizeONNXConvolutionAttributes(spx::CompileRequest *request,
                                        std::string *error) {
  if (!request)
    return SetError(error, "RMVPE execution request is null");
  for (spx::CompileTask &task : request->tasks) {
    if (task.opFamily != "Conv2D" &&
        task.opFamily != "ConvTranspose2D") {
      continue;
    }
    const auto rename = [&](std::string_view source,
                            std::string_view destination) -> bool {
      auto found = std::find_if(
          task.attributes.begin(), task.attributes.end(),
          [&](const spx::OpAttribute &attribute) {
            return attribute.name == source;
          });
      if (found == task.attributes.end())
        return true;
      if (std::any_of(task.attributes.begin(), task.attributes.end(),
                      [&](const spx::OpAttribute &attribute) {
                        return attribute.name == destination;
                      })) {
        return SetError(error, task.name +
                                   ": duplicate normalized convolution "
                                   "attribute");
      }
      found->name = std::string(destination);
      return true;
    };
    if (!rename("strides", "stride") ||
        !rename("dilations", "dilation") ||
        !rename("group", "groups") ||
        !rename("pads", "padding")) {
      return false;
    }
    const auto padding = std::find_if(
        task.attributes.begin(), task.attributes.end(),
        [](const spx::OpAttribute &attribute) {
          return attribute.name == "padding";
        });
    if (padding != task.attributes.end()) {
      if (padding->kind != spx::AttributeValueKind::IntegerList ||
          padding->integerList.size() != 4u) {
        return SetError(error, task.name +
                                   ": ONNX convolution padding is not a "
                                   "four-axis list");
      }
      // ONNX: [top, left, bottom, right]. SPX's common Apple convolution
      // contract: [top, bottom, left, right].
      padding->integerList = {padding->integerList[0],
                              padding->integerList[2],
                              padding->integerList[1],
                              padding->integerList[3]};
    }
  }
  return true;
}

bool ValidateExpectedInterface(
    const NeuralFrontendPackageSummary &summary,
    std::string_view inputSemantic, const std::vector<int64_t> &inputShape,
    std::string_view outputSemantic, const std::vector<int64_t> &outputShape,
    std::string *error) {
  if (summary.inputSemantic != inputSemantic ||
      summary.outputSemantic != outputSemantic ||
      summary.inputDataType != spx::TensorDataType::Float16 ||
      summary.outputDataType != spx::TensorDataType::Float16 ||
      summary.inputShape != inputShape || summary.outputShape != outputShape) {
    return SetError(
        error,
        "fixed neural frontend interface does not match the audited contract");
  }
  return true;
}

bool ValidateCanonicalPath(const std::filesystem::path &root,
                           const std::string &relative,
                           std::filesystem::path *file,
                           std::string *error) {
  if (!file || relative.empty())
    return SetError(error, "canonical neural resource path is empty");
  const std::filesystem::path component(relative);
  if (component.is_absolute() || component.lexically_normal() != component ||
      std::any_of(component.begin(), component.end(), [](const auto &part) {
        return part == ".." || part == ".";
      })) {
    return SetError(error, "canonical neural resource path is unsafe");
  }
  std::error_code filesystemError;
  const std::filesystem::path absoluteRoot =
      std::filesystem::absolute(root, filesystemError).lexically_normal();
  if (filesystemError)
    return SetError(error, "canonical neural resource root is unavailable");
  const std::filesystem::path candidate =
      (absoluteRoot / component).lexically_normal();
  auto rootIterator = absoluteRoot.begin();
  auto candidateIterator = candidate.begin();
  for (; rootIterator != absoluteRoot.end();
       ++rootIterator, ++candidateIterator) {
    if (candidateIterator == candidate.end() ||
        *candidateIterator != *rootIterator) {
      return SetError(error,
                      "canonical neural resource leaves its asset root");
    }
  }
  *file = candidate;
  return true;
}

template <typename CanonicalResource>
bool BindCanonicalResource(
    const std::filesystem::path &root, const CanonicalResource &canonical,
    const spx::ResourceRef &planned, std::string_view expectedName,
    std::unordered_map<uint32_t, InitialSource> *sources,
    std::unordered_map<uint32_t, std::string> *names, std::string *error) {
  if (!sources || !names || canonical.resourceIndex != planned.bindlessIndex ||
      canonical.byteOffset != 0u || canonical.byteSize != planned.byteSize ||
      canonical.dataType != planned.dataType ||
      canonical.semantic != planned.semantic ||
      canonical.shape != planned.shape ||
      canonical.tensorName != expectedName || planned.persistent == 0u) {
    return SetError(error,
                    "canonical neural resource metadata does not match plan");
  }
  if (canonical.sha256.size() != 64u)
    return SetError(error, planned.semantic + ": canonical SHA-256 is invalid");
  std::filesystem::path file;
  if (!ValidateCanonicalPath(root, canonical.relativeFile, &file, error))
    return false;
  std::string digest;
  if (!HashFileSlice(file, canonical.byteOffset, canonical.byteSize, &digest,
                     nullptr, error) ||
      digest != canonical.sha256) {
    if (error && error->empty())
      *error = planned.semantic + ": canonical SHA-256 mismatch";
    return false;
  }
  const std::string absolute = AbsolutePath(file, error);
  if (absolute.empty())
    return false;
  InitialSource source;
  source.file = FileSlice{absolute, canonical.byteOffset, canonical.byteSize};
  if (!sources->emplace(canonical.resourceIndex, std::move(source)).second ||
      !names->emplace(canonical.resourceIndex, canonical.tensorName).second) {
    return SetError(error, "duplicate canonical neural resource index");
  }
  return true;
}

basicx::TensorSessionPrepareOptions
MakeBasicXOptions(const NeuralFrontendPrepareOptions &source) {
  basicx::TensorSessionPrepareOptions options;
  options.backend = ToBasicXBackend(source.backend);
  options.frameBudgetMs = source.frameBudgetMs;
  options.maximumAllocatedBufferBytes =
      source.maximumAllocatedBufferBytes;
  options.runtimeFeedbackWindowCapacity =
      source.runtimeFeedbackWindowCapacity;
  options.runtimeFeedbackRefreshInterval =
      source.runtimeFeedbackRefreshInterval;
  options.runtimeAdmissionMaximumTrackedKeys =
      source.runtimeAdmissionMaximumTrackedKeys;
  options.runtimeAdmissionController = source.runtimeAdmissionController;
  options.sp4ExecutionBackend = source.sp4ExecutionBackend;
  options.sp4AssetProfile = source.sp4AssetProfile;
  return options;
}

class NeuralFrontendAutoRoutePolicy final
    : public basicx::TensorRoutePolicy {
public:
  explicit NeuralFrontendAutoRoutePolicy(NeuralFrontendKind kind)
      : m_kind(kind) {}

  bool Choose(const spx::CompileTask &task,
              const basicx::TensorRouteContext &context,
              basicx::TensorRouteChoice *choice,
              std::string *error) const override {
    if (context.preference == basicx::TensorBackendPreference::MPSGraph &&
        (m_kind == NeuralFrontendKind::FCPE ||
         m_kind == NeuralFrontendKind::RMVPE)) {
      if (!choice)
        return SetError(error, "pitch frontend route destination is null");
      choice->requested = spx::QuantBackendKind::SpxNative;
      choice->execution = spx::QuantBackendKind::SpxNative;
      choice->fallback = spx::QuantBackendKind::MPSGraphBaseline;
      choice->correctnessForced = 1u;
      choice->diagnostic =
          "MPSGraph whole-graph pitch baseline failed fixed-input parity; "
          "BasicX keeps the numerically qualified native SPX route and "
          "retains MPSGraph only as a per-operator fallback";
      return true;
    }
    if (context.preference != basicx::TensorBackendPreference::Auto ||
        (m_kind != NeuralFrontendKind::HuBERTV1 &&
         m_kind != NeuralFrontendKind::HuBERTV2)) {
      return m_default.Choose(task, context, choice, error);
    }
    if (!choice)
      return SetError(error, "HuBERT Auto route destination is null");
    if (task.preferredPrecision != spx::PrecisionFormat::FP16) {
      return SetError(error,
                      task.name +
                          ": HuBERT Auto whole-graph route requires FP16");
    }
    choice->requested = spx::QuantBackendKind::MPSGraphBaseline;
    choice->execution = spx::QuantBackendKind::MPSGraphBaseline;
    choice->fallback = spx::QuantBackendKind::SpxNative;
    choice->correctnessForced = 0u;
    choice->diagnostic =
        "Auralis Auto stage profile keeps whole-graph MPSGraph as the "
        "cross-device baseline until BasicX persists per-device HuBERT "
        "region qualification; explicit SP12 uses the measured native "
        "Metal path";
    return true;
  }

private:
  NeuralFrontendKind m_kind;
  basicx::DefaultTensorRoutePolicy m_default;
};

} // namespace

basicx::TensorBackendPreference
ToBasicXBackend(NeuralFrontendBackend backend) {
  switch (backend) {
  case NeuralFrontendBackend::Auto:
    return basicx::TensorBackendPreference::Auto;
  case NeuralFrontendBackend::SP12:
    return basicx::TensorBackendPreference::SP12;
  case NeuralFrontendBackend::SP4:
    return basicx::TensorBackendPreference::SP4;
  case NeuralFrontendBackend::MPSGraph:
    return basicx::TensorBackendPreference::MPSGraph;
  }
  return basicx::TensorBackendPreference::Auto;
}

bool NeuralFrontendPackageBuilder::BuildFCPE(
    const std::filesystem::path &checkpoint,
    const FCPEWeightCanonicalizationResult &canonical,
    basicx::TensorSessionPackage *package,
    NeuralFrontendPackageSummary *summary, std::string *error) const {
  if (!canonical.canonicalizationComplete ||
      !canonical.tensorContractVerified || !canonical.architectureVerified ||
      !canonical.fixedGraphOperatorCoverageComplete ||
      !canonical.assetReadyForBackendPrepare ||
      canonical.backendPrepareAttempted || canonical.backendPrepared ||
      canonical.executionReady || canonical.fixedFrameCount == 0u ||
      canonical.fixedFrameCount > kFCPEMaximumFrameLimit ||
      canonical.resources.size() != 73u) {
    return SetError(error,
                    "FCPE canonical asset is not an audited fixed-frame package");
  }
  if (!VerifyCanonicalSource(checkpoint, canonical.sourceFileBytes,
                             canonical.sourceSha256, error)) {
    return false;
  }
  FCPEImportOptions options;
  options.fixedFrameCount = canonical.fixedFrameCount;
  options.maximumFrameCount = canonical.fixedFrameCount;
  FCPEImportPlan plan;
  if (!FCPEModelImporter{}.Import(checkpoint, options, &plan, error))
    return false;
  if (!plan.tensorContractVerified || !plan.architectureVerified ||
      !plan.graphCompiled || !plan.schedulerPlanBuilt ||
      plan.backendBlockedTaskCount != 0u ||
      plan.compileRequest.tasks.size() != 58u ||
      plan.weights.size() != canonical.resources.size()) {
    return SetError(error, "fresh FCPE fixed graph is not fully covered");
  }

  std::unordered_map<uint32_t, InitialSource> sources;
  std::unordered_map<uint32_t, std::string> names;
  std::unordered_map<uint32_t, const FCPEWeightPlan *> weights;
  for (const FCPEWeightPlan &weight : plan.weights) {
    if (!weights.emplace(weight.resourceIndex, &weight).second)
      return SetError(error, "duplicate FCPE weight resource index");
  }
  for (const FCPECanonicalResource &resource : canonical.resources) {
    if (resource.resourceIndex >= plan.resources.size())
      return SetError(error, "FCPE canonical resource index is out of range");
    const auto weight = weights.find(resource.resourceIndex);
    if (weight == weights.end() ||
        !BindCanonicalResource(canonical.outputDirectory, resource,
                               plan.resources[resource.resourceIndex],
                               weight->second->name, &sources, &names, error)) {
      return false;
    }
  }

  // The materialized output-projection weight is produced by the audited
  // WeightNormMaterialize node. BasicX persistent resources still require a
  // deterministic initial source, so it starts from zero and is overwritten
  // before its first consumer executes.
  uint32_t generatedIndex = UINT32_MAX;
  for (const spx::CompileTask &task : plan.compileRequest.tasks) {
    if (task.opFamily == "WeightNormMaterialize" &&
        task.name == "output.weight_norm" && task.outputs.size() == 1u) {
      generatedIndex = task.outputs.front().bindlessIndex;
      break;
    }
  }
  if (generatedIndex >= plan.resources.size() ||
      plan.resources[generatedIndex].semantic !=
          "fcpe.activation:output.materialized_weight" ||
      plan.resources[generatedIndex].persistent == 0u ||
      sources.contains(generatedIndex)) {
    return SetError(error,
                    "FCPE generated output weight contract is missing");
  }
  InitialSource generated;
  generated.bytes.resize(
      static_cast<size_t>(plan.resources[generatedIndex].byteSize), 0u);
  sources.emplace(generatedIndex, std::move(generated));
  names.emplace(generatedIndex, "output.materialized_weight");

  spx::CompileRequest executionRequest = plan.compileRequest;
  if (!StripFixedPlannerAttributes(
          &executionRequest,
          {{"maximum_frames",
            static_cast<int64_t>(canonical.fixedFrameCount)},
           {"fixed_frames",
            static_cast<int64_t>(canonical.fixedFrameCount)}},
          error)) {
    return false;
  }
  if (!BuildStrictPackage(
          NeuralFrontendKind::FCPE, executionRequest, &plan.graph,
          plan.resources, std::move(sources), names,
          static_cast<uint32_t>(canonical.resources.size()),
          "fcpe.activation:mel.ntc", "fcpe.activation:fcpe.latent", package,
          summary, error)) {
    return false;
  }
  return ValidateExpectedInterface(
      *summary, "fcpe.activation:mel.ntc",
      {1, static_cast<int64_t>(canonical.fixedFrameCount), 128},
      "fcpe.activation:fcpe.latent",
      {1, static_cast<int64_t>(canonical.fixedFrameCount), 360}, error);
}

bool NeuralFrontendPackageBuilder::BuildRMVPE(
    const std::filesystem::path &onnx,
    const RMVPEWeightCanonicalizationResult &canonical,
    uint32_t fixedFrameCount,
    basicx::TensorSessionPackage *package,
    NeuralFrontendPackageSummary *summary, std::string *error) const {
  if (!canonical.canonicalizationComplete ||
      !canonical.rmvpeSignatureVerified ||
      !canonical.graphBackendExecutionReady ||
      !canonical.assetReadyForBackendPrepare ||
      canonical.backendPrepareAttempted || canonical.backendPrepared ||
      canonical.executionReady || canonical.blockedNodeCount != 0u ||
      canonical.unknownShapeTensorCount != 0u ||
      canonical.resources.size() != 299u || fixedFrameCount == 0u ||
      fixedFrameCount > 4096u) {
    return SetError(error,
                    "RMVPE canonical asset is not an audited fixed-frame package");
  }
  if (!VerifyCanonicalSource(onnx, canonical.sourceFileBytes,
                             canonical.sourceSha256, error)) {
    return false;
  }
  RMVPEOnnxImportOptions options;
  options.fixedInputShapes.push_back(
      {"input", {1, 128, static_cast<int64_t>(fixedFrameCount)}});
  RMVPEOnnxImportPlan plan;
  if (!RMVPEOnnxImporter{}.Import(onnx, options, &plan, error))
    return false;
  if (!plan.rmvpeSignatureVerified || plan.blockedNodeCount != 0u ||
      plan.unknownShapeTensorCount != 0u ||
      plan.compileRequest.tasks.size() != 335u) {
    return SetError(error, "fresh RMVPE fixed graph is not fully covered");
  }

  std::unordered_map<uint32_t, const RMVPEOnnxTensorPlan *> tensors;
  for (const RMVPEOnnxTensorPlan &tensor : plan.tensors) {
    if (!tensors.emplace(tensor.resourceIndex, &tensor).second)
      return SetError(error, "duplicate RMVPE tensor resource index");
  }
  std::unordered_map<uint32_t, InitialSource> sources;
  std::unordered_map<uint32_t, std::string> names;
  for (const RMVPECanonicalResource &resource : canonical.resources) {
    if (resource.resourceIndex >= plan.resources.size())
      return SetError(error, "RMVPE canonical resource index is out of range");
    const auto tensor = tensors.find(resource.resourceIndex);
    if (tensor == tensors.end() ||
        !BindCanonicalResource(canonical.outputDirectory, resource,
                               plan.resources[resource.resourceIndex],
                               tensor->second->name, &sources, &names, error)) {
      return false;
    }
  }

  spx::CompileRequest executionRequest = plan.compileRequest;
  if (!NormalizeONNXConvolutionAttributes(&executionRequest, error))
    return false;
  if (!BuildStrictPackage(
          NeuralFrontendKind::RMVPE, executionRequest, nullptr,
          plan.resources, std::move(sources), names,
          static_cast<uint32_t>(canonical.resources.size()),
          "rmvpe.graph_input:input", "rmvpe.graph_output:output", package,
          summary, error)) {
    return false;
  }
  return ValidateExpectedInterface(
      *summary, "rmvpe.graph_input:input",
      {1, 128, static_cast<int64_t>(fixedFrameCount)},
      "rmvpe.graph_output:output",
      {1, static_cast<int64_t>(fixedFrameCount), 360}, error);
}

bool NeuralFrontendPackageBuilder::BuildHuBERT(
    const std::filesystem::path &checkpoint, HuBERTOutputVariant variant,
    uint32_t fixedInputSamples,
    basicx::TensorSessionPackage *package,
    NeuralFrontendPackageSummary *summary, std::string *error) const {
  HuBERTImportOptions options;
  options.variant = variant;
  options.inputSamples = fixedInputSamples;
  HuBERTImportPlan plan;
  if (!HuBERTModelImporter{}.Import(checkpoint, options, &plan, error))
    return false;
  if (!plan.tensorContractVerified || !plan.architectureVerified ||
      !plan.positionalWeightMaterialized || !plan.graphCompiled ||
      !plan.schedulerPlanBuilt || !plan.operatorCoverageComplete ||
      plan.backendBlockedTaskCount != 0u || plan.weights.size() != 214u) {
    return SetError(error, "fresh HuBERT fixed graph is not fully covered");
  }

  ZipStoredArchive archive;
  if (!archive.Open(checkpoint, error))
    return false;
  const std::string absoluteCheckpoint = AbsolutePath(checkpoint, error);
  if (absoluteCheckpoint.empty())
    return false;

  std::unordered_map<uint32_t, InitialSource> sources;
  std::unordered_map<uint32_t, std::string> names;
  std::unordered_set<std::string> usedEntries;
  for (const HuBERTWeightPlan &weight : plan.weights) {
    if (weight.resourceIndex >= plan.resources.size() ||
        plan.resources[weight.resourceIndex].semantic !=
            "hubert.weight:" + weight.name ||
        plan.resources[weight.resourceIndex].byteSize != weight.sourceBytes ||
        !usedEntries.insert(weight.sourceArchiveEntry).second) {
      return SetError(error, "HuBERT weight/resource contract is invalid");
    }
    const ZipEntry *entry = nullptr;
    for (const ZipEntry &candidate : archive.Entries()) {
      if (candidate.name == weight.sourceArchiveEntry) {
        if (entry)
          return SetError(error, "duplicate HuBERT ZIP storage entry");
        entry = &candidate;
      }
    }
    uint64_t offset = 0u;
    uint64_t length = 0u;
    uint32_t crc = 0u;
    if (!entry || entry->uncompressedSize != weight.sourceBytes ||
        !archive.ResolveStoredDataRange(*entry, &offset, &length, error) ||
        !HashFileSlice(checkpoint, offset, length, nullptr, &crc, error) ||
        crc != entry->crc32) {
      if (error && error->empty())
        *error = "HuBERT stored weight CRC mismatch";
      return false;
    }
    InitialSource source;
    source.file = FileSlice{absoluteCheckpoint, offset, length};
    if (!sources.emplace(weight.resourceIndex, std::move(source)).second ||
        !names.emplace(weight.resourceIndex, weight.name).second) {
      return SetError(error, "duplicate HuBERT weight resource index");
    }
  }

  const auto bindDerived =
      [&](std::string_view semantic, std::string name,
          const std::vector<uint8_t> &bytes) -> bool {
    const auto found =
        std::find_if(plan.resources.begin(), plan.resources.end(),
                     [&](const spx::ResourceRef &resource) {
                       return resource.semantic == semantic;
                     });
    if (found == plan.resources.end() || found->persistent == 0u ||
        found->byteSize != bytes.size() ||
        sources.contains(found->bindlessIndex)) {
      return SetError(error,
                      "HuBERT derived persistent resource is invalid");
    }
    InitialSource source;
    source.bytes = bytes;
    sources.emplace(found->bindlessIndex, std::move(source));
    names.emplace(found->bindlessIndex, std::move(name));
    return true;
  };
  if (!bindDerived("hubert.derived:encoder.pos_conv.0.weight",
                   "encoder.pos_conv.0.materialized_weight",
                   plan.positionalWeightFP16) ||
      !bindDerived("hubert.constant:attention.scale", "attention.scale",
                   plan.attentionScaleFP16)) {
    return false;
  }
  const auto readWeight =
      [&](const std::string &name,
          std::vector<uint8_t> *bytes) -> bool {
    const auto weight = std::find_if(
        plan.weights.begin(), plan.weights.end(),
        [&](const HuBERTWeightPlan &candidate) {
          return candidate.name == name;
        });
    if (weight == plan.weights.end()) {
      return SetError(error, "HuBERT QKV source weight is missing: " + name);
    }
    const auto source = sources.find(weight->resourceIndex);
    if (source == sources.end() || !source->second.file ||
        !source->second.bytes.empty()) {
      return SetError(
          error, "HuBERT QKV source is not a verified file slice: " + name);
    }
    return ReadFileSlice(*source->second.file, bytes, error);
  };
  const auto bindPacked =
      [&](std::string semantic, std::string name,
          std::vector<uint8_t> bytes) -> bool {
    const auto found =
        std::find_if(plan.resources.begin(), plan.resources.end(),
                     [&](const spx::ResourceRef &resource) {
                       return resource.semantic == semantic;
                     });
    if (found == plan.resources.end() || found->persistent == 0u ||
        found->byteSize != bytes.size() ||
        sources.contains(found->bindlessIndex)) {
      return SetError(error,
                      "HuBERT packed QKV persistent resource is invalid");
    }
    InitialSource source;
    source.bytes = std::move(bytes);
    sources.emplace(found->bindlessIndex, std::move(source));
    names.emplace(found->bindlessIndex, std::move(name));
    return true;
  };
  for (uint32_t layer = 0u; layer < plan.encoderLayerCount; ++layer) {
    const std::string prefix =
        "encoder.layers." + std::to_string(layer) + ".self_attn.";
    std::vector<uint8_t> packedWeights;
    std::vector<uint8_t> packedBiases;
    for (std::string_view projection : {"q_proj", "k_proj", "v_proj"}) {
      std::vector<uint8_t> weight;
      std::vector<uint8_t> bias;
      if (!readWeight(prefix + std::string(projection) + ".weight",
                      &weight) ||
          !readWeight(prefix + std::string(projection) + ".bias",
                      &bias)) {
        return false;
      }
      packedWeights.insert(
          packedWeights.end(), weight.begin(), weight.end());
      packedBiases.insert(
          packedBiases.end(), bias.begin(), bias.end());
    }
    const std::string packedPrefix =
        "encoder.layers." + std::to_string(layer) +
        ".self_attn.qkv_packed";
    if (!bindPacked(
            "hubert.packed:qkv.layer." + std::to_string(layer) + ".weight",
            packedPrefix + ".weight", std::move(packedWeights)) ||
        !bindPacked(
            "hubert.packed:qkv.layer." + std::to_string(layer) + ".bias",
            packedPrefix + ".bias", std::move(packedBiases))) {
      return false;
    }
  }

  const NeuralFrontendKind kind =
      variant == HuBERTOutputVariant::RVCV1Layer9Projected256
          ? NeuralFrontendKind::HuBERTV1
          : NeuralFrontendKind::HuBERTV2;
  spx::CompileRequest executionRequest = plan.compileRequest;
  if (!StripFixedPlannerAttributes(
          &executionRequest,
          {{"fixed_input_samples",
            static_cast<int64_t>(plan.inputSamples)},
           {"fixed_feature_frames",
            static_cast<int64_t>(plan.convolutionFrames)}},
          error)) {
    return false;
  }
  if (!BuildStrictPackage(kind, executionRequest, &plan.graph,
                          plan.resources, std::move(sources), names, 214u,
                          "hubert.activation:audio.samples",
                          "hubert.activation:content.output", package, summary,
                          error)) {
    return false;
  }
  return ValidateExpectedInterface(
      *summary, "hubert.activation:audio.samples",
      {1, 1, static_cast<int64_t>(plan.inputSamples)},
      "hubert.activation:content.output",
      variant == HuBERTOutputVariant::RVCV1Layer9Projected256
          ? std::vector<int64_t>{
                1, static_cast<int64_t>(plan.outputFrames), 256}
          : std::vector<int64_t>{
                1, static_cast<int64_t>(plan.outputFrames), 768},
      error);
}

struct NeuralFrontendSession::Impl {
  explicit Impl(const basicx::BasicXDeviceContext &deviceContext)
      : session(deviceContext) {}
  Impl(void *metalDevice, void *metalCommandQueue)
      : session(metalDevice, metalCommandQueue) {}

  basicx::BasicXTensorSession session;
  NeuralFrontendPackageSummary summary;
};

NeuralFrontendSession::NeuralFrontendSession(
    const basicx::BasicXDeviceContext &deviceContext)
    : m_impl(std::make_unique<Impl>(deviceContext)) {}

NeuralFrontendSession::NeuralFrontendSession(void *metalDevice,
                                             void *metalCommandQueue)
    : m_impl(std::make_unique<Impl>(metalDevice, metalCommandQueue)) {}

NeuralFrontendSession::~NeuralFrontendSession() = default;

bool NeuralFrontendSession::PreparePackage(
    basicx::TensorSessionPackage package,
    NeuralFrontendPackageSummary summary,
    const NeuralFrontendPrepareOptions &options, std::string *error) {
  if (!m_impl)
    return SetError(error, "neural frontend session is unavailable");
  m_impl->session.Reset();
  m_impl->summary = {};
  package.kernelArtifacts = options.kernelArtifacts;
  NeuralFrontendAutoRoutePolicy routePolicy(summary.kind);
  basicx::TensorSessionPrepareOptions basicOptions =
      MakeBasicXOptions(options);
  basicOptions.routePolicy = &routePolicy;
#if defined(__APPLE__)
  // Use BasicX's canonical contract route instead of the legacy HuBERT/pitch
  // framework policy, whose fallback conflicts with strict-native admission.
  if (!options.kernelArtifacts.empty() &&
      (options.backend == NeuralFrontendBackend::Auto ||
       options.backend == NeuralFrontendBackend::SP12) &&
      std::all_of(options.kernelArtifacts.begin(), options.kernelArtifacts.end(),
          [](const auto& artifact) {
            if constexpr (requires { artifact.executionContractJson; })
              return !artifact.executionContractJson.empty();
            return false;
          })) {
    basicOptions.routePolicy = nullptr;
  }
#endif
  if (options.kernelArtifacts.empty()) {
    if (!m_impl->session.Prepare(package, basicOptions, error))
      return false;
  } else {
    basicx::TensorSessionPrepareOptionsV6 nativeOptions;
    nativeOptions.base.base = std::move(basicOptions);
    nativeOptions.requireDeviceNativeExecution = 1u;
    nativeOptions.forbidRuntimeFallback = 1u;
    nativeOptions.requireArtifactIdentity = 1u;
    if (!m_impl->session.Prepare(package, nativeOptions, error))
      return false;
  }
  if (!m_impl->session.IsExecutionReady() ||
      m_impl->session.Coverage().executionReady == 0u) {
    m_impl->session.Reset();
    return SetError(error,
                    "BasicX prepared the neural frontend only partially");
  }
  m_impl->summary = std::move(summary);
  return true;
}

bool NeuralFrontendSession::PrepareFCPE(
    const std::filesystem::path &checkpoint,
    const FCPEWeightCanonicalizationResult &canonical,
    const NeuralFrontendPrepareOptions &options, std::string *error) {
  basicx::TensorSessionPackage package;
  NeuralFrontendPackageSummary summary;
  if (!NeuralFrontendPackageBuilder{}.BuildFCPE(
          checkpoint, canonical, &package, &summary, error)) {
    return false;
  }
  return PreparePackage(std::move(package), std::move(summary), options,
                        error);
}

bool NeuralFrontendSession::PrepareRMVPE(
    const std::filesystem::path &onnx,
    const RMVPEWeightCanonicalizationResult &canonical,
    const NeuralFrontendPrepareOptions &options, std::string *error) {
  basicx::TensorSessionPackage package;
  NeuralFrontendPackageSummary summary;
  if (!NeuralFrontendPackageBuilder{}.BuildRMVPE(
          onnx, canonical, options.fixedFrameCount,
          &package, &summary, error)) {
    return false;
  }
  return PreparePackage(std::move(package), std::move(summary), options,
                        error);
}

bool NeuralFrontendSession::PrepareHuBERT(
    const std::filesystem::path &checkpoint, HuBERTOutputVariant variant,
    const NeuralFrontendPrepareOptions &options, std::string *error) {
  basicx::TensorSessionPackage package;
  NeuralFrontendPackageSummary summary;
  if (!NeuralFrontendPackageBuilder{}.BuildHuBERT(
          checkpoint, variant, options.fixedInputSamples,
          &package, &summary, error)) {
    return false;
  }
  return PreparePackage(std::move(package), std::move(summary), options,
                        error);
}

bool NeuralFrontendSession::Execute(
    const void *inputBytes, uint64_t inputByteCount,
    NeuralFrontendExecutionResult *result, std::string *error,
    uint64_t streamId, uint64_t sequence) {
  if (!m_impl || !result)
    return SetError(error, "neural frontend execution destination is null");
  *result = {};
  result->outputBytes.resize(
      static_cast<size_t>(m_impl->summary.outputBytes));
  if (!ExecuteInto(inputBytes, inputByteCount, result->outputBytes.data(),
                   result->outputBytes.size(), &result->execution, error,
                   streamId, sequence)) {
    result->outputBytes.clear();
    return false;
  }
  return true;
}

bool NeuralFrontendSession::Execute(
    const void *inputBytes, uint64_t inputByteCount,
    NeuralFrontendExecutionResult *result, std::string *error,
    uint64_t streamId, uint64_t sequence,
    const basicx::TensorSubmissionTiming &timing) {
  if (!m_impl || !result)
    return SetError(error, "neural frontend execution destination is null");
  *result = {};
  result->outputBytes.resize(
      static_cast<size_t>(m_impl->summary.outputBytes));
  if (!ExecuteInto(inputBytes, inputByteCount, result->outputBytes.data(),
                   result->outputBytes.size(), &result->execution, error,
                   streamId, sequence, timing)) {
    result->outputBytes.clear();
    return false;
  }
  return true;
}

bool NeuralFrontendSession::ExecuteInto(
    const void *inputBytes, uint64_t inputByteCount, void *outputBytes,
    uint64_t outputByteCapacity, basicx::TensorExecutionReport *report,
    std::string *error, uint64_t streamId, uint64_t sequence) {
  if (!m_impl || !report)
    return SetError(error, "neural frontend execution report is null");
  *report = {};
  if (!m_impl->session.IsExecutionReady() || !inputBytes ||
      inputByteCount != m_impl->summary.inputBytes) {
    return SetError(error,
                    "neural frontend input is unavailable or has wrong size");
  }
  if (!outputBytes ||
      outputByteCapacity != m_impl->summary.outputBytes) {
    return SetError(
        error,
        "neural frontend output capacity must exactly match the fixed tensor");
  }
  if (!m_impl->session.Write(m_impl->summary.inputSemantic, inputBytes,
                             inputByteCount, error)) {
    return false;
  }
  if (!m_impl->session.Execute(report, error, streamId, sequence))
    return false;
  return m_impl->session.Read(
      m_impl->summary.outputSemantic, 0u, outputBytes, outputByteCapacity,
      outputByteCapacity, error);
}

bool NeuralFrontendSession::ExecuteInto(
    const void *inputBytes, uint64_t inputByteCount, void *outputBytes,
    uint64_t outputByteCapacity, basicx::TensorExecutionReport *report,
    std::string *error, uint64_t streamId, uint64_t sequence,
    const basicx::TensorSubmissionTiming &timing) {
  if (!m_impl || !report)
    return SetError(error, "neural frontend execution report is null");
  *report = {};
  if (!m_impl->session.IsExecutionReady() || !inputBytes ||
      inputByteCount != m_impl->summary.inputBytes) {
    return SetError(error,
                    "neural frontend input is unavailable or has wrong size");
  }
  if (!outputBytes ||
      outputByteCapacity != m_impl->summary.outputBytes) {
    return SetError(
        error,
        "neural frontend output capacity must exactly match the fixed tensor");
  }
  if (!m_impl->session.Write(m_impl->summary.inputSemantic, inputBytes,
                             inputByteCount, error)) {
    return false;
  }
  if (!m_impl->session.Execute(report, error, streamId, sequence, timing))
    return false;
  return m_impl->session.Read(
      m_impl->summary.outputSemantic, 0u, outputBytes, outputByteCapacity,
      outputByteCapacity, error);
}

bool NeuralFrontendSession::ExecuteProfiledInto(
    const void *inputBytes, uint64_t inputByteCount, void *outputBytes,
    uint64_t outputByteCapacity, basicx::TensorExecutionReport *report,
    basicx::TensorLayerProfile *profile, std::string *error,
    uint64_t streamId, uint64_t sequence) {
  if (!m_impl || !report || !profile) {
    return SetError(
        error,
        "profiled neural frontend requires execution and layer reports");
  }
  *report = {};
  *profile = {};
  if (!m_impl->session.IsExecutionReady() || !inputBytes ||
      inputByteCount != m_impl->summary.inputBytes) {
    return SetError(error,
                    "neural frontend input is unavailable or has wrong size");
  }
  if (!outputBytes ||
      outputByteCapacity != m_impl->summary.outputBytes) {
    return SetError(
        error,
        "neural frontend output capacity must exactly match the fixed tensor");
  }
  if (!m_impl->session.Write(m_impl->summary.inputSemantic, inputBytes,
                             inputByteCount, error) ||
      !m_impl->session.ExecuteProfiled(report, profile, error, streamId,
                                       sequence)) {
    return false;
  }
  return m_impl->session.Read(
      m_impl->summary.outputSemantic, 0u, outputBytes, outputByteCapacity,
      outputByteCapacity, error);
}

void NeuralFrontendSession::Reset() {
  if (!m_impl)
    return;
  m_impl->session.Reset();
  m_impl->summary = {};
}

bool NeuralFrontendSession::IsExecutionReady() const noexcept {
  return m_impl && m_impl->session.IsExecutionReady();
}

const NeuralFrontendPackageSummary &
NeuralFrontendSession::Summary() const noexcept {
  static const NeuralFrontendPackageSummary empty;
  return m_impl ? m_impl->summary : empty;
}

const basicx::TensorSessionCoverage &
NeuralFrontendSession::Coverage() const noexcept {
  static const basicx::TensorSessionCoverage empty;
  return m_impl ? m_impl->session.Coverage() : empty;
}

const std::vector<basicx::TensorNodeRoute> &
NeuralFrontendSession::Routes() const noexcept {
  static const std::vector<basicx::TensorNodeRoute> empty;
  return m_impl ? m_impl->session.Routes() : empty;
}

const char *ToString(NeuralFrontendKind kind) {
  switch (kind) {
  case NeuralFrontendKind::FCPE:
    return "FCPE";
  case NeuralFrontendKind::RMVPE:
    return "RMVPE";
  case NeuralFrontendKind::HuBERTV1:
    return "HuBERT-v1";
  case NeuralFrontendKind::HuBERTV2:
    return "HuBERT-v2";
  }
  return "Unknown";
}

const char *ToString(NeuralFrontendBackend backend) {
  switch (backend) {
  case NeuralFrontendBackend::Auto:
    return "Auto";
  case NeuralFrontendBackend::SP12:
    return "SP12";
  case NeuralFrontendBackend::SP4:
    return "SP4";
  case NeuralFrontendBackend::MPSGraph:
    return "MPSGraph";
  }
  return "Unknown";
}

} // namespace auralis
