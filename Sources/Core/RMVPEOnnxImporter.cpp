#include "RMVPEOnnxImporter.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace auralis {
namespace {

constexpr uint64_t kMaxModelBytes = 4ull * 1024ull * 1024ull * 1024ull;
constexpr uint64_t kMaxStringBytes = 1ull * 1024ull * 1024ull;
constexpr uint64_t kMaxNodes = 1ull << 20;
constexpr uint64_t kMaxTensors = 1ull << 20;
constexpr uint64_t kMaxAttributesPerNode = 4096;
constexpr uint64_t kMaxNodeEdges = 1ull << 16;
constexpr uint64_t kMaxRank = 32;
constexpr uint64_t kMaxElements = 1ull << 38;
constexpr uint64_t kMaxAttributeItems = 1ull << 20;
constexpr uint64_t kMaxSmallConstantBytes = 4096;

bool CheckedAdd(uint64_t lhs, uint64_t rhs, uint64_t *result) {
  if (!result || rhs > std::numeric_limits<uint64_t>::max() - lhs) {
    return false;
  }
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

bool SafeString(std::string_view value) {
  return value.size() <= kMaxStringBytes &&
         std::none_of(value.begin(), value.end(),
                      [](unsigned char byte) { return byte == 0; });
}

bool ReadAt(std::ifstream &stream, uint64_t offset, void *destination,
            size_t byteCount) {
  if (offset >
          static_cast<uint64_t>(std::numeric_limits<std::streamoff>::max()) ||
      byteCount >
          static_cast<size_t>(std::numeric_limits<std::streamsize>::max())) {
    return false;
  }
  stream.clear();
  stream.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
  if (!stream)
    return false;
  if (byteCount == 0)
    return true;
  stream.read(static_cast<char *>(destination),
              static_cast<std::streamsize>(byteCount));
  return stream && static_cast<size_t>(stream.gcount()) == byteCount;
}

class WireReader {
public:
  WireReader() = default;
  WireReader(std::ifstream *stream, uint64_t begin, uint64_t end,
             std::string *error)
      : m_stream(stream), m_position(begin), m_end(end), m_error(error) {}

  bool Empty() const { return m_position == m_end; }
  uint64_t Position() const { return m_position; }
  uint64_t End() const { return m_end; }
  std::ifstream *Stream() const { return m_stream; }
  std::string *Error() const { return m_error; }

  bool ReadTag(uint32_t *field, uint8_t *wire) {
    uint64_t tag = 0;
    if (!ReadVarint(&tag) || tag == 0) {
      return Fail("invalid zero protobuf tag");
    }
    const uint64_t field64 = tag >> 3;
    const uint64_t wire64 = tag & 7;
    if (field64 == 0 || field64 > 0x1fffffffull ||
        (wire64 != 0 && wire64 != 1 && wire64 != 2 && wire64 != 5)) {
      return Fail("unsupported or out-of-range protobuf tag");
    }
    *field = static_cast<uint32_t>(field64);
    *wire = static_cast<uint8_t>(wire64);
    return true;
  }

  bool ReadVarint(uint64_t *value) {
    if (!value)
      return Fail("null protobuf varint destination");
    uint64_t result = 0;
    uint32_t bytes = 0;
    for (; bytes < 10; ++bytes) {
      uint8_t byte = 0;
      if (!ReadByte(&byte))
        return false;
      if (bytes == 9 && byte > 1) {
        return Fail("protobuf varint overflows uint64");
      }
      result |= static_cast<uint64_t>(byte & 0x7f) << (bytes * 7);
      if ((byte & 0x80) == 0) {
        ++bytes;
        uint32_t minimumBytes = 1;
        uint64_t remaining = result;
        while (remaining >= 0x80) {
          remaining >>= 7;
          ++minimumBytes;
        }
        if (bytes != minimumBytes) {
          return Fail("non-canonical protobuf varint rejected");
        }
        *value = result;
        return true;
      }
    }
    return Fail("unterminated protobuf varint");
  }

  bool ReadFixed32(uint32_t *value) {
    std::array<uint8_t, 4> bytes{};
    if (!ReadBytes(bytes.data(), bytes.size()))
      return false;
    *value = static_cast<uint32_t>(bytes[0]) |
             (static_cast<uint32_t>(bytes[1]) << 8) |
             (static_cast<uint32_t>(bytes[2]) << 16) |
             (static_cast<uint32_t>(bytes[3]) << 24);
    return true;
  }

  bool ReadFixed64(uint64_t *value) {
    std::array<uint8_t, 8> bytes{};
    if (!ReadBytes(bytes.data(), bytes.size()))
      return false;
    uint64_t result = 0;
    for (uint32_t index = 0; index < bytes.size(); ++index) {
      result |= static_cast<uint64_t>(bytes[index]) << (index * 8);
    }
    *value = result;
    return true;
  }

  bool ReadLengthRange(uint64_t *begin, uint64_t *end) {
    uint64_t length = 0;
    if (!ReadVarint(&length) || length > m_end - m_position) {
      return Fail("protobuf length-delimited field exceeds its parent");
    }
    *begin = m_position;
    *end = m_position + length;
    m_position = *end;
    return true;
  }

  bool ReadString(std::string *value) {
    uint64_t begin = 0;
    uint64_t end = 0;
    if (!ReadLengthRange(&begin, &end) || end - begin > kMaxStringBytes) {
      return Fail("protobuf string exceeds the safety limit");
    }
    value->assign(static_cast<size_t>(end - begin), '\0');
    if (!ReadAt(*m_stream, begin, value->data(), value->size()) ||
        !SafeString(*value)) {
      return Fail("protobuf string is invalid");
    }
    return true;
  }

  bool SkipField(uint8_t wire) {
    if (wire == 0) {
      uint64_t ignored = 0;
      return ReadVarint(&ignored);
    }
    if (wire == 1)
      return Skip(8);
    if (wire == 2) {
      uint64_t begin = 0;
      uint64_t end = 0;
      return ReadLengthRange(&begin, &end);
    }
    if (wire == 5)
      return Skip(4);
    return Fail("unsupported protobuf wire type");
  }

private:
  bool ReadByte(uint8_t *value) {
    if (m_position >= m_end) {
      return Fail("truncated protobuf field");
    }
    if (m_position < m_bufferBegin ||
        m_position >= m_bufferBegin + m_bufferSize) {
      m_bufferBegin = m_position;
      m_bufferSize = static_cast<size_t>(
          std::min<uint64_t>(m_buffer.size(), m_end - m_position));
      if (!ReadAt(*m_stream, m_bufferBegin, m_buffer.data(), m_bufferSize)) {
        return Fail("cannot read protobuf source bytes");
      }
    }
    *value = m_buffer[static_cast<size_t>(m_position - m_bufferBegin)];
    ++m_position;
    return true;
  }

  bool ReadBytes(void *destination, size_t byteCount) {
    if (byteCount > m_end - m_position ||
        !ReadAt(*m_stream, m_position, destination, byteCount)) {
      return Fail("fixed-width protobuf field is truncated");
    }
    m_position += byteCount;
    return true;
  }

  bool Skip(uint64_t byteCount) {
    if (byteCount > m_end - m_position) {
      return Fail("protobuf field skip exceeds its parent");
    }
    m_position += byteCount;
    return true;
  }

  bool Fail(const char *message) {
    if (m_error && m_error->empty())
      *m_error = message;
    return false;
  }

  std::ifstream *m_stream = nullptr;
  uint64_t m_position = 0;
  uint64_t m_end = 0;
  std::string *m_error = nullptr;
  std::array<uint8_t, 65536> m_buffer{};
  uint64_t m_bufferBegin = std::numeric_limits<uint64_t>::max();
  size_t m_bufferSize = 0;
};

bool ExpectWire(uint8_t actual, uint8_t expected, std::string_view field,
                std::string *error) {
  if (actual == expected)
    return true;
  if (error && error->empty()) {
    *error = "ONNX " + std::string(field) + " has the wrong protobuf wire type";
  }
  return false;
}

bool Child(WireReader *parent, WireReader *child) {
  uint64_t begin = 0;
  uint64_t end = 0;
  if (!parent || !child || !parent->ReadLengthRange(&begin, &end)) {
    return false;
  }
  *child = WireReader(parent->Stream(), begin, end, parent->Error());
  return true;
}

uint32_t ElementByteWidth(uint32_t type) {
  switch (type) {
  case 1:
    return 4; // FLOAT
  case 2:
    return 1; // UINT8
  case 3:
    return 1; // INT8
  case 4:
    return 2; // UINT16
  case 5:
    return 2; // INT16
  case 6:
    return 4; // INT32
  case 7:
    return 8; // INT64
  case 9:
    return 1; // BOOL
  case 10:
    return 2; // FLOAT16
  case 11:
    return 8; // DOUBLE
  case 12:
    return 4; // UINT32
  case 13:
    return 8; // UINT64
  case 14:
    return 8; // COMPLEX64
  case 15:
    return 16; // COMPLEX128
  case 16:
    return 2; // BFLOAT16
  default:
    return 0;
  }
}

spx::TensorDataType ToSPXType(uint32_t type) {
  switch (type) {
  case 1:
    return spx::TensorDataType::Float32;
  case 2:
    return spx::TensorDataType::UInt8;
  case 3:
    return spx::TensorDataType::Int8;
  case 4:
    return spx::TensorDataType::UInt16;
  case 5:
    return spx::TensorDataType::Int16;
  case 6:
    return spx::TensorDataType::Int32;
  case 7:
    return spx::TensorDataType::Int64;
  case 9:
    return spx::TensorDataType::UInt8;
  case 10:
    return spx::TensorDataType::Float16;
  case 12:
    return spx::TensorDataType::UInt32;
  default:
    return spx::TensorDataType::Unknown;
  }
}

bool IsFloatingONNXType(uint32_t type) {
  return type == 1 || type == 10 || type == 11 || type == 16;
}

bool ComputeElements(RMVPEOnnxTensorPlan *tensor, bool dynamicAllowed,
                     std::string *error) {
  if (tensor->shape.size() > kMaxRank) {
    if (error)
      *error = "ONNX tensor rank exceeds the safety limit";
    return false;
  }
  uint64_t count = 1;
  bool dynamic = false;
  bool empty = false;
  for (int64_t dimension : tensor->shape) {
    if (dimension < 0) {
      dynamic = true;
      continue;
    }
    empty = empty || dimension == 0;
    if (!CheckedMultiply(count, static_cast<uint64_t>(dimension), &count) ||
        count > kMaxElements) {
      if (error)
        *error = "ONNX tensor element count exceeds safety limit";
      return false;
    }
  }
  if (dynamic && !dynamicAllowed) {
    if (error)
      *error = "ONNX initializer has a dynamic dimension";
    return false;
  }
  tensor->dynamicShape = dynamic;
  tensor->elementCount = dynamic ? 0 : (empty ? 0 : count);
  return true;
}

struct ParserState {
  std::filesystem::path source;
  std::filesystem::path sourceDirectory;
  RMVPEOnnxImportPlan *plan = nullptr;
  std::unordered_map<std::string, uint32_t> tensorByName;
  std::unordered_set<std::string> initializerNames;
  std::unordered_set<std::string> graphInputNames;
  std::unordered_set<std::string> graphOutputNames;
  std::unordered_set<std::string> valueInfoNames;
};

bool ShapesCompatible(const RMVPEOnnxTensorPlan &lhs,
                      const RMVPEOnnxTensorPlan &rhs) {
  if (!lhs.shapeKnown || !rhs.shapeKnown)
    return true;
  if (lhs.shape.size() != rhs.shape.size())
    return false;
  for (size_t index = 0; index < lhs.shape.size(); ++index) {
    if (lhs.shape[index] >= 0 && rhs.shape[index] >= 0 &&
        lhs.shape[index] != rhs.shape[index]) {
      return false;
    }
  }
  return true;
}

bool AddOrMergeTensor(ParserState *state, RMVPEOnnxTensorPlan tensor,
                      uint32_t *tensorIndex, std::string *error) {
  if (!state || !state->plan || tensor.name.empty()) {
    if (error)
      *error = "ONNX tensor has no name";
    return false;
  }
  const auto existing = state->tensorByName.find(tensor.name);
  if (existing == state->tensorByName.end()) {
    if (state->plan->tensors.size() >= kMaxTensors) {
      if (error)
        *error = "ONNX tensor count exceeds safety limit";
      return false;
    }
    const uint32_t index = static_cast<uint32_t>(state->plan->tensors.size());
    state->tensorByName.emplace(tensor.name, index);
    state->plan->tensors.push_back(std::move(tensor));
    if (tensorIndex)
      *tensorIndex = index;
    return true;
  }

  RMVPEOnnxTensorPlan &destination = state->plan->tensors[existing->second];
  if (destination.initializer && tensor.initializer &&
      !destination.constantAttribute && !tensor.constantAttribute) {
    if (error)
      *error = "duplicate ONNX initializer name rejected";
    return false;
  }
  if (destination.onnxDataType != 0 && tensor.onnxDataType != 0 &&
      destination.onnxDataType != tensor.onnxDataType) {
    if (error)
      *error = "ONNX tensor annotations disagree on data type";
    return false;
  }
  if (!ShapesCompatible(destination, tensor)) {
    if (error)
      *error = "ONNX tensor annotations disagree on shape";
    return false;
  }
  if (destination.onnxDataType == 0) {
    destination.onnxDataType = tensor.onnxDataType;
    destination.sourceDataType = tensor.sourceDataType;
    destination.executionDataType = tensor.executionDataType;
  }
  if (!destination.shapeKnown && tensor.shapeKnown) {
    destination.shape = std::move(tensor.shape);
    destination.symbolicDimensions = std::move(tensor.symbolicDimensions);
    destination.elementCount = tensor.elementCount;
    destination.dynamicShape = tensor.dynamicShape;
    destination.shapeKnown = true;
  }
  if (tensor.initializer) {
    destination.initializer = true;
    destination.constantAttribute =
        destination.constantAttribute || tensor.constantAttribute;
    destination.sourceSlices = std::move(tensor.sourceSlices);
    destination.encodedSourceBytes = tensor.encodedSourceBytes;
  }
  destination.graphInput = destination.graphInput || tensor.graphInput;
  destination.graphOutput = destination.graphOutput || tensor.graphOutput;
  if (tensorIndex)
    *tensorIndex = existing->second;
  return true;
}

bool ParseDimension(WireReader *reader, int64_t *value, std::string *symbolic,
                    std::string *error) {
  bool alternative = false;
  while (!reader->Empty()) {
    uint32_t field = 0;
    uint8_t wire = 0;
    if (!reader->ReadTag(&field, &wire))
      return false;
    if (field == 1) {
      if (alternative || !ExpectWire(wire, 0, "shape dimension", error)) {
        if (error && error->empty()) {
          *error = "ONNX shape dimension has multiple alternatives";
        }
        return false;
      }
      uint64_t dimension = 0;
      if (!reader->ReadVarint(&dimension) ||
          dimension >
              static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
        if (error)
          *error = "ONNX shape dimension is invalid";
        return false;
      }
      *value = static_cast<int64_t>(dimension);
      alternative = true;
    } else if (field == 2) {
      if (alternative || !ExpectWire(wire, 2, "symbolic dimension", error) ||
          !reader->ReadString(symbolic) || symbolic->empty()) {
        if (error && error->empty()) {
          *error = "ONNX symbolic dimension is invalid";
        }
        return false;
      }
      *value = -1;
      alternative = true;
    } else if (!reader->SkipField(wire)) {
      return false;
    }
  }
  if (!alternative)
    *value = -1;
  return true;
}

bool ParseShape(WireReader *reader, RMVPEOnnxTensorPlan *tensor,
                std::string *error) {
  while (!reader->Empty()) {
    uint32_t field = 0;
    uint8_t wire = 0;
    if (!reader->ReadTag(&field, &wire))
      return false;
    if (field == 1) {
      if (!ExpectWire(wire, 2, "shape dimension", error) ||
          tensor->shape.size() >= kMaxRank) {
        if (error && error->empty()) {
          *error = "ONNX tensor rank exceeds safety limit";
        }
        return false;
      }
      WireReader child;
      int64_t dimension = -1;
      std::string symbolic;
      if (!Child(reader, &child) ||
          !ParseDimension(&child, &dimension, &symbolic, error)) {
        return false;
      }
      tensor->shape.push_back(dimension);
      tensor->symbolicDimensions.push_back(std::move(symbolic));
    } else if (!reader->SkipField(wire)) {
      return false;
    }
  }
  return true;
}

bool ParseTensorType(WireReader *reader, RMVPEOnnxTensorPlan *tensor,
                     std::string *error) {
  bool foundType = false;
  bool foundShape = false;
  while (!reader->Empty()) {
    uint32_t field = 0;
    uint8_t wire = 0;
    if (!reader->ReadTag(&field, &wire))
      return false;
    if (field == 1) {
      uint64_t type = 0;
      if (foundType || !ExpectWire(wire, 0, "tensor element type", error) ||
          !reader->ReadVarint(&type) ||
          type > std::numeric_limits<uint32_t>::max()) {
        if (error && error->empty()) {
          *error = "ONNX tensor element type is invalid";
        }
        return false;
      }
      tensor->onnxDataType = static_cast<uint32_t>(type);
      tensor->sourceDataType = ToSPXType(tensor->onnxDataType);
      foundType = true;
    } else if (field == 2) {
      if (foundShape || !ExpectWire(wire, 2, "tensor shape", error)) {
        if (error && error->empty()) {
          *error = "duplicate ONNX tensor shape rejected";
        }
        return false;
      }
      WireReader child;
      if (!Child(reader, &child) || !ParseShape(&child, tensor, error)) {
        return false;
      }
      foundShape = true;
    } else if (!reader->SkipField(wire)) {
      return false;
    }
  }
  return foundType;
}

bool ParseTypeProto(WireReader *reader, RMVPEOnnxTensorPlan *tensor,
                    std::string *error) {
  bool foundTensor = false;
  while (!reader->Empty()) {
    uint32_t field = 0;
    uint8_t wire = 0;
    if (!reader->ReadTag(&field, &wire))
      return false;
    if (field == 1) {
      if (foundTensor || !ExpectWire(wire, 2, "tensor type", error)) {
        if (error && error->empty()) {
          *error = "ONNX value has duplicate tensor types";
        }
        return false;
      }
      WireReader child;
      if (!Child(reader, &child) || !ParseTensorType(&child, tensor, error)) {
        return false;
      }
      foundTensor = true;
    } else if (!reader->SkipField(wire)) {
      return false;
    }
  }
  return foundTensor;
}

bool ParseValueInfo(WireReader *reader, RMVPEOnnxTensorPlan *tensor,
                    std::string *error) {
  bool foundType = false;
  bool foundName = false;
  while (!reader->Empty()) {
    uint32_t field = 0;
    uint8_t wire = 0;
    if (!reader->ReadTag(&field, &wire))
      return false;
    if (field == 1) {
      if (foundName || !ExpectWire(wire, 2, "value name", error) ||
          !reader->ReadString(&tensor->name) || tensor->name.empty()) {
        if (error && error->empty()) {
          *error = "duplicate or invalid ONNX value name";
        }
        return false;
      }
      foundName = true;
    } else if (field == 2) {
      if (foundType || !ExpectWire(wire, 2, "value type", error)) {
        if (error && error->empty()) {
          *error = "ONNX value has duplicate type annotations";
        }
        return false;
      }
      WireReader child;
      if (!Child(reader, &child) || !ParseTypeProto(&child, tensor, error)) {
        return false;
      }
      foundType = true;
    } else if (!reader->SkipField(wire)) {
      return false;
    }
  }
  if (tensor->name.empty() || !foundType || tensor->onnxDataType == 0 ||
      tensor->sourceDataType == spx::TensorDataType::Unknown ||
      !ComputeElements(tensor, true, error)) {
    if (error && error->empty()) {
      *error = "ONNX graph value lacks a supported typed name";
    }
    return false;
  }
  tensor->shapeKnown = true;
  return true;
}

bool CountPackedVarints(WireReader *reader, uint64_t *count,
                        std::string *error) {
  uint64_t result = 0;
  while (!reader->Empty()) {
    uint64_t ignored = 0;
    if (!reader->ReadVarint(&ignored) ||
        result == std::numeric_limits<uint64_t>::max()) {
      if (error && error->empty()) {
        *error = "ONNX packed integer payload is invalid";
      }
      return false;
    }
    ++result;
  }
  *count = result;
  return true;
}

bool ParseExternalEntry(WireReader *reader,
                        std::map<std::string, std::string> *entries,
                        std::string *error) {
  std::string key;
  std::string value;
  bool hasKey = false;
  bool hasValue = false;
  while (!reader->Empty()) {
    uint32_t field = 0;
    uint8_t wire = 0;
    if (!reader->ReadTag(&field, &wire))
      return false;
    if (field == 1) {
      if (hasKey || !ExpectWire(wire, 2, "external-data key", error) ||
          !reader->ReadString(&key)) {
        return false;
      }
      hasKey = true;
    } else if (field == 2) {
      if (hasValue || !ExpectWire(wire, 2, "external-data value", error) ||
          !reader->ReadString(&value)) {
        return false;
      }
      hasValue = true;
    } else if (!reader->SkipField(wire)) {
      return false;
    }
  }
  if (!hasKey || !hasValue || key.empty() ||
      !entries->emplace(key, value).second) {
    if (error)
      *error = "duplicate or empty ONNX external-data key";
    return false;
  }
  return true;
}

bool ParseDecimal(std::string_view text, uint64_t *value) {
  if (text.empty())
    return false;
  uint64_t parsed = 0;
  const auto result =
      std::from_chars(text.data(), text.data() + text.size(), parsed);
  if (result.ec != std::errc{} || result.ptr != text.data() + text.size()) {
    return false;
  }
  *value = parsed;
  return true;
}

bool SafeRelativePath(const std::filesystem::path &path) {
  if (path.empty() || path.is_absolute() || path.has_root_path())
    return false;
  for (const auto &component : path) {
    if (component == ".." || component == "." || component.empty()) {
      return false;
    }
  }
  return true;
}

bool PathWithin(const std::filesystem::path &root,
                const std::filesystem::path &candidate) {
  auto rootIterator = root.begin();
  auto candidateIterator = candidate.begin();
  for (; rootIterator != root.end(); ++rootIterator, ++candidateIterator) {
    if (candidateIterator == candidate.end() ||
        *candidateIterator != *rootIterator) {
      return false;
    }
  }
  return true;
}

bool FinalizeExternalTensor(ParserState *state,
                            const std::map<std::string, std::string> &entries,
                            uint64_t expectedBytes, RMVPEOnnxTensorPlan *tensor,
                            std::string *error) {
  static const std::set<std::string> allowed{"location", "offset", "length",
                                             "checksum"};
  for (const auto &[key, value] : entries) {
    (void)value;
    if (!allowed.contains(key)) {
      if (error)
        *error = "unknown ONNX external-data key rejected";
      return false;
    }
  }
  if (entries.contains("checksum")) {
    if (error) {
      *error = "ONNX external checksum cannot be verified by this importer";
    }
    return false;
  }
  const auto locationEntry = entries.find("location");
  if (locationEntry == entries.end()) {
    if (error)
      *error = "ONNX external tensor has no location";
    return false;
  }
  const std::filesystem::path relative(locationEntry->second);
  if (!SafeRelativePath(relative)) {
    if (error)
      *error = "unsafe ONNX external tensor path rejected";
    return false;
  }
  uint64_t offset = 0;
  uint64_t length = expectedBytes;
  if (const auto found = entries.find("offset"); found != entries.end()) {
    if (!ParseDecimal(found->second, &offset)) {
      if (error)
        *error = "ONNX external tensor offset is invalid";
      return false;
    }
  }
  if (const auto found = entries.find("length"); found != entries.end()) {
    if (!ParseDecimal(found->second, &length)) {
      if (error)
        *error = "ONNX external tensor length is invalid";
      return false;
    }
  }
  if (length != expectedBytes) {
    if (error) {
      *error = "ONNX external tensor length does not match shape and dtype";
    }
    return false;
  }

  std::error_code canonicalError;
  const auto canonicalRoot =
      std::filesystem::weakly_canonical(state->sourceDirectory, canonicalError);
  if (canonicalError) {
    if (error)
      *error = "cannot canonicalize ONNX model directory";
    return false;
  }
  const auto canonicalFile = std::filesystem::weakly_canonical(
      state->sourceDirectory / relative, canonicalError);
  if (canonicalError || !PathWithin(canonicalRoot, canonicalFile)) {
    if (error)
      *error = "ONNX external tensor escapes model directory";
    return false;
  }
  const uint64_t fileBytes =
      std::filesystem::file_size(canonicalFile, canonicalError);
  uint64_t end = 0;
  if (canonicalError || !CheckedAdd(offset, length, &end) || end > fileBytes ||
      fileBytes > kMaxModelBytes) {
    if (error)
      *error = "ONNX external tensor range is out of bounds";
    return false;
  }
  tensor->sourceSlices.push_back({relative.lexically_normal().generic_string(),
                                  offset, length, tensor->elementCount,
                                  RMVPEOnnxDataEncoding::RawLittleEndian});
  tensor->encodedSourceBytes = length;
  state->plan->externalDataUsed = true;
  return true;
}

bool ParseTensorProto(WireReader *reader, ParserState *state,
                      bool allowAnonymous, RMVPEOnnxTensorPlan *tensor,
                      std::string *error) {
  std::vector<int64_t> dimensions;
  std::vector<RMVPEOnnxDataSlice> slices;
  std::map<std::string, std::string> externalEntries;
  std::optional<RMVPEOnnxDataEncoding> payloadEncoding;
  uint64_t payloadElements = 0;
  bool rawData = false;
  bool hasElementType = false;
  bool hasName = false;
  uint64_t rawBytes = 0;
  uint64_t dataLocation = 0;
  bool hasDataLocation = false;

  auto setEncoding = [&](RMVPEOnnxDataEncoding encoding) -> bool {
    if (payloadEncoding && *payloadEncoding != encoding) {
      if (error) {
        *error = "ONNX initializer mixes incompatible payload fields";
      }
      return false;
    }
    payloadEncoding = encoding;
    return true;
  };
  auto addScalarSlice = [&](uint64_t begin, RMVPEOnnxDataEncoding encoding) {
    slices.push_back({"", begin, reader->Position() - begin, 1, encoding});
    ++payloadElements;
  };

  while (!reader->Empty()) {
    uint32_t field = 0;
    uint8_t wire = 0;
    if (!reader->ReadTag(&field, &wire))
      return false;
    if (field == 1) {
      if (wire == 0) {
        uint64_t dimension = 0;
        if (!reader->ReadVarint(&dimension) ||
            dimension >
                static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) ||
            dimensions.size() >= kMaxRank) {
          if (error)
            *error = "ONNX initializer dimension is invalid";
          return false;
        }
        dimensions.push_back(static_cast<int64_t>(dimension));
      } else if (wire == 2) {
        WireReader packed;
        if (!Child(reader, &packed))
          return false;
        while (!packed.Empty()) {
          uint64_t dimension = 0;
          if (!packed.ReadVarint(&dimension) ||
              dimension >
                  static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) ||
              dimensions.size() >= kMaxRank) {
            if (error) {
              *error = "ONNX packed initializer dimensions are invalid";
            }
            return false;
          }
          dimensions.push_back(static_cast<int64_t>(dimension));
        }
      } else {
        return ExpectWire(wire, 0, "initializer dimensions", error);
      }
    } else if (field == 2) {
      uint64_t type = 0;
      if (hasElementType ||
          !ExpectWire(wire, 0, "initializer element type", error) ||
          !reader->ReadVarint(&type) ||
          type > std::numeric_limits<uint32_t>::max()) {
        if (error && error->empty()) {
          *error = "duplicate or invalid ONNX initializer element type";
        }
        return false;
      }
      tensor->onnxDataType = static_cast<uint32_t>(type);
      tensor->sourceDataType = ToSPXType(tensor->onnxDataType);
      hasElementType = true;
    } else if (field == 8) {
      if (hasName || !ExpectWire(wire, 2, "initializer name", error) ||
          !reader->ReadString(&tensor->name)) {
        if (error && error->empty()) {
          *error = "duplicate ONNX initializer name field";
        }
        return false;
      }
      hasName = true;
    } else if (field == 9) {
      if (rawData || !ExpectWire(wire, 2, "initializer raw_data", error)) {
        if (error && error->empty()) {
          *error = "duplicate ONNX raw_data field rejected";
        }
        return false;
      }
      uint64_t begin = 0;
      uint64_t end = 0;
      if (!reader->ReadLengthRange(&begin, &end) ||
          !setEncoding(RMVPEOnnxDataEncoding::RawLittleEndian)) {
        return false;
      }
      rawData = true;
      rawBytes = end - begin;
      slices.push_back(
          {"", begin, rawBytes, 0, RMVPEOnnxDataEncoding::RawLittleEndian});
    } else if (field == 4 || field == 5 || field == 7 || field == 10 ||
               field == 11) {
      const bool fixed32 = field == 4;
      const bool fixed64 = field == 10;
      const RMVPEOnnxDataEncoding packedEncoding =
          field == 4    ? RMVPEOnnxDataEncoding::PackedFloat32
          : field == 5  ? RMVPEOnnxDataEncoding::PackedInt32Varint
          : field == 7  ? RMVPEOnnxDataEncoding::PackedInt64Varint
          : field == 10 ? RMVPEOnnxDataEncoding::PackedFloat64
                        : RMVPEOnnxDataEncoding::PackedUInt64Varint;
      const RMVPEOnnxDataEncoding scalarEncoding =
          field == 4    ? RMVPEOnnxDataEncoding::ScalarFloat32
          : field == 5  ? RMVPEOnnxDataEncoding::ScalarInt32Varint
          : field == 7  ? RMVPEOnnxDataEncoding::ScalarInt64Varint
          : field == 10 ? RMVPEOnnxDataEncoding::ScalarFloat64
                        : RMVPEOnnxDataEncoding::ScalarUInt64Varint;
      if (wire == 2) {
        uint64_t begin = 0;
        uint64_t end = 0;
        if (!reader->ReadLengthRange(&begin, &end) ||
            !setEncoding(packedEncoding)) {
          return false;
        }
        const uint64_t bytes = end - begin;
        uint64_t count = 0;
        if (fixed32 || fixed64) {
          const uint64_t width = fixed32 ? 4 : 8;
          if (bytes % width != 0) {
            if (error) {
              *error = "packed ONNX fixed-width tensor is misaligned";
            }
            return false;
          }
          count = bytes / width;
        } else {
          WireReader packed(reader->Stream(), begin, end, error);
          if (!CountPackedVarints(&packed, &count, error)) {
            return false;
          }
        }
        slices.push_back({"", begin, bytes, count, packedEncoding});
        if (!CheckedAdd(payloadElements, count, &payloadElements)) {
          if (error)
            *error = "ONNX typed payload count overflow";
          return false;
        }
      } else if ((fixed32 && wire == 5) || (fixed64 && wire == 1) ||
                 ((!fixed32 && !fixed64) && wire == 0)) {
        const uint64_t begin = reader->Position();
        if (!setEncoding(scalarEncoding))
          return false;
        if (fixed32) {
          uint32_t ignored = 0;
          if (!reader->ReadFixed32(&ignored))
            return false;
        } else if (fixed64) {
          uint64_t ignored = 0;
          if (!reader->ReadFixed64(&ignored))
            return false;
        } else {
          uint64_t ignored = 0;
          if (!reader->ReadVarint(&ignored))
            return false;
        }
        addScalarSlice(begin, scalarEncoding);
      } else {
        if (error)
          *error = "ONNX typed tensor payload has wrong wire type";
        return false;
      }
    } else if (field == 6) {
      if (error)
        *error = "ONNX string tensor payload is unsupported";
      return false;
    } else if (field == 13) {
      if (!ExpectWire(wire, 2, "external_data entry", error)) {
        return false;
      }
      WireReader child;
      if (!Child(reader, &child) ||
          !ParseExternalEntry(&child, &externalEntries, error)) {
        return false;
      }
    } else if (field == 14) {
      if (hasDataLocation || !ExpectWire(wire, 0, "data_location", error) ||
          !reader->ReadVarint(&dataLocation)) {
        if (error && error->empty()) {
          *error = "duplicate ONNX data_location rejected";
        }
        return false;
      }
      hasDataLocation = true;
    } else if (!reader->SkipField(wire)) {
      return false;
    }
  }

