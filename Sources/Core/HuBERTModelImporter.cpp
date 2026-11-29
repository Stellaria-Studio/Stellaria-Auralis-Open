#include "HuBERTModelImporter.h"

#include "ZipStoredArchive.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <exception>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <set>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace auralis {
namespace {

constexpr size_t kMaximumPickleBytes = 4u * 1024u * 1024u;
constexpr uint64_t kMaximumCheckpointBytes = 256ull * 1024ull * 1024ull;
constexpr size_t kMaximumStackDepth = 1u << 20;
constexpr uint32_t kMaximumMemoIndex = 1u << 20;
constexpr size_t kMaximumContainerItems = 1u << 20;
constexpr size_t kMaximumTensorRank = 8;
constexpr uint64_t kMaximumTensorElements = 1ull << 34;
constexpr uint32_t kExpectedModelTensorCount = 214;
constexpr uint32_t kExpectedRebuiltTensorCount = 222;
constexpr uint32_t kExpectedArchiveEntryCount = 224;
constexpr uint64_t kExpectedModelTensorBytes = 189395200ull;
constexpr uint64_t kExpectedArchiveStorageBytes = 189395232ull;
constexpr uint32_t kEncoderLayers = 12;

bool SetError(std::string *error, std::string message) {
  if (error)
    *error = std::move(message);
  return false;
}

bool SetBoundaryError(std::string *error, const char *message) noexcept {
  if (error) {
    try {
      error->assign(message);
    } catch (...) {
    }
  }
  return false;
}

uint16_t U16(const uint8_t *bytes) {
  return static_cast<uint16_t>(
      bytes[0] | (static_cast<uint16_t>(bytes[1]) << 8));
}

uint32_t U32(const uint8_t *bytes) {
  return static_cast<uint32_t>(bytes[0]) |
         (static_cast<uint32_t>(bytes[1]) << 8) |
         (static_cast<uint32_t>(bytes[2]) << 16) |
         (static_cast<uint32_t>(bytes[3]) << 24);
}

int32_t I32(const uint8_t *bytes) {
  return std::bit_cast<int32_t>(U32(bytes));
}

bool CheckedAdd(uint64_t left, uint64_t right, uint64_t *result) {
  if (!result || right > std::numeric_limits<uint64_t>::max() - left)
    return false;
  *result = left + right;
  return true;
}

bool CheckedMultiply(uint64_t left, uint64_t right, uint64_t *result) {
  if (!result ||
      (left != 0 && right > std::numeric_limits<uint64_t>::max() / left)) {
    return false;
  }
  *result = left * right;
  return true;
}

uint32_t TensorByteWidth(RVCTensorDType dtype) {
  switch (dtype) {
  case RVCTensorDType::Float16:
    return 2;
  case RVCTensorDType::Float32:
  case RVCTensorDType::Int32:
    return 4;
  case RVCTensorDType::Int64:
    return 8;
  }
  return 0;
}

bool SafeStorageKey(std::string_view key) {
  if (key.empty() || key.size() > 255 || key == "." || key == "..")
    return false;
  return std::all_of(key.begin(), key.end(), [](unsigned char character) {
    return (character >= '0' && character <= '9') ||
           (character >= 'A' && character <= 'Z') ||
           (character >= 'a' && character <= 'z') || character == '_' ||
           character == '-' || character == '.';
  });
}

bool SafeStorageLocation(std::string_view location) {
  if (location == "cpu" || location == "cuda")
    return true;
  constexpr std::string_view prefix = "cuda:";
  return location.starts_with(prefix) && location.size() > prefix.size() &&
         location.size() <= 8 &&
         std::all_of(location.begin() +
                         static_cast<ptrdiff_t>(prefix.size()),
                     location.end(), [](unsigned char character) {
                       return character >= '0' && character <= '9';
                     });
}

bool ComputeElements(const std::vector<uint64_t> &shape,
                     uint64_t *elements) {
  if (!elements || shape.size() > kMaximumTensorRank)
    return false;
  uint64_t result = 1;
  for (uint64_t dimension : shape) {
    if (dimension == 0 ||
        !CheckedMultiply(result, dimension, &result) ||
        result > kMaximumTensorElements) {
      return false;
    }
  }
  *elements = result;
  return true;
}

std::vector<uint64_t>
ContiguousElementStrides(const std::vector<uint64_t> &shape) {
  std::vector<uint64_t> strides(shape.size(), 1);
  uint64_t running = 1;
  for (size_t index = shape.size(); index > 0; --index) {
    strides[index - 1] = running;
    running *= shape[index - 1];
  }
  return strides;
}

bool ValidateTensorBounds(const RVCTensorDescriptor &tensor,
                          std::string *error) {
  if (tensor.shape.size() != tensor.stride.size() ||
      tensor.shape.size() > kMaximumTensorRank) {
    return SetError(error, "HuBERT tensor shape/stride rank mismatch");
  }
  uint64_t elements = 0;
  if (!ComputeElements(tensor.shape, &elements))
    return SetError(error, "HuBERT tensor shape exceeds the safety limit");
  if (tensor.storageOffset > tensor.storageElementCount)
    return SetError(error, "HuBERT tensor storage offset is out of bounds");
  uint64_t maximumIndex = tensor.storageOffset;
  for (size_t index = 0; index < tensor.shape.size(); ++index) {
    uint64_t extent = 0;
    if (!CheckedMultiply(tensor.shape[index] - 1, tensor.stride[index],
                         &extent) ||
        !CheckedAdd(maximumIndex, extent, &maximumIndex)) {
      return SetError(error, "HuBERT tensor stride calculation overflow");
    }
  }
  if (elements != 0 && maximumIndex >= tensor.storageElementCount)
    return SetError(error, "HuBERT tensor descriptor exceeds its storage");
  return true;
}

struct Node;
using NodePtr = std::shared_ptr<Node>;

struct Node {
  enum class Kind : uint8_t {
    None,
    Boolean,
    Integer,
    Float,
    String,
    List,
    Tuple,
    Dictionary,
    Global,
    InertDictionary,
    Storage,
    Tensor,
  };

  Kind kind = Kind::None;
  bool boolean = false;
  int64_t integer = 0;
  double floating = 0.0;
  std::string string;
  std::vector<NodePtr> sequence;
  std::vector<std::pair<std::string, NodePtr>> dictionary;
  RVCTensorDescriptor tensor;
};

NodePtr MakeNode(Node::Kind kind) {
  auto node = std::make_shared<Node>();
  node->kind = kind;
  return node;
}

NodePtr MakeInteger(int64_t value) {
  NodePtr node = MakeNode(Node::Kind::Integer);
  node->integer = value;
  return node;
}

NodePtr MakeBoolean(bool value) {
  NodePtr node = MakeNode(Node::Kind::Boolean);
  node->boolean = value;
  return node;
}

NodePtr MakeFloat(double value) {
  NodePtr node = MakeNode(Node::Kind::Float);
  node->floating = value;
  return node;
}

NodePtr MakeString(std::string value) {
  NodePtr node = MakeNode(Node::Kind::String);
  node->string = std::move(value);
  return node;
}

const NodePtr *FindDictionaryValue(const NodePtr &dictionary,
                                   std::string_view key) {
  if (!dictionary || dictionary->kind != Node::Kind::Dictionary)
    return nullptr;
  const auto found =
      std::find_if(dictionary->dictionary.begin(),
                   dictionary->dictionary.end(),
                   [&](const auto &item) { return item.first == key; });
  return found == dictionary->dictionary.end() ? nullptr : &found->second;
}

bool DictionaryIntegerEquals(const NodePtr &dictionary,
                             std::string_view key, int64_t value) {
  const NodePtr *node = FindDictionaryValue(dictionary, key);
  return node && *node && (*node)->kind == Node::Kind::Integer &&
         (*node)->integer == value;
}

bool DictionaryBooleanEquals(const NodePtr &dictionary,
                             std::string_view key, bool value) {
  const NodePtr *node = FindDictionaryValue(dictionary, key);
  return node && *node && (*node)->kind == Node::Kind::Boolean &&
         (*node)->boolean == value;
}

bool DictionaryStringEquals(const NodePtr &dictionary,
                            std::string_view key,
                            std::string_view value) {
  const NodePtr *node = FindDictionaryValue(dictionary, key);
  return node && *node && (*node)->kind == Node::Kind::String &&
         (*node)->string == value;
}

bool ReadIntegerSequence(const NodePtr &node,
                         std::vector<uint64_t> *values,
                         std::string *error) {
  if (!node || !values ||
      (node->kind != Node::Kind::Tuple &&
       node->kind != Node::Kind::List)) {
    return SetError(error,
                    "HuBERT tensor shape is not an integer sequence");
  }
  if (node->sequence.size() > kMaximumTensorRank)
    return SetError(error, "HuBERT tensor rank exceeds the safety limit");
  values->clear();
  values->reserve(node->sequence.size());
  for (const NodePtr &item : node->sequence) {
    if (!item || item->kind != Node::Kind::Integer ||
        item->integer < 0) {
      return SetError(
          error, "negative or non-integer HuBERT dimension rejected");
    }
    values->push_back(static_cast<uint64_t>(item->integer));
  }
  return true;
}

class RestrictedHuBERTPickleVM {
public:
  RestrictedHuBERTPickleVM(const std::vector<uint8_t> &bytes,
                           HuBERTCheckpointInfo *info,
                           std::string *error)
      : m_bytes(bytes), m_info(info), m_error(error) {}

  bool Run() {
    if (!m_info || m_bytes.empty() ||
        m_bytes.size() > kMaximumPickleBytes) {
      return Fail("HuBERT pickle is empty or exceeds its safety limit");
    }
    if (m_bytes.size() < 3 || m_bytes[0] != 0x80 ||
        m_bytes[1] != 2) {
      return Fail("only HuBERT pickle protocol 2 is accepted");
    }
    while (m_cursor < m_bytes.size() && !m_stopped) {
      if (!Execute(m_bytes[m_cursor++]))
        return false;
      if (m_stack.size() > kMaximumStackDepth)
        return Fail("HuBERT pickle stack exceeds the safety limit");
    }
    if (!m_stopped)
      return Fail("HuBERT pickle STOP opcode is missing");
    if (m_cursor != m_bytes.size())
      return Fail("trailing bytes after HuBERT pickle STOP rejected");
    if (m_stack.size() != 1 || m_stack.front().marker ||
        !m_stack.front().value) {
      return Fail(
          "HuBERT pickle did not produce exactly one root object");
    }
    if (!RestoreRoot(m_stack.front().value))
      return false;
    m_info->restrictedPickleValidated = true;
    m_info->dictionaryObjectsInert = m_dictionaryBuildCount == 1;
    m_info->inertDictionaryCount = m_dictionaryBuildCount;
    m_info->inertOrderedMetadataCount =
        m_orderedMetadataBuildCount;
    m_info->reconstructedTensorCount =
        static_cast<uint32_t>(m_info->allTensorStorages.size());
    m_info->pickleCallableExecuted = false;
    m_info->pythonExecuted = false;
    return true;
  }

private:
  struct StackEntry {
    bool marker = false;
    NodePtr value;
  };

  bool Fail(std::string message) {
    return SetError(m_error, std::move(message));
  }

  bool Need(size_t count) {
    if (m_cursor <= m_bytes.size() &&
        count <= m_bytes.size() - m_cursor) {
      return true;
    }
    return Fail("truncated HuBERT pickle payload rejected");
  }

  bool Push(NodePtr value) {
    if (!value)
      return Fail("HuBERT pickle attempted to push a null object");
    m_stack.push_back({false, std::move(value)});
    return true;
  }

  bool Pop(NodePtr *value) {
    if (!value || m_stack.empty() || m_stack.back().marker ||
        !m_stack.back().value) {
      return Fail("HuBERT pickle stack underflow or misplaced MARK");
    }
    *value = std::move(m_stack.back().value);
    m_stack.pop_back();
    return true;
  }

  bool LastMarker(size_t *index) {
    if (!index)
      return false;
    for (size_t cursor = m_stack.size(); cursor > 0; --cursor) {
      if (m_stack[cursor - 1].marker) {
        *index = cursor - 1;
        return true;
      }
    }
    return Fail("HuBERT pickle container opcode is missing MARK");
  }

