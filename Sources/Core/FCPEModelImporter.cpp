#include "FCPEModelImporter.h"

#include "ZipStoredArchive.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <exception>
#include <fstream>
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

constexpr size_t kMaxPickleBytes = 4u * 1024u * 1024u;
constexpr uint64_t kMaxCheckpointBytes = 512ull * 1024ull * 1024ull;
constexpr size_t kMaxStackDepth = 1u << 20;
constexpr uint32_t kMaxMemoIndex = 1u << 20;
constexpr size_t kMaxContainerItems = 1u << 20;
constexpr size_t kMaxTensorRank = 8;
constexpr uint64_t kMaxTensorElements = 1ull << 32;
constexpr uint32_t kExpectedTensorCount = 73;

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
      // The public import boundary must remain non-throwing even when the
      // diagnostic allocation itself cannot be satisfied.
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
  const uint32_t bits = U32(bytes);
  return std::bit_cast<int32_t>(bits);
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
         std::all_of(location.begin() + static_cast<ptrdiff_t>(prefix.size()),
                     location.end(), [](unsigned char character) {
                       return character >= '0' && character <= '9';
                     });
}

bool ComputeElements(const std::vector<uint64_t> &shape, uint64_t *elements) {
  if (!elements || shape.size() > kMaxTensorRank)
    return false;
  uint64_t result = 1;
  for (uint64_t dimension : shape) {
    if (dimension == 0 ||
        !CheckedMultiply(result, dimension, &result) ||
        result > kMaxTensorElements) {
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
      tensor.shape.size() > kMaxTensorRank) {
    return SetError(error, "FCPE tensor shape/stride rank mismatch");
  }
  uint64_t elements = 0;
  if (!ComputeElements(tensor.shape, &elements)) {
    return SetError(error, "FCPE tensor shape exceeds the safety limit");
  }
  if (tensor.storageOffset > tensor.storageElementCount) {
    return SetError(error, "FCPE tensor storage offset is out of bounds");
  }
  uint64_t maximumIndex = tensor.storageOffset;
  for (size_t index = 0; index < tensor.shape.size(); ++index) {
    uint64_t extent = 0;
    if (!CheckedMultiply(tensor.shape[index] - 1, tensor.stride[index],
                         &extent) ||
        !CheckedAdd(maximumIndex, extent, &maximumIndex)) {
      return SetError(error, "FCPE tensor stride calculation overflow");
    }
  }
  if (elements != 0 && maximumIndex >= tensor.storageElementCount) {
    return SetError(error, "FCPE tensor descriptor exceeds its storage");
  }
  return true;
}

struct Node;
using NodePtr = std::shared_ptr<Node>;

struct Node {
  enum class Kind : uint8_t {
    Boolean,
    Integer,
    Float,
    String,
    List,
    Tuple,
    Dictionary,
    Global,
    Storage,
    Tensor,
  };

  Kind kind = Kind::Integer;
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
      std::find_if(dictionary->dictionary.begin(), dictionary->dictionary.end(),
                   [&](const auto &item) { return item.first == key; });
  return found == dictionary->dictionary.end() ? nullptr : &found->second;
}

bool ReadIntegerSequence(const NodePtr &node, std::vector<uint64_t> *values,
                         std::string *error) {
  if (!node || !values ||
      (node->kind != Node::Kind::Tuple && node->kind != Node::Kind::List)) {
    return SetError(error, "FCPE tensor shape is not an integer sequence");
  }
  if (node->sequence.size() > kMaxTensorRank) {
    return SetError(error, "FCPE tensor rank exceeds the safety limit");
  }
  values->clear();
  values->reserve(node->sequence.size());
  for (const NodePtr &item : node->sequence) {
    if (!item || item->kind != Node::Kind::Integer || item->integer < 0) {
      return SetError(error,
                      "negative or non-integer FCPE dimension rejected");
    }
    values->push_back(static_cast<uint64_t>(item->integer));
  }
  return true;
}

bool ReadConfigInteger(const NodePtr &dictionary, std::string_view key,
                       uint32_t minimum, uint32_t maximum, uint32_t *value,
                       std::string *error) {
  const NodePtr *node = FindDictionaryValue(dictionary, key);
  if (!node || !*node || (*node)->kind != Node::Kind::Integer ||
      (*node)->integer < static_cast<int64_t>(minimum) ||
      (*node)->integer > static_cast<int64_t>(maximum)) {
    return SetError(error, "FCPE config integer is missing or invalid: " +
                               std::string(key));
  }
  *value = static_cast<uint32_t>((*node)->integer);
  return true;
}

bool ReadConfigNumber(const NodePtr &dictionary, std::string_view key,
                      double minimum, double maximum, double *value,
                      std::string *error) {
  const NodePtr *node = FindDictionaryValue(dictionary, key);
  if (!node || !*node) {
    return SetError(error,
                    "FCPE config number is missing: " + std::string(key));
  }
  double result = 0.0;
  if ((*node)->kind == Node::Kind::Float)
    result = (*node)->floating;
  else if ((*node)->kind == Node::Kind::Integer)
    result = static_cast<double>((*node)->integer);
  else
    return SetError(error,
                    "FCPE config number has the wrong type: " +
                        std::string(key));
  if (!std::isfinite(result) || result < minimum || result > maximum) {
    return SetError(error,
                    "FCPE config number is out of range: " + std::string(key));
  }
  *value = result;
  return true;
}

bool ReadConfigBoolean(const NodePtr &dictionary, std::string_view key,
                       bool *value, std::string *error) {
  const NodePtr *node = FindDictionaryValue(dictionary, key);
  if (!node || !*node || (*node)->kind != Node::Kind::Boolean) {
    return SetError(error, "FCPE config boolean is missing or invalid: " +
                               std::string(key));
  }
  *value = (*node)->boolean;
  return true;
}

bool ReadConfigString(const NodePtr &dictionary, std::string_view key,
                      std::string *value, std::string *error) {
  const NodePtr *node = FindDictionaryValue(dictionary, key);
  if (!node || !*node || (*node)->kind != Node::Kind::String ||
      (*node)->string.empty() || (*node)->string.size() > 1024) {
    return SetError(error, "FCPE config string is missing or invalid: " +
                               std::string(key));
  }
  *value = (*node)->string;
  return true;
}

class RestrictedFCPEPickleVM {
public:
  RestrictedFCPEPickleVM(const std::vector<uint8_t> &bytes,
                         FCPECheckpointInfo *info, std::string *error)
      : m_bytes(bytes), m_info(info), m_error(error) {}

  bool Run() {
    if (!m_info || m_bytes.empty() || m_bytes.size() > kMaxPickleBytes) {
      return Fail("FCPE pickle is empty or exceeds its safety limit");
    }
    if (m_bytes.size() < 3 || m_bytes[0] != 0x80 || m_bytes[1] != 2) {
      return Fail("only FCPE pickle protocol 2 is accepted");
    }
    while (m_cursor < m_bytes.size() && !m_stopped) {
      if (!Execute(m_bytes[m_cursor++]))
        return false;
      if (m_stack.size() > kMaxStackDepth)
        return Fail("FCPE pickle stack exceeds the safety limit");
    }
    if (!m_stopped)
      return Fail("FCPE pickle STOP opcode is missing");
    if (m_cursor != m_bytes.size())
      return Fail("trailing bytes after FCPE pickle STOP rejected");
    if (m_stack.size() != 1 || m_stack.front().marker ||
        !m_stack.front().value) {
      return Fail("FCPE pickle did not produce exactly one root object");
    }
    if (!RestoreRoot(m_stack.front().value))
      return false;
    m_info->pickleValidated = true;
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
    return count <= m_bytes.size() - m_cursor ||
           Fail("truncated FCPE pickle payload rejected");
  }

  bool Push(NodePtr value) {
    if (!value)
      return Fail("FCPE pickle attempted to push a null object");
    m_stack.push_back({false, std::move(value)});
    return true;
  }

  bool Pop(NodePtr *value) {
    if (!value || m_stack.empty() || m_stack.back().marker ||
        !m_stack.back().value) {
      return Fail("FCPE pickle stack underflow or misplaced MARK");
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
    return Fail("FCPE pickle container opcode is missing MARK");
  }

  bool ReadLine(std::string *value) {
    if (!value)
      return false;
    const size_t begin = m_cursor;
    while (m_cursor < m_bytes.size() && m_bytes[m_cursor] != '\n')
      ++m_cursor;
    if (m_cursor >= m_bytes.size())
      return Fail("truncated FCPE pickle GLOBAL rejected");
    value->assign(reinterpret_cast<const char *>(m_bytes.data() + begin),
                  m_cursor - begin);
    ++m_cursor;
    return true;
  }

  bool StoreMemo(uint32_t index) {
    if (index > kMaxMemoIndex || m_stack.empty() || m_stack.back().marker ||
        !m_stack.back().value) {
      return Fail("invalid FCPE pickle memo write rejected");
    }
    if (m_memo.size() <= index)
      m_memo.resize(static_cast<size_t>(index) + 1);
    m_memo[index] = m_stack.back().value;
    return true;
  }

  bool LoadMemo(uint32_t index) {
    if (index >= m_memo.size() || !m_memo[index])
      return Fail("FCPE pickle references an undefined memo entry");
    return Push(m_memo[index]);
  }

  bool MakeTuple(size_t count) {
    if (m_stack.size() < count)
      return Fail("FCPE tuple stack underflow");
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
        return Fail("nested MARK inside FCPE tuple rejected");
      tuple->sequence.push_back(m_stack[index].value);
    }
    m_stack.resize(marker);
    return Push(std::move(tuple));
  }

  bool Insert(NodePtr dictionary, const NodePtr &key, const NodePtr &value) {
    if (!dictionary || dictionary->kind != Node::Kind::Dictionary || !key ||
        key->kind != Node::Kind::String || !value) {
      return Fail("FCPE dictionary key/value is invalid");
    }
    if (dictionary->dictionary.size() >= kMaxContainerItems)
      return Fail("FCPE dictionary exceeds the safety limit");
    const auto duplicate =
        std::find_if(dictionary->dictionary.begin(),
                     dictionary->dictionary.end(),
                     [&](const auto &item) { return item.first == key->string; });
    if (duplicate != dictionary->dictionary.end())
      return Fail("duplicate FCPE dictionary key rejected: " + key->string);
    dictionary->dictionary.emplace_back(key->string, value);
    return true;
  }

  bool SetItem() {
    NodePtr value;
    NodePtr key;
    if (!Pop(&value) || !Pop(&key) || m_stack.empty() ||
        m_stack.back().marker) {
      return Fail("FCPE SETITEM stack is invalid");
    }
    return Insert(m_stack.back().value, key, value);
  }

  bool SetItems() {
    size_t marker = 0;
    if (!LastMarker(&marker) || marker == 0 ||
        m_stack[marker - 1].marker || !m_stack[marker - 1].value ||
        m_stack[marker - 1].value->kind != Node::Kind::Dictionary) {
      return Fail("FCPE SETITEMS target is not a dictionary");
    }
    const size_t incoming = m_stack.size() - marker - 1;
    if ((incoming & 1u) != 0)
      return Fail("FCPE SETITEMS has an odd item count");
    NodePtr dictionary = m_stack[marker - 1].value;
    for (size_t index = marker + 1; index < m_stack.size(); index += 2) {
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
      return Fail("FCPE APPEND target is not a list");
    }
    if (m_stack.back().value->sequence.size() >= kMaxContainerItems)
      return Fail("FCPE list exceeds the safety limit");
    m_stack.back().value->sequence.push_back(std::move(value));
    return true;
  }

  bool PersistentStorage() {
    NodePtr persistent;
    if (!Pop(&persistent))
      return false;
    if (!persistent || persistent->kind != Node::Kind::Tuple ||
        persistent->sequence.size() != 5) {
      return Fail("unknown FCPE persistent ID rejected");
    }
    const auto &values = persistent->sequence;
    if (!values[0] || values[0]->kind != Node::Kind::String ||
        values[0]->string != "storage" || !values[1] ||
        values[1]->kind != Node::Kind::Global ||
        values[1]->string != "torch FloatStorage" || !values[2] ||
        values[2]->kind != Node::Kind::String ||
        !SafeStorageKey(values[2]->string) || !values[3] ||
        values[3]->kind != Node::Kind::String ||
        !SafeStorageLocation(values[3]->string) || !values[4] ||
        values[4]->kind != Node::Kind::Integer || values[4]->integer <= 0) {
      return Fail("malformed or non-Float32 FCPE storage rejected");
    }
    NodePtr storage = MakeNode(Node::Kind::Storage);
    storage->tensor.storageKey = values[2]->string;
    storage->tensor.storageLocation = values[3]->string;
    storage->tensor.dtype = RVCTensorDType::Float32;
    storage->tensor.storageElementCount =
        static_cast<uint64_t>(values[4]->integer);
    return Push(std::move(storage));
  }

  bool RebuildTensor(const NodePtr &arguments) {
    if (!arguments || arguments->kind != Node::Kind::Tuple ||
        arguments->sequence.size() != 6) {
      return Fail("FCPE tensor rebuild argument count is invalid");
    }
    const NodePtr &storage = arguments->sequence[0];
    const NodePtr &offset = arguments->sequence[1];
    if (!storage || storage->kind != Node::Kind::Storage || !offset ||
        offset->kind != Node::Kind::Integer || offset->integer < 0) {
      return Fail("FCPE tensor rebuild storage/offset is invalid");
    }
    RVCTensorDescriptor descriptor = storage->tensor;
    descriptor.storageOffset = static_cast<uint64_t>(offset->integer);
    if (!ReadIntegerSequence(arguments->sequence[2], &descriptor.shape,
                             m_error) ||
        !ReadIntegerSequence(arguments->sequence[3], &descriptor.stride,
                             m_error)) {
      return false;
    }
    if (!arguments->sequence[4] ||
        arguments->sequence[4]->kind != Node::Kind::Boolean ||
        !arguments->sequence[5] ||
        arguments->sequence[5]->kind != Node::Kind::Dictionary) {
      return Fail("FCPE tensor rebuild flags/hooks are invalid");
    }
    descriptor.requiresGrad = arguments->sequence[4]->boolean;
    if (!ValidateTensorBounds(descriptor, m_error))
      return false;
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
      return Fail("FCPE REDUCE callable is not an approved GLOBAL");
    if (callable->string == "collections OrderedDict") {
      if (!arguments || arguments->kind != Node::Kind::Tuple ||
          !arguments->sequence.empty()) {
        return Fail("FCPE OrderedDict constructor arguments rejected");
      }
      return Push(MakeNode(Node::Kind::Dictionary));
    }
    if (callable->string == "torch._utils _rebuild_tensor_v2")
      return RebuildTensor(arguments);
    return Fail("FCPE REDUCE callable rejected");
  }

  bool Build() {
    NodePtr state;
    if (!Pop(&state) || m_stack.empty() || m_stack.back().marker ||
        !m_stack.back().value ||
        m_stack.back().value->kind != Node::Kind::Dictionary || !state ||
        state->kind != Node::Kind::Dictionary || ++m_buildCount > 1) {
      return Fail("FCPE BUILD state is not the single safe metadata dictionary");
    }
    // PyTorch uses BUILD here only to attach OrderedDict._metadata. Keeping
    // the already reconstructed dictionary and discarding inert metadata is
    // equivalent for state_dict inspection and never invokes __setstate__.
    return true;
  }

  bool Execute(uint8_t opcode) {
    static const std::set<std::string> allowedGlobals = {
        "collections OrderedDict",
        "torch FloatStorage",
        "torch._utils _rebuild_tensor_v2",
    };
    switch (opcode) {
    case 0x80:
      if (m_cursor != 1 || !Need(1) || m_bytes[m_cursor++] != 2)
        return Fail("only one leading FCPE protocol-2 header is accepted");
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
        return Fail("unsafe FCPE pickle GLOBAL rejected: " + global);
      if (std::find(m_info->globals.begin(), m_info->globals.end(), global) ==
          m_info->globals.end()) {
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
        return Fail("FCPE pickle string exceeds the safety limit");
      std::string value(
          reinterpret_cast<const char *>(m_bytes.data() + m_cursor), length);
      if (value.find('\0') != std::string::npos)
        return Fail("FCPE pickle string contains NUL");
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
    case 'G': {
      if (!Need(8))
        return false;
      uint64_t bits = 0;
      for (uint32_t byte = 0; byte < 8; ++byte)
        bits = (bits << 8) | m_bytes[m_cursor + byte];
      m_cursor += 8;
      const double value = std::bit_cast<double>(bits);
      if (!std::isfinite(value))
        return Fail("non-finite FCPE pickle float rejected");
      return Push(MakeFloat(value));
    }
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
    case 's':
      return SetItem();
    case 'u':
      return SetItems();
    case 'Q':
      return PersistentStorage();
    case 'R':
      return Reduce();
    case 'b':
      return Build();
    default: {
      std::ostringstream message;
      message << "unknown or unsafe FCPE pickle opcode rejected: 0x"
              << std::hex << static_cast<unsigned>(opcode);
      return Fail(message.str());
    }
    }
  }

  bool RestoreRoot(const NodePtr &root) {
    if (!root || root->kind != Node::Kind::Dictionary ||
        root->dictionary.size() != 3) {
      return Fail("FCPE checkpoint root must contain exactly "
                  "global_step/model/config_dict");
    }
    const NodePtr *globalStep = FindDictionaryValue(root, "global_step");
    const NodePtr *model = FindDictionaryValue(root, "model");
    const NodePtr *config = FindDictionaryValue(root, "config_dict");
    if (!globalStep || !*globalStep ||
        (*globalStep)->kind != Node::Kind::Integer ||
        (*globalStep)->integer < 0 || !model || !*model ||
        (*model)->kind != Node::Kind::Dictionary || !config || !*config ||
        (*config)->kind != Node::Kind::Dictionary) {
      return Fail("FCPE checkpoint root types are invalid");
    }
    m_info->globalStep = static_cast<uint64_t>((*globalStep)->integer);

    if ((*model)->dictionary.size() != kExpectedTensorCount)
      return Fail("FCPE model must contain exactly 73 tensors");
    std::unordered_set<std::string> names;
    std::unordered_set<std::string> storageKeys;
    m_info->tensors.clear();
    m_info->tensors.reserve((*model)->dictionary.size());
    for (const auto &[name, value] : (*model)->dictionary) {
      if (name.empty() || name.size() > 4096 || !value ||
          value->kind != Node::Kind::Tensor || !names.insert(name).second) {
        return Fail("FCPE model contains an invalid tensor entry");
      }
      RVCTensorDescriptor tensor = value->tensor;
      tensor.name = name;
      if (tensor.dtype != RVCTensorDType::Float32 || tensor.requiresGrad ||
          !storageKeys.insert(tensor.storageKey).second ||
          !ValidateTensorBounds(tensor, m_error)) {
        return Fail("FCPE tensor dtype/grad/storage contract rejected: " +
                    name);
      }
      m_info->tensors.push_back(std::move(tensor));
    }

    const NodePtr *mel = FindDictionaryValue(*config, "mel");
    const NodePtr *modelConfig = FindDictionaryValue(*config, "model");
    if (!mel || !*mel || (*mel)->kind != Node::Kind::Dictionary ||
        !modelConfig || !*modelConfig ||
        (*modelConfig)->kind != Node::Kind::Dictionary) {
      return Fail("FCPE mel/model config dictionaries are missing");
    }
    FCPEModelConfig &destination = m_info->config;
    if (!ReadConfigInteger(*mel, "sr", 8000, 192000,
                           &destination.sampleRate, m_error) ||
        !ReadConfigInteger(*mel, "num_mels", 1, 4096,
                           &destination.melBins, m_error) ||
        !ReadConfigInteger(*mel, "n_fft", 16, 65536,
                           &destination.fftSize, m_error) ||
        !ReadConfigInteger(*mel, "win_size", 16, 65536,
                           &destination.windowSize, m_error) ||
        !ReadConfigInteger(*mel, "hop_size", 1, 65536,
                           &destination.hopSize, m_error) ||
        !ReadConfigString(*modelConfig, "type", &destination.modelType,
                          m_error) ||
        !ReadConfigInteger(*modelConfig, "out_dims", 1, 4096,
                           &destination.outputDimensions, m_error) ||
        !ReadConfigInteger(*modelConfig, "hidden_dims", 1, 8192,
                           &destination.hiddenDimensions, m_error) ||
        !ReadConfigInteger(*modelConfig, "n_layers", 1, 128,
                           &destination.layerCount, m_error) ||
        !ReadConfigInteger(*modelConfig, "n_heads", 1, 128,
                           &destination.headCount, m_error) ||
        !ReadConfigNumber(*modelConfig, "f0_min", 1.0, 20000.0,
                          &destination.minimumF0, m_error) ||
        !ReadConfigNumber(*modelConfig, "f0_max", 1.0, 40000.0,
                          &destination.maximumF0, m_error) ||
        !ReadConfigBoolean(*modelConfig, "use_fa_norm",
                           &destination.useFastAttentionNorm, m_error) ||
        !ReadConfigBoolean(*modelConfig, "conv_only",
                           &destination.convolutionOnly, m_error)) {
      return false;
    }
    return true;
  }

  const std::vector<uint8_t> &m_bytes;
  FCPECheckpointInfo *m_info = nullptr;
  std::string *m_error = nullptr;
  size_t m_cursor = 0;
  bool m_stopped = false;
  uint32_t m_buildCount = 0;
  std::vector<StackEntry> m_stack;
  std::vector<NodePtr> m_memo;
};

struct WeightExpectation {
  std::vector<uint64_t> shape;
  bool usedByForward = true;
};

std::map<std::string, WeightExpectation> ExpectedWeights() {
  std::map<std::string, WeightExpectation> result;
  const auto add = [&](std::string name, std::vector<uint64_t> shape,
                       bool used = true) {
    result.emplace(std::move(name),
                   WeightExpectation{std::move(shape), used});
  };
  add("cent_table", {360}, false);
  add("gaussian_blurred_cent_mask", {}, false);
  add("input_stack.0.weight", {512, 128, 3});
  add("input_stack.0.bias", {512});
  add("input_stack.1.weight", {512});
  add("input_stack.1.bias", {512});
  add("input_stack.3.weight", {512, 512, 3});
  add("input_stack.3.bias", {512});
  for (uint32_t layer = 0; layer < 6; ++layer) {
    const std::string prefix =
        "net.encoder_layers." + std::to_string(layer);
    add(prefix + ".conformer.net.0.weight", {512});
    add(prefix + ".conformer.net.0.bias", {512});
    add(prefix + ".conformer.net.2.weight", {2048, 512, 1});
    add(prefix + ".conformer.net.2.bias", {2048});
    add(prefix + ".conformer.net.4.conv.weight", {1024, 1, 31});
    add(prefix + ".conformer.net.4.conv.bias", {1024});
    add(prefix + ".conformer.net.6.weight", {512, 1024, 1});
    add(prefix + ".conformer.net.6.bias", {512});
    // This attention pre-norm remains in the state_dict for compatibility but
    // is unreachable when conv_only=true.
    add(prefix + ".norm.weight", {512}, false);
    add(prefix + ".norm.bias", {512}, false);
  }
  add("norm.weight", {512});
  add("norm.bias", {512});
  add("output_proj.bias", {360});
  add("output_proj.weight_g", {360, 1});
  add("output_proj.weight_v", {360, 512});
  return result;
}

bool Approximately(double value, double reference) {
  return std::abs(value - reference) <=
         1.0e-9 * std::max(1.0, std::abs(reference));
}

bool ValidateCheckpointContract(FCPECheckpointInfo *checkpoint,
                                std::string *error) {
  if (!checkpoint || !checkpoint->pickleValidated)
    return SetError(error, "FCPE restricted pickle was not validated");
  const FCPEModelConfig &config = checkpoint->config;
  if (config.modelType != "CFNaiveMelPE" || config.sampleRate != 16000 ||
      config.melBins != 128 || config.fftSize != 1024 ||
      config.windowSize != 1024 || config.hopSize != 160 ||
      config.outputDimensions != 360 || config.hiddenDimensions != 512 ||
      config.layerCount != 6 || config.headCount != 8 ||
      !Approximately(config.minimumF0, 32.7) ||
      !Approximately(config.maximumF0, 1975.5) ||
      !config.useFastAttentionNorm || !config.convolutionOnly) {
    return SetError(
        error,
        "FCPE config is not the conv_only CFNaiveMelPE 128/512/6/360 "
        "architecture contract");
  }

  const auto expected = ExpectedWeights();
  if (expected.size() != kExpectedTensorCount ||
      checkpoint->tensors.size() != expected.size()) {
    return SetError(error, "FCPE tensor count is not the exact 73-tensor contract");
  }
  std::unordered_set<std::string> names;
  for (const RVCTensorDescriptor &tensor : checkpoint->tensors) {
    const auto found = expected.find(tensor.name);
    if (found == expected.end())
      return SetError(error, "unknown FCPE weight rejected: " + tensor.name);
    if (!names.insert(tensor.name).second)
      return SetError(error, "duplicate FCPE weight rejected: " + tensor.name);
    if (tensor.dtype != RVCTensorDType::Float32 || tensor.requiresGrad ||
        tensor.storageOffset != 0 || tensor.shape != found->second.shape ||
        tensor.stride != ContiguousElementStrides(found->second.shape)) {
      return SetError(error,
                      "FCPE weight shape/stride/dtype mismatch: " +
                          tensor.name);
    }
    uint64_t elements = 0;
    if (!ComputeElements(tensor.shape, &elements) ||
        elements != tensor.storageElementCount) {
      return SetError(error,
                      "FCPE weight must own one exact contiguous storage: " +
                          tensor.name);
    }
  }
  checkpoint->tensorContractVerified = true;
  checkpoint->architectureVerified = true;
  return true;
}

uint32_t CRC32(const std::vector<uint8_t> &bytes) {
  uint32_t crc = 0xffffffffu;
  for (uint8_t byte : bytes) {
    crc ^= byte;
    for (uint32_t bit = 0; bit < 8; ++bit)
      crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
  }
  return ~crc;
}

bool ValidateArchiveEntry(const ZipStoredArchive &archive,
                          const ZipEntry &entry, std::vector<uint8_t> *bytes,
                          std::string *error) {
  if (entry.compression != 0 ||
      entry.compressedSize != entry.uncompressedSize ||
      !archive.Read(entry, bytes, error)) {
    return false;
  }
  if (CRC32(*bytes) != entry.crc32)
    return SetError(error, "FCPE ZIP entry CRC mismatch: " + entry.name);
  return true;
}

spx::TensorDataType ToSPX(RVCTensorDType dtype) {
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

std::vector<int64_t> IntShape(const std::vector<uint64_t> &shape) {
  std::vector<int64_t> result;
  result.reserve(shape.size());
  for (uint64_t dimension : shape)
    result.push_back(static_cast<int64_t>(dimension));
  return result;
}

bool ResourceByteLayout(const std::vector<int64_t> &shape,
                        uint32_t maximumFrames, uint32_t elementBytes,
                        std::vector<int64_t> *byteStrides, uint64_t *byteSize) {
  if (!byteStrides || !byteSize || shape.empty() || elementBytes == 0)
    return false;
  byteStrides->clear();
  if (std::find(shape.begin(), shape.end(), -1) != shape.end()) {
    std::vector<int64_t> bounded = shape;
    std::replace(bounded.begin(), bounded.end(), int64_t{-1},
                 static_cast<int64_t>(maximumFrames));
    std::vector<int64_t> ignored;
    return ResourceByteLayout(bounded, maximumFrames, elementBytes, &ignored,
                              byteSize);
  }
  uint64_t running = elementBytes;
  byteStrides->resize(shape.size());
  for (size_t index = shape.size(); index > 0; --index) {
    if (shape[index - 1] <= 0 ||
        running > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
      return false;
    (*byteStrides)[index - 1] = static_cast<int64_t>(running);
    if (!CheckedMultiply(running, static_cast<uint64_t>(shape[index - 1]),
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

class FCPEGraphBuilder {
public:
  FCPEGraphBuilder(const FCPECheckpointInfo &checkpoint,
                   const FCPEImportOptions &options, FCPEImportPlan *plan,
                   std::string *error)
      : m_checkpoint(checkpoint), m_options(options), m_plan(plan),
        m_error(error) {
    if (m_plan) {
      m_plan->compileRequest.graphName = "Auralis.FCPE.ConvOnly";
      m_plan->compileRequest.forceSequentialWhenNoDependencies = 0;
    }
  }

  bool InitializeWeights() {
    if (!m_plan)
      return SetError(m_error, "FCPE plan destination is null");
    const auto expected = ExpectedWeights();
    m_plan->weights.reserve(m_checkpoint.tensors.size());
    for (uint32_t index = 0; index < m_checkpoint.tensors.size(); ++index) {
      const RVCTensorDescriptor &tensor = m_checkpoint.tensors[index];
      const auto specification = expected.find(tensor.name);
      if (specification == expected.end())
        return SetError(m_error, "unknown FCPE weight during planning");
      uint64_t elements = 0;
      uint64_t sourceBytes = 0;
      uint64_t canonicalBytes = 0;
      if (!ComputeElements(tensor.shape, &elements) ||
          !CheckedMultiply(elements, 4, &sourceBytes) ||
          !CheckedMultiply(elements, 2, &canonicalBytes) ||
          !CheckedAdd(m_plan->sourceWeightBytes, sourceBytes,
                      &m_plan->sourceWeightBytes) ||
          !CheckedAdd(m_plan->canonicalFP16WeightBytes, canonicalBytes,
                      &m_plan->canonicalFP16WeightBytes)) {
        return SetError(m_error, "FCPE weight byte accounting overflow");
      }
      FCPEWeightPlan weight;
      weight.sourceTensorIndex = index;
      weight.resourceIndex =
          static_cast<uint32_t>(m_plan->resources.size());
      weight.name = tensor.name;
      weight.sourceArchiveEntry =
          m_checkpoint.archiveRoot.empty()
              ? std::string("data/") + tensor.storageKey
              : m_checkpoint.archiveRoot + "data/" + tensor.storageKey;
      weight.sourceDataType = ToSPX(tensor.dtype);
      weight.executionDataType = spx::TensorDataType::Float16;
      weight.shape = IntShape(tensor.shape);
      weight.sourceBytes = sourceBytes;
      weight.canonicalBytes = canonicalBytes;
      weight.usedByForward = specification->second.usedByForward;
      weight.requiresFP16Canonicalization = true;

      spx::ResourceRef resource;
      resource.bindlessIndex = weight.resourceIndex;
      resource.byteSize = canonicalBytes;
      resource.semantic = "fcpe.weight:" + tensor.name;
      resource.dataType = spx::TensorDataType::Float16;
      resource.layout = spx::TensorLayout::Contiguous;
      resource.shape = weight.shape.empty()
                           ? std::vector<int64_t>{1}
                           : weight.shape;
      ResourceByteLayout(resource.shape, m_options.maximumFrameCount, 2,
                         &resource.byteStrides, &resource.byteSize);
      resource.persistent = 1;
      m_weightResources.emplace(weight.name, resource.bindlessIndex);
      m_plan->resources.push_back(std::move(resource));
      m_plan->weights.push_back(std::move(weight));
    }
    return true;
  }

  bool Build() {
    const int64_t frames =
        m_options.fixedFrameCount == 0
            ? -1
            : static_cast<int64_t>(m_options.fixedFrameCount);
    if (!DeclareValue(
            {"mel.ntc", {1, frames, 128}, spx::TensorLayout::NTC, false})) {
      return false;
    }
    if (!Add("input.transpose_to_nct", "input_stack", "Transpose",
             {"mel.ntc"}, {},
             {{"input.nct", {1, 128, frames}, spx::TensorLayout::NCT, false}},
             {IntegersAttribute("permutation", {0, 2, 1})}, true)) {
      return false;
    }
    if (!Add("input.conv1", "input_stack", "Conv1D", {"input.nct"},
             {"input_stack.0.weight", "input_stack.0.bias"},
             {{"input.conv1", {1, 512, frames}, spx::TensorLayout::NCT,
               false}},
             {IntegerAttribute("stride", 1), IntegerAttribute("padding", 1),
              IntegerAttribute("dilation", 1),
              IntegerAttribute("groups", 1),
              StringAttribute("layout", "NCT")},
             true) ||
        !Add("input.group_norm", "input_stack", "GroupNorm", {"input.conv1"},
             {"input_stack.1.weight", "input_stack.1.bias"},
             {{"input.group_norm", {1, 512, frames},
               spx::TensorLayout::NCT, false}},
             {IntegerAttribute("groups", 4),
              FloatAttribute("epsilon", 1.0e-5)},
             true) ||
        !Add("input.leaky_relu", "input_stack", "LeakyReLU",
             {"input.group_norm"}, {},
             {{"input.leaky_relu", {1, 512, frames},
               spx::TensorLayout::NCT, false}},
             {FloatAttribute("negative_slope", 0.01)}, true) ||
        !Add("input.conv2", "input_stack", "Conv1D", {"input.leaky_relu"},
             {"input_stack.3.weight", "input_stack.3.bias"},
             {{"input.conv2", {1, 512, frames}, spx::TensorLayout::NCT,
               false}},
             {IntegerAttribute("stride", 1), IntegerAttribute("padding", 1),
              IntegerAttribute("dilation", 1),
              IntegerAttribute("groups", 1),
              StringAttribute("layout", "NCT")},
             true) ||
        !Add("input.transpose_to_ntc", "input_stack", "Transpose",
             {"input.conv2"}, {},
             {{"encoder.0", {1, frames, 512}, spx::TensorLayout::NTC,
               false}},
             {IntegersAttribute("permutation", {0, 2, 1})}, true)) {
      return false;
    }

    for (uint32_t layer = 0; layer < 6; ++layer) {
      if (!AddConformerLayer(layer, frames))
        return false;
    }
    if (!Add("output.layer_norm", "norm", "LayerNorm", {"encoder.6"},
             {"norm.weight", "norm.bias"},
             {{"output.normalized", {1, frames, 512},
               spx::TensorLayout::NTC, false}},
             {IntegerAttribute("axis", -1),
              FloatAttribute("epsilon", 1.0e-5)},
             true) ||
        !Add("output.weight_norm", "output_proj",
             "WeightNormMaterialize", {},
             {"output_proj.weight_g", "output_proj.weight_v"},
             {{"output.materialized_weight", {360, 512},
               spx::TensorLayout::Contiguous, true}},
             {FloatAttribute("epsilon", 1.0e-12)}, true) ||
        !Add("output.linear", "output_proj", "Linear",
             {"output.normalized", "output.materialized_weight"},
             {"output_proj.bias"},
             {{"output.logits", {1, frames, 360}, spx::TensorLayout::NTC,
               false}},
             {IntegerAttribute("weight_layout_out_in", 1)}, true) ||
        !Add("output.sigmoid", "output_proj", "Sigmoid", {"output.logits"},
             {},
             {{"fcpe.latent", {1, frames, 360}, spx::TensorLayout::NTC,
               false}},
             {}, true)) {
      return false;
    }
    return true;
  }

private:
  bool AddConformerLayer(uint32_t layer, int64_t frames) {
    const std::string prefix =
        "net.encoder_layers." + std::to_string(layer);
    const std::string input = "encoder." + std::to_string(layer);
    const std::string stem = "layer." + std::to_string(layer);
    const std::string output = "encoder." + std::to_string(layer + 1);
    return Add(stem + ".layer_norm", prefix + ".conformer.net.0",
               "LayerNorm", {input},
               {prefix + ".conformer.net.0.weight",
                prefix + ".conformer.net.0.bias"},
               {{stem + ".normalized", {1, frames, 512},
                 spx::TensorLayout::NTC, false}},
               {IntegerAttribute("axis", -1),
                FloatAttribute("epsilon", 1.0e-5)},
               true) &&
           Add(stem + ".transpose_to_nct", prefix + ".conformer",
               "Transpose", {stem + ".normalized"}, {},
               {{stem + ".nct", {1, 512, frames},
                 spx::TensorLayout::NCT, false}},
               {IntegersAttribute("permutation", {0, 2, 1})}, true) &&
           Add(stem + ".pointwise_glu", prefix + ".conformer.net.2",
               "PointwiseConv1DGLU", {stem + ".nct"},
               {prefix + ".conformer.net.2.weight",
                prefix + ".conformer.net.2.bias"},
               {{stem + ".glu.output", {1, 1024, frames},
                 spx::TensorLayout::NCT, false}},
               {IntegerAttribute("stride", 1),
                IntegerAttribute("padding", 0),
                IntegerAttribute("dilation", 1),
                IntegerAttribute("groups", 1),
                IntegerAttribute("projection_count", 2),
                StringAttribute("gate", "sigmoid"),
                StringAttribute("layout", "NCT")},
               true) &&
           Add(stem + ".depthwise_k31", prefix + ".conformer.net.4.conv",
               "Conv1D", {stem + ".glu.output"},
               {prefix + ".conformer.net.4.conv.weight",
                prefix + ".conformer.net.4.conv.bias"},
               {{stem + ".depthwise", {1, 1024, frames},
                 spx::TensorLayout::NCT, false}},
               {IntegerAttribute("stride", 1),
                IntegerAttribute("padding", 15),
                IntegerAttribute("dilation", 1),
                IntegerAttribute("groups", 1024),
                IntegerAttribute("kernel_size", 31),
                StringAttribute("layout", "NCT")},
               true) &&
           Add(stem + ".swish", prefix + ".conformer.net.5", "Swish",
               {stem + ".depthwise"}, {},
               {{stem + ".swish", {1, 1024, frames},
                 spx::TensorLayout::NCT, false}},
               {}, true) &&
           Add(stem + ".pointwise_project", prefix + ".conformer.net.6",
               "Conv1D", {stem + ".swish"},
               {prefix + ".conformer.net.6.weight",
                prefix + ".conformer.net.6.bias"},
               {{stem + ".projected", {1, 512, frames},
                 spx::TensorLayout::NCT, false}},
               {IntegerAttribute("stride", 1),
                IntegerAttribute("padding", 0),
                IntegerAttribute("dilation", 1),
                IntegerAttribute("groups", 1),
                StringAttribute("layout", "NCT")},
               true) &&
           Add(stem + ".transpose_to_ntc", prefix + ".conformer",
               "Transpose", {stem + ".projected"}, {},
               {{stem + ".ntc", {1, frames, 512},
                 spx::TensorLayout::NTC, false}},
               {IntegersAttribute("permutation", {0, 2, 1})}, true) &&
           Add(stem + ".residual", prefix, "Add", {input, stem + ".ntc"},
               {},
               {{output, {1, frames, 512}, spx::TensorLayout::NTC, false}},
               {}, true);
  }

  bool DeclareValue(ValueSpec specification) {
    if (specification.name.empty() || specification.shape.empty() ||
        m_valueResources.contains(specification.name))
      return SetError(m_error, "invalid or duplicate FCPE graph value");
    spx::ResourceRef resource;
    resource.bindlessIndex =
        static_cast<uint32_t>(m_plan->resources.size());
    resource.semantic = "fcpe.activation:" + specification.name;
    resource.dataType = spx::TensorDataType::Float16;
    resource.layout = specification.layout;
    resource.shape = std::move(specification.shape);
    resource.persistent = specification.persistent ? 1u : 0u;
    if (!ResourceByteLayout(resource.shape, m_options.maximumFrameCount, 2,
                            &resource.byteStrides, &resource.byteSize) ||
        !CheckedAdd(m_plan->maximumActivationBytes, resource.byteSize,
                    &m_plan->maximumActivationBytes)) {
      return SetError(m_error, "FCPE activation byte accounting overflow");
    }
    m_valueResources.emplace(specification.name, resource.bindlessIndex);
    m_plan->resources.push_back(std::move(resource));
    return true;
  }

  const spx::ResourceRef *Value(std::string_view name) const {
    const auto found = m_valueResources.find(std::string(name));
    return found == m_valueResources.end()
               ? nullptr
               : &m_plan->resources[found->second];
  }

  const spx::ResourceRef *Weight(std::string_view name) const {
    const auto found = m_weightResources.find(std::string(name));
    return found == m_weightResources.end()
               ? nullptr
               : &m_plan->resources[found->second];
  }

  bool Add(std::string name, std::string fusionGroup, std::string family,
           const std::vector<std::string> &inputs,
           const std::vector<std::string> &weights,
           const std::vector<ValueSpec> &outputs,
           std::vector<spx::OpAttribute> attributes, bool directSPX,
           std::string blocker = {}) {
    if (outputs.empty())
      return SetError(m_error, "FCPE task has no output");
    spx::CompileTask task;
    task.name = name;
    task.taskClass = spx::TaskClass::AudioInference;
    task.preferredPrecision = spx::PrecisionFormat::FP16;
    task.preferredBackend = spx::QuantBackendKind::SpxNative;
    task.fallbackBackend = spx::QuantBackendKind::MPSGraphBaseline;
    task.opFamily = family;
    task.fusionGroup = std::move(fusionGroup);
    task.frameBudgetMs = 20.0f;
    task.latencyClass = 3;
    task.allowSPXDispatch =
        directSPX && m_options.fixedFrameCount != 0 ? 1u : 0u;
    task.allowGraphCapture = 1;
    task.allowImplicitSequentialDependency = 0;
    task.attributes = std::move(attributes);
    task.attributes.push_back(IntegerAttribute(
        "maximum_frames", static_cast<int64_t>(m_options.maximumFrameCount)));
    task.attributes.push_back(IntegerAttribute(
        "fixed_frames", static_cast<int64_t>(m_options.fixedFrameCount)));
    task.analysisHints.structure = spx::AlgorithmStructure::StreamingPipeline;
    task.analysisHints.batchable = 1;
    task.analysisHints.reentrant = 1;
    task.analysisHints.stateful = 0;
    task.analysisHints.maxBatchSize = 8;
    // The audited FCPE DAG peaks at two same-key nodes in one ready wave.
    // Reserve four lane units so two independent realtime jobs may coexist.
    task.analysisHints.maxConcurrency = 4;
    task.analysisHints.modelKey = "auralis.fcpe.conv_only";
    task.analysisHints.weightVersion = "fcpe_c_v001.fp32_to_fp16";
    task.analysisHints.homogeneousBatchKey = "fcpe." + family;
    task.analysisHints.concurrencyKey = "auralis.audio.pitch.fcpe";
    task.timingHints.serviceClass = spx::ServiceClass::Realtime;
    // The 20 ms stage budget remains observable by BasicX, but FCPE currently
    // has no separately prepared degraded graph. RunLate therefore preserves
    // deadline feedback and adaptive scheduling instead of converting the
    // first qualified prediction into a permanent false execution failure.
    task.timingHints.deadlineAction = spx::DeadlineAction::RunLate;
    task.timingHints.periodMs = 10.0f;
    task.timingHints.deadlineMs = 20.0f;
    task.timingHints.maxQueueDelayMs = 2.0f;
    task.timingHints.maxJitterMs = 2.0f;
    task.timingHints.priority = 95;
    task.timingHints.maxInFlight = 2;

    std::set<uint32_t> dependencies;
    for (const std::string &input : inputs) {
      const spx::ResourceRef *resource = Value(input);
      if (!resource)
        return SetError(m_error,
                        "FCPE task input has no producer: " + input);
      task.inputs.push_back(*resource);
      const auto producer = m_producers.find(input);
      if (producer != m_producers.end())
        dependencies.insert(producer->second);
      task.analysisHints.workingSetBytes += resource->byteSize;
    }
    for (const std::string &weight : weights) {
      const spx::ResourceRef *resource = Weight(weight);
      if (!resource)
        return SetError(m_error, "FCPE task weight is missing: " + weight);
      task.inputs.push_back(*resource);
      task.analysisHints.persistentBytes += resource->byteSize;
    }
    const uint32_t taskIndex =
        static_cast<uint32_t>(m_plan->compileRequest.tasks.size());
    for (const ValueSpec &output : outputs) {
      if (!DeclareValue(output))
        return false;
      const spx::ResourceRef *resource = Value(output.name);
      task.outputs.push_back(*resource);
      task.analysisHints.workingSetBytes += resource->byteSize;
      m_producers.emplace(output.name, taskIndex);
    }
    task.dependencies.assign(dependencies.begin(), dependencies.end());
    task.estimatedOps =
        std::max<uint64_t>(1, task.analysisHints.workingSetBytes / 2);

    FCPEOperatorPlan operation;
    operation.taskIndex = taskIndex;
    operation.name = name;
    operation.semantic =
        name.find(".glu.") != std::string::npos ? "GLU" : family;
    operation.spxFamily = family;
    operation.directSPX = directSPX;
    operation.blocker = std::move(blocker);
    if (directSPX)
      ++m_plan->directSPXTaskCount;
    else {
      ++m_plan->backendBlockedTaskCount;
      m_plan->blockers.push_back(operation.name + ": " + operation.blocker);
    }
    m_plan->operators.push_back(std::move(operation));
    m_plan->compileRequest.tasks.push_back(std::move(task));
    return true;
  }

  const FCPECheckpointInfo &m_checkpoint;
  const FCPEImportOptions &m_options;
  FCPEImportPlan *m_plan = nullptr;
  std::string *m_error = nullptr;
  std::unordered_map<std::string, uint32_t> m_weightResources;
  std::unordered_map<std::string, uint32_t> m_valueResources;
  std::unordered_map<std::string, uint32_t> m_producers;
};

} // namespace

bool FCPEModelImporter::InspectPicklePayload(
    const std::vector<uint8_t> &pickle, FCPECheckpointInfo *info,
    std::string *error) const {
  try {
    if (!info)
      return SetError(error, "FCPE checkpoint destination is null");
    *info = {};
    if (!RestrictedFCPEPickleVM(pickle, info, error).Run())
      return false;
    return ValidateCheckpointContract(info, error);
  } catch (const std::bad_alloc &) {
    if (info)
      *info = {};
    return SetBoundaryError(
        error, "FCPE pickle rejected: bounded allocation could not be satisfied");
  } catch (const std::exception &) {
    if (info)
      *info = {};
    return SetBoundaryError(error,
                            "FCPE pickle rejected after a parser exception");
  } catch (...) {
    if (info)
      *info = {};
    return SetBoundaryError(error,
                            "FCPE pickle rejected after an unknown exception");
  }
}

bool FCPEModelImporter::InspectCheckpoint(
    const std::filesystem::path &checkpoint, FCPECheckpointInfo *info,
    std::string *error) const {
  try {
    if (!info)
      return SetError(error, "FCPE checkpoint destination is null");
    *info = {};
    if (checkpoint.extension() != ".pt")
      return SetError(error,
                      "only the standard FCPE .pt checkpoint is accepted");
    std::error_code fileError;
    const uint64_t fileBytes =
        std::filesystem::file_size(checkpoint, fileError);
    if (fileError || fileBytes == 0 || fileBytes > kMaxCheckpointBytes)
      return SetError(error, "FCPE checkpoint size is invalid");

    ZipStoredArchive archive;
    if (!archive.Open(checkpoint, error))
      return false;
    if (archive.Entries().size() != 77)
      return SetError(error, "FCPE ZIP must contain exactly 77 entries");

    const ZipEntry *pickleEntry = nullptr;
    std::unordered_set<std::string> entryNames;
    std::unordered_set<uint64_t> localOffsets;
    for (const ZipEntry &entry : archive.Entries()) {
      if (!entryNames.insert(entry.name).second ||
          !localOffsets.insert(entry.localHeaderOffset).second) {
        return SetError(error, "duplicate FCPE ZIP name/local offset rejected");
      }
      constexpr std::string_view suffix = "/data.pkl";
      if (entry.name.ends_with(suffix)) {
        if (pickleEntry)
          return SetError(error, "multiple FCPE data.pkl entries rejected");
        pickleEntry = &entry;
      }
    }
    if (!pickleEntry || pickleEntry->uncompressedSize == 0 ||
        pickleEntry->uncompressedSize > kMaxPickleBytes)
      return SetError(error, "bounded FCPE data.pkl entry is missing");
    const std::string archiveRoot =
        pickleEntry->name.substr(0, pickleEntry->name.size() - 8);
    if (archiveRoot.empty() || archiveRoot.front() == '/' ||
        archiveRoot.find("..") != std::string::npos)
      return SetError(error, "unsafe FCPE archive root rejected");

    std::unordered_map<std::string, const ZipEntry *> storages;
    const std::string storagePrefix = archiveRoot + "data/";
    const std::set<std::string> metadataEntries = {
        archiveRoot + "data.pkl", archiveRoot + "byteorder",
        archiveRoot + "version", archiveRoot + ".data/serialization_id"};
    uint64_t storageBytes = 0;
    for (const ZipEntry &entry : archive.Entries()) {
      if (entry.name.starts_with(storagePrefix)) {
        const std::string key = entry.name.substr(storagePrefix.size());
        if (!SafeStorageKey(key) || key.find('/') != std::string::npos ||
            !storages.emplace(key, &entry).second ||
            !CheckedAdd(storageBytes, entry.uncompressedSize, &storageBytes)) {
          return SetError(error, "unsafe or duplicate FCPE storage rejected");
        }
      } else if (!metadataEntries.contains(entry.name)) {
        return SetError(error,
                        "unknown FCPE ZIP entry rejected: " + entry.name);
      }
    }
    if (storages.size() != kExpectedTensorCount)
      return SetError(error, "FCPE ZIP must contain exactly 73 storages");

    std::vector<uint8_t> pickle;
    if (!ValidateArchiveEntry(archive, *pickleEntry, &pickle, error))
      return false;
    FCPECheckpointInfo decoded;
    if (!InspectPicklePayload(pickle, &decoded, error))
      return false;

    std::unordered_set<std::string> declaredStorages;
    for (const RVCTensorDescriptor &tensor : decoded.tensors) {
      const auto storage = storages.find(tensor.storageKey);
      uint64_t expectedBytes = 0;
      if (storage == storages.end() ||
          !declaredStorages.insert(tensor.storageKey).second ||
          !CheckedMultiply(tensor.storageElementCount, 4, &expectedBytes) ||
          storage->second->uncompressedSize != expectedBytes) {
        return SetError(error, "FCPE tensor storage contract mismatch: " +
                                   tensor.name);
      }
    }
    if (declaredStorages.size() != storages.size())
      return SetError(error, "unreferenced FCPE tensor storage rejected");

    for (const ZipEntry &entry : archive.Entries()) {
      std::vector<uint8_t> bytes;
      if (!ValidateArchiveEntry(archive, entry, &bytes, error))
        return false;
      if (entry.name == archiveRoot + "byteorder" &&
          std::string(bytes.begin(), bytes.end()) != "little") {
        return SetError(error, "FCPE ZIP byte order must be little-endian");
      }
      if (entry.name == archiveRoot + "version" &&
          (bytes.empty() || bytes.size() > 16 ||
           !std::all_of(bytes.begin(), bytes.end(), [](unsigned char byte) {
             return (byte >= '0' && byte <= '9') || byte == '\n';
           }))) {
        return SetError(error, "FCPE ZIP version entry is invalid");
      }
    }

    decoded.archiveValidated = true;
    decoded.tensorStorageValidated = true;
    decoded.sourceFileBytes = fileBytes;
    decoded.archiveEntryCount =
        static_cast<uint32_t>(archive.Entries().size());
    decoded.archiveStorageCount = static_cast<uint32_t>(storages.size());
    decoded.archiveStorageBytes = storageBytes;
    decoded.archiveRoot = archiveRoot;
    *info = std::move(decoded);
    return true;
  } catch (const std::bad_alloc &) {
    if (info)
      *info = {};
    return SetBoundaryError(
        error,
        "FCPE checkpoint rejected: bounded allocation could not be satisfied");
  } catch (const std::exception &) {
    if (info)
      *info = {};
    return SetBoundaryError(
        error, "FCPE checkpoint rejected after an importer exception");
  } catch (...) {
    if (info)
      *info = {};
    return SetBoundaryError(
        error, "FCPE checkpoint rejected after an unknown exception");
  }
}

bool FCPEModelPlanner::Build(const FCPECheckpointInfo &checkpoint,
                             const FCPEImportOptions &options,
                             FCPEImportPlan *plan,
                             std::string *error) const {
  try {
    if (!plan)
      return SetError(error, "FCPE import-plan destination is null");
    *plan = {};
    if (options.maximumFrameCount == 0 ||
        options.maximumFrameCount > kFCPEMaximumFrameLimit ||
        options.fixedFrameCount > options.maximumFrameCount) {
      return SetError(error, "FCPE frame specialization/bound is invalid");
    }
    FCPECheckpointInfo validated = checkpoint;
    if (!ValidateCheckpointContract(&validated, error))
      return false;

    plan->archiveValidated = checkpoint.archiveValidated;
    plan->restrictedPickleValidated = checkpoint.pickleValidated;
    plan->tensorContractVerified = validated.tensorContractVerified;
    plan->architectureVerified = validated.architectureVerified;
    plan->pythonExecuted = false;
    plan->pickleCallableExecuted = false;
    plan->fixedFrameCount = options.fixedFrameCount;
    plan->maximumFrameCount = options.maximumFrameCount;
    plan->config = checkpoint.config;

    FCPEGraphBuilder builder(validated, options, plan, error);
    if (!builder.InitializeWeights() || !builder.Build())
      return false;
    if (plan->weights.size() != kExpectedTensorCount ||
        plan->compileRequest.tasks.size() != 58 ||
        plan->operators.size() != plan->compileRequest.tasks.size() ||
        plan->directSPXTaskCount != 58 ||
        plan->backendBlockedTaskCount != 0) {
      return SetError(error, "FCPE graph-plan accounting mismatch");
    }
    plan->graphPlanned = true;
    plan->graph = spx::Compiler{}.Compile(plan->compileRequest);
    if (plan->graph.ops.size() != plan->compileRequest.tasks.size())
      return SetError(error, "BasicX rejected the FCPE CompileRequest");
    plan->graphCompiled = true;

    spx::ScheduleRequest scheduleRequest;
    scheduleRequest.graph = plan->graph;
    scheduleRequest.frameBudgetMs = 20.0f;
    scheduleRequest.maxWorkingSetBytes =
        plan->maximumActivationBytes + plan->canonicalFP16WeightBytes;
    scheduleRequest.preferGraphCapture = 1;
    plan->schedule = spx::Scheduler{}.BuildPlan(scheduleRequest);
    if (plan->schedule.valid == 0 ||
        plan->schedule.nodes.size() != plan->graph.ops.size() ||
        plan->schedule.topologicalOrder.size() != plan->graph.ops.size()) {
      return SetError(error, "BasicX scheduler rejected the FCPE graph: " +
                                 plan->schedule.diagnosticSummary);
    }
    plan->schedulerPlanBuilt = true;

    plan->blockers.push_back(
        "73 Float32 storages are source descriptors only; package compilation "
        "must canonicalize and bind verified FP16 bytes");
    if (options.fixedFrameCount == 0) {
      plan->blockers.push_back(
          "symbolic T is bounded but must be specialized before backend "
          "Prepare");
    }
    plan->blockers.push_back(
        "no Metal/MPSGraph Executor::Prepare was attempted by this safe "
        "import-and-plan stage");
    plan->backendPrepareAttempted = false;
    plan->backendPrepared = false;
    plan->executionReady = false;
    return true;
  } catch (const std::bad_alloc &) {
    if (plan)
      *plan = {};
    return SetBoundaryError(
        error, "FCPE planning rejected: bounded allocation could not be satisfied");
  } catch (const std::exception &) {
    if (plan)
      *plan = {};
    return SetBoundaryError(error,
                            "FCPE planning rejected after a planner exception");
  } catch (...) {
    if (plan)
      *plan = {};
    return SetBoundaryError(
        error, "FCPE planning rejected after an unknown exception");
  }
}

bool FCPEModelImporter::Import(const std::filesystem::path &checkpoint,
                               const FCPEImportOptions &options,
                               FCPEImportPlan *plan,
                               std::string *error) const {
  try {
    FCPECheckpointInfo info;
    if (!InspectCheckpoint(checkpoint, &info, error))
      return false;
    return FCPEModelPlanner{}.Build(info, options, plan, error);
  } catch (const std::bad_alloc &) {
    if (plan)
      *plan = {};
    return SetBoundaryError(
        error, "FCPE import rejected: bounded allocation could not be satisfied");
  } catch (const std::exception &) {
    if (plan)
      *plan = {};
    return SetBoundaryError(error,
                            "FCPE import rejected after an importer exception");
  } catch (...) {
    if (plan)
      *plan = {};
    return SetBoundaryError(error,
                            "FCPE import rejected after an unknown exception");
  }
}

} // namespace auralis