  tensor->shape = std::move(dimensions);
  tensor->symbolicDimensions.resize(tensor->shape.size());
  tensor->initializer = true;
  if ((!allowAnonymous && tensor->name.empty()) || tensor->onnxDataType == 0 ||
      tensor->sourceDataType == spx::TensorDataType::Unknown ||
      ElementByteWidth(tensor->onnxDataType) == 0 ||
      !ComputeElements(tensor, false, error)) {
    if (error && error->empty()) {
      *error = "ONNX initializer lacks supported typed metadata";
    }
    return false;
  }
  tensor->shapeKnown = true;

  uint64_t expectedBytes = 0;
  if (!CheckedMultiply(tensor->elementCount,
                       ElementByteWidth(tensor->onnxDataType),
                       &expectedBytes)) {
    if (error)
      *error = "ONNX initializer byte count overflow";
    return false;
  }
  const bool external = dataLocation == 1 || !externalEntries.empty();
  if (dataLocation > 1 ||
      (external && (!hasDataLocation || dataLocation != 1)) ||
      (!external && hasDataLocation && dataLocation != 0)) {
    if (error)
      *error = "ONNX external data_location is inconsistent";
    return false;
  }
  if (external) {
    if (rawData || payloadEncoding) {
      if (error) {
        *error = "ONNX tensor mixes embedded and external payload data";
      }
      return false;
    }
    if (!FinalizeExternalTensor(state, externalEntries, expectedBytes, tensor,
                                error)) {
      return false;
    }
  } else if (rawData) {
    if (rawBytes != expectedBytes) {
      if (error) {
        *error = "ONNX initializer raw bytes do not match shape and dtype";
      }
      return false;
    }
    slices.front().elementCount = tensor->elementCount;
    tensor->sourceSlices = std::move(slices);
    tensor->encodedSourceBytes = rawBytes;
  } else if (payloadEncoding) {
    if (payloadElements != tensor->elementCount) {
      if (error) {
        *error = "ONNX typed initializer count does not match its shape";
      }
      return false;
    }
    tensor->sourceSlices = std::move(slices);
    for (const auto &slice : tensor->sourceSlices) {
      if (!CheckedAdd(tensor->encodedSourceBytes, slice.byteLength,
                      &tensor->encodedSourceBytes)) {
        if (error)
          *error = "ONNX initializer source byte overflow";
        return false;
      }
    }
  } else if (tensor->elementCount != 0) {
    if (error)
      *error = "ONNX initializer has no tensor payload";
    return false;
  }
  return true;
}