  bool ReadLine(std::string *value) {
    if (!value)
      return false;
    const size_t begin = m_cursor;
    while (m_cursor < m_bytes.size() && m_bytes[m_cursor] != '\n')
      ++m_cursor;
    if (m_cursor >= m_bytes.size())
      return Fail("truncated HuBERT pickle GLOBAL rejected");
    value->assign(
        reinterpret_cast<const char *>(m_bytes.data() + begin),
        m_cursor - begin);
    ++m_cursor;
    if (value->empty() || value->size() > 1024 ||
        value->find('\0') != std::string::npos) {
      return Fail("invalid HuBERT pickle GLOBAL name rejected");
    }
    return true;
  }

  bool StoreMemo(uint32_t index) {
    if (index > kMaximumMemoIndex || m_stack.empty() ||
        m_stack.back().marker || !m_stack.back().value) {
      return Fail("invalid HuBERT pickle memo write rejected");
    }
    if (m_memo.size() <= index)
      m_memo.resize(static_cast<size_t>(index) + 1);
    m_memo[index] = m_stack.back().value;
    return true;
  }

  bool LoadMemo(uint32_t index) {
    if (index >= m_memo.size() || !m_memo[index])
      return Fail("HuBERT pickle references an undefined memo entry");
    return Push(m_memo[index]);
  }

  bool MakeTuple(size_t count) {
    if (m_stack.size() < count)
      return Fail("HuBERT tuple stack underflow");
    NodePtr tuple = MakeNode(Node::Kind::Tuple);
    tuple->sequence.resize(count);
    for (size_t index = count; index > 0; --index) {
      if (!Pop(&tuple->sequence[index - 1]))
        return false;
    }
    return Push(std::move(tuple));
  }

  bool MakeMarkedTuple() {
    size_t marker = 0;
    if (!LastMarker(&marker))
      return false;
    NodePtr tuple = MakeNode(Node::Kind::Tuple);
    tuple->sequence.reserve(m_stack.size() - marker - 1);
    for (size_t index = marker + 1; index < m_stack.size(); ++index) {
      if (m_stack[index].marker || !m_stack[index].value)
        return Fail("nested MARK inside HuBERT tuple rejected");
      tuple->sequence.push_back(m_stack[index].value);
    }
    m_stack.resize(marker);
    return Push(std::move(tuple));
  }

  bool Insert(const NodePtr &dictionary, const NodePtr &key,
              const NodePtr &value) {
    if (!dictionary ||
        dictionary->kind != Node::Kind::Dictionary || !key ||
        key->kind != Node::Kind::String || !value) {
      return Fail("HuBERT dictionary key/value is invalid");
    }
    if (dictionary->dictionary.size() >= kMaximumContainerItems)
      return Fail("HuBERT dictionary exceeds the safety limit");
    const auto duplicate = std::find_if(
        dictionary->dictionary.begin(), dictionary->dictionary.end(),
        [&](const auto &item) { return item.first == key->string; });
    if (duplicate != dictionary->dictionary.end()) {
      return Fail("duplicate HuBERT dictionary key rejected: " +
                  key->string);
    }
    dictionary->dictionary.emplace_back(key->string, value);
    return true;
  }

  bool SetItem() {
    NodePtr value;
    NodePtr key;
    if (!Pop(&value) || !Pop(&key) || m_stack.empty() ||
        m_stack.back().marker) {
      return Fail("HuBERT SETITEM stack is invalid");
    }
    return Insert(m_stack.back().value, key, value);
  }

  bool SetItems() {
    size_t marker = 0;
    if (!LastMarker(&marker) || marker == 0 ||
        m_stack[marker - 1].marker || !m_stack[marker - 1].value ||
        m_stack[marker - 1].value->kind != Node::Kind::Dictionary) {
      return Fail("HuBERT SETITEMS target is not a dictionary");
    }
    const size_t incoming = m_stack.size() - marker - 1;
    if ((incoming & 1u) != 0)
      return Fail("HuBERT SETITEMS has an odd item count");
    NodePtr dictionary = m_stack[marker - 1].value;
    for (size_t index = marker + 1; index < m_stack.size();
         index += 2) {
      if (m_stack[index].marker || m_stack[index + 1].marker ||
          !Insert(dictionary, m_stack[index].value,
                  m_stack[index + 1].value)) {
        return false;
      }
    }
    m_stack.resize(marker);
    return true;
  }

  bool Append() {
    NodePtr value;
    if (!Pop(&value) || m_stack.empty() || m_stack.back().marker ||
        !m_stack.back().value ||
        m_stack.back().value->kind != Node::Kind::List) {
      return Fail("HuBERT APPEND target is not a list");
    }
    if (m_stack.back().value->sequence.size() >=
        kMaximumContainerItems) {
      return Fail("HuBERT list exceeds the safety limit");
    }
    m_stack.back().value->sequence.push_back(std::move(value));
    return true;
  }

  bool Appends() {
    size_t marker = 0;
    if (!LastMarker(&marker) || marker == 0 ||
        m_stack[marker - 1].marker || !m_stack[marker - 1].value ||
        m_stack[marker - 1].value->kind != Node::Kind::List) {
      return Fail("HuBERT APPENDS target is not a list");
    }
    NodePtr list = m_stack[marker - 1].value;
    const size_t incoming = m_stack.size() - marker - 1;
    if (incoming > kMaximumContainerItems - list->sequence.size())
      return Fail("HuBERT list exceeds the safety limit");
    for (size_t index = marker + 1; index < m_stack.size(); ++index) {
      if (m_stack[index].marker || !m_stack[index].value)
        return Fail("nested MARK inside HuBERT APPENDS rejected");
      list->sequence.push_back(m_stack[index].value);
    }
    m_stack.resize(marker);
    return true;
  }

  bool PersistentStorage() {
    NodePtr persistent;
    if (!Pop(&persistent))
      return false;
    if (!persistent || persistent->kind != Node::Kind::Tuple ||
        persistent->sequence.size() != 5) {
      return Fail("unknown HuBERT persistent ID rejected");
    }
    const auto &values = persistent->sequence;
    if (!values[0] || values[0]->kind != Node::Kind::String ||
        values[0]->string != "storage" || !values[1] ||
        values[1]->kind != Node::Kind::Global || !values[2] ||
        values[2]->kind != Node::Kind::String ||
        !SafeStorageKey(values[2]->string) || !values[3] ||
        values[3]->kind != Node::Kind::String ||
        !SafeStorageLocation(values[3]->string) || !values[4] ||
        values[4]->kind != Node::Kind::Integer ||
        values[4]->integer <= 0) {
      return Fail("malformed HuBERT storage persistent ID rejected");
    }
    RVCTensorDType dataType;
    if (values[1]->string == "torch HalfStorage")
      dataType = RVCTensorDType::Float16;
    else if (values[1]->string == "torch FloatStorage")
      dataType = RVCTensorDType::Float32;
    else
      return Fail("non-FP16/FP32 HuBERT storage rejected");

    NodePtr storage = MakeNode(Node::Kind::Storage);
    storage->tensor.storageKey = values[2]->string;
    storage->tensor.storageLocation = values[3]->string;
    storage->tensor.dtype = dataType;
    storage->tensor.storageElementCount =
        static_cast<uint64_t>(values[4]->integer);
    return Push(std::move(storage));
  }

  bool RebuildTensor(const NodePtr &arguments) {
    if (!arguments || arguments->kind != Node::Kind::Tuple ||
        arguments->sequence.size() != 6) {
      return Fail("HuBERT tensor rebuild argument count is invalid");
    }
    const NodePtr &storage = arguments->sequence[0];
    const NodePtr &offset = arguments->sequence[1];
    if (!storage || storage->kind != Node::Kind::Storage || !offset ||
        offset->kind != Node::Kind::Integer || offset->integer < 0) {
      return Fail("HuBERT tensor rebuild storage/offset is invalid");
    }
    RVCTensorDescriptor descriptor = storage->tensor;
    descriptor.storageOffset =
        static_cast<uint64_t>(offset->integer);
    if (!ReadIntegerSequence(arguments->sequence[2],
                             &descriptor.shape, m_error) ||
        !ReadIntegerSequence(arguments->sequence[3],
                             &descriptor.stride, m_error)) {
      return false;
    }
    if (!arguments->sequence[4] ||
        arguments->sequence[4]->kind != Node::Kind::Boolean ||
        !arguments->sequence[5] ||
        arguments->sequence[5]->kind != Node::Kind::Dictionary ||
        !arguments->sequence[5]->dictionary.empty()) {
      return Fail("HuBERT tensor rebuild flags/hooks are invalid");
    }
    descriptor.requiresGrad = arguments->sequence[4]->boolean;
    if (!ValidateTensorBounds(descriptor, m_error))
      return false;
    if (m_info->allTensorStorages.size() >=
        kExpectedRebuiltTensorCount) {
      return Fail("too many HuBERT tensors reconstructed");
    }
    m_info->allTensorStorages.push_back(descriptor);
    NodePtr tensor = MakeNode(Node::Kind::Tensor);
    tensor->tensor = std::move(descriptor);
    return Push(std::move(tensor));
  }

  bool Reduce() {
    NodePtr arguments;
    NodePtr callable;
    if (!Pop(&arguments) || !Pop(&callable))
      return false;
    if (!callable || callable->kind != Node::Kind::Global)
      return Fail("HuBERT REDUCE callable is not an approved GLOBAL");
    if (callable->string == "collections OrderedDict") {
      if (!arguments || arguments->kind != Node::Kind::Tuple ||
          !arguments->sequence.empty()) {
        return Fail("HuBERT OrderedDict constructor arguments rejected");
      }
      return Push(MakeNode(Node::Kind::Dictionary));
    }
    if (callable->string == "torch._utils _rebuild_tensor_v2")
      return RebuildTensor(arguments);
    return Fail("HuBERT REDUCE callable rejected");
  }

  bool NewObject() {
    NodePtr arguments;
    NodePtr global;
    if (!Pop(&arguments) || !Pop(&global) || !global ||
        global->kind != Node::Kind::Global ||
        global->string != "fairseq.data.dictionary Dictionary" ||
        !arguments || arguments->kind != Node::Kind::Tuple ||
        !arguments->sequence.empty()) {
      return Fail("HuBERT NEWOBJ target/arguments rejected");
    }
    return Push(MakeNode(Node::Kind::InertDictionary));
  }

  bool Build() {
    NodePtr state;
    if (!Pop(&state) || m_stack.empty() || m_stack.back().marker ||
        !m_stack.back().value || !state ||
        state->kind != Node::Kind::Dictionary) {
      return Fail("HuBERT BUILD state/target is invalid");
    }
    NodePtr target = m_stack.back().value;
    if (target->kind == Node::Kind::InertDictionary) {
      if (++m_dictionaryBuildCount != 1)
        return Fail("multiple HuBERT Dictionary BUILD objects rejected");
      // The fairseq Dictionary is intentionally represented by a marker.
      // Its validated primitive state is discarded; __setstate__ is never
      // resolved or invoked.
      return true;
    }
    if (target->kind == Node::Kind::Dictionary) {
      const NodePtr *metadata =
          FindDictionaryValue(state, "_metadata");
      if (++m_orderedMetadataBuildCount != 1 ||
          state->dictionary.size() != 1 || !metadata || !*metadata ||
          (*metadata)->kind != Node::Kind::Dictionary) {
        return Fail(
            "HuBERT OrderedDict BUILD is not inert _metadata");
      }
      return true;
    }
    return Fail("HuBERT BUILD target is not an inert approved object");
  }

  bool PushLong1() {
    if (!Need(1))
      return false;
    const uint8_t length = m_bytes[m_cursor++];
    if (length > 8 || !Need(length))
      return Fail("HuBERT LONG1 exceeds signed 64-bit safety bounds");
    if (length == 0)
      return Push(MakeInteger(0));
    uint64_t bits = 0;
    for (uint8_t index = 0; index < length; ++index)
      bits |= static_cast<uint64_t>(m_bytes[m_cursor + index])
              << (index * 8);
    const bool negative =
        (m_bytes[m_cursor + length - 1] & 0x80u) != 0;
    m_cursor += length;
    if (negative && length < 8)
      bits |= ~uint64_t{0} << (length * 8);
    return Push(MakeInteger(std::bit_cast<int64_t>(bits)));
  }

