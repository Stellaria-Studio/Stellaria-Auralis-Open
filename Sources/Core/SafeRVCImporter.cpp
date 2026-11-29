#include "SafeRVCImporter.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <memory>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace auralis {
namespace {

constexpr size_t kMaxPickleBytes = 64u * 1024u * 1024u;
constexpr size_t kMaxStackDepth = 1u << 20;
constexpr uint32_t kMaxMemoIndex = 1u << 20;
constexpr size_t kMaxContainerItems = 1u << 20;
constexpr size_t kMaxTensorRank = 16;
constexpr uint64_t kMaxTensorElements = 1ull << 34;

uint16_t U16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t U32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

int32_t I32(const uint8_t* p) {
    const uint32_t bits = U32(p);
    int32_t value = 0;
    static_assert(sizeof(value) == sizeof(bits));
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

bool CheckedMultiply(uint64_t a, uint64_t b, uint64_t* result) {
    if (!result || (a != 0 && b > std::numeric_limits<uint64_t>::max() / a)) {
        return false;
    }
    *result = a * b;
    return true;
}

bool CheckedAdd(uint64_t a, uint64_t b, uint64_t* result) {
    if (!result || b > std::numeric_limits<uint64_t>::max() - a) return false;
    *result = a + b;
    return true;
}

bool SafeStorageKey(const std::string& key) {
    if (key.empty() || key.size() > 255) return false;
    return std::all_of(key.begin(), key.end(), [](unsigned char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') ||
               (ch >= 'a' && ch <= 'z') || ch == '_' || ch == '-' || ch == '.';
    });
}

bool SafeStorageLocation(const std::string& location) {
    if (location == "cpu" || location == "cuda") return true;
    constexpr const char* prefix = "cuda:";
    if (!location.starts_with(prefix) || location.size() <= 5 ||
        location.size() > 8) {
        return false;
    }
    return std::all_of(location.begin() + 5, location.end(),
                       [](unsigned char ch) { return ch >= '0' && ch <= '9'; });
}

struct Node;
using NodePtr = std::shared_ptr<Node>;

struct Node {
    enum class Kind : uint8_t {
        Boolean,
        Integer,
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

NodePtr MakeString(std::string value) {
    NodePtr node = MakeNode(Node::Kind::String);
    node->string = std::move(value);
    return node;
}

NodePtr FindDictionaryValue(const NodePtr& dictionary, const std::string& key) {
    if (!dictionary || dictionary->kind != Node::Kind::Dictionary) return {};
    for (const auto& [candidate, value] : dictionary->dictionary) {
        if (candidate == key) return value;
    }
    return {};
}

bool ReadIntegerSequence(const NodePtr& node,
                         std::vector<uint64_t>* values,
                         std::string* error) {
    if (!node || !values ||
        (node->kind != Node::Kind::Tuple && node->kind != Node::Kind::List)) {
        if (error) *error = "tensor shape/stride is not an integer sequence";
        return false;
    }
    if (node->sequence.size() > kMaxTensorRank) {
        if (error) *error = "tensor rank exceeds safety limit";
        return false;
    }
    values->clear();
    values->reserve(node->sequence.size());
    for (const NodePtr& item : node->sequence) {
        if (!item || item->kind != Node::Kind::Integer || item->integer < 0) {
            if (error) *error = "negative or non-integer tensor dimension rejected";
            return false;
        }
        values->push_back(static_cast<uint64_t>(item->integer));
    }
    return true;
}

bool ValidateTensorBounds(const RVCTensorDescriptor& tensor, std::string* error) {
    if (tensor.shape.size() != tensor.stride.size() ||
        tensor.shape.size() > kMaxTensorRank) {
        if (error) *error = "tensor shape/stride rank mismatch";
        return false;
    }

    uint64_t elementCount = 1;
    bool empty = false;
    for (uint64_t dimension : tensor.shape) {
        if (dimension == 0) empty = true;
        if (!CheckedMultiply(elementCount, dimension, &elementCount) ||
            elementCount > kMaxTensorElements) {
            if (error) *error = "tensor element count exceeds safety limit";
            return false;
        }
    }
    if (empty) elementCount = 0;
    if (tensor.storageOffset > tensor.storageElementCount) {
        if (error) *error = "tensor storage offset is out of bounds";
        return false;
    }
    if (elementCount == 0) return true;

    uint64_t maximumIndex = tensor.storageOffset;
    for (size_t i = 0; i < tensor.shape.size(); ++i) {
        uint64_t extent = 0;
        if (!CheckedMultiply(tensor.shape[i] - 1, tensor.stride[i], &extent) ||
            !CheckedAdd(maximumIndex, extent, &maximumIndex)) {
            if (error) *error = "tensor stride calculation overflow";
            return false;
        }
    }
    if (maximumIndex >= tensor.storageElementCount) {
        if (error) *error = "tensor descriptor exceeds its declared storage";
        return false;
    }
    return true;
}

bool ConvertConfig(const NodePtr& node,
                   RVCConfigValue* value,
                   std::unordered_set<const Node*>* active,
                   size_t depth,
                   std::string* error) {
    if (!node || !value || !active || depth > 32) {
        if (error) *error = "RVC config nesting exceeds safety limit";
        return false;
    }
    switch (node->kind) {
        case Node::Kind::Integer:
            value->kind = RVCConfigValue::Kind::Integer;
            value->integer = node->integer;
            return true;
        case Node::Kind::Boolean:
            value->kind = RVCConfigValue::Kind::Boolean;
            value->boolean = node->boolean;
            return true;
        case Node::Kind::String:
            value->kind = RVCConfigValue::Kind::String;
            value->string = node->string;
            return true;
        case Node::Kind::List:
        case Node::Kind::Tuple: {
            if (!active->insert(node.get()).second) {
                if (error) *error = "cyclic RVC config rejected";
                return false;
            }
            value->kind = RVCConfigValue::Kind::List;
            value->list.clear();
            value->list.reserve(node->sequence.size());
            for (const NodePtr& item : node->sequence) {
                RVCConfigValue converted;
                if (!ConvertConfig(item, &converted, active, depth + 1, error)) {
                    active->erase(node.get());
                    return false;
                }
                value->list.push_back(std::move(converted));
            }
            active->erase(node.get());
            return true;
        }
        default:
            if (error) *error = "callable or tensor object found in RVC config";
            return false;
    }
}

class PickleVM {
public:
    PickleVM(const std::vector<uint8_t>& bytes,
             RVCModelInfo* info,
             std::string* error)
        : m_bytes(bytes), m_info(info), m_error(error) {}

    bool Run() {
        if (!m_info || m_bytes.empty() || m_bytes.size() > kMaxPickleBytes) {
            return Fail("pickle payload is empty or exceeds safety limit");
        }
        if (m_bytes.size() < 3 || m_bytes[0] != 0x80 || m_bytes[1] != 2) {
            return Fail("only pickle protocol 2 is accepted");
        }

        while (m_cursor < m_bytes.size() && !m_stopped) {
            const uint8_t opcode = m_bytes[m_cursor++];
            if (!Execute(opcode)) return false;
            if (m_stack.size() > kMaxStackDepth) {
                return Fail("pickle stack exceeds safety limit");
            }
        }
        if (!m_stopped) return Fail("pickle STOP opcode is missing");
        if (m_cursor != m_bytes.size()) return Fail("trailing data after pickle STOP rejected");
        if (m_stack.size() != 1 || m_stack.front().marker || !m_stack.front().value) {
            return Fail("pickle did not produce exactly one root object");
        }
        return RestoreRoot(m_stack.front().value);
    }

private:
    struct StackEntry {
        bool marker = false;
        NodePtr value;
    };

    bool Fail(const std::string& message) {
        if (m_error) *m_error = message;
        return false;
    }

    bool Need(size_t count) {
        if (count > m_bytes.size() - m_cursor) {
            return Fail("truncated pickle payload rejected");
        }
        return true;
    }

    bool Push(NodePtr value) {
        if (!value) return Fail("pickle attempted to push a null value");
        m_stack.push_back({false, std::move(value)});
        return true;
    }

    bool PopValue(NodePtr* value) {
        if (!value || m_stack.empty() || m_stack.back().marker) {
            return Fail("pickle stack underflow or misplaced MARK");
        }
        *value = std::move(m_stack.back().value);
        m_stack.pop_back();
        return true;
    }

    bool FindLastMarker(size_t* index) {
        if (!index) return false;
        for (size_t i = m_stack.size(); i > 0; --i) {
            if (m_stack[i - 1].marker) {
                *index = i - 1;
                return true;
            }
        }
        return Fail("pickle container opcode is missing MARK");
    }

    bool ReadLine(std::string* value) {
        if (!value) return false;
        const size_t begin = m_cursor;
        while (m_cursor < m_bytes.size() && m_bytes[m_cursor] != '\n') ++m_cursor;
        if (m_cursor >= m_bytes.size()) return Fail("truncated pickle GLOBAL rejected");
        value->assign(reinterpret_cast<const char*>(m_bytes.data() + begin),
                      m_cursor - begin);
        ++m_cursor;
        return true;
    }

    bool StoreMemo(uint32_t index) {
        if (index > kMaxMemoIndex || m_stack.empty() || m_stack.back().marker ||
            !m_stack.back().value) {
            return Fail("invalid pickle memo write rejected");
        }
        if (m_memo.size() <= index) m_memo.resize(static_cast<size_t>(index) + 1);
        m_memo[index] = m_stack.back().value;
        return true;
    }

    bool LoadMemo(uint32_t index) {
        if (index >= m_memo.size() || !m_memo[index]) {
            return Fail("pickle references an undefined memo entry");
        }
        return Push(m_memo[index]);
    }

    bool MakeTuple(size_t count) {
        if (m_stack.size() < count) return Fail("pickle tuple stack underflow");
        NodePtr tuple = MakeNode(Node::Kind::Tuple);
        tuple->sequence.resize(count);
        for (size_t i = count; i > 0; --i) {
            if (!PopValue(&tuple->sequence[i - 1])) return false;
        }
        return Push(std::move(tuple));
    }

    bool MakeMarkedTuple() {
        size_t marker = 0;
        if (!FindLastMarker(&marker)) return false;
        NodePtr tuple = MakeNode(Node::Kind::Tuple);
        tuple->sequence.reserve(m_stack.size() - marker - 1);
        for (size_t i = marker + 1; i < m_stack.size(); ++i) {
            if (m_stack[i].marker || !m_stack[i].value) {
                return Fail("nested MARK escaped a pickle tuple");
            }
            tuple->sequence.push_back(m_stack[i].value);
        }
        m_stack.resize(marker);
        return Push(std::move(tuple));
    }

    bool AppendItems() {
        size_t marker = 0;
        if (!FindLastMarker(&marker) || marker == 0 ||
            m_stack[marker - 1].marker || !m_stack[marker - 1].value ||
            m_stack[marker - 1].value->kind != Node::Kind::List) {
            return Fail("pickle APPENDS target is not a list");
        }
        NodePtr list = m_stack[marker - 1].value;
        const size_t incoming = m_stack.size() - marker - 1;
        if (list->sequence.size() + incoming > kMaxContainerItems) {
            return Fail("pickle list exceeds safety limit");
        }
        for (size_t i = marker + 1; i < m_stack.size(); ++i) {
            if (m_stack[i].marker || !m_stack[i].value) {
                return Fail("nested MARK escaped pickle APPENDS");
            }
            list->sequence.push_back(m_stack[i].value);
        }
        m_stack.resize(marker);
        return true;
    }

    bool SetItems() {
        size_t marker = 0;
        if (!FindLastMarker(&marker) || marker == 0 ||
            m_stack[marker - 1].marker || !m_stack[marker - 1].value ||
            m_stack[marker - 1].value->kind != Node::Kind::Dictionary) {
            return Fail("pickle SETITEMS target is not a dictionary");
        }
        const size_t incoming = m_stack.size() - marker - 1;
        if ((incoming & 1u) != 0) return Fail("pickle SETITEMS has an odd item count");
        NodePtr dictionary = m_stack[marker - 1].value;
        if (dictionary->dictionary.size() + incoming / 2 > kMaxContainerItems) {
            return Fail("pickle dictionary exceeds safety limit");
        }
        for (size_t i = marker + 1; i < m_stack.size(); i += 2) {
            const StackEntry& key = m_stack[i];
            const StackEntry& value = m_stack[i + 1];
            if (key.marker || value.marker || !key.value || !value.value ||
                key.value->kind != Node::Kind::String) {
                return Fail("pickle dictionary key is not a string");
            }
            auto found = std::find_if(
                dictionary->dictionary.begin(), dictionary->dictionary.end(),
                [&](const auto& item) { return item.first == key.value->string; });
            if (found == dictionary->dictionary.end()) {
                dictionary->dictionary.emplace_back(key.value->string, value.value);
            } else {
                found->second = value.value;
            }
        }
        m_stack.resize(marker);
        return true;
    }

    bool PersistentStorage() {
        NodePtr persistentID;
        if (!PopValue(&persistentID)) return false;
        if (!persistentID || persistentID->kind != Node::Kind::Tuple ||
            persistentID->sequence.size() != 5) {
            return Fail("unknown pickle persistent ID rejected");
        }
        const auto& values = persistentID->sequence;
        if (!values[0] || values[0]->kind != Node::Kind::String ||
            values[0]->string != "storage" ||
            !values[1] || values[1]->kind != Node::Kind::Global ||
            !values[2] || values[2]->kind != Node::Kind::String ||
            !values[3] || values[3]->kind != Node::Kind::String ||
            !SafeStorageLocation(values[3]->string) ||
            !values[4] || values[4]->kind != Node::Kind::Integer ||
            values[4]->integer < 0 || !SafeStorageKey(values[2]->string)) {
            return Fail("malformed tensor storage descriptor rejected");
        }

        RVCTensorDType dtype;
        if (values[1]->string == "torch HalfStorage") {
            dtype = RVCTensorDType::Float16;
        } else if (values[1]->string == "torch FloatStorage") {
            dtype = RVCTensorDType::Float32;
        } else if (values[1]->string == "torch IntStorage") {
            dtype = RVCTensorDType::Int32;
        } else if (values[1]->string == "torch LongStorage") {
            dtype = RVCTensorDType::Int64;
        } else {
            return Fail("unsupported tensor storage type rejected");
        }

        NodePtr storage = MakeNode(Node::Kind::Storage);
        storage->tensor.storageKey = values[2]->string;
        storage->tensor.storageLocation = values[3]->string;
        storage->tensor.dtype = dtype;
        storage->tensor.storageElementCount =
            static_cast<uint64_t>(values[4]->integer);
        return Push(std::move(storage));
    }

    bool RebuildTensor(const std::string& callable, const NodePtr& args) {
        if (!args || args->kind != Node::Kind::Tuple) {
            return Fail("pickle REDUCE arguments are not a tuple");
        }
        const bool version2 = callable == "torch._utils _rebuild_tensor_v2";
        const size_t expected = version2 ? 6 : 4;
        if (args->sequence.size() != expected) {
            return Fail("tensor rebuild argument count is invalid");
        }
        const NodePtr& storage = args->sequence[0];
        const NodePtr& offset = args->sequence[1];
        if (!storage || storage->kind != Node::Kind::Storage ||
            !offset || offset->kind != Node::Kind::Integer || offset->integer < 0) {
            return Fail("tensor rebuild storage/offset is invalid");
        }

        RVCTensorDescriptor descriptor = storage->tensor;
        descriptor.storageOffset = static_cast<uint64_t>(offset->integer);
        if (!ReadIntegerSequence(args->sequence[2], &descriptor.shape, m_error) ||
            !ReadIntegerSequence(args->sequence[3], &descriptor.stride, m_error)) {
            return false;
        }
        if (version2) {
            if (!args->sequence[4] ||
                args->sequence[4]->kind != Node::Kind::Boolean) {
                return Fail("tensor requires_grad flag is invalid");
            }
            descriptor.requiresGrad = args->sequence[4]->boolean;
            if (!args->sequence[5] ||
                args->sequence[5]->kind != Node::Kind::Dictionary) {
                return Fail("tensor backward-hook container is invalid");
            }
        }
        if (!ValidateTensorBounds(descriptor, m_error)) return false;
        NodePtr tensor = MakeNode(Node::Kind::Tensor);
        tensor->tensor = std::move(descriptor);
        return Push(std::move(tensor));
    }

    bool Reduce() {
        NodePtr args;
        NodePtr callable;
        if (!PopValue(&args) || !PopValue(&callable)) return false;
        if (!callable || callable->kind != Node::Kind::Global) {
            return Fail("pickle REDUCE callable is not an approved GLOBAL");
        }
        if (callable->string == "collections OrderedDict") {
            if (!args || args->kind != Node::Kind::Tuple || !args->sequence.empty()) {
                return Fail("OrderedDict constructor arguments rejected");
            }
            return Push(MakeNode(Node::Kind::Dictionary));
        }
        if (callable->string == "torch._utils _rebuild_tensor" ||
            callable->string == "torch._utils _rebuild_tensor_v2") {
            return RebuildTensor(callable->string, args);
        }
        if (callable->string == "torch._utils _rebuild_parameter") {
            if (!args || args->kind != Node::Kind::Tuple ||
                args->sequence.size() != 3 || !args->sequence[0] ||
                args->sequence[0]->kind != Node::Kind::Tensor ||
                !args->sequence[1] ||
                args->sequence[1]->kind != Node::Kind::Boolean ||
                !args->sequence[2] ||
                args->sequence[2]->kind != Node::Kind::Dictionary) {
                return Fail("_rebuild_parameter arguments rejected");
            }
            NodePtr parameter = MakeNode(Node::Kind::Tensor);
            parameter->tensor = args->sequence[0]->tensor;
            parameter->tensor.requiresGrad = args->sequence[1]->boolean;
            return Push(std::move(parameter));
        }
        return Fail("pickle REDUCE callable rejected");
    }

    bool Execute(uint8_t opcode) {
        static const std::set<std::string> allowedGlobals = {
            "collections OrderedDict",
            "torch HalfStorage",
            "torch FloatStorage",
            "torch IntStorage",
            "torch LongStorage",
            "torch._utils _rebuild_tensor",
            "torch._utils _rebuild_tensor_v2",
            "torch._utils _rebuild_parameter",
        };

        switch (opcode) {
            case 0x80: { // PROTO
                if (m_cursor != 1 || !Need(1) || m_bytes[m_cursor++] != 2) {
                    return Fail("only one leading pickle protocol-2 header is accepted");
                }
                return true;
            }
            case '.': // STOP
                m_stopped = true;
                return true;
            case 'c': { // GLOBAL
                std::string module;
                std::string name;
                if (!ReadLine(&module) || !ReadLine(&name)) return false;
                const std::string global = module + " " + name;
                if (!allowedGlobals.contains(global)) {
                    return Fail("unsafe pickle GLOBAL rejected: " + global);
                }
                if (std::find(m_info->globals.begin(), m_info->globals.end(), global) ==
                    m_info->globals.end()) {
                    m_info->globals.push_back(global);
                }
                NodePtr node = MakeNode(Node::Kind::Global);
                node->string = global;
                return Push(std::move(node));
            }
            case 'X': { // BINUNICODE
                if (!Need(4)) return false;
                const uint32_t length = U32(m_bytes.data() + m_cursor);
                m_cursor += 4;
                if (length > (1u << 20) || !Need(length)) {
                    return Fail("pickle string is truncated or exceeds safety limit");
                }
                std::string value(
                    reinterpret_cast<const char*>(m_bytes.data() + m_cursor), length);
                m_cursor += length;
                return Push(MakeString(std::move(value)));
            }
            case 'J': { // BININT
                if (!Need(4)) return false;
                const int32_t value = I32(m_bytes.data() + m_cursor);
                m_cursor += 4;
                return Push(MakeInteger(value));
            }
            case 'K': { // BININT1
                if (!Need(1)) return false;
                return Push(MakeInteger(m_bytes[m_cursor++]));
            }
            case 'M': { // BININT2
                if (!Need(2)) return false;
                const uint16_t value = U16(m_bytes.data() + m_cursor);
                m_cursor += 2;
                return Push(MakeInteger(value));
            }
            case 'q': { // BINPUT
                if (!Need(1)) return false;
                return StoreMemo(m_bytes[m_cursor++]);
            }
            case 'r': { // LONG_BINPUT
                if (!Need(4)) return false;
                const uint32_t index = U32(m_bytes.data() + m_cursor);
                m_cursor += 4;
                return StoreMemo(index);
            }
            case 'h': { // BINGET
                if (!Need(1)) return false;
                return LoadMemo(m_bytes[m_cursor++]);
            }
            case 'j': { // LONG_BINGET
                if (!Need(4)) return false;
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
            case 0x89:
                return Push(MakeBoolean(false));
            case 'e':
                return AppendItems();
            case 'u':
                return SetItems();
            case 'Q':
                return PersistentStorage();
            case 'R':
                return Reduce();
            default: {
                std::ostringstream message;
                message << "unknown or unsafe pickle opcode rejected: 0x"
                        << std::hex << static_cast<unsigned>(opcode);
                return Fail(message.str());
            }
        }
    }

    bool RestoreRoot(const NodePtr& root) {
        if (!root || root->kind != Node::Kind::Dictionary) {
            return Fail("RVC checkpoint root must be an OrderedDict/dictionary");
        }
        const NodePtr weights = FindDictionaryValue(root, "weight");
        const NodePtr config = FindDictionaryValue(root, "config");
        const NodePtr sampleRate = FindDictionaryValue(root, "sr");
        const NodePtr f0 = FindDictionaryValue(root, "f0");
        const NodePtr version = FindDictionaryValue(root, "version");
        if (!weights || weights->kind != Node::Kind::Dictionary ||
            !config || config->kind != Node::Kind::List ||
            !sampleRate || (sampleRate->kind != Node::Kind::String &&
                            sampleRate->kind != Node::Kind::Integer)) {
            return Fail("checkpoint is missing typed RVC weight/config/sr roots");
        }

        if (sampleRate->kind == Node::Kind::Integer) {
            if (sampleRate->integer != 32000 && sampleRate->integer != 40000 &&
                sampleRate->integer != 48000)
                return Fail("RVC integer sample rate is unsupported");
            m_info->sampleRate = std::to_string(sampleRate->integer / 1000) + "k";
        } else {
            m_info->sampleRate = sampleRate->string;
        }
        if (version) {
            if (version->kind != Node::Kind::String) {
                return Fail("RVC version root has the wrong type");
            }
            m_info->version = version->string;
        }
        if (f0) {
            if (f0->kind == Node::Kind::Boolean) {
                m_info->usesF0 = f0->boolean;
            } else if (f0->kind == Node::Kind::Integer &&
                       (f0->integer == 0 || f0->integer == 1)) {
                m_info->usesF0 = f0->integer != 0;
            } else {
                return Fail("RVC f0 root must be boolean or 0/1");
            }
        }

        std::unordered_set<const Node*> active;
        m_info->config.clear();
        m_info->config.reserve(config->sequence.size());
        for (const NodePtr& item : config->sequence) {
            RVCConfigValue converted;
            if (!ConvertConfig(item, &converted, &active, 0, m_error)) return false;
            m_info->config.push_back(std::move(converted));
        }

        std::unordered_set<std::string> names;
        m_info->tensors.clear();
        m_info->tensors.reserve(weights->dictionary.size());
        for (const auto& [name, value] : weights->dictionary) {
            if (name.empty() || name.size() > 4096 || !value ||
                value->kind != Node::Kind::Tensor || !names.insert(name).second) {
                return Fail("RVC weight dictionary contains an invalid tensor entry");
            }
            RVCTensorDescriptor descriptor = value->tensor;
            descriptor.name = name;
            if (!ValidateTensorBounds(descriptor, m_error)) return false;
            m_info->tensors.push_back(std::move(descriptor));
        }
        if (m_info->tensors.empty()) return Fail("RVC weight dictionary is empty");
        return true;
    }

    const std::vector<uint8_t>& m_bytes;
    RVCModelInfo* m_info = nullptr;
    std::string* m_error = nullptr;
    size_t m_cursor = 0;
    bool m_stopped = false;
    std::vector<StackEntry> m_stack;
    std::vector<NodePtr> m_memo;
};

} // namespace

const char* ToString(RVCTensorDType dtype) {
    switch (dtype) {
        case RVCTensorDType::Float16: return "float16";
        case RVCTensorDType::Float32: return "float32";
        case RVCTensorDType::Int32: return "int32";
        case RVCTensorDType::Int64: return "int64";
    }
    return "unknown";
}

uint32_t ByteWidth(RVCTensorDType dtype) {
    switch (dtype) {
        case RVCTensorDType::Float16: return 2;
        case RVCTensorDType::Float32: return 4;
        case RVCTensorDType::Int32: return 4;
        case RVCTensorDType::Int64: return 8;
    }
    return 0;
}

bool SafeRVCImporter::Inspect(const std::filesystem::path& checkpoint,
                              RVCModelInfo* info,
                              std::string* error) {
    if (!info) {
        if (error) *error = "model-info destination is null";
        return false;
    }
    *info = {};
    if (checkpoint.extension() == ".yuan") {
        if (error) *error = ".yuan is a private DRM format and is intentionally unsupported";
        return false;
    }
    if (checkpoint.extension() != ".pth") {
        if (error) *error = "only standard RVC .pth checkpoints are accepted";
        return false;
    }
    if (!m_archive.Open(checkpoint, error)) return false;
    const ZipEntry* pickleEntry = m_archive.FindSuffix("/data.pkl");
    if (!pickleEntry) {
        if (error) *error = "PyTorch data.pkl is missing";
        return false;
    }
    std::vector<uint8_t> pickle;
    if (!m_archive.Read(*pickleEntry, &pickle, error) ||
        !ScanPickle(pickle, info, error)) {
        return false;
    }

    info->name = checkpoint.stem().string();
    std::unordered_map<std::string, const ZipEntry*> storages;
    for (const ZipEntry& entry : m_archive.Entries()) {
        const size_t marker = entry.name.rfind("/data/");
        if (marker == std::string::npos || entry.name.empty() ||
            entry.name.back() == '/') {
            continue;
        }
        const std::string key = entry.name.substr(marker + 6);
        if (!SafeStorageKey(key) || key.find('/') != std::string::npos ||
            !storages.emplace(key, &entry).second) {
            if (error) *error = "duplicate or unsafe tensor storage entry rejected";
            return false;
        }
        ++info->tensorStorageCount;
        if (!CheckedAdd(info->tensorBytes, entry.uncompressedSize,
                        &info->tensorBytes)) {
            if (error) *error = "tensor storage byte count overflow";
            return false;
        }
    }

    std::unordered_map<std::string, std::pair<RVCTensorDType, uint64_t>> declarations;
    for (const RVCTensorDescriptor& tensor : info->tensors) {
        const auto found = storages.find(tensor.storageKey);
        if (found == storages.end()) {
            if (error) *error = "tensor references missing storage: " + tensor.storageKey;
            return false;
        }
        uint64_t expectedBytes = 0;
        if (!CheckedMultiply(tensor.storageElementCount, ByteWidth(tensor.dtype),
                             &expectedBytes) ||
            found->second->uncompressedSize != expectedBytes) {
            if (error) *error = "tensor storage size does not match pickle descriptor: " +
                                tensor.storageKey;
            return false;
        }
        const auto [declared, inserted] = declarations.emplace(
            tensor.storageKey,
            std::make_pair(tensor.dtype, tensor.storageElementCount));
        if (!inserted &&
            (declared->second.first != tensor.dtype ||
             declared->second.second != tensor.storageElementCount)) {
            if (error) *error = "inconsistent shared tensor storage descriptor rejected";
            return false;
        }
    }

    // Early RVC v1 checkpoints commonly omit the explicit "version" key.
    if (info->version.empty() && !info->sampleRate.empty()) info->version = "v1";
    if (info->version != "v1" && info->version != "v2") {
        if (error) *error = "checkpoint is not a supported RVC v1/v2 model";
        return false;
    }
    if (info->sampleRate != "32k" && info->sampleRate != "40k" &&
        info->sampleRate != "48k") {
        if (error) *error = "checkpoint sample rate is unsupported";
        return false;
    }
    info->contentDimensions = info->version == "v2" ? 768u : 256u;
    return true;
}

bool SafeRVCImporter::InspectPicklePayload(const std::vector<uint8_t>& pickle,
                                           RVCModelInfo* info,
                                           std::string* error) const {
    if (!info) {
        if (error) *error = "model-info destination is null";
        return false;
    }
    *info = {};
    return ScanPickle(pickle, info, error);
}

bool SafeRVCImporter::ScanPickle(const std::vector<uint8_t>& pickle,
                                 RVCModelInfo* info,
                                 std::string* error) const {
    return PickleVM(pickle, info, error).Run();
}

} // namespace auralis