bool ParseFloat(WireReader *reader, double *value) {
  uint32_t bits = 0;
  if (!reader->ReadFixed32(&bits))
    return false;
  *value = static_cast<double>(std::bit_cast<float>(bits));
  return std::isfinite(*value);
}

bool ParseAttribute(WireReader *reader, ParserState *state, uint32_t nodeIndex,
                    uint32_t attributeIndex, RMVPEOnnxAttribute *attribute,
                    std::string *error) {
  std::optional<RMVPEOnnxAttributeKind> observedKind;
  uint64_t declaredType = 0;
  bool hasDeclaredType = false;
  bool hasName = false;
  bool hasSingularValue = false;
  auto observe = [&](RMVPEOnnxAttributeKind kind) -> bool {
    if (observedKind && *observedKind != kind) {
      if (error)
        *error = "ONNX attribute mixes incompatible value kinds";
      return false;
    }
    observedKind = kind;
    return true;
  };

  while (!reader->Empty()) {
    uint32_t field = 0;
    uint8_t wire = 0;
    if (!reader->ReadTag(&field, &wire))
      return false;
    if (field == 1) {
      if (hasName || !ExpectWire(wire, 2, "attribute name", error) ||
          !reader->ReadString(&attribute->name) || attribute->name.empty()) {
        return false;
      }
      hasName = true;
    } else if (field == 20) {
      if (hasDeclaredType || !ExpectWire(wire, 0, "attribute type", error) ||
          !reader->ReadVarint(&declaredType)) {
        if (error && error->empty()) {
          *error = "duplicate ONNX attribute type rejected";
        }
        return false;
      }
      hasDeclaredType = true;
    } else if (field == 2) {
      if (hasSingularValue || !ExpectWire(wire, 5, "float attribute", error) ||
          !observe(RMVPEOnnxAttributeKind::Float) ||
          !ParseFloat(reader, &attribute->floatValue)) {
        if (error && error->empty()) {
          *error = "non-finite ONNX float attribute rejected";
        }
        return false;
      }
      hasSingularValue = true;
    } else if (field == 3) {
      uint64_t integer = 0;
      if (hasSingularValue ||
          !ExpectWire(wire, 0, "integer attribute", error) ||
          !observe(RMVPEOnnxAttributeKind::Integer) ||
          !reader->ReadVarint(&integer)) {
        return false;
      }
      attribute->integerValue = static_cast<int64_t>(integer);
      hasSingularValue = true;
    } else if (field == 4) {
      if (hasSingularValue || !ExpectWire(wire, 2, "string attribute", error) ||
          !observe(RMVPEOnnxAttributeKind::String) ||
          !reader->ReadString(&attribute->stringValue)) {
        return false;
      }
      hasSingularValue = true;
    } else if (field == 5) {
      if (hasSingularValue || !ExpectWire(wire, 2, "tensor attribute", error) ||
          !observe(RMVPEOnnxAttributeKind::Tensor)) {
        return false;
      }
      WireReader child;
      RMVPEOnnxTensorPlan tensor;
      if (!Child(reader, &child) ||
          !ParseTensorProto(&child, state, true, &tensor, error)) {
        return false;
      }
      tensor.constantAttribute = true;
      tensor.name = "@attribute." + std::to_string(nodeIndex) + "." +
                    std::to_string(attributeIndex) + "." + attribute->name;
      if (!AddOrMergeTensor(state, std::move(tensor), &attribute->tensorIndex,
                            error)) {
        return false;
      }
      hasSingularValue = true;
    } else if (field == 7) {
      if (!observe(RMVPEOnnxAttributeKind::FloatList))
        return false;
      if (wire == 5) {
        double value = 0.0;
        if (!ParseFloat(reader, &value))
          return false;
        attribute->floatValues.push_back(value);
      } else if (wire == 2) {
        WireReader child;
        if (!Child(reader, &child) ||
            (child.End() - child.Position()) % 4 != 0) {
          if (error && error->empty()) {
            *error = "packed ONNX float attribute is misaligned";
          }
          return false;
        }
        while (!child.Empty()) {
          double value = 0.0;
          if (!ParseFloat(&child, &value))
            return false;
          attribute->floatValues.push_back(value);
        }
      } else {
        return ExpectWire(wire, 5, "float-list attribute", error);
      }
      if (attribute->floatValues.size() > kMaxAttributeItems) {
        if (error)
          *error = "ONNX float attribute list is too large";
        return false;
      }
    } else if (field == 8) {
      if (!observe(RMVPEOnnxAttributeKind::IntegerList))
        return false;
      if (wire == 0) {
        uint64_t value = 0;
        if (!reader->ReadVarint(&value))
          return false;
        attribute->integerValues.push_back(static_cast<int64_t>(value));
      } else if (wire == 2) {
        WireReader child;
        if (!Child(reader, &child))
          return false;
        while (!child.Empty()) {
          uint64_t value = 0;
          if (!child.ReadVarint(&value))
            return false;
          attribute->integerValues.push_back(static_cast<int64_t>(value));
        }
      } else {
        return ExpectWire(wire, 0, "integer-list attribute", error);
      }
      if (attribute->integerValues.size() > kMaxAttributeItems) {
        if (error)
          *error = "ONNX integer attribute list is too large";
        return false;
      }
    } else if (field == 9 || field == 10 || field == 11 || field == 14 ||
               field == 15 || field == 22 || field == 23) {
      if (error) {
        *error = "ONNX repeated string/tensor/graph/type attribute is not "
                 "accepted by the RMVPE importer";
      }
      return false;
    } else if (field == 6) {
      if (error) {
        *error = "ONNX graph-valued attribute is not accepted by RMVPE";
      }
      return false;
    } else if (!reader->SkipField(wire)) {
      return false;
    }
  }

  if (attribute->name.empty() || !observedKind) {
    if (error)
      *error = "ONNX attribute lacks a typed name/value";
    return false;
  }
  attribute->kind = *observedKind;
  if (hasDeclaredType) {
    const uint64_t expected =
        *observedKind == RMVPEOnnxAttributeKind::Float       ? 1
        : *observedKind == RMVPEOnnxAttributeKind::Integer   ? 2
        : *observedKind == RMVPEOnnxAttributeKind::String    ? 3
        : *observedKind == RMVPEOnnxAttributeKind::Tensor    ? 4
        : *observedKind == RMVPEOnnxAttributeKind::FloatList ? 6
                                                             : 7;
    if (declaredType != expected) {
      if (error)
        *error = "ONNX attribute declared type disagrees with payload";
      return false;
    }
  }
  return true;
}

bool ParseNode(WireReader *reader, ParserState *state, uint32_t nodeIndex,
               RMVPEOnnxNodePlan *node, std::string *error) {
  std::unordered_set<std::string> attributeNames;
  bool hasName = false;
  bool hasOpType = false;
  bool hasDomain = false;
  while (!reader->Empty()) {
    uint32_t field = 0;
    uint8_t wire = 0;
    if (!reader->ReadTag(&field, &wire))
      return false;
    if (field == 1 || field == 2) {
      std::string edge;
      if (!ExpectWire(wire, 2, field == 1 ? "node input" : "node output",
                      error) ||
          !reader->ReadString(&edge)) {
        return false;
      }
      auto &edges = field == 1 ? node->inputs : node->outputs;
      if (edges.size() >= kMaxNodeEdges) {
        if (error)
          *error = "ONNX node edge count exceeds safety limit";
        return false;
      }
      edges.push_back(std::move(edge));
    } else if (field == 3) {
      if (hasName || !ExpectWire(wire, 2, "node name", error) ||
          !reader->ReadString(&node->name)) {
        return false;
      }
      hasName = true;
    } else if (field == 4) {
      if (hasOpType || !ExpectWire(wire, 2, "node op_type", error) ||
          !reader->ReadString(&node->opType) || node->opType.empty()) {
        return false;
      }
      hasOpType = true;
    } else if (field == 5) {
      if (!ExpectWire(wire, 2, "node attribute", error) ||
          node->attributes.size() >= kMaxAttributesPerNode) {
        if (error && error->empty()) {
          *error = "ONNX node attribute count exceeds safety limit";
        }
        return false;
      }
      WireReader child;
      RMVPEOnnxAttribute attribute;
      if (!Child(reader, &child) ||
          !ParseAttribute(&child, state, nodeIndex,
                          static_cast<uint32_t>(node->attributes.size()),
                          &attribute, error) ||
          !attributeNames.insert(attribute.name).second) {
        if (error && error->empty()) {
          *error = "duplicate ONNX node attribute rejected";
        }
        return false;
      }
      node->attributes.push_back(std::move(attribute));
    } else if (field == 7) {
      if (hasDomain || !ExpectWire(wire, 2, "node domain", error) ||
          !reader->ReadString(&node->domain)) {
        return false;
      }
      hasDomain = true;
    } else if (!reader->SkipField(wire)) {
      return false;
    }
  }
  if (node->opType.empty() || node->outputs.empty()) {
    if (error)
      *error = "ONNX node lacks an operator or output";
    return false;
  }
  node->onnxIndex = nodeIndex;
  if (node->name.empty()) {
    node->name = "rmvpe.node." + std::to_string(nodeIndex) + "." + node->opType;
  }

  if (node->opType == "Constant") {
    if (node->outputs.size() != 1) {
      if (error)
        *error = "ONNX Constant must have exactly one output";
      return false;
    }
    const auto value =
        std::find_if(node->attributes.begin(), node->attributes.end(),
                     [](const RMVPEOnnxAttribute &attribute) {
                       return attribute.name == "value" &&
                              attribute.kind == RMVPEOnnxAttributeKind::Tensor;
                     });
    if (value != node->attributes.end()) {
      if (value->tensorIndex >= state->plan->tensors.size()) {
        if (error)
          *error = "ONNX Constant tensor index is invalid";
        return false;
      }
      RMVPEOnnxTensorPlan &tensor = state->plan->tensors[value->tensorIndex];
      const std::string oldName = tensor.name;
      if (state->tensorByName.contains(node->outputs.front())) {
        if (error) {
          *error = "ONNX Constant output conflicts with an existing value";
        }
        return false;
      }
      state->tensorByName.erase(oldName);
      tensor.name = node->outputs.front();
      state->tensorByName.emplace(tensor.name, value->tensorIndex);
    }
  }
  return true;
}