  bool Execute(uint8_t opcode) {
    static const std::set<std::string> allowedGlobals = {
        "collections OrderedDict",
        "torch._utils _rebuild_tensor_v2",
        "torch HalfStorage",
        "torch FloatStorage",
        "fairseq.data.dictionary Dictionary",
    };
    switch (opcode) {
    case 0x80:
      if (m_cursor != 1 || !Need(1) ||
          m_bytes[m_cursor++] != 2) {
        return Fail(
            "only one leading HuBERT protocol-2 header is accepted");
      }
      return true;
    case '.':
      m_stopped = true;
      return true;
    case 'c': {
      std::string module;
      std::string name;
      if (!ReadLine(&module) || !ReadLine(&name))
        return false;
      const std::string global = module + " " + name;
      if (!allowedGlobals.contains(global))
        return Fail("unsafe HuBERT pickle GLOBAL rejected: " + global);
      if (std::find(m_info->globals.begin(), m_info->globals.end(),
                    global) == m_info->globals.end()) {
        m_info->globals.push_back(global);
      }
      NodePtr node = MakeNode(Node::Kind::Global);
      node->string = global;
      return Push(std::move(node));
    }
    case 'X': {
      if (!Need(4))
        return false;
      const uint32_t length = U32(m_bytes.data() + m_cursor);
      m_cursor += 4;
      if (length > (1u << 20) || !Need(length))
        return Fail("HuBERT pickle string exceeds the safety limit");
      std::string value(
          reinterpret_cast<const char *>(m_bytes.data() + m_cursor),
          length);
      if (value.find('\0') != std::string::npos)
        return Fail("HuBERT pickle string contains NUL");
      m_cursor += length;
      return Push(MakeString(std::move(value)));
    }
    case 'J':
      if (!Need(4))
        return false;
      {
        const int32_t value = I32(m_bytes.data() + m_cursor);
        m_cursor += 4;
        return Push(MakeInteger(value));
      }
    case 'K':
      if (!Need(1))
        return false;
      return Push(MakeInteger(m_bytes[m_cursor++]));
    case 'M':
      if (!Need(2))
        return false;
      {
        const uint16_t value = U16(m_bytes.data() + m_cursor);
        m_cursor += 2;
        return Push(MakeInteger(value));
      }
    case 0x8a:
      return PushLong1();
    case 'G': {
      if (!Need(8))
        return false;
      uint64_t bits = 0;
      for (uint32_t byte = 0; byte < 8; ++byte)
        bits = (bits << 8) | m_bytes[m_cursor + byte];
      m_cursor += 8;
      const double value = std::bit_cast<double>(bits);
      if (!std::isfinite(value))
        return Fail("non-finite HuBERT pickle float rejected");
      return Push(MakeFloat(value));
    }
    case 'N':
      return Push(MakeNode(Node::Kind::None));
    case 'q':
      if (!Need(1))
        return false;
      return StoreMemo(m_bytes[m_cursor++]);
    case 'r':
      if (!Need(4))
        return false;
      {
        const uint32_t index = U32(m_bytes.data() + m_cursor);
        m_cursor += 4;
        return StoreMemo(index);
      }
    case 'h':
      if (!Need(1))
        return false;
      return LoadMemo(m_bytes[m_cursor++]);
    case 'j':
      if (!Need(4))
        return false;
      {
        const uint32_t index = U32(m_bytes.data() + m_cursor);
        m_cursor += 4;
        return LoadMemo(index);
      }
    case '(':
      m_stack.push_back({true, {}});
      return true;
    case ')':
      return Push(MakeNode(Node::Kind::Tuple));
    case ']':
      return Push(MakeNode(Node::Kind::List));
    case '}':
      return Push(MakeNode(Node::Kind::Dictionary));
    case 't':
      return MakeMarkedTuple();
    case 0x85:
      return MakeTuple(1);
    case 0x86:
      return MakeTuple(2);
    case 0x87:
      return MakeTuple(3);
    case 0x88:
      return Push(MakeBoolean(true));
    case 0x89:
      return Push(MakeBoolean(false));
    case 'a':
      return Append();
    case 'e':
      return Appends();
    case 's':
      return SetItem();
    case 'u':
      return SetItems();
    case 'Q':
      return PersistentStorage();
    case 'R':
      return Reduce();
    case 0x81:
      return NewObject();
    case 'b':
      return Build();
    default: {
      std::ostringstream message;
      message
          << "unknown or unsafe HuBERT pickle opcode rejected: 0x"
          << std::hex << static_cast<unsigned>(opcode);
      return Fail(message.str());
    }
    }
  }

  bool RestoreRoot(const NodePtr &root) {
    if (!root || root->kind != Node::Kind::Dictionary ||
        root->dictionary.size() != 7) {
      return Fail(
          "HuBERT checkpoint root must contain the exact seven-key "
          "fairseq checkpoint structure");
    }
    static const std::set<std::string> expectedRootKeys = {
        "args", "cfg", "model", "criterion", "optimizer_history",
        "task_state", "extra_state"};
    for (const auto &[name, value] : root->dictionary) {
      if (!expectedRootKeys.contains(name) || !value)
        return Fail("unknown or invalid HuBERT checkpoint root key");
    }
    const NodePtr *model = FindDictionaryValue(root, "model");
    const NodePtr *configuration = FindDictionaryValue(root, "cfg");
    const NodePtr *taskState =
        FindDictionaryValue(root, "task_state");
    if (!model || !*model ||
        (*model)->kind != Node::Kind::Dictionary ||
        (*model)->dictionary.size() != kExpectedModelTensorCount ||
        !configuration || !*configuration ||
        (*configuration)->kind != Node::Kind::Dictionary ||
        !taskState || !*taskState ||
        (*taskState)->kind != Node::Kind::Dictionary) {
      return Fail("HuBERT model/task_state root contract is invalid");
    }
    const NodePtr *modelConfiguration =
        FindDictionaryValue(*configuration, "model");
    constexpr std::string_view convolutionContract =
        "[(512,10,5)] + [(512,3,2)] * 4 + [(512,2,2)] * 2";
    if (!modelConfiguration || !*modelConfiguration ||
        (*modelConfiguration)->kind != Node::Kind::Dictionary ||
        !DictionaryStringEquals(*modelConfiguration, "_name", "hubert") ||
        !DictionaryStringEquals(*modelConfiguration, "extractor_mode",
                                "default") ||
        !DictionaryIntegerEquals(*modelConfiguration, "encoder_layers",
                                 12) ||
        !DictionaryIntegerEquals(*modelConfiguration,
                                 "encoder_embed_dim", 768) ||
        !DictionaryIntegerEquals(*modelConfiguration,
                                 "encoder_ffn_embed_dim", 3072) ||
        !DictionaryIntegerEquals(*modelConfiguration,
                                 "encoder_attention_heads", 12) ||
        !DictionaryStringEquals(*modelConfiguration, "activation_fn",
                                "gelu") ||
        !DictionaryIntegerEquals(*modelConfiguration, "final_dim", 256) ||
        !DictionaryBooleanEquals(*modelConfiguration,
                                 "untie_final_proj", true) ||
        !DictionaryBooleanEquals(*modelConfiguration,
                                 "layer_norm_first", false) ||
        !DictionaryStringEquals(*modelConfiguration,
                                "conv_feature_layers",
                                convolutionContract) ||
        !DictionaryBooleanEquals(*modelConfiguration, "conv_bias",
                                 false) ||
        !DictionaryIntegerEquals(*modelConfiguration, "conv_pos", 128) ||
        !DictionaryIntegerEquals(*modelConfiguration,
                                 "conv_pos_groups", 16)) {
      return Fail(
          "HuBERT cfg.model is not the exact base post-norm "
          "512/768/3072/12x12 convolution/transformer contract");
    }
    const NodePtr *dictionaries =
        FindDictionaryValue(*taskState, "dictionaries");
    if (!dictionaries || !*dictionaries ||
        (*dictionaries)->kind != Node::Kind::List ||
        (*dictionaries)->sequence.size() != 1 ||
        !(*dictionaries)->sequence.front() ||
        (*dictionaries)->sequence.front()->kind !=
            Node::Kind::InertDictionary) {
      return Fail(
          "HuBERT task Dictionary was not represented inertly");
    }

    std::unordered_set<std::string> names;
    std::unordered_set<std::string> storageKeys;
    m_info->tensors.clear();
    m_info->tensors.reserve((*model)->dictionary.size());
    for (const auto &[name, value] : (*model)->dictionary) {
      if (name.empty() || name.size() > 4096 || !value ||
          value->kind != Node::Kind::Tensor ||
          !names.insert(name).second) {
        return Fail("HuBERT model contains an invalid tensor entry");
      }
      RVCTensorDescriptor tensor = value->tensor;
      tensor.name = name;
      if (tensor.dtype != RVCTensorDType::Float16 ||
          tensor.requiresGrad ||
          !storageKeys.insert(tensor.storageKey).second ||
          !ValidateTensorBounds(tensor, m_error)) {
        return Fail(
            "HuBERT model tensor dtype/grad/storage contract rejected: " +
            name);
      }
      m_info->tensors.push_back(std::move(tensor));
    }
    return true;
  }