bool ParseOpset(WireReader *reader, RMVPEOnnxOpset *opset, std::string *error) {
  bool version = false;
  bool domain = false;
  while (!reader->Empty()) {
    uint32_t field = 0;
    uint8_t wire = 0;
    if (!reader->ReadTag(&field, &wire))
      return false;
    if (field == 1) {
      if (domain || !ExpectWire(wire, 2, "opset domain", error) ||
          !reader->ReadString(&opset->domain)) {
        return false;
      }
      domain = true;
    } else if (field == 2) {
      if (version || !ExpectWire(wire, 0, "opset version", error) ||
          !reader->ReadVarint(&opset->version)) {
        if (error && error->empty()) {
          *error = "duplicate ONNX opset version rejected";
        }
        return false;
      }
      version = true;
    } else if (!reader->SkipField(wire)) {
      return false;
    }
  }
  if (!version || opset->version == 0) {
    if (error)
      *error = "ONNX opset has no positive version";
    return false;
  }
  return true;
}

bool ParseGraph(WireReader *reader, ParserState *state, std::string *error) {
  bool graphName = false;
  std::unordered_set<std::string> nodeNames;
  while (!reader->Empty()) {
    uint32_t field = 0;
    uint8_t wire = 0;
    if (!reader->ReadTag(&field, &wire))
      return false;
    if (field == 1) {
      if (!ExpectWire(wire, 2, "graph node", error) ||
          state->plan->nodes.size() >= kMaxNodes) {
        if (error && error->empty()) {
          *error = "ONNX node count exceeds safety limit";
        }
        return false;
      }
      WireReader child;
      RMVPEOnnxNodePlan node;
      if (!Child(reader, &child) ||
          !ParseNode(&child, state,
                     static_cast<uint32_t>(state->plan->nodes.size()), &node,
                     error) ||
          !nodeNames.insert(node.name).second) {
        if (error && error->empty()) {
          *error = "duplicate ONNX node name rejected";
        }
        return false;
      }
      state->plan->nodes.push_back(std::move(node));
    } else if (field == 2) {
      if (graphName || !ExpectWire(wire, 2, "graph name", error) ||
          !reader->ReadString(&state->plan->graphName)) {
        if (error && error->empty()) {
          *error = "duplicate ONNX graph name rejected";
        }
        return false;
      }
      graphName = true;
    } else if (field == 5) {
      if (!ExpectWire(wire, 2, "graph initializer", error)) {
        return false;
      }
      WireReader child;
      RMVPEOnnxTensorPlan tensor;
      if (!Child(reader, &child) ||
          !ParseTensorProto(&child, state, false, &tensor, error) ||
          !state->initializerNames.insert(tensor.name).second ||
          !AddOrMergeTensor(state, std::move(tensor), nullptr, error)) {
        if (error && error->empty()) {
          *error = "duplicate ONNX initializer name rejected";
        }
        return false;
      }
    } else if (field == 11 || field == 12 || field == 13) {
      if (!ExpectWire(wire, 2, "graph value info", error)) {
        return false;
      }
      WireReader child;
      RMVPEOnnxTensorPlan tensor;
      if (!Child(reader, &child) || !ParseValueInfo(&child, &tensor, error)) {
        return false;
      }
      std::unordered_set<std::string> *names =
          field == 11   ? &state->graphInputNames
          : field == 12 ? &state->graphOutputNames
                        : &state->valueInfoNames;
      if (!names->insert(tensor.name).second) {
        if (error)
          *error = "duplicate ONNX graph value name rejected";
        return false;
      }
      tensor.graphInput = field == 11;
      tensor.graphOutput = field == 12;
      if (!AddOrMergeTensor(state, std::move(tensor), nullptr, error)) {
        return false;
      }
    } else if (field == 15) {
      if (error) {
        *error = "ONNX sparse initializers are not accepted by RMVPE";
      }
      return false;
    } else if (!reader->SkipField(wire)) {
      return false;
    }
  }
  if (state->plan->nodes.empty() || state->graphInputNames.empty() ||
      state->graphOutputNames.empty()) {
    if (error)
      *error = "ONNX graph has no nodes, inputs or outputs";
    return false;
  }
  return true;
}

bool ParseModel(WireReader *reader, ParserState *state, std::string *error) {
  bool irVersion = false;
  bool graph = false;
  bool producerName = false;
  bool producerVersion = false;
  std::set<std::string> opsetDomains;
  while (!reader->Empty()) {
    uint32_t field = 0;
    uint8_t wire = 0;
    if (!reader->ReadTag(&field, &wire))
      return false;
    if (field == 1) {
      if (irVersion || !ExpectWire(wire, 0, "IR version", error) ||
          !reader->ReadVarint(&state->plan->irVersion)) {
        if (error && error->empty()) {
          *error = "duplicate ONNX IR version rejected";
        }
        return false;
      }
      irVersion = true;
    } else if (field == 2) {
      if (producerName || !ExpectWire(wire, 2, "producer name", error) ||
          !reader->ReadString(&state->plan->producerName)) {
        return false;
      }
      producerName = true;
    } else if (field == 3) {
      if (producerVersion || !ExpectWire(wire, 2, "producer version", error) ||
          !reader->ReadString(&state->plan->producerVersion)) {
        return false;
      }
      producerVersion = true;
    } else if (field == 7) {
      if (graph || !ExpectWire(wire, 2, "model graph", error)) {
        if (error && error->empty()) {
          *error = "duplicate ONNX model graph rejected";
        }
        return false;
      }
      WireReader child;
      if (!Child(reader, &child) || !ParseGraph(&child, state, error)) {
        return false;
      }
      graph = true;
    } else if (field == 8) {
      if (!ExpectWire(wire, 2, "opset import", error))
        return false;
      WireReader child;
      RMVPEOnnxOpset opset;
      if (!Child(reader, &child) || !ParseOpset(&child, &opset, error) ||
          !opsetDomains.insert(opset.domain).second) {
        if (error && error->empty()) {
          *error = "duplicate ONNX opset domain rejected";
        }
        return false;
      }
      state->plan->opsets.push_back(std::move(opset));
    } else if (field == 20 || field == 25) {
      if (error) {
        *error = "ONNX training/function bodies are not accepted by RMVPE";
      }
      return false;
    } else if (!reader->SkipField(wire)) {
      return false;
    }
  }
  if (!irVersion || state->plan->irVersion == 0 || !graph ||
      state->plan->opsets.empty()) {
    if (error)
      *error = "ONNX model lacks IR, graph or opset metadata";
    return false;
  }
  return true;
}

const RMVPEOnnxAttribute *FindAttribute(const RMVPEOnnxNodePlan &node,
                                        std::string_view name) {
  const auto found =
      std::find_if(node.attributes.begin(), node.attributes.end(),
                   [&](const RMVPEOnnxAttribute &attribute) {
                     return attribute.name == name;
                   });
  return found == node.attributes.end() ? nullptr : &*found;
}

int64_t IntegerAttribute(const RMVPEOnnxNodePlan &node, std::string_view name,
                         int64_t fallback) {
  const auto *attribute = FindAttribute(node, name);
  return attribute && attribute->kind == RMVPEOnnxAttributeKind::Integer
             ? attribute->integerValue
             : fallback;
}

const std::vector<int64_t> *IntegerListAttribute(const RMVPEOnnxNodePlan &node,
                                                 std::string_view name) {
  const auto *attribute = FindAttribute(node, name);
  return attribute && attribute->kind == RMVPEOnnxAttributeKind::IntegerList
             ? &attribute->integerValues
             : nullptr;
}

bool ReadSliceBytes(const std::filesystem::path &source,
                    const RMVPEOnnxDataSlice &slice,
                    std::vector<uint8_t> *bytes) {
  if (slice.byteLength > kMaxSmallConstantBytes)
    return false;
  const std::filesystem::path file =
      slice.sourceRelativeFile.empty()
          ? source
          : source.parent_path() / slice.sourceRelativeFile;
  std::ifstream stream(file, std::ios::binary);
  if (!stream)
    return false;
  bytes->resize(static_cast<size_t>(slice.byteLength));
  return ReadAt(stream, slice.fileOffset, bytes->data(), bytes->size());
}

bool DecodeVarints(const std::vector<uint8_t> &bytes, bool signedValue,
                   std::vector<int64_t> *values) {
  size_t position = 0;
  while (position < bytes.size()) {
    uint64_t result = 0;
    bool terminated = false;
    for (uint32_t index = 0; index < 10 && position < bytes.size(); ++index) {
      const uint8_t byte = bytes[position++];
      if (index == 9 && byte > 1)
        return false;
      result |= static_cast<uint64_t>(byte & 0x7f) << (index * 7);
      if ((byte & 0x80) == 0) {
        terminated = true;
        break;
      }
    }
    if (!terminated)
      return false;
    if (!signedValue &&
        result > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
      return false;
    }
    values->push_back(signedValue ? static_cast<int64_t>(result)
                                  : static_cast<int64_t>(result));
  }
  return true;
}

bool ReadSmallIntegerTensor(const std::filesystem::path &source,
                            const RMVPEOnnxTensorPlan &tensor,
                            std::vector<int64_t> *values) {
  if (!tensor.initializer || tensor.elementCount > 64 ||
      (tensor.onnxDataType != 6 && tensor.onnxDataType != 7) ||
      tensor.sourceSlices.empty()) {
    return false;
  }
  values->clear();
  for (const auto &slice : tensor.sourceSlices) {
    std::vector<uint8_t> bytes;
    if (!ReadSliceBytes(source, slice, &bytes))
      return false;
    if (slice.encoding == RMVPEOnnxDataEncoding::RawLittleEndian) {
      const size_t width = tensor.onnxDataType == 6 ? 4 : 8;
      if (bytes.size() % width != 0)
        return false;
      for (size_t offset = 0; offset < bytes.size(); offset += width) {
        uint64_t raw = 0;
        for (size_t index = 0; index < width; ++index) {
          raw |= static_cast<uint64_t>(bytes[offset + index]) << (index * 8);
        }
        values->push_back(width == 4
                              ? static_cast<int64_t>(static_cast<int32_t>(
                                    static_cast<uint32_t>(raw)))
                              : static_cast<int64_t>(raw));
      }
    } else if (slice.encoding == RMVPEOnnxDataEncoding::PackedInt32Varint ||
               slice.encoding == RMVPEOnnxDataEncoding::PackedInt64Varint ||
               slice.encoding == RMVPEOnnxDataEncoding::ScalarInt32Varint ||
               slice.encoding == RMVPEOnnxDataEncoding::ScalarInt64Varint) {
      if (!DecodeVarints(bytes, true, values))
        return false;
    } else {
      return false;
    }
  }
  return values->size() == tensor.elementCount;
}

bool ReadCompileTimeIntegerTensor(const std::filesystem::path &source,
                                  const RMVPEOnnxTensorPlan &tensor,
                                  std::vector<int64_t> *values) {
  if (tensor.compileTimeValueKind ==
      RMVPEOnnxCompileTimeValueKind::IntegerVector) {
    *values = tensor.compileTimeIntegerValues;
    return tensor.shapeKnown && !tensor.dynamicShape &&
           values->size() == tensor.elementCount;
  }
  return ReadSmallIntegerTensor(source, tensor, values);
}

bool AssignStaticShape(RMVPEOnnxTensorPlan *tensor,
                       std::vector<int64_t> shape, std::string *error) {
  if (!tensor ||
      std::any_of(shape.begin(), shape.end(),
                  [](int64_t dimension) { return dimension < 0; })) {
    if (error)
      *error = "compile-time tensor shape is not fully static";
    return false;
  }
  // Shapes on parser-created intermediates are conservative local inference
  // and may be refined by exact constant evaluation. Graph annotations and
  // initializers remain authoritative.
  if (tensor->shapeKnown && !tensor->intermediate) {
    if (tensor->shape.size() != shape.size()) {
      if (error)
        *error = "compile-time shape conflicts with annotated tensor rank";
      return false;
    }
    for (size_t axis = 0; axis < shape.size(); ++axis) {
      if (tensor->shape[axis] >= 0 && tensor->shape[axis] != shape[axis]) {
        if (error)
          *error = "compile-time shape conflicts with annotated dimension";
        return false;
      }
    }
  }
  tensor->shape = std::move(shape);
  tensor->symbolicDimensions.assign(tensor->shape.size(), {});
  tensor->shapeKnown = true;
  return ComputeElements(tensor, false, error);
}

bool MaterializeIntegerVector(RMVPEOnnxTensorPlan *tensor,
                              std::vector<int64_t> values,
                              std::string *error) {
  if (!tensor || (tensor->onnxDataType != 6 && tensor->onnxDataType != 7) ||
      !tensor->shapeKnown || tensor->dynamicShape ||
      tensor->elementCount != values.size()) {
    if (error)
      *error = "compile-time integer resource metadata is inconsistent";
    return false;
  }
  tensor->compileTimeValueKind =
      RMVPEOnnxCompileTimeValueKind::IntegerVector;
  tensor->compileTimeIntegerValues = std::move(values);
  tensor->compileTimeScalarTensorIndex = UINT32_MAX;
  return true;
}

bool ResolveReshapeShape(const RMVPEOnnxTensorPlan *input,
                         const std::vector<int64_t> &requested,
                         std::vector<int64_t> *resolved,
                         std::string *error) {
  if (!resolved || requested.size() > kMaxRank) {
    if (error)
      *error = "Reshape target rank exceeds the safety limit";
    return false;
  }
  *resolved = requested;
  std::optional<size_t> inferredAxis;
  uint64_t knownProduct = 1;
  bool productDynamic = false;
  for (size_t axis = 0; axis < resolved->size(); ++axis) {
    int64_t &dimension = (*resolved)[axis];
    if (dimension < -1) {
      if (error)
        *error = "Reshape target contains a dimension below -1";
      return false;
    }
    if (dimension == -1) {
      if (inferredAxis) {
        if (error)
          *error = "Reshape target contains more than one inferred dimension";
        return false;
      }
      inferredAxis = axis;
      continue;
    }
    if (dimension == 0) {
      if (!input || !input->shapeKnown) {
        dimension = -1;
      } else if (axis >= input->shape.size()) {
        if (error)
          *error = "Reshape zero dimension cannot copy an input axis";
        return false;
      } else {
        dimension = input->shape[axis];
      }
    }
    if (dimension < 0) {
      productDynamic = true;
      continue;
    }
    if (!CheckedMultiply(knownProduct, static_cast<uint64_t>(dimension),
                         &knownProduct) ||
        knownProduct > kMaxElements) {
      if (error)
        *error = "Reshape target element count exceeds the safety limit";
      return false;
    }
  }

  const bool inputStatic = input && input->shapeKnown && !input->dynamicShape;
  if (inferredAxis && inputStatic && !productDynamic) {
    if (knownProduct == 0 || input->elementCount % knownProduct != 0) {
      if (error)
        *error = "Reshape inferred dimension does not divide input elements";
      return false;
    }
    const uint64_t inferred = input->elementCount / knownProduct;
    if (inferred > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
      if (error)
        *error = "Reshape inferred dimension exceeds int64";
      return false;
    }
    (*resolved)[*inferredAxis] = static_cast<int64_t>(inferred);
  } else if (!inferredAxis && inputStatic && !productDynamic &&
             knownProduct != input->elementCount) {
    if (error)
      *error = "Reshape target element count does not match its input";
    return false;
  }
  return true;
}

struct FamilyMapping {
  const char *family = nullptr;
  RMVPEOnnxLoweringDisposition disposition =
      RMVPEOnnxLoweringDisposition::Unsupported;
  const char *blocker = nullptr;
};

FamilyMapping MapFamily(std::string_view opType) {
  if (opType == "Constant") {
    return {"ConstantResource",
            RMVPEOnnxLoweringDisposition::CompileTimeResource, nullptr};
  }
  if (opType == "Abs") {
    return {"Abs", RMVPEOnnxLoweringDisposition::RequiresBackend,
            "Abs has no current native Metal/MPSGraph SPX lowering"};
  }
  if (opType == "BatchNormalization") {
    return {"BatchNormalization", RMVPEOnnxLoweringDisposition::DirectSPX,
            nullptr};
  }
  if (opType == "AveragePool") {
    return {"AveragePool2D", RMVPEOnnxLoweringDisposition::DirectSPX, nullptr};
  }
  if (opType == "ConstantOfShape") {
    return {"ConstantOfShape", RMVPEOnnxLoweringDisposition::RequiresBackend,
            "ConstantOfShape needs fixed-frame shape specialization"};
  }
  if (opType == "Shape") {
    return {"Shape", RMVPEOnnxLoweringDisposition::RequiresBackend,
            "Shape needs fixed-frame symbolic-shape specialization"};
  }
  if (opType == "GRU") {
    return {"GRU", RMVPEOnnxLoweringDisposition::DirectSPX, nullptr};
  }
  static const std::map<std::string_view, const char *> direct{
      {"Add", "Add"},
      {"Concat", "Concat"},
      {"Conv", "Conv2D"},
      {"ConvTranspose", "ConvTranspose2D"},
      {"Gather", "Gather"},
      {"MatMul", "MatMul"},
      {"Pad", "Pad"},
      {"Relu", "ReLU"},
      {"Reshape", "Reshape"},
      {"Sigmoid", "Sigmoid"},
      {"Slice", "Slice"},
      {"Transpose", "Transpose"},
      {"Unsqueeze", "Unsqueeze"},
  };
  const auto found = direct.find(opType);
  if (found != direct.end()) {
    return {found->second, RMVPEOnnxLoweringDisposition::DirectSPX, nullptr};
  }
  return {"UnsupportedONNX", RMVPEOnnxLoweringDisposition::Unsupported,
          "operator has no audited RMVPE ONNX-to-SPX mapping"};
}

bool RenameAndAppendAttribute(RMVPEOnnxNodePlan *node, std::string name,
                              std::vector<int64_t> values) {
  if (std::any_of(node->attributes.begin(), node->attributes.end(),
                  [&](const RMVPEOnnxAttribute &attribute) {
                    return attribute.name == name;
                  })) {
    return false;
  }
  RMVPEOnnxAttribute attribute;
  attribute.name = std::move(name);
  attribute.kind = RMVPEOnnxAttributeKind::IntegerList;
  attribute.integerValues = std::move(values);
  node->attributes.push_back(std::move(attribute));
  return true;
}

bool RequiredInputs(const RMVPEOnnxNodePlan &node, size_t count) {
  return node.inputs.size() >= count &&
         std::all_of(node.inputs.begin(), node.inputs.begin() + count,
                     [](const std::string &input) { return !input.empty(); });
}

bool ValidateIntegerList(const RMVPEOnnxNodePlan &node, std::string_view name,
                         size_t expected, bool positive) {
  const auto *attribute = FindAttribute(node, name);
  if (!attribute)
    return true;
  if (attribute->kind != RMVPEOnnxAttributeKind::IntegerList)
    return false;
  const auto &values = attribute->integerValues;
  return values.size() == expected &&
         std::all_of(values.begin(), values.end(), [&](int64_t value) {
           return positive ? value > 0 : value >= 0;
         });
}

bool ValidateNodeContract(const RMVPEOnnxImportPlan &plan,
                          RMVPEOnnxNodePlan *node, std::string *error) {
  static const std::map<std::string_view, std::set<std::string_view>>
      allowedAttributes{
          {"Add", {}},
          {"AveragePool", {"kernel_shape", "pads", "strides"}},
          {"BatchNormalization", {"epsilon", "momentum"}},
          {"Concat", {"axis"}},
          {"Constant", {"value"}},
          {"ConstantOfShape", {"value"}},
          {"Conv", {"dilations", "group", "kernel_shape", "pads", "strides"}},
          {"ConvTranspose",
           {"dilations", "group", "kernel_shape", "output_padding", "pads",
            "strides"}},
          {"GRU", {"direction", "hidden_size", "linear_before_reset"}},
          {"Gather", {"axis"}},
          {"MatMul", {}},
          {"Pad", {"mode", "pads", "value"}},
          {"Relu", {}},
          // "shape" is an importer-generated SPX attribute. ONNX opset 10
          // supplies it as input 1, so accepting it from the file would allow
          // contradictory parameter sources.
          {"Reshape", {}},
          {"Shape", {}},
          {"Sigmoid", {}},
          {"Slice", {"axes", "ends", "starts", "steps"}},
          {"Transpose", {"perm"}},
          {"Unsqueeze", {"axes"}},
      };

  const auto allowed = allowedAttributes.find(node->opType);
  if (allowed == allowedAttributes.end()) {
    // Structurally valid unknown ONNX is retained as an explicit unsupported
    // task rather than interpreted using guessed semantics.
    return true;
  }
  for (const auto &attribute : node->attributes) {
    if (!allowed->second.contains(attribute.name)) {
      if (error) {
        *error = node->name + ": unaudited " + node->opType +
                 " attribute rejected: " + attribute.name;
      }
      return false;
    }
  }

  auto exact = [&](size_t inputs, size_t outputs) {
    return node->inputs.size() == inputs && RequiredInputs(*node, inputs) &&
           node->outputs.size() == outputs;
  };
  bool valid = true;
  if (node->opType == "Add" || node->opType == "MatMul") {
    valid = exact(2, 1);
  } else if (node->opType == "AveragePool") {
    const auto *kernel = IntegerListAttribute(*node, "kernel_shape");
    valid = exact(1, 1) && kernel && kernel->size() == 2 &&
            std::all_of(kernel->begin(), kernel->end(),
                        [](int64_t value) { return value > 0; }) &&
            ValidateIntegerList(*node, "pads", 4, false) &&
            ValidateIntegerList(*node, "strides", 2, true);
  } else if (node->opType == "BatchNormalization") {
    const auto *epsilon = FindAttribute(*node, "epsilon");
    const auto *momentum = FindAttribute(*node, "momentum");
    valid =
        exact(5, 1) &&
        (!epsilon ||
         (epsilon->kind == RMVPEOnnxAttributeKind::Float &&
          std::isfinite(epsilon->floatValue) && epsilon->floatValue > 0.0 &&
          epsilon->floatValue <=
              static_cast<double>(std::numeric_limits<float>::max()))) &&
        (!momentum ||
         (momentum->kind == RMVPEOnnxAttributeKind::Float &&
          std::isfinite(momentum->floatValue) &&
          momentum->floatValue >= 0.0 && momentum->floatValue <= 1.0));
  } else if (node->opType == "Concat") {
    const auto *axis = FindAttribute(*node, "axis");
    valid = node->inputs.size() >= 1 &&
            RequiredInputs(*node, node->inputs.size()) &&
            node->outputs.size() == 1 && axis &&
            axis->kind == RMVPEOnnxAttributeKind::Integer;
  } else if (node->opType == "Constant") {
    const auto *value = FindAttribute(*node, "value");
    valid = node->inputs.empty() && node->outputs.size() == 1 && value &&
            value->kind == RMVPEOnnxAttributeKind::Tensor;
  } else if (node->opType == "ConstantOfShape") {
    const auto *value = FindAttribute(*node, "value");
    valid = exact(1, 1) &&
            (!value ||
             (value->kind == RMVPEOnnxAttributeKind::Tensor &&
              value->tensorIndex < plan.tensors.size() &&
              plan.tensors[value->tensorIndex].initializer &&
              plan.tensors[value->tensorIndex].shapeKnown &&
              !plan.tensors[value->tensorIndex].dynamicShape &&
              plan.tensors[value->tensorIndex].elementCount == 1));
  } else if (node->opType == "Conv" || node->opType == "ConvTranspose") {
    valid = node->inputs.size() >= 2 && node->inputs.size() <= 3 &&
            RequiredInputs(*node, node->inputs.size()) &&
            node->outputs.size() == 1 &&
            IntegerAttribute(*node, "group", 1) > 0 &&
            ValidateIntegerList(*node, "kernel_shape", 2, true) &&
            ValidateIntegerList(*node, "dilations", 2, true) &&
            ValidateIntegerList(*node, "strides", 2, true) &&
            ValidateIntegerList(*node, "pads", 4, false);
    if (node->opType == "ConvTranspose") {
      valid = valid && ValidateIntegerList(*node, "output_padding", 2, false);
    }
  } else if (node->opType == "GRU") {
    const auto *direction = FindAttribute(*node, "direction");
    const auto *hiddenSize = FindAttribute(*node, "hidden_size");
    const auto *linearBeforeReset =
        FindAttribute(*node, "linear_before_reset");
    const bool sequenceLengthsAbsent =
        node->inputs.size() <= 4 || node->inputs[4].empty();
    valid = node->inputs.size() >= 3 && node->inputs.size() <= 6 &&
            RequiredInputs(*node, 3) && node->outputs.size() >= 1 &&
            node->outputs.size() <= 2 && sequenceLengthsAbsent && direction &&
            direction->kind == RMVPEOnnxAttributeKind::String &&
            direction->stringValue == "bidirectional" && hiddenSize &&
            hiddenSize->kind == RMVPEOnnxAttributeKind::Integer &&
            hiddenSize->integerValue > 0 && hiddenSize->integerValue <= 256 &&
            linearBeforeReset &&
            linearBeforeReset->kind == RMVPEOnnxAttributeKind::Integer &&
            linearBeforeReset->integerValue == 1;
  } else if (node->opType == "Gather") {
    valid = exact(2, 1);
  } else if (node->opType == "Pad") {
    const auto *mode = FindAttribute(*node, "mode");
    const auto *value = FindAttribute(*node, "value");
    const auto *pads = IntegerListAttribute(*node, "pads");
    const bool backendCompatible =
        (!mode || (mode->kind == RMVPEOnnxAttributeKind::String &&
                   mode->stringValue == "constant")) &&
        (!value || (value->kind == RMVPEOnnxAttributeKind::Float &&
                    value->floatValue == 0.0));
    valid = exact(1, 1) && pads && !pads->empty() && pads->size() % 2 == 0;
    if (valid && !backendCompatible) {
      node->disposition = RMVPEOnnxLoweringDisposition::RequiresBackend;
      node->blocker =
          "Pad mode/value is outside the current zero-constant SPX backend";
    }
  } else if (node->opType == "Relu" || node->opType == "Shape" ||
             node->opType == "Sigmoid" || node->opType == "Transpose") {
    valid = exact(1, 1);
    if (node->opType == "Transpose") {
      const auto *permutation = IntegerListAttribute(*node, "perm");
      valid = valid && permutation && !permutation->empty();
    }
  } else if (node->opType == "Reshape") {
    valid = exact(2, 1);
  } else if (node->opType == "Slice") {
    valid = node->inputs.size() >= 3 && node->inputs.size() <= 5 &&
            RequiredInputs(*node, 3) && node->outputs.size() == 1;
  } else if (node->opType == "Unsqueeze") {
    const auto *axes = IntegerListAttribute(*node, "axes");
    valid = exact(1, 1) && axes && !axes->empty();
  }
  if (!valid && error) {
    *error = node->name + ": invalid audited " + node->opType +
             " arity or attribute contract";
  }
  return valid;
}

RMVPEOnnxTensorPlan *
FindTensor(RMVPEOnnxImportPlan *plan,
           const std::unordered_map<std::string, uint32_t> &map,
           std::string_view name) {
  const auto found = map.find(std::string(name));
  return found == map.end() ? nullptr : &plan->tensors[found->second];
}

const RMVPEOnnxTensorPlan *
FindTensor(const RMVPEOnnxImportPlan &plan,
           const std::unordered_map<std::string, uint32_t> &map,
           std::string_view name) {
  const auto found = map.find(std::string(name));
  return found == map.end() ? nullptr : &plan.tensors[found->second];
}

std::vector<int64_t> BroadcastShape(const std::vector<int64_t> &lhs,
                                    const std::vector<int64_t> &rhs) {
  const size_t rank = std::max(lhs.size(), rhs.size());
  std::vector<int64_t> result(rank, 1);
  for (size_t reverse = 0; reverse < rank; ++reverse) {
    const int64_t left =
        reverse < lhs.size() ? lhs[lhs.size() - 1 - reverse] : 1;
    const int64_t right =
        reverse < rhs.size() ? rhs[rhs.size() - 1 - reverse] : 1;
    int64_t output = -1;
    if (left == right)
      output = left;
    else if (left == 1)
      output = right;
    else if (right == 1)
      output = left;
    else if (left < 0 || right < 0)
      output = -1;
    result[rank - 1 - reverse] = output;
  }
  return result;
}