  const std::vector<uint8_t> &m_bytes;
  HuBERTCheckpointInfo *m_info = nullptr;
  std::string *m_error = nullptr;
  size_t m_cursor = 0;
  bool m_stopped = false;
  uint32_t m_dictionaryBuildCount = 0;
  uint32_t m_orderedMetadataBuildCount = 0;
  std::vector<StackEntry> m_stack;
  std::vector<NodePtr> m_memo;
};

struct WeightExpectation {
  std::vector<uint64_t> shape;
  bool usedByV1 = false;
  bool usedByV2 = false;
};

using WeightExpectations =
    std::map<std::string, WeightExpectation>;

void AddExpected(WeightExpectations *expected, std::string name,
                 std::vector<uint64_t> shape, bool v1 = true,
                 bool v2 = true) {
  expected->emplace(std::move(name),
                    WeightExpectation{std::move(shape), v1, v2});
}

WeightExpectations ExpectedWeights() {
  WeightExpectations expected;
  AddExpected(&expected, "mask_emb", {768}, false, false);
  AddExpected(&expected, "label_embs_concat", {504, 256}, false,
              false);

  AddExpected(&expected,
              "feature_extractor.conv_layers.0.0.weight",
              {512, 1, 10});
  AddExpected(&expected,
              "feature_extractor.conv_layers.0.2.weight", {512});
  AddExpected(&expected,
              "feature_extractor.conv_layers.0.2.bias", {512});
  for (uint32_t layer = 1; layer <= 4; ++layer) {
    AddExpected(
        &expected,
        "feature_extractor.conv_layers." + std::to_string(layer) +
            ".0.weight",
        {512, 512, 3});
  }
  for (uint32_t layer = 5; layer <= 6; ++layer) {
    AddExpected(
        &expected,
        "feature_extractor.conv_layers." + std::to_string(layer) +
            ".0.weight",
        {512, 512, 2});
  }
  AddExpected(&expected, "post_extract_proj.weight", {768, 512});
  AddExpected(&expected, "post_extract_proj.bias", {768});
  AddExpected(&expected, "encoder.pos_conv.0.bias", {768});
  AddExpected(&expected, "encoder.pos_conv.0.weight_g", {1, 1, 128});
  AddExpected(&expected, "encoder.pos_conv.0.weight_v",
              {768, 48, 128});

  for (uint32_t layer = 0; layer < kEncoderLayers; ++layer) {
    const bool v1 = layer < 9;
    const std::string prefix =
        "encoder.layers." + std::to_string(layer) + ".";
    for (std::string_view projection :
         {"k_proj", "v_proj", "q_proj", "out_proj"}) {
      AddExpected(
          &expected,
          prefix + "self_attn." + std::string(projection) + ".weight",
          {768, 768}, v1, true);
      AddExpected(
          &expected,
          prefix + "self_attn." + std::string(projection) + ".bias",
          {768}, v1, true);
    }
    AddExpected(&expected,
                prefix + "self_attn_layer_norm.weight", {768}, v1,
                true);
    AddExpected(&expected,
                prefix + "self_attn_layer_norm.bias", {768}, v1,
                true);
    AddExpected(&expected, prefix + "fc1.weight", {3072, 768}, v1,
                true);
    AddExpected(&expected, prefix + "fc1.bias", {3072}, v1, true);
    AddExpected(&expected, prefix + "fc2.weight", {768, 3072}, v1,
                true);
    AddExpected(&expected, prefix + "fc2.bias", {768}, v1, true);
    AddExpected(&expected, prefix + "final_layer_norm.weight", {768},
                v1, true);
    AddExpected(&expected, prefix + "final_layer_norm.bias", {768},
                v1, true);
  }

  AddExpected(&expected, "encoder.layer_norm.weight", {768});
  AddExpected(&expected, "encoder.layer_norm.bias", {768});
  AddExpected(&expected, "layer_norm.weight", {512});
  AddExpected(&expected, "layer_norm.bias", {512});
  AddExpected(&expected, "final_proj.weight", {256, 768}, true,
              false);
  AddExpected(&expected, "final_proj.bias", {256}, true, false);
  return expected;
}

bool ValidateCheckpointContract(HuBERTCheckpointInfo *checkpoint,
                                std::string *error) {
  if (!checkpoint || !checkpoint->restrictedPickleValidated)
    return SetError(error,
                    "HuBERT restricted pickle was not validated");
  static const std::set<std::string> allowedGlobals = {
      "collections OrderedDict",
      "torch._utils _rebuild_tensor_v2",
      "torch HalfStorage",
      "torch FloatStorage",
      "fairseq.data.dictionary Dictionary",
  };
  if (checkpoint->globals.size() != allowedGlobals.size() ||
      std::set<std::string>(checkpoint->globals.begin(),
                            checkpoint->globals.end()) !=
          allowedGlobals) {
    return SetError(error,
                    "HuBERT GLOBAL whitelist coverage is incomplete");
  }
  if (!checkpoint->dictionaryObjectsInert ||
      checkpoint->inertDictionaryCount != 1 ||
      checkpoint->inertOrderedMetadataCount != 1 ||
      checkpoint->pythonExecuted ||
      checkpoint->pickleCallableExecuted) {
    return SetError(
        error, "HuBERT Dictionary/callable inertness contract failed");
  }

  const WeightExpectations expected = ExpectedWeights();
  if (expected.size() != kExpectedModelTensorCount ||
      checkpoint->tensors.size() != expected.size()) {
    return SetError(
        error, "HuBERT tensor count is not the exact 214-tensor contract");
  }
  std::unordered_set<std::string> names;
  std::unordered_set<std::string> modelStorageKeys;
  uint64_t modelBytes = 0;
  for (const RVCTensorDescriptor &tensor : checkpoint->tensors) {
    const auto found = expected.find(tensor.name);
    if (found == expected.end())
      return SetError(error,
                      "unknown HuBERT weight rejected: " + tensor.name);
    if (!names.insert(tensor.name).second)
      return SetError(error,
                      "duplicate HuBERT weight rejected: " +
                          tensor.name);
    if (!modelStorageKeys.insert(tensor.storageKey).second)
      return SetError(error, "duplicate HuBERT model storage rejected");
    if (tensor.dtype != RVCTensorDType::Float16 ||
        tensor.requiresGrad || tensor.storageOffset != 0 ||
        tensor.shape != found->second.shape ||
        tensor.stride !=
            ContiguousElementStrides(found->second.shape)) {
      return SetError(
          error, "HuBERT weight shape/stride/dtype mismatch: " +
                     tensor.name);
    }
    uint64_t elements = 0;
    uint64_t bytes = 0;
    if (!ComputeElements(tensor.shape, &elements) ||
        elements != tensor.storageElementCount ||
        !CheckedMultiply(elements, 2, &bytes) ||
        !CheckedAdd(modelBytes, bytes, &modelBytes)) {
      return SetError(
          error,
          "HuBERT weight must own one exact contiguous storage: " +
              tensor.name);
    }
  }
  if (modelBytes != kExpectedModelTensorBytes)
    return SetError(error, "HuBERT model tensor byte baseline changed");

  if (checkpoint->allTensorStorages.size() !=
          kExpectedRebuiltTensorCount ||
      checkpoint->reconstructedTensorCount !=
          kExpectedRebuiltTensorCount) {
    return SetError(error,
                    "HuBERT must reconstruct exactly 222 tensors");
  }
  std::unordered_set<std::string> allStorageKeys;
  uint32_t halfStorageCount = 0;
  uint32_t floatStorageCount = 0;
  for (const RVCTensorDescriptor &tensor :
       checkpoint->allTensorStorages) {
    uint64_t elements = 0;
    if (!allStorageKeys.insert(tensor.storageKey).second ||
        tensor.requiresGrad || tensor.storageOffset != 0 ||
        !ValidateTensorBounds(tensor, error) ||
        !ComputeElements(tensor.shape, &elements) ||
        elements != tensor.storageElementCount ||
        tensor.stride != ContiguousElementStrides(tensor.shape)) {
      return SetError(
          error,
          "HuBERT reconstructed storage/shape/stride contract failed");
    }
    if (tensor.dtype == RVCTensorDType::Float16)
      ++halfStorageCount;
    else if (tensor.dtype == RVCTensorDType::Float32)
      ++floatStorageCount;
    else
      return SetError(error,
                      "HuBERT reconstructed tensor dtype rejected");
  }
  if (halfStorageCount != kExpectedModelTensorCount ||
      floatStorageCount != 8 ||
      allStorageKeys.size() != kExpectedRebuiltTensorCount) {
    return SetError(
        error, "HuBERT FP16/model and FP32/metric storage counts changed");
  }

  checkpoint->modelTensorBytes = modelBytes;
  checkpoint->tensorContractVerified = true;
  checkpoint->architectureVerified = true;
  return true;
}

uint32_t CRC32(const std::vector<uint8_t> &bytes) {
  uint32_t crc = 0xffffffffu;
  for (uint8_t byte : bytes) {
    crc ^= byte;
    for (uint32_t bit = 0; bit < 8; ++bit)
      crc = (crc >> 1) ^
            (0xedb88320u & (0u - (crc & 1u)));
  }
  return ~crc;
}

bool ValidateArchiveEntry(const ZipStoredArchive &archive,
                          const ZipEntry &entry,
                          std::vector<uint8_t> *bytes,
                          std::string *error) {
  if (entry.compression != 0 ||
      entry.compressedSize != entry.uncompressedSize ||
      !archive.Read(entry, bytes, error)) {
    return false;
  }
  if (CRC32(*bytes) != entry.crc32)
    return SetError(error,
                    "HuBERT ZIP entry CRC mismatch: " + entry.name);
  return true;
}

uint16_t ReadU16LE(const uint8_t *bytes) {
  return static_cast<uint16_t>(
      bytes[0] | (static_cast<uint16_t>(bytes[1]) << 8));
}

void WriteU16LE(uint16_t value, uint8_t *bytes) {
  bytes[0] = static_cast<uint8_t>(value);
  bytes[1] = static_cast<uint8_t>(value >> 8);
}

float HalfToFloat(uint16_t half) {
  const uint32_t sign =
      static_cast<uint32_t>(half & 0x8000u) << 16;
  uint32_t exponent = (half >> 10) & 0x1fu;
  uint32_t mantissa = half & 0x03ffu;
  uint32_t bits = sign;
  if (exponent == 0) {
    if (mantissa != 0) {
      int32_t normalizedExponent = -14;
      while ((mantissa & 0x0400u) == 0) {
        mantissa <<= 1;
        --normalizedExponent;
      }
      mantissa &= 0x03ffu;
      bits |=
          static_cast<uint32_t>(normalizedExponent + 127) << 23;
      bits |= mantissa << 13;
    }
  } else if (exponent == 0x1fu) {
    bits |= 0x7f800000u | (mantissa << 13);
  } else {
    bits |= (exponent + 112u) << 23;
    bits |= mantissa << 13;
  }
  return std::bit_cast<float>(bits);
}

uint16_t FloatToHalf(float value) {
  const uint32_t bits = std::bit_cast<uint32_t>(value);
  const uint16_t sign =
      static_cast<uint16_t>((bits >> 16) & 0x8000u);
  const uint32_t exponent = (bits >> 23) & 0xffu;
  const uint32_t mantissa = bits & 0x7fffffu;
  if (exponent == 0xffu) {
    return static_cast<uint16_t>(
        sign | 0x7c00u | (mantissa != 0 ? 0x0200u : 0u));
  }
  const int32_t halfExponent =
      static_cast<int32_t>(exponent) - 127 + 15;
  if (halfExponent >= 31)
    return static_cast<uint16_t>(sign | 0x7c00u);
  if (halfExponent <= 0) {
    if (halfExponent < -10)
      return sign;
    uint32_t normalized = mantissa | 0x800000u;
    const uint32_t shift =
        static_cast<uint32_t>(14 - halfExponent);
    uint32_t rounded = normalized >> shift;
    const uint32_t remainder =
        normalized & ((uint32_t{1} << shift) - 1);
    const uint32_t halfway = uint32_t{1} << (shift - 1);
    if (remainder > halfway ||
        (remainder == halfway && (rounded & 1u)))
      ++rounded;
    return static_cast<uint16_t>(sign | rounded);
  }
  uint32_t roundedMantissa = mantissa >> 13;
  const uint32_t remainder = mantissa & 0x1fffu;
  if (remainder > 0x1000u ||
      (remainder == 0x1000u && (roundedMantissa & 1u))) {
    ++roundedMantissa;
    if (roundedMantissa == 0x400u) {
      if (halfExponent + 1 >= 31)
        return static_cast<uint16_t>(sign | 0x7c00u);
      return static_cast<uint16_t>(
          sign | ((halfExponent + 1) << 10));
    }
  }
  return static_cast<uint16_t>(
      sign | (halfExponent << 10) | roundedMantissa);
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

spx::OpAttribute StringAttribute(std::string name,
                                 std::string value) {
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

std::vector<int64_t>
IntShape(const std::vector<uint64_t> &shape) {
  std::vector<int64_t> result;
  result.reserve(shape.size());
  for (uint64_t dimension : shape)
    result.push_back(static_cast<int64_t>(dimension));
  return result;
}

bool ResourceByteLayout(const std::vector<int64_t> &shape,
                        uint32_t elementBytes,
                        std::vector<int64_t> *byteStrides,
                        uint64_t *byteSize) {
  if (!byteStrides || !byteSize || shape.empty() ||
      elementBytes == 0) {
    return false;
  }
  uint64_t running = elementBytes;
  byteStrides->resize(shape.size());
  for (size_t index = shape.size(); index > 0; --index) {
    if (shape[index - 1] <= 0 ||
        running >
            static_cast<uint64_t>(
                std::numeric_limits<int64_t>::max())) {
      return false;
    }
    (*byteStrides)[index - 1] =
        static_cast<int64_t>(running);
    if (!CheckedMultiply(
            running, static_cast<uint64_t>(shape[index - 1]),
            &running)) {
      return false;
    }
  }
  *byteSize = running;
  return true;
}

struct ValueSpec {
  std::string name;
  std::vector<int64_t> shape;
  spx::TensorLayout layout = spx::TensorLayout::Contiguous;
  bool persistent = false;
};

class HuBERTGraphBuilder {
public:
  HuBERTGraphBuilder(const HuBERTCheckpointInfo &checkpoint,
                     const HuBERTImportOptions &options,
                     HuBERTImportPlan *plan, std::string *error)
      : m_checkpoint(checkpoint), m_options(options), m_plan(plan),
        m_error(error) {
    static constexpr uint32_t kernels[7] = {10, 3, 3, 3, 3, 2, 2};
    static constexpr uint32_t strides[7] = {5, 2, 2, 2, 2, 2, 2};
    uint32_t frames = options.inputSamples;
    for (uint32_t layer = 0; layer < 7; ++layer) {
      frames = (frames - kernels[layer]) / strides[layer] + 1u;
      m_featureFrames[layer] = frames;
    }
    m_convolutionFrames = m_featureFrames[6];
    m_tailExtendedFrames = m_convolutionFrames + 1u;
    m_doubledFrames = m_tailExtendedFrames * 2u;
    m_outputFrames = options.inputSamples / 160u;
    if (m_plan) {
      m_plan->compileRequest.graphName =
          options.variant ==
                  HuBERTOutputVariant::RVCV1Layer9Projected256
              ? "Auralis.HuBERT.RVCv1.Layer9.Projected256"
              : "Auralis.HuBERT.RVCv2.Layer12.Raw768";
      m_plan->compileRequest.graphName +=
          ".T" + std::to_string(m_outputFrames);
      m_plan->compileRequest.forceSequentialWhenNoDependencies = 0;
      m_plan->inputSamples = options.inputSamples;
      m_plan->convolutionFrames = m_convolutionFrames;
      m_plan->tailExtendedFrames = m_tailExtendedFrames;
      m_plan->doubledFrames = m_doubledFrames;
      m_plan->outputFrames = m_outputFrames;
    }
  }

  bool InitializeWeights() {
    if (!m_plan)
      return SetError(m_error,
                      "HuBERT plan destination is null");
    const WeightExpectations expected = ExpectedWeights();
    m_plan->weights.reserve(m_checkpoint.tensors.size());
    for (uint32_t index = 0; index < m_checkpoint.tensors.size();
         ++index) {
      const RVCTensorDescriptor &tensor =
          m_checkpoint.tensors[index];
      const auto specification = expected.find(tensor.name);
      if (specification == expected.end())
        return SetError(m_error,
                        "unknown HuBERT weight during planning");
      uint64_t elements = 0;
      uint64_t sourceBytes = 0;
      if (!ComputeElements(tensor.shape, &elements) ||
          !CheckedMultiply(elements, 2, &sourceBytes) ||
          !CheckedAdd(m_plan->sourceWeightBytes, sourceBytes,
                      &m_plan->sourceWeightBytes)) {
        return SetError(m_error,
                        "HuBERT weight byte accounting overflow");
      }
      const bool selected =
          m_options.variant ==
                  HuBERTOutputVariant::RVCV1Layer9Projected256
              ? specification->second.usedByV1
              : specification->second.usedByV2;
      if (selected &&
          !CheckedAdd(m_plan->selectedWeightBytes, sourceBytes,
                      &m_plan->selectedWeightBytes)) {
        return SetError(
            m_error,
            "HuBERT selected-weight byte accounting overflow");
      }

      HuBERTWeightPlan weight;
      weight.sourceTensorIndex = index;
      weight.resourceIndex =
          static_cast<uint32_t>(m_plan->resources.size());
      weight.name = tensor.name;
      weight.sourceArchiveEntry =
          m_checkpoint.archiveRoot.empty()
              ? std::string("data/") + tensor.storageKey
              : m_checkpoint.archiveRoot + "data/" +
                    tensor.storageKey;
      weight.shape = IntShape(tensor.shape);
      weight.sourceBytes = sourceBytes;
      weight.usedByV1 = specification->second.usedByV1;
      weight.usedByV2 = specification->second.usedByV2;
      weight.usedBySelectedPlan = selected;

      spx::ResourceRef resource;
      resource.bindlessIndex = weight.resourceIndex;
      resource.byteSize = sourceBytes;
      resource.semantic = "hubert.weight:" + tensor.name;
      resource.dataType = spx::TensorDataType::Float16;
      resource.layout = spx::TensorLayout::Contiguous;
      resource.shape = weight.shape;
      if (!ResourceByteLayout(resource.shape, 2,
                              &resource.byteStrides,
                              &resource.byteSize)) {
        return SetError(m_error,
                        "HuBERT weight layout is invalid");
      }
      resource.persistent = 1;
      m_weightResources.emplace(weight.name,
                                resource.bindlessIndex);
      m_plan->resources.push_back(std::move(resource));
      m_plan->weights.push_back(std::move(weight));
    }

    if (!DeclareDerivedWeight(
            "encoder.pos_conv.0.materialized_weight",
            {768, 48, 128},
            "hubert.derived:encoder.pos_conv.0.weight") ||
        !DeclareDerivedWeight("attention.scale", {1},
                              "hubert.constant:attention.scale")) {
      return false;
    }
    const uint32_t layerCount =
        m_options.variant ==
                HuBERTOutputVariant::RVCV1Layer9Projected256
            ? 9u
            : 12u;
    for (uint32_t layer = 0u; layer < layerCount; ++layer) {
      const std::string prefix =
          "encoder.layers." + std::to_string(layer) +
          ".self_attn.qkv_packed";
      if (!DeclareDerivedWeight(
              prefix + ".weight", {2304, 768},
              "hubert.packed:qkv.layer." +
                  std::to_string(layer) + ".weight") ||
          !DeclareDerivedWeight(
              prefix + ".bias", {2304},
              "hubert.packed:qkv.layer." +
                  std::to_string(layer) + ".bias")) {
        return false;
      }
    }
    return true;
  }

  bool Build() {
    if (!DeclareValue(
            {"audio.samples", {1, 1,
                               static_cast<int64_t>(m_options.inputSamples)},
             spx::TensorLayout::NCT, false})) {
      return false;
    }

    static constexpr uint32_t kernels[7] = {10, 3, 3, 3, 3, 2, 2};
    static constexpr uint32_t strides[7] = {5, 2, 2, 2, 2, 2, 2};
    std::string feature = "audio.samples";
    for (uint32_t layer = 0; layer < 7; ++layer) {
      const std::string stem =
          "feature.conv." + std::to_string(layer);
      const std::string prefix =
          "feature_extractor.conv_layers." +
          std::to_string(layer);
      const uint32_t inputChannels = layer == 0 ? 1 : 512;
      if (!Add(stem, "feature_extractor", "Conv1D", {feature},
               {prefix + ".0.weight"},
               {{stem + ".output",
                 {1, 512, static_cast<int64_t>(m_featureFrames[layer])},
                 spx::TensorLayout::NCT, false}},
               {IntegerAttribute("stride", strides[layer]),
                IntegerAttribute("padding", 0),
                IntegerAttribute("dilation", 1),
                IntegerAttribute("groups", 1),
                IntegerAttribute("kernel_size", kernels[layer]),
                IntegerAttribute("input_channels", inputChannels),
                IntegerAttribute("spx_output_channel_tile", 4),
                IntegerAttribute("spx_time_tile", 4)},
               true)) {
        return false;
      }
      feature = stem + ".output";
      if (layer == 0) {
        if (!Add(
                "feature.conv.0.group_norm", "feature_extractor",
                "GroupNorm", {feature},
                {"feature_extractor.conv_layers.0.2.weight",
                 "feature_extractor.conv_layers.0.2.bias"},
                {{"feature.conv.0.normalized",
                  {1, 512, static_cast<int64_t>(m_featureFrames[0])},
                  spx::TensorLayout::NCT, false}},
                {IntegerAttribute("groups", 512),
                 FloatAttribute("epsilon", 1.0e-5)},
                true)) {
          return false;
        }
        feature = "feature.conv.0.normalized";
      }
      if (!Add(stem + ".gelu", "feature_extractor", "GELU",
               {feature}, {},
               {{stem + ".activated",
                 {1, 512, static_cast<int64_t>(m_featureFrames[layer])},
                 spx::TensorLayout::NCT, false}},
               {StringAttribute("approximation", "none")}, true)) {
        return false;
      }
      feature = stem + ".activated";
    }
    if (!Add("feature.transpose_to_ntc", "feature_projection",
             "Transpose", {feature}, {},
             {{"feature.ntc",
               {1, static_cast<int64_t>(m_convolutionFrames), 512},
               spx::TensorLayout::NTC, false}},
             {IntegersAttribute("permutation", {0, 2, 1})}, true) ||
        !Add("feature.layer_norm", "feature_projection", "LayerNorm",
             {"feature.ntc"},
             {"layer_norm.weight", "layer_norm.bias"},
             {{"feature.normalized",
               {1, static_cast<int64_t>(m_convolutionFrames), 512},
               spx::TensorLayout::NTC, false}},
             {IntegerAttribute("axis", -1),
              FloatAttribute("epsilon", 1.0e-5)},
             true) ||
        !Add("feature.post_extract_proj", "feature_projection",
             "Linear", {"feature.normalized"},
             {"post_extract_proj.weight", "post_extract_proj.bias"},
             {{"encoder.projected",
               {1, static_cast<int64_t>(m_convolutionFrames), 768},
               spx::TensorLayout::NTC, false}},
             {}, true) ||
        !BuildPositionalEncoder()) {
      return false;
    }

    std::string hidden = "encoder.initial";
    const uint32_t layerCount =
        m_options.variant ==
                HuBERTOutputVariant::RVCV1Layer9Projected256
            ? 9
            : 12;
    for (uint32_t layer = 0; layer < layerCount; ++layer) {
      if (!BuildTransformerLayer(layer, hidden, &hidden))
        return false;
    }

    uint32_t dimensions = 768;
    if (m_options.variant ==
        HuBERTOutputVariant::RVCV1Layer9Projected256) {
      if (!Add("content.final_proj", "content_projection", "Linear",
               {hidden},
               {"final_proj.weight", "final_proj.bias"},
               {{"content.selected",
                 {1, static_cast<int64_t>(m_convolutionFrames), 256},
                 spx::TensorLayout::NTC, false}},
               {}, true)) {
        return false;
      }
      hidden = "content.selected";
      dimensions = 256;
    }
    return BuildFrameExpansion(hidden, dimensions);
  }

private:
  bool DeclareDerivedWeight(std::string name,
                            std::vector<int64_t> shape,
                            std::string semantic) {
    if (m_weightResources.contains(name))
      return SetError(m_error,
                      "duplicate HuBERT derived weight");
    spx::ResourceRef resource;
    resource.bindlessIndex =
        static_cast<uint32_t>(m_plan->resources.size());
    resource.semantic = std::move(semantic);
    resource.dataType = spx::TensorDataType::Float16;
    resource.layout = spx::TensorLayout::Contiguous;
    resource.shape = std::move(shape);
    resource.persistent = 1;
    if (!ResourceByteLayout(resource.shape, 2,
                            &resource.byteStrides,
                            &resource.byteSize)) {
      return SetError(m_error,
                      "HuBERT derived weight layout is invalid");
    }
    m_weightResources.emplace(name, resource.bindlessIndex);
    m_plan->resources.push_back(std::move(resource));
    return true;
  }

  bool BuildPositionalEncoder() {
    return Add(
               "encoder.pos.transpose_to_nct", "positional_encoder",
               "Transpose", {"encoder.projected"}, {},
               {{"encoder.pos.nct",
                 {1, 768, static_cast<int64_t>(m_convolutionFrames)},
                 spx::TensorLayout::NCT, false}},
               {IntegersAttribute("permutation", {0, 2, 1})}, true) &&
           Add("encoder.pos.conv", "positional_encoder", "Conv1D",
               {"encoder.pos.nct"},
               {"encoder.pos_conv.0.materialized_weight",
                "encoder.pos_conv.0.bias"},
               {{"encoder.pos.padded",
                 {1, 768, static_cast<int64_t>(m_tailExtendedFrames)},
                 spx::TensorLayout::NCT, false}},
               {IntegerAttribute("stride", 1),
                IntegerAttribute("padding", 64),
                IntegerAttribute("dilation", 1),
                IntegerAttribute("groups", 16),
                IntegerAttribute("kernel_size", 128),
                IntegerAttribute("spx_output_channel_tile", 4),
                IntegerAttribute("spx_time_tile", 4)},
               true) &&
           Add("encoder.pos.crop_last", "positional_encoder", "Slice",
               {"encoder.pos.padded"}, {},
               {{"encoder.pos.cropped",
                 {1, 768, static_cast<int64_t>(m_convolutionFrames)},
                 spx::TensorLayout::NCT, false}},
               {IntegerAttribute("axis", 2),
                IntegerAttribute("start", 0),
                IntegerAttribute("length", m_convolutionFrames),
                IntegerAttribute("step", 1)},
               true) &&
           Add("encoder.pos.transpose_to_ntc", "positional_encoder",
               "Transpose", {"encoder.pos.cropped"}, {},
               {{"encoder.pos.ntc",
                 {1, static_cast<int64_t>(m_convolutionFrames), 768},
                 spx::TensorLayout::NTC, false}},
               {IntegersAttribute("permutation", {0, 2, 1})}, true) &&
           Add("encoder.pos.gelu", "positional_encoder", "GELU",
               {"encoder.pos.ntc"}, {},
               {{"encoder.pos.activated",
                 {1, static_cast<int64_t>(m_convolutionFrames), 768},
                 spx::TensorLayout::NTC, false}},
               {StringAttribute("approximation", "none")}, true) &&
           Add("encoder.pos.residual", "positional_encoder", "Add",
               {"encoder.projected", "encoder.pos.activated"}, {},
               {{"encoder.pos.residual",
                 {1, static_cast<int64_t>(m_convolutionFrames), 768},
                 spx::TensorLayout::NTC, false}},
               {}, true) &&
           Add("encoder.embedding_layer_norm", "positional_encoder",
               "LayerNorm", {"encoder.pos.residual"},
               {"encoder.layer_norm.weight",
                "encoder.layer_norm.bias"},
               {{"encoder.initial",
                 {1, static_cast<int64_t>(m_convolutionFrames), 768},
                 spx::TensorLayout::NTC, false}},
               {IntegerAttribute("axis", -1),
                FloatAttribute("epsilon", 1.0e-5)},
               true);
  }

  bool BuildTransformerLayer(uint32_t layer,
                             const std::string &input,
                             std::string *output) {
    const std::string stem =
        "encoder.layer." + std::to_string(layer);
    const std::string prefix =
        "encoder.layers." + std::to_string(layer);
    if (!Add(
            stem + ".attention.qkv", stem + ".attention",
            "StackedLinear3", {input},
            {prefix + ".self_attn.q_proj.weight",
             prefix + ".self_attn.q_proj.bias",
             prefix + ".self_attn.k_proj.weight",
            prefix + ".self_attn.k_proj.bias",
             prefix + ".self_attn.v_proj.weight",
             prefix + ".self_attn.v_proj.bias",
             prefix + ".self_attn.qkv_packed.weight",
             prefix + ".self_attn.qkv_packed.bias"},
            {{stem + ".attention.q.linear",
              {1, static_cast<int64_t>(m_convolutionFrames), 768},
              spx::TensorLayout::NTC, false},
             {stem + ".attention.k.linear",
              {1, static_cast<int64_t>(m_convolutionFrames), 768},
              spx::TensorLayout::NTC, false},
             {stem + ".attention.v.linear",
              {1, static_cast<int64_t>(m_convolutionFrames), 768},
              spx::TensorLayout::NTC, false}},
            {IntegerAttribute("projection_count", 3),
             StringAttribute("projection_roles", "q,k,v")},
            true)) {
      return false;
    }
    for (std::string_view projection : {"q", "k", "v"}) {
      const std::string name =
          stem + ".attention." + std::string(projection);
      if (!Add(name + ".reshape", stem + ".attention", "Reshape",
               {name + ".linear"}, {},
               {{name + ".heads",
                 {1, static_cast<int64_t>(m_convolutionFrames), 12, 64},
                 spx::TensorLayout::Contiguous, false}},
               {IntegersAttribute(
                    "shape",
                    {1, static_cast<int64_t>(m_convolutionFrames), 12, 64})},
               true)) {
        return false;
      }
      const std::vector<int64_t> permutation =
          projection == "k" ? std::vector<int64_t>{0, 2, 3, 1}
                            : std::vector<int64_t>{0, 2, 1, 3};
      const std::vector<int64_t> shape =
          projection == "k"
              ? std::vector<int64_t>{
                    1, 12, 64,
                    static_cast<int64_t>(m_convolutionFrames)}
              : std::vector<int64_t>{
                    1, 12,
                    static_cast<int64_t>(m_convolutionFrames), 64};
      if (!Add(name + ".transpose", stem + ".attention",
               "Transpose", {name + ".heads"}, {},
               {{name + ".ready", shape,
                 spx::TensorLayout::Contiguous, false}},
               {IntegersAttribute("permutation", permutation)}, true)) {
        return false;
      }
    }
    if (!Add(
            stem + ".attention.q.scale", stem + ".attention", "Mul",
            {stem + ".attention.q.ready"}, {"attention.scale"},
            {{stem + ".attention.q.scaled",
              {1, 12, static_cast<int64_t>(m_convolutionFrames), 64},
              spx::TensorLayout::Contiguous, false}},
            {}, true) ||
        !Add(stem + ".attention.scores", stem + ".attention",
             "MatMul",
             {stem + ".attention.q.scaled",
              stem + ".attention.k.ready"},
             {},
             {{stem + ".attention.scores",
               {1, 12, static_cast<int64_t>(m_convolutionFrames),
                static_cast<int64_t>(m_convolutionFrames)},
               spx::TensorLayout::Contiguous, false}},
             {}, true) ||
        !Add(stem + ".attention.softmax", stem + ".attention",
             "Softmax", {stem + ".attention.scores"}, {},
             {{stem + ".attention.probabilities",
               {1, 12, static_cast<int64_t>(m_convolutionFrames),
                static_cast<int64_t>(m_convolutionFrames)},
               spx::TensorLayout::Contiguous, false}},
             {IntegerAttribute("axis", -1)}, true) ||
        !Add(stem + ".attention.context", stem + ".attention",
             "MatMul",
             {stem + ".attention.probabilities",
              stem + ".attention.v.ready"},
             {},
             {{stem + ".attention.context",
               {1, 12, static_cast<int64_t>(m_convolutionFrames), 64},
               spx::TensorLayout::Contiguous, false}},
             {}, true) ||
        !Add(stem + ".attention.context.transpose",
             stem + ".attention", "Transpose",
             {stem + ".attention.context"}, {},
             {{stem + ".attention.context.ntc_heads",
               {1, static_cast<int64_t>(m_convolutionFrames), 12, 64},
               spx::TensorLayout::Contiguous, false}},
             {IntegersAttribute("permutation", {0, 2, 1, 3})},
             true) ||
        !Add(stem + ".attention.context.reshape",
             stem + ".attention", "Reshape",
             {stem + ".attention.context.ntc_heads"}, {},
             {{stem + ".attention.context.ntc",
               {1, static_cast<int64_t>(m_convolutionFrames), 768},
               spx::TensorLayout::NTC, false}},
             {IntegersAttribute(
                  "shape",
                  {1, static_cast<int64_t>(m_convolutionFrames), 768})},
             true) ||
        !Add(stem + ".attention.out_proj", stem + ".attention",
             "Linear", {stem + ".attention.context.ntc"},
             {prefix + ".self_attn.out_proj.weight",
              prefix + ".self_attn.out_proj.bias"},
             {{stem + ".attention.projected",
               {1, static_cast<int64_t>(m_convolutionFrames), 768},
               spx::TensorLayout::NTC, false}},
             {}, true) ||
        !Add(stem + ".attention.residual", stem, "Add",
             {input, stem + ".attention.projected"}, {},
             {{stem + ".attention.residual",
               {1, static_cast<int64_t>(m_convolutionFrames), 768},
               spx::TensorLayout::NTC, false}},
             {}, true) ||
        !Add(stem + ".attention.post_norm", stem, "LayerNorm",
             {stem + ".attention.residual"},
             {prefix + ".self_attn_layer_norm.weight",
              prefix + ".self_attn_layer_norm.bias"},
             {{stem + ".attention.normalized",
               {1, static_cast<int64_t>(m_convolutionFrames), 768},
               spx::TensorLayout::NTC, false}},
             {IntegerAttribute("axis", -1),
              FloatAttribute("epsilon", 1.0e-5)},
             true) ||
        !Add(stem + ".ffn.fc1", stem + ".ffn", "Linear",
             {stem + ".attention.normalized"},
             {prefix + ".fc1.weight", prefix + ".fc1.bias"},
             {{stem + ".ffn.expanded",
               {1, static_cast<int64_t>(m_convolutionFrames), 3072},
               spx::TensorLayout::NTC, false}},
             {}, true) ||
        !Add(stem + ".ffn.gelu", stem + ".ffn", "GELU",
             {stem + ".ffn.expanded"}, {},
             {{stem + ".ffn.activated",
               {1, static_cast<int64_t>(m_convolutionFrames), 3072},
               spx::TensorLayout::NTC, false}},
             {StringAttribute("approximation", "none")}, true) ||
        !Add(stem + ".ffn.fc2", stem + ".ffn", "Linear",
             {stem + ".ffn.activated"},
             {prefix + ".fc2.weight", prefix + ".fc2.bias"},
             {{stem + ".ffn.projected",
               {1, static_cast<int64_t>(m_convolutionFrames), 768},
               spx::TensorLayout::NTC, false}},
             {}, true) ||
        !Add(stem + ".ffn.residual", stem, "Add",
             {stem + ".attention.normalized",
              stem + ".ffn.projected"},
             {},
             {{stem + ".ffn.residual",
               {1, static_cast<int64_t>(m_convolutionFrames), 768},
               spx::TensorLayout::NTC, false}},
             {}, true) ||
        !Add(stem + ".ffn.post_norm", stem, "LayerNorm",
             {stem + ".ffn.residual"},
             {prefix + ".final_layer_norm.weight",
              prefix + ".final_layer_norm.bias"},
             {{stem + ".output",
               {1, static_cast<int64_t>(m_convolutionFrames), 768},
               spx::TensorLayout::NTC, false}},
             {IntegerAttribute("axis", -1),
              FloatAttribute("epsilon", 1.0e-5)},
             true)) {
      return false;
    }
    *output = stem + ".output";
    return true;
  }

  bool BuildFrameExpansion(const std::string &input,
                           uint32_t dimensions) {
    const int64_t channels = static_cast<int64_t>(dimensions);
    return Add(
               "content.transpose_to_nct", "content_frame_expansion",
               "Transpose", {input}, {},
               {{"content.nct",
                 {1, channels, static_cast<int64_t>(m_convolutionFrames)},
                 spx::TensorLayout::NCT, false}},
               {IntegersAttribute("permutation", {0, 2, 1})}, true) &&
           Add("content.tail", "content_frame_expansion", "Slice",
               {"content.nct"}, {},
               {{"content.tail", {1, channels, 1},
                 spx::TensorLayout::NCT, false}},
               {IntegerAttribute("axis", 2),
                IntegerAttribute("start", m_convolutionFrames - 1u),
                IntegerAttribute("length", 1),
                IntegerAttribute("step", 1)},
               true) &&
           Add("content.append_tail", "content_frame_expansion",
               "Concat", {"content.nct", "content.tail"}, {},
               {{"content.extended",
                 {1, channels, static_cast<int64_t>(m_tailExtendedFrames)},
                 spx::TensorLayout::NCT, false}},
               {IntegerAttribute("axis", 2)}, true) &&
           Add("content.upsample_2x", "content_frame_expansion",
               "Interpolate1DNearest", {"content.extended"}, {},
               {{"content.doubled",
                 {1, channels, static_cast<int64_t>(m_doubledFrames)},
                 spx::TensorLayout::NCT, false}},
               {StringAttribute("mode", "nearest"),
                IntegerAttribute("size", m_doubledFrames),
                FloatAttribute("scale_factor", 2.0),
                IntegerAttribute("antialias", 0)},
               true) &&
           Add("content.crop_259", "content_frame_expansion", "Slice",
               {"content.doubled"}, {},
               {{"content.cropped",
                 {1, channels, static_cast<int64_t>(m_outputFrames)},
                 spx::TensorLayout::NCT, false}},
               {IntegerAttribute("axis", 2),
                IntegerAttribute("start", 0),
                IntegerAttribute("length", m_outputFrames),
                IntegerAttribute("step", 1)},
               true) &&
           Add("content.transpose_to_ntc", "content_frame_expansion",
               "Transpose", {"content.cropped"}, {},
               {{"content.output",
                 {1, static_cast<int64_t>(m_outputFrames), channels},
                 spx::TensorLayout::NTC, false}},
               {IntegersAttribute("permutation", {0, 2, 1})}, true);
  }

  bool DeclareValue(ValueSpec specification) {
    if (specification.name.empty() || specification.shape.empty() ||
        m_valueResources.contains(specification.name)) {
      return SetError(m_error,
                      "invalid or duplicate HuBERT graph value");
    }
    spx::ResourceRef resource;
    resource.bindlessIndex =
        static_cast<uint32_t>(m_plan->resources.size());
    resource.semantic =
        "hubert.activation:" + specification.name;
    resource.dataType = spx::TensorDataType::Float16;
    resource.layout = specification.layout;
    resource.shape = std::move(specification.shape);
    resource.persistent = specification.persistent ? 1u : 0u;
    if (!ResourceByteLayout(resource.shape, 2,
                            &resource.byteStrides,
                            &resource.byteSize) ||
        !CheckedAdd(m_plan->maximumActivationBytes,
                    resource.byteSize,
                    &m_plan->maximumActivationBytes)) {
      return SetError(
          m_error, "HuBERT activation byte accounting overflow");
    }
    m_valueResources.emplace(specification.name,
                             resource.bindlessIndex);
    m_plan->resources.push_back(std::move(resource));
    return true;
  }

  const spx::ResourceRef *Value(std::string_view name) const {
    const auto found =
        m_valueResources.find(std::string(name));
    return found == m_valueResources.end()
               ? nullptr
               : &m_plan->resources[found->second];
  }

  const spx::ResourceRef *Weight(std::string_view name) const {
    const auto found =
        m_weightResources.find(std::string(name));
    return found == m_weightResources.end()
               ? nullptr
               : &m_plan->resources[found->second];
  }

  bool Add(std::string name, std::string fusionGroup,
           std::string family,
           const std::vector<std::string> &inputs,
           const std::vector<std::string> &weights,
           const std::vector<ValueSpec> &outputs,
           std::vector<spx::OpAttribute> attributes, bool directSPX,
           std::string blocker = {}) {
    if (outputs.empty())
      return SetError(m_error, "HuBERT task has no output");
    spx::CompileTask task;
    task.name = name;
    task.taskClass = spx::TaskClass::AudioInference;
    task.preferredPrecision = spx::PrecisionFormat::FP16;
    task.preferredBackend = spx::QuantBackendKind::SpxNative;
    task.fallbackBackend =
        spx::QuantBackendKind::MPSGraphBaseline;
    task.opFamily = family;
    task.fusionGroup = std::move(fusionGroup);
    task.frameBudgetMs = 35.0f;
    task.latencyClass = 3;
    task.allowSPXDispatch = directSPX ? 1u : 0u;
    task.allowGraphCapture = 1;
    task.allowImplicitSequentialDependency = 0;
    task.attributes = std::move(attributes);
    if (family == "Conv1D" &&
        std::none_of(task.attributes.begin(), task.attributes.end(),
                     [](const spx::OpAttribute &attribute) {
                       return attribute.name == "layout";
                     })) {
      task.attributes.push_back(StringAttribute("layout", "NCT"));
    }
    if ((family == "Linear" || family == "StackedLinear3") &&
        std::none_of(task.attributes.begin(), task.attributes.end(),
                     [](const spx::OpAttribute &attribute) {
                       return attribute.name == "weight_layout_out_in";
                     })) {
      task.attributes.push_back(IntegerAttribute("weight_layout_out_in", 1));
    }
    task.attributes.push_back(IntegerAttribute(
        "fixed_input_samples", m_options.inputSamples));
    task.attributes.push_back(IntegerAttribute(
        "fixed_feature_frames", m_convolutionFrames));
    task.analysisHints.structure =
        spx::AlgorithmStructure::StreamingPipeline;
    task.analysisHints.batchable = 1;
    task.analysisHints.reentrant = 1;
    task.analysisHints.stateful = 0;
    task.analysisHints.maxBatchSize = 4;
    // The fixed HuBERT DAG has a peak ready-wave width of three. Whole-plan
    // admission sums same-key work inside a wave, so capacity six admits up
    // to two independent realtime jobs while still bounding the shared lane.
    task.analysisHints.maxConcurrency = 6;
    task.analysisHints.modelKey = "auralis.hubert_base";
    task.analysisHints.weightVersion =
        "hubert_base.fp16.protocol2";
    task.analysisHints.homogeneousBatchKey =
        "hubert." + family;
    task.analysisHints.concurrencyKey =
        "auralis.audio.contentvec";
    task.timingHints.serviceClass = spx::ServiceClass::Deadline;
    // 35 ms is the stage optimization target, not an executable quality
    // branch. Until Auralis owns a separately prepared lower-quality HuBERT
    // graph, DegradeQuality would make qualified timing feedback reject every
    // later block without a graph to run. RunLate keeps BasicX feedback,
    // deadline-risk scheduling and concurrency throttling active while the
    // realtime pipeline applies the product-level 130 ms recovery policy.
    task.timingHints.deadlineAction =
        spx::DeadlineAction::RunLate;
    task.timingHints.periodMs = 20.0f;
    task.timingHints.deadlineMs = 35.0f;
    task.timingHints.maxQueueDelayMs = 2.0f;
    task.timingHints.maxJitterMs = 2.0f;
    task.timingHints.priority = 100;
    task.timingHints.maxInFlight = 2;

    std::set<uint32_t> dependencies;
    for (const std::string &input : inputs) {
      const spx::ResourceRef *resource = Value(input);
      if (!resource)
        return SetError(
            m_error, "HuBERT task input has no producer: " + input);
      task.inputs.push_back(*resource);
      const auto producer = m_producers.find(input);
      if (producer != m_producers.end())
        dependencies.insert(producer->second);
      task.analysisHints.workingSetBytes += resource->byteSize;
    }
    for (const std::string &weight : weights) {
      const spx::ResourceRef *resource = Weight(weight);
      if (!resource)
        return SetError(
            m_error, "HuBERT task weight is missing: " + weight);
      task.inputs.push_back(*resource);
      task.analysisHints.persistentBytes += resource->byteSize;
    }
    const uint32_t taskIndex =
        static_cast<uint32_t>(
            m_plan->compileRequest.tasks.size());
    for (const ValueSpec &output : outputs) {
      if (!DeclareValue(output))
        return false;
      const spx::ResourceRef *resource = Value(output.name);
      task.outputs.push_back(*resource);
      task.analysisHints.workingSetBytes += resource->byteSize;
      m_producers.emplace(output.name, taskIndex);
    }
    task.dependencies.assign(dependencies.begin(),
                             dependencies.end());
    task.estimatedOps =
        std::max<uint64_t>(1,
                           task.analysisHints.workingSetBytes / 2);

    HuBERTOperatorPlan operation;
    operation.taskIndex = taskIndex;
    operation.name = name;
    operation.spxFamily = family;
    operation.directSPX = directSPX;
    operation.blocker = std::move(blocker);
    if (directSPX) {
      ++m_plan->directSPXTaskCount;
    } else {
      ++m_plan->backendBlockedTaskCount;
      m_plan->blockers.push_back(operation.name + ": " +
                                 operation.blocker);
    }
    m_plan->operators.push_back(std::move(operation));
    m_plan->compileRequest.tasks.push_back(std::move(task));
    return true;
  }

  const HuBERTCheckpointInfo &m_checkpoint;
  const HuBERTImportOptions &m_options;
  HuBERTImportPlan *m_plan = nullptr;
  std::string *m_error = nullptr;
  uint32_t m_featureFrames[7]{};
  uint32_t m_convolutionFrames = 0;
  uint32_t m_tailExtendedFrames = 0;
  uint32_t m_doubledFrames = 0;
  uint32_t m_outputFrames = 0;
  std::unordered_map<std::string, uint32_t> m_weightResources;
  std::unordered_map<std::string, uint32_t> m_valueResources;
  std::unordered_map<std::string, uint32_t> m_producers;
};

const RVCTensorDescriptor *
FindTensor(const HuBERTCheckpointInfo &checkpoint,
           std::string_view name) {
  const auto found = std::find_if(
      checkpoint.tensors.begin(), checkpoint.tensors.end(),
      [&](const RVCTensorDescriptor &tensor) {
        return tensor.name == name;
      });
  return found == checkpoint.tensors.end() ? nullptr : &*found;
}

const ZipEntry *FindExactEntry(const ZipStoredArchive &archive,
                               std::string_view name) {
  const auto found = std::find_if(
      archive.Entries().begin(), archive.Entries().end(),
      [&](const ZipEntry &entry) { return entry.name == name; });
  return found == archive.Entries().end() ? nullptr : &*found;
}

bool MaterializePositionalWeight(
    const std::filesystem::path &checkpointPath,
    const HuBERTCheckpointInfo &checkpoint,
    HuBERTImportPlan *plan, std::string *error) {
  if (!plan || !plan->graphCompiled ||
      !plan->schedulerPlanBuilt) {
    return SetError(
        error,
        "HuBERT positional weight requires a compiled fixed plan");
  }
  const RVCTensorDescriptor *g =
      FindTensor(checkpoint, "encoder.pos_conv.0.weight_g");
  const RVCTensorDescriptor *v =
      FindTensor(checkpoint, "encoder.pos_conv.0.weight_v");
  if (!g || !v || g->dtype != RVCTensorDType::Float16 ||
      v->dtype != RVCTensorDType::Float16 ||
      g->shape != std::vector<uint64_t>({1, 1, 128}) ||
      v->shape != std::vector<uint64_t>({768, 48, 128}) ||
      g->storageOffset != 0 || v->storageOffset != 0) {
    return SetError(
        error, "HuBERT positional weight_norm source is invalid");
  }

  ZipStoredArchive archive;
  if (!archive.Open(checkpointPath, error))
    return false;
  const std::string gName =
      checkpoint.archiveRoot + "data/" + g->storageKey;
  const std::string vName =
      checkpoint.archiveRoot + "data/" + v->storageKey;
  const ZipEntry *gEntry = FindExactEntry(archive, gName);
  const ZipEntry *vEntry = FindExactEntry(archive, vName);
  if (!gEntry || !vEntry)
    return SetError(
        error, "HuBERT positional weight_norm storage is missing");
  std::vector<uint8_t> gBytes;
  std::vector<uint8_t> vBytes;
  if (!ValidateArchiveEntry(archive, *gEntry, &gBytes, error) ||
      !ValidateArchiveEntry(archive, *vEntry, &vBytes, error) ||
      gBytes.size() != 128u * 2u ||
      vBytes.size() != 768u * 48u * 128u * 2u) {
    return SetError(
        error,
        "HuBERT positional weight_norm storage size/CRC mismatch");
  }

  plan->positionalWeightFP16.resize(vBytes.size());
  constexpr size_t outputChannels = 768;
  constexpr size_t inputChannelsPerGroup = 48;
  constexpr size_t kernelSize = 128;
  for (size_t kernel = 0; kernel < kernelSize; ++kernel) {
    const float scale =
        HalfToFloat(ReadU16LE(gBytes.data() + kernel * 2));
    if (!std::isfinite(scale))
      return SetError(
          error, "non-finite HuBERT positional weight_g rejected");
    double sumSquares = 0.0;
    for (size_t output = 0; output < outputChannels; ++output) {
      for (size_t input = 0; input < inputChannelsPerGroup;
           ++input) {
        const size_t index =
            (output * inputChannelsPerGroup + input) * kernelSize +
            kernel;
        const float value =
            HalfToFloat(ReadU16LE(vBytes.data() + index * 2));
        if (!std::isfinite(value))
          return SetError(
              error,
              "non-finite HuBERT positional weight_v rejected");
        sumSquares +=
            static_cast<double>(value) * static_cast<double>(value);
      }
    }
    const double norm = std::sqrt(sumSquares);
    if (!std::isfinite(norm) || norm <= 1.0e-12)
      return SetError(
          error, "degenerate HuBERT positional weight_v norm rejected");
    const float multiplier =
        static_cast<float>(static_cast<double>(scale) / norm);
    for (size_t output = 0; output < outputChannels; ++output) {
      for (size_t input = 0; input < inputChannelsPerGroup;
           ++input) {
        const size_t index =
            (output * inputChannelsPerGroup + input) * kernelSize +
            kernel;
        const float value =
            HalfToFloat(ReadU16LE(vBytes.data() + index * 2));
        const float materialized = value * multiplier;
        if (!std::isfinite(materialized) ||
            std::abs(materialized) > 65504.0f) {
          return SetError(
              error,
              "HuBERT positional materialization overflow rejected");
        }
        WriteU16LE(
            FloatToHalf(materialized),
            plan->positionalWeightFP16.data() + index * 2);
      }
    }
  }
  plan->positionalWeightCRC32 =
      CRC32(plan->positionalWeightFP16);
  plan->positionalWeightMaterialized = true;
  plan->attentionScaleFP16.resize(2);
  WriteU16LE(FloatToHalf(0.125f),
             plan->attentionScaleFP16.data());
  return true;
}

} // namespace

bool HuBERTModelImporter::InspectPicklePayload(
    const std::vector<uint8_t> &pickle, HuBERTCheckpointInfo *info,
    std::string *error) const {
  try {
    if (!info)
      return SetError(error,
                      "HuBERT checkpoint destination is null");
    *info = {};
    if (!RestrictedHuBERTPickleVM(pickle, info, error).Run()) {
      *info = {};
      return false;
    }
    if (!ValidateCheckpointContract(info, error)) {
      *info = {};
      return false;
    }
    return true;
  } catch (const std::bad_alloc &) {
    if (info)
      *info = {};
    return SetBoundaryError(
        error,
        "HuBERT pickle rejected: bounded allocation could not be "
        "satisfied");
  } catch (const std::exception &) {
    if (info)
      *info = {};
    return SetBoundaryError(
        error, "HuBERT pickle rejected after a parser exception");
  } catch (...) {
    if (info)
      *info = {};
    return SetBoundaryError(
        error,
        "HuBERT pickle rejected after an unknown exception");
  }
}

bool HuBERTModelImporter::InspectCheckpoint(
    const std::filesystem::path &checkpoint,
    HuBERTCheckpointInfo *info, std::string *error) const {
  try {
    if (!info)
      return SetError(error,
                      "HuBERT checkpoint destination is null");
    *info = {};
    if (checkpoint.extension() != ".pt")
      return SetError(
          error, "only the standard HuBERT .pt checkpoint is accepted");
    std::error_code fileError;
    const uint64_t fileBytes =
        std::filesystem::file_size(checkpoint, fileError);
    if (fileError || fileBytes == 0 ||
        fileBytes > kMaximumCheckpointBytes) {
      return SetError(error, "HuBERT checkpoint size is invalid");
    }

    ZipStoredArchive archive;
    if (!archive.Open(checkpoint, error))
      return false;
    if (archive.Entries().size() != kExpectedArchiveEntryCount) {
      return SetError(
          error, "HuBERT ZIP must contain exactly 224 entries");
    }

    const ZipEntry *pickleEntry = nullptr;
    std::unordered_set<std::string> entryNames;
    std::unordered_set<uint64_t> localOffsets;
    for (const ZipEntry &entry : archive.Entries()) {
      if (!entryNames.insert(entry.name).second ||
          !localOffsets.insert(entry.localHeaderOffset).second) {
        return SetError(
            error,
            "duplicate HuBERT ZIP name/local offset rejected");
      }
      if (entry.compression != 0 ||
          entry.compressedSize != entry.uncompressedSize) {
        return SetError(
            error, "HuBERT requires a fully stored ZIP checkpoint");
      }
      constexpr std::string_view suffix = "/data.pkl";
      if (entry.name.ends_with(suffix)) {
        if (pickleEntry)
          return SetError(
              error, "multiple HuBERT data.pkl entries rejected");
        pickleEntry = &entry;
      }
    }
    if (!pickleEntry || pickleEntry->uncompressedSize == 0 ||
        pickleEntry->uncompressedSize > kMaximumPickleBytes) {
      return SetError(
          error, "bounded HuBERT data.pkl entry is missing");
    }
    const std::string archiveRoot = pickleEntry->name.substr(
        0, pickleEntry->name.size() - std::string_view("data.pkl").size());
    if (archiveRoot.empty() || archiveRoot.front() == '/' ||
        archiveRoot.find("..") != std::string::npos ||
        archiveRoot.back() != '/') {
      return SetError(error, "unsafe HuBERT archive root rejected");
    }

    std::unordered_map<std::string, const ZipEntry *> storages;
    const std::string storagePrefix = archiveRoot + "data/";
    const std::set<std::string> metadataEntries = {
        archiveRoot + "data.pkl", archiveRoot + "version"};
    uint64_t storageBytes = 0;
    for (const ZipEntry &entry : archive.Entries()) {
      if (entry.name.starts_with(storagePrefix)) {
        const std::string key =
            entry.name.substr(storagePrefix.size());
        if (!SafeStorageKey(key) ||
            key.find('/') != std::string::npos ||
            !storages.emplace(key, &entry).second ||
            !CheckedAdd(storageBytes, entry.uncompressedSize,
                        &storageBytes)) {
          return SetError(
              error, "unsafe or duplicate HuBERT storage rejected");
        }
      } else if (!metadataEntries.contains(entry.name)) {
        return SetError(
            error,
            "unknown HuBERT ZIP entry rejected: " + entry.name);
      }
    }
    if (storages.size() != kExpectedRebuiltTensorCount ||
        storageBytes != kExpectedArchiveStorageBytes) {
      return SetError(
          error,
          "HuBERT ZIP storage count/byte baseline changed");
    }

    std::vector<uint8_t> pickle;
    if (!ValidateArchiveEntry(archive, *pickleEntry, &pickle, error))
      return false;
    HuBERTCheckpointInfo decoded;
    if (!InspectPicklePayload(pickle, &decoded, error))
      return false;

    std::unordered_set<std::string> declaredStorages;
    for (const RVCTensorDescriptor &tensor :
         decoded.allTensorStorages) {
      const auto storage = storages.find(tensor.storageKey);
      uint64_t expectedBytes = 0;
      if (storage == storages.end() ||
          !declaredStorages.insert(tensor.storageKey).second ||
          !CheckedMultiply(tensor.storageElementCount,
                           TensorByteWidth(tensor.dtype),
                           &expectedBytes) ||
          storage->second->uncompressedSize != expectedBytes) {
        return SetError(
            error,
            "HuBERT tensor storage contract mismatch: " +
                tensor.storageKey);
      }
    }
    if (declaredStorages.size() != storages.size())
      return SetError(
          error, "unreferenced HuBERT tensor storage rejected");

    for (const ZipEntry &entry : archive.Entries()) {
      if (&entry == pickleEntry)
        continue;
      std::vector<uint8_t> bytes;
      if (!ValidateArchiveEntry(archive, entry, &bytes, error))
        return false;
      if (entry.name == archiveRoot + "version" &&
          (bytes.empty() || bytes.size() > 16 ||
           !std::all_of(
               bytes.begin(), bytes.end(), [](unsigned char byte) {
                 return (byte >= '0' && byte <= '9') ||
                        byte == '\n';
               }))) {
        return SetError(
            error, "HuBERT ZIP version entry is invalid");
      }
    }

    decoded.archiveValidated = true;
    decoded.tensorStorageValidated = true;
    decoded.sourceFileBytes = fileBytes;
    decoded.archiveEntryCount =
        static_cast<uint32_t>(archive.Entries().size());
    decoded.archiveStorageCount =
        static_cast<uint32_t>(storages.size());
    decoded.archiveStorageBytes = storageBytes;
    decoded.archiveRoot = archiveRoot;
    *info = std::move(decoded);
    return true;
  } catch (const std::bad_alloc &) {
    if (info)
      *info = {};
    return SetBoundaryError(
        error,
        "HuBERT checkpoint rejected: bounded allocation could not be "
        "satisfied");
  } catch (const std::exception &) {
    if (info)
      *info = {};
    return SetBoundaryError(
        error, "HuBERT checkpoint rejected after an importer exception");
  } catch (...) {
    if (info)
      *info = {};
    return SetBoundaryError(
        error,
        "HuBERT checkpoint rejected after an unknown exception");
  }
}

bool HuBERTModelPlanner::Build(
    const HuBERTCheckpointInfo &checkpoint,
    const HuBERTImportOptions &options, HuBERTImportPlan *plan,
    std::string *error) const {
  try {
    if (!plan)
      return SetError(error,
                      "HuBERT import-plan destination is null");
    *plan = {};
    if (options.variant !=
            HuBERTOutputVariant::RVCV1Layer9Projected256 &&
        options.variant !=
            HuBERTOutputVariant::RVCV2Layer12Raw768) {
      return SetError(error,
                      "unknown HuBERT output variant rejected");
    }
    if (options.inputSamples < 9u * 160u ||
        options.inputSamples > 4096u * 160u ||
        options.inputSamples % 160u != 0u) {
      return SetError(
          error,
          "HuBERT fixed input must be 9..4096 100 Hz frames");
    }
    HuBERTCheckpointInfo validated = checkpoint;
    if (!ValidateCheckpointContract(&validated, error))
      return false;

    plan->archiveValidated = checkpoint.archiveValidated;
    plan->restrictedPickleValidated =
        checkpoint.restrictedPickleValidated;
    plan->tensorContractVerified =
        validated.tensorContractVerified;
    plan->architectureVerified = validated.architectureVerified;
    plan->dictionaryObjectsInert =
        checkpoint.dictionaryObjectsInert;
    plan->pythonExecuted = false;
    plan->pickleCallableExecuted = false;
    plan->variant = options.variant;
    plan->encoderLayerCount =
        options.variant ==
                HuBERTOutputVariant::RVCV1Layer9Projected256
            ? 9
            : 12;
    plan->outputDimensions =
        options.variant ==
                HuBERTOutputVariant::RVCV1Layer9Projected256
            ? 256
            : 768;

    HuBERTGraphBuilder builder(validated, options, plan, error);
    if (!builder.InitializeWeights() || !builder.Build())
      return false;
    const size_t expectedTasks =
        options.variant ==
                HuBERTOutputVariant::RVCV1Layer9Projected256
            ? 221u
            : 283u;
    if (plan->weights.size() != kExpectedModelTensorCount ||
        plan->compileRequest.tasks.size() != expectedTasks ||
        plan->operators.size() != expectedTasks ||
        plan->directSPXTaskCount != expectedTasks ||
        plan->backendBlockedTaskCount != 0) {
      return SetError(error,
                      "HuBERT graph-plan accounting mismatch");
    }
    plan->graphPlanned = true;
    plan->operatorCoverageComplete = true;
    plan->graph =
        spx::Compiler{}.Compile(plan->compileRequest);
    if (plan->graph.ops.size() !=
        plan->compileRequest.tasks.size()) {
      return SetError(
          error, "BasicX rejected the HuBERT CompileRequest");
    }
    plan->graphCompiled = true;

    uint64_t maximumWorkingSet = 0;
    if (!CheckedAdd(plan->maximumActivationBytes,
                    plan->sourceWeightBytes,
                    &maximumWorkingSet)) {
      return SetError(
          error, "HuBERT scheduler working-set accounting overflow");
    }
    spx::ScheduleRequest scheduleRequest;
    scheduleRequest.graph = plan->graph;
    scheduleRequest.frameBudgetMs = 35.0f;
    scheduleRequest.maxWorkingSetBytes = maximumWorkingSet;
    scheduleRequest.preferGraphCapture = 1;
    plan->schedule =
        spx::Scheduler{}.BuildPlan(scheduleRequest);
    if (plan->schedule.valid == 0 ||
        plan->schedule.nodes.size() != plan->graph.ops.size() ||
        plan->schedule.topologicalOrder.size() !=
            plan->graph.ops.size()) {
      return SetError(
          error,
          "BasicX scheduler rejected the HuBERT graph: " +
              plan->schedule.diagnosticSummary);
    }
    plan->schedulerPlanBuilt = true;
    plan->blockers.push_back(
        "checkpoint FP16 storages are verified source descriptors but "
        "are not yet bound/uploaded to BasicX execution resources");
    plan->blockers.push_back(
        "backend Prepare/dispatch is intentionally outside safe import "
        "and planning; executionReady remains false");
    plan->backendPrepareAttempted = false;
    plan->backendPrepared = false;
    plan->executionReady = false;
    return true;
  } catch (const std::bad_alloc &) {
    if (plan)
      *plan = {};
    return SetBoundaryError(
        error,
        "HuBERT plan rejected: bounded allocation could not be "
        "satisfied");
  } catch (const std::exception &) {
    if (plan)
      *plan = {};
    return SetBoundaryError(
        error, "HuBERT plan rejected after a planner exception");
  } catch (...) {
    if (plan)
      *plan = {};
    return SetBoundaryError(
        error, "HuBERT plan rejected after an unknown exception");
  }
}

bool HuBERTModelImporter::Import(
    const std::filesystem::path &checkpoint,
    const HuBERTImportOptions &options, HuBERTImportPlan *plan,
    std::string *error) const {
  try {
    if (!plan)
      return SetError(error,
                      "HuBERT import-plan destination is null");
    *plan = {};
    HuBERTCheckpointInfo checkpointInfo;
    if (!InspectCheckpoint(checkpoint, &checkpointInfo, error))
      return false;
    HuBERTModelPlanner planner;
    if (!planner.Build(checkpointInfo, options, plan, error))
      return false;
    if (!MaterializePositionalWeight(checkpoint, checkpointInfo, plan,
                                     error)) {
      *plan = {};
      return false;
    }
    // Import owns only the positional and scale constants. Package preparation
    // creates packed QKV copies from the already verified immutable storage
    // slices; safe import still never uploads weights or calls backend Prepare.
    plan->executionReady = false;
    return true;
  } catch (const std::bad_alloc &) {
    if (plan)
      *plan = {};
    return SetBoundaryError(
        error,
        "HuBERT import rejected: bounded allocation could not be "
        "satisfied");
  } catch (const std::exception &) {
    if (plan)
      *plan = {};
    return SetBoundaryError(
        error, "HuBERT import rejected after an importer exception");
  } catch (...) {
    if (plan)
      *plan = {};
    return SetBoundaryError(
        error, "HuBERT import rejected after an unknown exception");
  }
}

} // namespace auralis