void InferNodeOutputs(RMVPEOnnxImportPlan *plan,
                      std::unordered_map<std::string, uint32_t> *tensorMap,
                      RMVPEOnnxNodePlan *node, std::string *error) {
  const RMVPEOnnxTensorPlan *first =
      node->inputs.empty() || node->inputs.front().empty()
          ? nullptr
          : FindTensor(*plan, *tensorMap, node->inputs.front());
  std::vector<int64_t> shape;
  uint32_t type = first ? first->onnxDataType : 0;

  const bool sameShape = node->opType == "BatchNormalization" ||
                         node->opType == "Relu" || node->opType == "Sigmoid";
  if (sameShape && first)
    shape = first->shape;
  if ((node->opType == "Add" || node->opType == "Div" ||
       node->opType == "Mul" || node->opType == "Sub") &&
      node->inputs.size() >= 2) {
    const auto *second = FindTensor(*plan, *tensorMap, node->inputs[1]);
    if (first && second)
      shape = BroadcastShape(first->shape, second->shape);
  } else if (node->opType == "Transpose" && first) {
    if (const auto *permutation = IntegerListAttribute(*node, "perm");
        permutation && permutation->size() == first->shape.size()) {
      for (int64_t dimension : *permutation) {
        int64_t normalized =
            dimension < 0
                ? dimension + static_cast<int64_t>(first->shape.size())
                : dimension;
        if (normalized < 0 ||
            normalized >= static_cast<int64_t>(first->shape.size())) {
          shape.clear();
          break;
        }
        shape.push_back(first->shape[normalized]);
      }
    }
  } else if (node->opType == "Reshape") {
    if (const auto *target = IntegerListAttribute(*node, "shape")) {
      if (!ResolveReshapeShape(first, *target, &shape, error))
        return;
    }
  } else if (node->opType == "Concat" && first) {
    shape = first->shape;
    int64_t axis = IntegerAttribute(*node, "axis", 1);
    if (axis < 0)
      axis += static_cast<int64_t>(shape.size());
    if (axis >= 0 && axis < static_cast<int64_t>(shape.size())) {
      for (size_t input = 1; input < node->inputs.size(); ++input) {
        const auto *tensor = FindTensor(*plan, *tensorMap, node->inputs[input]);
        if (!tensor || tensor->shape.size() != shape.size() ||
            shape[axis] < 0 || tensor->shape[axis] < 0) {
          shape[axis] = -1;
          continue;
        }
        shape[axis] += tensor->shape[axis];
      }
    }
  } else if (node->opType == "MatMul" && node->inputs.size() >= 2) {
    const auto *second = FindTensor(*plan, *tensorMap, node->inputs[1]);
    if (first && second && first->shape.size() >= 2 &&
        second->shape.size() >= 2) {
      shape = BroadcastShape(
          std::vector<int64_t>(first->shape.begin(), first->shape.end() - 2),
          std::vector<int64_t>(second->shape.begin(), second->shape.end() - 2));
      shape.push_back(first->shape[first->shape.size() - 2]);
      shape.push_back(second->shape.back());
    }
  } else if (node->opType == "Gather" && node->inputs.size() >= 2) {
    const auto *indices = FindTensor(*plan, *tensorMap, node->inputs[1]);
    if (first && indices && !first->shape.empty()) {
      int64_t axis = IntegerAttribute(*node, "axis", 0);
      if (axis < 0)
        axis += static_cast<int64_t>(first->shape.size());
      if (axis >= 0 && axis < static_cast<int64_t>(first->shape.size())) {
        shape.assign(first->shape.begin(), first->shape.begin() + axis);
        shape.insert(shape.end(), indices->shape.begin(), indices->shape.end());
        shape.insert(shape.end(), first->shape.begin() + axis + 1,
                     first->shape.end());
      }
    }
  } else if (node->opType == "Conv" && node->inputs.size() >= 2) {
    const auto *weight = FindTensor(*plan, *tensorMap, node->inputs[1]);
    if (first && weight && first->shape.size() == 4 &&
        weight->shape.size() == 4) {
      shape = first->shape;
      shape[1] = weight->shape[0];
      const std::vector<int64_t> defaultPair{1, 1};
      const std::vector<int64_t> defaultPads{0, 0, 0, 0};
      const auto *strides = IntegerListAttribute(*node, "strides");
      const auto *dilations = IntegerListAttribute(*node, "dilations");
      const auto *pads = IntegerListAttribute(*node, "pads");
      const auto &stride = strides ? *strides : defaultPair;
      const auto &dilation = dilations ? *dilations : defaultPair;
      const auto &padding = pads ? *pads : defaultPads;
      if (stride.size() == 2 && dilation.size() == 2 && padding.size() == 4) {
        for (uint32_t axis = 0; axis < 2; ++axis) {
          const int64_t input = first->shape[2 + axis];
          const int64_t kernel = weight->shape[2 + axis];
          if (input < 0 || kernel < 0) {
            shape[2 + axis] = -1;
          } else {
            shape[2 + axis] = (input + padding[axis] + padding[2 + axis] -
                               dilation[axis] * (kernel - 1) - 1) /
                                  stride[axis] +
                              1;
          }
        }
      }
    }
  } else if (node->opType == "ConvTranspose" && node->inputs.size() >= 2) {
    const auto *weight = FindTensor(*plan, *tensorMap, node->inputs[1]);
    if (first && weight && first->shape.size() == 4 &&
        weight->shape.size() == 4) {
      shape = first->shape;
      const int64_t groups = IntegerAttribute(*node, "group", 1);
      shape[1] = weight->shape[1] < 0 ? -1 : weight->shape[1] * groups;
      const std::vector<int64_t> defaultPair{1, 1};
      const std::vector<int64_t> defaultZeros{0, 0};
      const std::vector<int64_t> defaultPads{0, 0, 0, 0};
      const auto *strides = IntegerListAttribute(*node, "strides");
      const auto *dilations = IntegerListAttribute(*node, "dilations");
      const auto *outputPadding = IntegerListAttribute(*node, "output_padding");
      const auto *pads = IntegerListAttribute(*node, "pads");
      const auto &stride = strides ? *strides : defaultPair;
      const auto &dilation = dilations ? *dilations : defaultPair;
      const auto &padding = pads ? *pads : defaultPads;
      const auto &extra = outputPadding ? *outputPadding : defaultZeros;
      if (stride.size() == 2 && dilation.size() == 2 && padding.size() == 4 &&
          extra.size() == 2) {
        for (uint32_t axis = 0; axis < 2; ++axis) {
          const int64_t input = first->shape[2 + axis];
          const int64_t kernel = weight->shape[2 + axis];
          shape[2 + axis] = input < 0 || kernel < 0
                                ? -1
                                : stride[axis] * (input - 1) + extra[axis] +
                                      dilation[axis] * (kernel - 1) + 1 -
                                      padding[axis] - padding[2 + axis];
        }
      }
    }
  } else if (node->opType == "AveragePool" && first &&
             first->shape.size() >= 3) {
    shape = first->shape;
    const auto *kernel = IntegerListAttribute(*node, "kernel_shape");
    const auto *strides = IntegerListAttribute(*node, "strides");
    const auto *pads = IntegerListAttribute(*node, "pads");
    if (kernel && kernel->size() + 2 == shape.size()) {
      const size_t spatial = kernel->size();
      for (size_t axis = 0; axis < spatial; ++axis) {
        const int64_t input = first->shape[2 + axis];
        const int64_t stride =
            strides && axis < strides->size() ? (*strides)[axis] : 1;
        const int64_t padBegin =
            pads && axis < pads->size() ? (*pads)[axis] : 0;
        const int64_t padEnd =
            pads && spatial + axis < pads->size() ? (*pads)[spatial + axis] : 0;
        shape[2 + axis] =
            input < 0 || stride <= 0
                ? -1
                : (input + padBegin + padEnd - (*kernel)[axis]) / stride + 1;
      }
    }
  } else if (node->opType == "Pad" && first) {
    shape = first->shape;
    if (const auto *pads = IntegerListAttribute(*node, "pads");
        pads && pads->size() == shape.size() * 2) {
      for (size_t axis = 0; axis < shape.size(); ++axis) {
        if (shape[axis] >= 0) {
          shape[axis] += (*pads)[axis] + (*pads)[shape.size() + axis];
        }
      }
    }
  } else if (node->opType == "Unsqueeze" && first) {
    shape = first->shape;
    if (const auto *axes = IntegerListAttribute(*node, "axes")) {
      std::vector<int64_t> normalized = *axes;
      const int64_t outputRank =
          static_cast<int64_t>(shape.size() + axes->size());
      for (int64_t &axis : normalized) {
        if (axis < 0)
          axis += outputRank;
      }
      std::sort(normalized.begin(), normalized.end());
      for (int64_t axis : normalized) {
        if (axis >= 0 && axis <= static_cast<int64_t>(shape.size())) {
          shape.insert(shape.begin() + axis, 1);
        } else {
          shape.clear();
          break;
        }
      }
    }
  } else if (node->opType == "Shape" && first) {
    type = 7;
    shape = {static_cast<int64_t>(first->shape.size())};
  } else if (node->opType == "ConstantOfShape" && !node->inputs.empty()) {
    type = 1;
    if (const auto *value = FindAttribute(*node, "value");
        value && value->kind == RMVPEOnnxAttributeKind::Tensor &&
        value->tensorIndex < plan->tensors.size()) {
      type = plan->tensors[value->tensorIndex].onnxDataType;
    }
  } else if (node->opType == "Slice" && first) {
    shape = first->shape;
    const auto *starts = IntegerListAttribute(*node, "starts");
    const auto *ends = IntegerListAttribute(*node, "ends");
    const auto *axes = IntegerListAttribute(*node, "axes");
    const auto *steps = IntegerListAttribute(*node, "steps");
    if (starts && ends && starts->size() == ends->size()) {
      for (size_t item = 0; item < starts->size(); ++item) {
        int64_t axis = axes && item < axes->size() ? (*axes)[item]
                                                   : static_cast<int64_t>(item);
        if (axis < 0)
          axis += static_cast<int64_t>(shape.size());
        const int64_t step = steps && item < steps->size() ? (*steps)[item] : 1;
        if (axis >= 0 && axis < static_cast<int64_t>(shape.size()) &&
            shape[axis] >= 0 && step > 0) {
          const int64_t begin =
              std::clamp((*starts)[item], int64_t{0}, shape[axis]);
          const int64_t end =
              std::clamp((*ends)[item], int64_t{0}, shape[axis]);
          shape[axis] = std::max<int64_t>(0, (end - begin + step - 1) / step);
        } else if (axis >= 0 && axis < static_cast<int64_t>(shape.size())) {
          shape[axis] = -1;
        }
      }
    }
  } else if (node->opType == "GRU" && first && first->shape.size() == 3) {
    const int64_t hidden = IntegerAttribute(*node, "hidden_size", -1);
    const auto *direction = FindAttribute(*node, "direction");
    const int64_t directions =
        direction && direction->kind == RMVPEOnnxAttributeKind::String &&
                direction->stringValue == "bidirectional"
            ? 2
            : 1;
    if (!node->outputs.empty()) {
      shape = {first->shape[0], directions, first->shape[1], hidden};
    }
  }

  for (size_t outputIndex = 0; outputIndex < node->outputs.size();
       ++outputIndex) {
    const std::string &name = node->outputs[outputIndex];
    RMVPEOnnxTensorPlan *existing = FindTensor(plan, *tensorMap, name);
    if (!existing) {
      RMVPEOnnxTensorPlan tensor;
      tensor.name = name;
      tensor.onnxDataType = type;
      tensor.sourceDataType = ToSPXType(type);
      tensor.shape = shape;
      if (node->opType == "GRU" && outputIndex == 1 && first) {
        tensor.shape = {shape.size() > 1 ? shape[1] : -1,
                        first->shape.size() > 1 ? first->shape[1] : -1,
                        IntegerAttribute(*node, "hidden_size", -1)};
      }
      tensor.symbolicDimensions.resize(tensor.shape.size());
      tensor.intermediate = true;
      tensor.shapeKnown = !tensor.shape.empty();
      if (tensor.shapeKnown)
        ComputeElements(&tensor, true, error);
      const uint32_t index = static_cast<uint32_t>(plan->tensors.size());
      tensorMap->emplace(name, index);
      plan->tensors.push_back(std::move(tensor));
    } else if (!existing->shapeKnown && !shape.empty()) {
      existing->shape = shape;
      existing->symbolicDimensions.resize(shape.size());
      existing->shapeKnown = true;
      ComputeElements(existing, true, error);
    } else if (existing->shapeKnown && existing->shape.size() == shape.size() &&
               !shape.empty()) {
      bool changed = false;
      for (size_t axis = 0; axis < shape.size(); ++axis) {
        if (existing->shape[axis] < 0 && shape[axis] >= 0) {
          existing->shape[axis] = shape[axis];
          if (axis < existing->symbolicDimensions.size())
            existing->symbolicDimensions[axis].clear();
          changed = true;
        } else if (existing->shape[axis] >= 0 && shape[axis] >= 0 &&
                   existing->shape[axis] != shape[axis]) {
          if (error)
            *error = node->name + ": inferred output shape conflicts with ONNX";
          return;
        }
      }
      if (changed)
        ComputeElements(existing, true, error);
    }
  }
}

bool SpecializeCompileTimeNode(
    const std::filesystem::path &source, RMVPEOnnxImportPlan *plan,
    const std::unordered_map<std::string, uint32_t> &map,
    RMVPEOnnxNodePlan *node, std::string *error) {
  if (!plan || !node || node->outputs.size() != 1)
    return true;
  RMVPEOnnxTensorPlan *output =
      FindTensor(plan, map, node->outputs.front());
  if (!output)
    return true;

  auto finishInteger = [&](std::vector<int64_t> values,
                           std::vector<int64_t> shape) {
    if (!AssignStaticShape(output, std::move(shape), error) ||
        !MaterializeIntegerVector(output, std::move(values), error)) {
      return false;
    }
    node->disposition =
        RMVPEOnnxLoweringDisposition::CompileTimeResource;
    node->blocker.clear();
    return true;
  };

  const RMVPEOnnxTensorPlan *first =
      node->inputs.empty() ? nullptr : FindTensor(*plan, map, node->inputs[0]);
  if (node->opType == "Shape") {
    if (!first || !first->shapeKnown || first->dynamicShape)
      return true;
    return finishInteger(first->shape,
                         {static_cast<int64_t>(first->shape.size())});
  }

  if (node->opType == "Slice" && first) {
    std::vector<int64_t> sourceValues;
    if (!ReadCompileTimeIntegerTensor(source, *first, &sourceValues))
      return true;
    const auto *starts = IntegerListAttribute(*node, "starts");
    const auto *ends = IntegerListAttribute(*node, "ends");
    const auto *axes = IntegerListAttribute(*node, "axes");
    const auto *steps = IntegerListAttribute(*node, "steps");
    if (!starts || !ends || starts->size() != 1 || ends->size() != 1 ||
        (axes && (axes->size() != 1 || axes->front() != 0)) ||
        (steps && (steps->size() != 1 || steps->front() <= 0))) {
      return true;
    }
    const int64_t count = static_cast<int64_t>(sourceValues.size());
    const int64_t step = steps ? steps->front() : 1;
    auto normalize = [&](int64_t value) {
      if (value < 0)
        return value < -count ? int64_t{0} : value + count;
      return std::min(value, count);
    };
    const int64_t begin = normalize(starts->front());
    const int64_t end = normalize(ends->front());
    std::vector<int64_t> values;
    for (int64_t index = begin; index < end;) {
      values.push_back(sourceValues[static_cast<size_t>(index)]);
      if (step > std::numeric_limits<int64_t>::max() - index)
        break;
      index += step;
    }
    const int64_t outputCount = static_cast<int64_t>(values.size());
    return finishInteger(std::move(values), {outputCount});
  }

  if (node->opType == "Gather" && node->inputs.size() == 2 && first) {
    const auto *indices = FindTensor(*plan, map, node->inputs[1]);
    std::vector<int64_t> sourceValues;
    std::vector<int64_t> indexValues;
    int64_t axis = IntegerAttribute(*node, "axis", 0);
    if (!indices ||
        !ReadCompileTimeIntegerTensor(source, *first, &sourceValues) ||
        !ReadCompileTimeIntegerTensor(source, *indices, &indexValues) ||
        axis != 0 || !indices->shapeKnown || indices->dynamicShape) {
      return true;
    }
    std::vector<int64_t> values;
    values.reserve(indexValues.size());
    const int64_t count = static_cast<int64_t>(sourceValues.size());
    for (int64_t index : indexValues) {
      if (index < 0)
        index += count;
      if (index < 0 || index >= count) {
        if (error)
          *error = node->name + ": compile-time Gather index is out of range";
        return false;
      }
      values.push_back(sourceValues[static_cast<size_t>(index)]);
    }
    return finishInteger(std::move(values), indices->shape);
  }

  if (node->opType == "Unsqueeze" && first) {
    std::vector<int64_t> values;
    if (!ReadCompileTimeIntegerTensor(source, *first, &values) ||
        !output->shapeKnown || output->dynamicShape) {
      return true;
    }
    return finishInteger(std::move(values), output->shape);
  }

  if (node->opType == "Concat" && !node->inputs.empty()) {
    int64_t axis = IntegerAttribute(*node, "axis", 0);
    std::vector<int64_t> values;
    for (const auto &input : node->inputs) {
      const auto *tensor = FindTensor(*plan, map, input);
      std::vector<int64_t> part;
      if (!tensor || !tensor->shapeKnown || tensor->dynamicShape ||
          tensor->shape.size() != 1 ||
          !ReadCompileTimeIntegerTensor(source, *tensor, &part)) {
        return true;
      }
      if (part.size() > kMaxAttributeItems - values.size()) {
        if (error)
          *error = node->name + ": compile-time Concat exceeds safety limit";
        return false;
      }
      values.insert(values.end(), part.begin(), part.end());
    }
    if (axis < 0)
      axis += 1;
    if (axis != 0)
      return true;
    const int64_t outputCount = static_cast<int64_t>(values.size());
    return finishInteger(std::move(values), {outputCount});
  }

  if (node->opType == "ConstantOfShape" && first) {
    std::vector<int64_t> shape;
    if (!ReadCompileTimeIntegerTensor(source, *first, &shape))
      return true;
    if (shape.size() > kMaxRank ||
        std::any_of(shape.begin(), shape.end(),
                    [](int64_t dimension) { return dimension < 0; })) {
      if (error)
        *error = node->name +
                 ": ConstantOfShape contains an invalid static dimension";
      return false;
    }
    if (!AssignStaticShape(output, std::move(shape), error))
      return false;
    output->compileTimeValueKind =
        RMVPEOnnxCompileTimeValueKind::ScalarFill;
    output->compileTimeIntegerValues.clear();
    if (const auto *value = FindAttribute(*node, "value")) {
      output->compileTimeScalarTensorIndex = value->tensorIndex;
    } else {
      output->compileTimeScalarTensorIndex = UINT32_MAX;
    }
    node->disposition =
        RMVPEOnnxLoweringDisposition::CompileTimeResource;
    node->blocker.clear();
  }
  return true;
}

bool FoldParameterInputs(const std::filesystem::path &source,
                         RMVPEOnnxImportPlan *plan,
                         const std::unordered_map<std::string, uint32_t> &map,
                         RMVPEOnnxNodePlan *node) {
  if (node->opType == "Reshape" && node->inputs.size() == 2) {
    const auto *shape = FindTensor(*plan, map, node->inputs[1]);
    std::vector<int64_t> values;
    if (!shape || !ReadCompileTimeIntegerTensor(source, *shape, &values)) {
      node->disposition = RMVPEOnnxLoweringDisposition::RequiresBackend;
      node->blocker = "Reshape shape input is not a bounded constant tensor";
      return false;
    }
    if (!RenameAndAppendAttribute(node, "shape", std::move(values))) {
      node->disposition = RMVPEOnnxLoweringDisposition::RequiresBackend;
      node->blocker = "Reshape has contradictory shape parameter sources";
      return false;
    }
    return true;
  }
  if (node->opType == "Slice" && node->inputs.size() >= 3) {
    static const std::array<const char *, 4> names{"starts", "ends", "axes",
                                                   "steps"};
    for (size_t input = 1; input < node->inputs.size() && input <= 4; ++input) {
      if (node->inputs[input].empty())
        continue;
      const auto *tensor = FindTensor(*plan, map, node->inputs[input]);
      std::vector<int64_t> values;
      if (!tensor ||
          !ReadCompileTimeIntegerTensor(source, *tensor, &values)) {
        node->disposition = RMVPEOnnxLoweringDisposition::RequiresBackend;
        node->blocker =
            "Slice parameter input is not a bounded constant tensor";
        return false;
      }
      RenameAndAppendAttribute(node, names[input - 1], std::move(values));
    }
  }
  return true;
}

spx::ResourceRef MakeResource(const RMVPEOnnxTensorPlan &tensor,
                              uint32_t resourceIndex) {
  spx::ResourceRef resource;
  const bool generated =
      tensor.compileTimeValueKind != RMVPEOnnxCompileTimeValueKind::None;
  resource.bindlessIndex = resourceIndex;
  resource.byteOffset = 0;
  resource.byteSize = tensor.canonicalExecutionBytes;
  const std::string category =
      tensor.compileTimeValueKind ==
              RMVPEOnnxCompileTimeValueKind::IntegerVector
          ? "rmvpe.compile_time_integer"
      : tensor.compileTimeValueKind ==
                RMVPEOnnxCompileTimeValueKind::ScalarFill
          ? "rmvpe.compile_time_scalar_fill"
      : tensor.initializer   ? "rmvpe.persistent_weight"
                      : tensor.graphInput  ? "rmvpe.graph_input"
                      : tensor.graphOutput ? "rmvpe.graph_output"
                                           : "rmvpe.intermediate";
  // BasicX sessions address mutable resources by semantic, so the semantic is
  // both descriptive and globally unique within the package. Tensor names
  // have already passed the ONNX duplicate-name checks above.
  resource.semantic = category + ":" + tensor.name;
  resource.dataType = tensor.executionDataType;
  resource.layout = tensor.shape.size() == 4   ? spx::TensorLayout::NCHW
                    : tensor.shape.size() == 3 ? spx::TensorLayout::NCT
                                               : spx::TensorLayout::Contiguous;
  resource.shape = tensor.shapeKnown && tensor.shape.empty()
                       ? std::vector<int64_t>{1}
                       : tensor.shape;
  resource.persistent = tensor.initializer || generated ? 1u : 0u;
  return resource;
}

spx::OpAttribute MakeSPXAttribute(const RMVPEOnnxAttribute &source) {
  spx::OpAttribute attribute;
  attribute.name = source.name == "perm" ? "permutation" : source.name;
  if (source.kind == RMVPEOnnxAttributeKind::Integer) {
    attribute.kind = spx::AttributeValueKind::Integer;
    attribute.integerValue = source.integerValue;
  } else if (source.kind == RMVPEOnnxAttributeKind::Float) {
    attribute.kind = spx::AttributeValueKind::Float;
    attribute.floatValue = source.floatValue;
  } else if (source.kind == RMVPEOnnxAttributeKind::String) {
    attribute.kind = spx::AttributeValueKind::String;
    attribute.stringValue = source.stringValue;
  } else if (source.kind == RMVPEOnnxAttributeKind::IntegerList) {
    attribute.kind = spx::AttributeValueKind::IntegerList;
    attribute.integerList = source.integerValues;
  } else if (source.kind == RMVPEOnnxAttributeKind::FloatList) {
    attribute.kind = spx::AttributeValueKind::FloatList;
    attribute.floatList = source.floatValues;
  }
  return attribute;
}

bool ApplyFixedInputShapes(ParserState *state,
                           const RMVPEOnnxImportOptions &options,
                           std::string *error) {
  if (!state || !state->plan)
    return false;
  std::unordered_set<std::string> specialized;
  for (const auto &fixed : options.fixedInputShapes) {
    if (fixed.tensorName.empty() ||
        !specialized.insert(fixed.tensorName).second) {
      if (error)
        *error = "duplicate or empty fixed ONNX input-shape name";
      return false;
    }
    RMVPEOnnxTensorPlan *tensor =
        FindTensor(state->plan, state->tensorByName, fixed.tensorName);
    if (!tensor || !tensor->graphInput) {
      if (error)
        *error = "fixed ONNX shape does not name a graph input";
      return false;
    }
    if (!tensor->shapeKnown || tensor->shape.size() != fixed.shape.size()) {
      if (error)
        *error = "fixed ONNX input shape has the wrong rank";
      return false;
    }
    for (size_t axis = 0; axis < fixed.shape.size(); ++axis) {
      if (fixed.shape[axis] < 0 ||
          (tensor->shape[axis] >= 0 &&
           tensor->shape[axis] != fixed.shape[axis])) {
        if (error)
          *error = "fixed ONNX input shape conflicts with graph metadata";
        return false;
      }
    }
    if (!AssignStaticShape(tensor, fixed.shape, error))
      return false;
    ++state->plan->fixedInputShapeCount;
  }
  return true;
}

bool ValidateAndPlan(ParserState *state, std::string *error) {
  RMVPEOnnxImportPlan &plan = *state->plan;
  std::unordered_set<std::string> produced;
  std::unordered_map<std::string, uint32_t> producerNode;
  std::unordered_set<std::string> nodeOutputs;
  std::unordered_map<uint32_t, uint32_t> nodeToTask;

  for (const auto &tensor : plan.tensors) {
    if ((tensor.graphInput || tensor.initializer) &&
        !tensor.constantAttribute) {
      produced.insert(tensor.name);
    }
  }

  for (RMVPEOnnxNodePlan &node : plan.nodes) {
    const FamilyMapping mapping = MapFamily(node.opType);
    node.spxFamily = mapping.family;
    node.disposition = mapping.disposition;
    if (mapping.blocker)
      node.blocker = mapping.blocker;
    if (!node.domain.empty() && node.domain != "ai.onnx") {
      node.disposition = RMVPEOnnxLoweringDisposition::Unsupported;
      node.blocker = "non-default ONNX operator domain is unsupported";
    }

    std::set<uint32_t> dependencies;
    for (const std::string &input : node.inputs) {
      if (input.empty())
        continue;
      if (!produced.contains(input)) {
        if (error) {
          *error = "ONNX graph is not topologically sorted: " + node.name +
                   " reads unavailable value " + input;
        }
        return false;
      }
      if (const auto producer = producerNode.find(input);
          producer != producerNode.end()) {
        dependencies.insert(producer->second);
      }
    }
    node.dependencies.assign(dependencies.begin(), dependencies.end());

    for (const std::string &output : node.outputs) {
      if (output.empty() || produced.contains(output) ||
          !nodeOutputs.insert(output).second) {
        if (error) {
          *error = "duplicate or empty ONNX node output name rejected";
        }
        return false;
      }
      produced.insert(output);
      producerNode.emplace(output, node.onnxIndex);
    }
    if (!ValidateNodeContract(plan, &node, error))
      return false;
    if (!FoldParameterInputs(state->source, &plan, state->tensorByName, &node)) {
      // A fold failure is an execution blocker, not malformed ONNX.
    }
    InferNodeOutputs(&plan, &state->tensorByName, &node, error);
    if (error && !error->empty())
      return false;
    if (!SpecializeCompileTimeNode(state->source, &plan,
                                   state->tensorByName, &node, error)) {
      return false;
    }
  }

  for (const std::string &output : state->graphOutputNames) {
    if (!produced.contains(output)) {
      if (error)
        *error = "ONNX graph output has no producer";
      return false;
    }
  }

  plan.compileRequest.graphName = "Auralis.RMVPE." + plan.graphName;
  plan.compileRequest.forceSequentialWhenNoDependencies = 0;

  for (uint32_t index = 0; index < plan.tensors.size(); ++index) {
    RMVPEOnnxTensorPlan &tensor = plan.tensors[index];
    tensor.resourceIndex = index;
    tensor.executionDataType = IsFloatingONNXType(tensor.onnxDataType)
                                   ? spx::TensorDataType::Float16
                                   : tensor.sourceDataType;
    tensor.requiresCanonicalization =
        tensor.initializer &&
        tensor.sourceDataType == spx::TensorDataType::Float32;
    const uint32_t width =
        tensor.executionDataType == spx::TensorDataType::Float16   ? 2
        : tensor.executionDataType == spx::TensorDataType::Float32 ? 4
        : tensor.executionDataType == spx::TensorDataType::Int64   ? 8
        : tensor.executionDataType == spx::TensorDataType::Int32   ? 4
        : tensor.executionDataType == spx::TensorDataType::Int16   ? 2
        : tensor.executionDataType == spx::TensorDataType::UInt16  ? 2
                                                                   : 1;
    if (tensor.elementCount != 0 &&
        !CheckedMultiply(tensor.elementCount, width,
                         &tensor.canonicalExecutionBytes)) {
      if (error)
        *error = "RMVPE canonical tensor byte count overflow";
      return false;
    }
    if (tensor.compileTimeValueKind !=
        RMVPEOnnxCompileTimeValueKind::None) {
      ++plan.generatedCompileTimeTensorCount;
      if (!CheckedAdd(plan.generatedCompileTimeElementCount,
                      tensor.elementCount,
                      &plan.generatedCompileTimeElementCount) ||
          !CheckedAdd(plan.generatedCompileTimeBytes,
                      tensor.canonicalExecutionBytes,
                      &plan.generatedCompileTimeBytes)) {
        if (error)
          *error = "RMVPE generated compile-time resource accounting overflow";
        return false;
      }
    }
    if (tensor.initializer) {
      if (!tensor.constantAttribute)
        ++plan.initializerCount;
      if (!CheckedAdd(plan.initializerElementCount, tensor.elementCount,
                      &plan.initializerElementCount) ||
          !CheckedAdd(plan.initializerEncodedBytes, tensor.encodedSourceBytes,
                      &plan.initializerEncodedBytes) ||
          !CheckedAdd(plan.canonicalPersistentBytes,
                      tensor.canonicalExecutionBytes,
                      &plan.canonicalPersistentBytes)) {
        if (error)
          *error = "RMVPE initializer accounting overflow";
        return false;
      }
      if (tensor.requiresCanonicalization &&
          (!CheckedAdd(plan.fp16CanonicalizationSourceBytes,
                       tensor.encodedSourceBytes,
                       &plan.fp16CanonicalizationSourceBytes) ||
           !CheckedAdd(plan.fp16CanonicalizationTargetBytes,
                       tensor.canonicalExecutionBytes,
                       &plan.fp16CanonicalizationTargetBytes))) {
        if (error) {
          *error = "RMVPE FP16 canonicalization accounting overflow";
        }
        return false;
      }
    }
    if (!tensor.shapeKnown || tensor.dynamicShape) {
      ++plan.unknownShapeTensorCount;
    }
    plan.resources.push_back(MakeResource(tensor, index));
  }

  for (RMVPEOnnxNodePlan &node : plan.nodes) {
    if (node.disposition == RMVPEOnnxLoweringDisposition::CompileTimeResource) {
      ++plan.compileTimeResourceNodeCount;
      continue;
    }
    if (node.disposition == RMVPEOnnxLoweringDisposition::DirectSPX) {
      ++plan.directLowerableNodeCount;
    } else {
      ++plan.blockedNodeCount;
    }

    spx::CompileTask task;
    task.name = node.name;
    task.taskClass = spx::TaskClass::AudioInference;
    task.preferredPrecision = spx::PrecisionFormat::FP16;
    // Basic/SPX now has audited native FP16 NCHW Conv2D and output-driven
    // ConvTranspose2D coverage for every fixed RMVPE shape. Keep MPSGraph as
    // the correctness fallback/baseline instead of forcing Auto through it.
    task.preferredBackend = spx::QuantBackendKind::SpxNative;
    task.fallbackBackend =
        spx::QuantBackendKind::MPSGraphBaseline;
    task.opFamily = node.spxFamily;
    task.fusionGroup = "rmvpe." + std::to_string(node.onnxIndex / 16);
    task.frameBudgetMs = 20.0f;
    task.latencyClass = 3;
    task.allowSPXDispatch =
        node.disposition == RMVPEOnnxLoweringDisposition::DirectSPX ? 1 : 0;
    task.allowGraphCapture = 1;
    task.allowImplicitSequentialDependency = 0;
    task.analysisHints.structure =
        node.opType == "GRU" ? spx::AlgorithmStructure::Recurrent
                             : spx::AlgorithmStructure::EncoderDecoder;
    task.analysisHints.batchable = node.opType == "GRU" ? 0 : 1;
    task.analysisHints.reentrant = 1;
    task.analysisHints.stateful = node.opType == "GRU" ? 1 : 0;
    task.analysisHints.maxBatchSize = 1;
    // The fixed RMVPE DAG peaks at two same-key nodes in one ready wave.
    // Stateful GRU keys still serialize their own state; four lane units
    // preserve two-job capacity for the remaining reentrant operators.
    task.analysisHints.maxConcurrency = 4;
    task.analysisHints.modelKey = "auralis.rmvpe.onnx";
    task.analysisHints.weightVersion = "embedded.fp32.to.fp16.v1";
    task.analysisHints.concurrencyKey =
        node.opType == "GRU" ? "auralis.audio.pitch.stateful"
                             : "auralis.audio.pitch";
    task.timingHints.serviceClass = spx::ServiceClass::Realtime;
    // RMVPE has no alternate lower-quality executable today. Keep its 20 ms
    // budget as scheduler/telemetry input, but allow the prepared fixed-quality
    // graph to run so the outer audio pipeline can perform honest recovery at
    // the end-to-end deadline.
    task.timingHints.deadlineAction = spx::DeadlineAction::RunLate;
    task.timingHints.periodMs = 10.0f;
    task.timingHints.deadlineMs = 20.0f;
    task.timingHints.maxQueueDelayMs = 2.0f;
    task.timingHints.maxJitterMs = 2.0f;
    task.timingHints.priority = 90;
    task.timingHints.maxInFlight = 2;

    size_t effectiveInputCount = node.inputs.size();
    if (node.opType == "Reshape" && effectiveInputCount == 2 &&
        FindAttribute(node, "shape")) {
      effectiveInputCount = 1;
    } else if (node.opType == "Slice" && FindAttribute(node, "starts") &&
               FindAttribute(node, "ends")) {
      effectiveInputCount = std::min<size_t>(1, node.inputs.size());
    }
    for (size_t input = 0; input < effectiveInputCount; ++input) {
      if (node.inputs[input].empty())
        continue;
      const auto found = state->tensorByName.find(node.inputs[input]);
      if (found == state->tensorByName.end()) {
        if (error)
          *error = "RMVPE task input has no resource";
        return false;
      }
      task.inputs.push_back(plan.resources[found->second]);
    }
    for (const std::string &output : node.outputs) {
      const auto found = state->tensorByName.find(output);
      if (found == state->tensorByName.end()) {
        if (error)
          *error = "RMVPE task output has no resource";
        return false;
      }
      task.outputs.push_back(plan.resources[found->second]);
    }
    for (const RMVPEOnnxAttribute &source : node.attributes) {
      if (source.kind == RMVPEOnnxAttributeKind::Tensor)
        continue;
      task.attributes.push_back(MakeSPXAttribute(source));
    }
    node.compileTaskIndex =
        static_cast<uint32_t>(plan.compileRequest.tasks.size());
    nodeToTask.emplace(node.onnxIndex, node.compileTaskIndex);
    plan.compileRequest.tasks.push_back(std::move(task));
  }

  for (RMVPEOnnxNodePlan &node : plan.nodes) {
    if (node.compileTaskIndex == UINT32_MAX)
      continue;
    spx::CompileTask &task = plan.compileRequest.tasks[node.compileTaskIndex];
    std::set<uint32_t> dependencies;
    for (uint32_t dependencyNode : node.dependencies) {
      const auto taskIndex = nodeToTask.find(dependencyNode);
      if (taskIndex != nodeToTask.end()) {
        dependencies.insert(taskIndex->second);
      }
    }
    task.dependencies.assign(dependencies.begin(), dependencies.end());
  }

  std::map<std::pair<std::string, std::string>, RMVPEOnnxOperatorCoverage>
      coverage;
  for (const RMVPEOnnxNodePlan &node : plan.nodes) {
    auto &item = coverage[{node.domain, node.opType}];
    item.domain = node.domain;
    item.opType = node.opType;
    item.spxFamily = node.spxFamily;
    ++item.nodeCount;
    if (node.disposition == RMVPEOnnxLoweringDisposition::DirectSPX) {
      ++item.directSPXCount;
    } else if (node.disposition ==
               RMVPEOnnxLoweringDisposition::CompileTimeResource) {
      ++item.compileTimeResourceCount;
    } else {
      ++item.blockedCount;
      item.blocker = node.blocker;
    }
  }
  for (auto &[key, item] : coverage) {
    (void)key;
    plan.operatorCoverage.push_back(std::move(item));
  }

  for (const auto &item : plan.operatorCoverage) {
    if (item.blockedCount != 0) {
      plan.blockers.push_back(item.opType + ": " +
                              std::to_string(item.blockedCount) +
                              " node(s): " + item.blocker);
    }
  }
  if (plan.unknownShapeTensorCount != 0) {
    plan.blockers.push_back(
        std::to_string(plan.unknownShapeTensorCount) +
        " tensor(s) require fixed-frame dynamic-shape specialization "
        "before backend Prepare");
  }
  if (plan.fp16CanonicalizationTargetBytes != 0) {
    plan.blockers.push_back(
        "persistent Float32 tensors must be streamed into canonical FP16 "
        "Auralis assets before dispatch");
  }

  const std::map<std::string, uint64_t> expectedHistogram{
      {"Add", 57},      {"AveragePool", 5},   {"BatchNormalization", 6},
      {"Concat", 7},    {"Constant", 8},      {"ConstantOfShape", 1},
      {"Conv", 124},    {"ConvTranspose", 5}, {"GRU", 1},
      {"Gather", 1},    {"MatMul", 1},        {"Pad", 5},
      {"Relu", 117},    {"Reshape", 2},       {"Shape", 2},
      {"Sigmoid", 1},   {"Slice", 1},         {"Transpose", 5},
      {"Unsqueeze", 2},
  };
  std::map<std::string, uint64_t> observedHistogram;
  for (const auto &item : plan.operatorCoverage) {
    if (item.domain.empty() || item.domain == "ai.onnx") {
      observedHistogram[item.opType] += item.nodeCount;
    }
  }
  const bool defaultOpset = std::any_of(
      plan.opsets.begin(), plan.opsets.end(), [](const RMVPEOnnxOpset &opset) {
        return opset.domain.empty() && opset.version == 10;
      });
  const RMVPEOnnxTensorPlan *signatureInput =
      FindTensor(plan, state->tensorByName, "input");
  const RMVPEOnnxTensorPlan *signatureOutput =
      FindTensor(plan, state->tensorByName, "output");
  const bool interfaceMatches =
      signatureInput && signatureInput->graphInput &&
      signatureInput->onnxDataType == 1 &&
      signatureInput->shape.size() == 3 && signatureInput->shape[0] == 1 &&
      signatureInput->shape[1] == 128 &&
      (signatureInput->shape[2] == -1 ||
       (plan.fixedInputShapeCount == 1 && signatureInput->shape[2] >= 0)) &&
      signatureOutput && signatureOutput->graphOutput &&
      signatureOutput->onnxDataType == 1 && signatureOutput->shape.size() == 3;
  // ParserState owns the input-name set. Keep the signature check explicit
  // and independent from caller-supplied filenames.
  plan.rmvpeSignatureVerified =
      expectedHistogram == observedHistogram && plan.nodes.size() == 351 &&
      plan.initializerCount == 282 && state->graphInputNames.size() == 1 &&
      state->graphOutputNames.size() == 1 && defaultOpset && interfaceMatches &&
      plan.producerName == "pytorch";
  plan.graphValidated = true;
  plan.initializerRangesValidated = true;
  plan.executionReady = plan.blockedNodeCount == 0 &&
                        plan.unknownShapeTensorCount == 0 &&
                        plan.fp16CanonicalizationTargetBytes == 0;
  return true;
}

} // namespace

const char *ToString(RMVPEOnnxDataEncoding encoding) {
  switch (encoding) {
  case RMVPEOnnxDataEncoding::RawLittleEndian:
    return "raw-little-endian";
  case RMVPEOnnxDataEncoding::PackedFloat32:
    return "packed-float32";
  case RMVPEOnnxDataEncoding::PackedInt32Varint:
    return "packed-int32-varint";
  case RMVPEOnnxDataEncoding::PackedInt64Varint:
    return "packed-int64-varint";
  case RMVPEOnnxDataEncoding::PackedFloat64:
    return "packed-float64";
  case RMVPEOnnxDataEncoding::PackedUInt64Varint:
    return "packed-uint64-varint";
  case RMVPEOnnxDataEncoding::ScalarFloat32:
    return "scalar-float32";
  case RMVPEOnnxDataEncoding::ScalarInt32Varint:
    return "scalar-int32-varint";
  case RMVPEOnnxDataEncoding::ScalarInt64Varint:
    return "scalar-int64-varint";
  case RMVPEOnnxDataEncoding::ScalarFloat64:
    return "scalar-float64";
  case RMVPEOnnxDataEncoding::ScalarUInt64Varint:
    return "scalar-uint64-varint";
  }
  return "unknown";
}

const char *ToString(RMVPEOnnxLoweringDisposition disposition) {
  switch (disposition) {
  case RMVPEOnnxLoweringDisposition::DirectSPX:
    return "direct-spx";
  case RMVPEOnnxLoweringDisposition::CompileTimeResource:
    return "compile-time-resource";
  case RMVPEOnnxLoweringDisposition::RequiresBackend:
    return "requires-backend";
  case RMVPEOnnxLoweringDisposition::Unsupported:
    return "unsupported";
  }
  return "unknown";
}

bool RMVPEOnnxImporter::Import(const std::filesystem::path &source,
                               RMVPEOnnxImportPlan *plan,
                               std::string *error) const {
  return Import(source, RMVPEOnnxImportOptions{}, plan, error);
}

bool RMVPEOnnxImporter::Import(const std::filesystem::path &source,
                               const RMVPEOnnxImportOptions &options,
                               RMVPEOnnxImportPlan *plan,
                               std::string *error) const {
  if (error)
    error->clear();
  if (!plan) {
    if (error)
      *error = "RMVPE ONNX import plan pointer is null";
    return false;
  }
  *plan = {};
  std::error_code fileError;
  const uint64_t fileBytes = std::filesystem::file_size(source, fileError);
  if (fileError || fileBytes == 0 || fileBytes > kMaxModelBytes) {
    if (error)
      *error = "RMVPE ONNX source size is outside safety limits";
    return false;
  }
  std::ifstream stream(source, std::ios::binary);
  if (!stream) {
    if (error)
      *error = "cannot open RMVPE ONNX source";
    return false;
  }
  plan->sourceFileBytes = fileBytes;
  ParserState state;
  state.source = source;
  state.sourceDirectory = source.parent_path();
  state.plan = plan;
  WireReader reader(&stream, 0, fileBytes, error);
  if (!ParseModel(&reader, &state, error) || !reader.Empty() ||
      !ApplyFixedInputShapes(&state, options, error) ||
      !ValidateAndPlan(&state, error)) {
    *plan = {};
    return false;
  }
  plan->protobufValidated = true;
  return true;
}

} // namespace auralis
