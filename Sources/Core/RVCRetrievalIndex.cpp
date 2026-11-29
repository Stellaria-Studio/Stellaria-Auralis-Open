#include "RVCRetrievalIndex.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <numeric>
#include <system_error>
#include <utility>

namespace auralis {
namespace {

// Byte layout compatibility is intentionally limited to the contracts emitted
// by the MIT-licensed Faiss write_index/write_ivf_header/write_InvertedLists
// functions in faiss/impl/index_write.cpp (and their index_read.cpp peers).
// The parsing and search code below is an independent bounds-checked
// implementation and does not embed or link Faiss runtime code.
constexpr uint64_t kMaximumIndexBytes = uint64_t{16} << 30;
constexpr uint32_t kMaximumDimensions = 4096;
constexpr uint64_t kMaximumLists = uint64_t{1} << 24;
constexpr size_t kMaximumTopK = 1024;
constexpr int32_t kMetricL2 = 1;
constexpr int64_t kHeaderDummy = int64_t{1} << 20;

void SetError(std::string *error, std::string message) {
  if (error) {
    *error = std::move(message);
  }
}

bool CheckedMultiply(uint64_t lhs, uint64_t rhs, uint64_t *result) {
  if (!result) {
    return false;
  }
  if (lhs != 0 && rhs > std::numeric_limits<uint64_t>::max() / lhs) {
    return false;
  }
  *result = lhs * rhs;
  return true;
}

bool CheckedAdd(uint64_t lhs, uint64_t rhs, uint64_t *result) {
  if (!result || rhs > std::numeric_limits<uint64_t>::max() - lhs) {
    return false;
  }
  *result = lhs + rhs;
  return true;
}

class LittleEndianReader {
public:
  LittleEndianReader(const std::filesystem::path &path, uint64_t fileSize,
                     std::string *error)
      : m_stream(path, std::ios::binary), m_fileSize(fileSize), m_error(error) {
    if (!m_stream) {
      Fail("cannot open retrieval index");
    }
  }

  bool Good() const noexcept { return m_good; }
  uint64_t Remaining() const noexcept { return m_fileSize - m_offset; }

  bool AtEnd() {
    if (!m_good) {
      return false;
    }
    if (m_offset != m_fileSize) {
      return Fail("unexpected trailing bytes after ArrayInvertedLists");
    }
    // file_size() is checked before opening. Also inspect the opened
    // stream so an append in that narrow interval cannot hide trailing
    // bytes behind the earlier size.
    if (m_stream.peek() != std::char_traits<char>::eof()) {
      return Fail("unexpected trailing bytes after ArrayInvertedLists");
    }
    return true;
  }

  bool ReadFourCC(const char expected[5], const char *field) {
    std::array<char, 4> value{};
    if (!ReadRaw(value.data(), value.size(), field)) {
      return false;
    }
    if (!std::equal(value.begin(), value.end(), expected)) {
      std::string actual(value.data(), value.size());
      return Fail(std::string(field) + " must be \"" + expected +
                  "\", found \"" + actual + "\"");
    }
    return true;
  }

  bool ReadU8(uint8_t *value, const char *field) {
    return ReadRaw(value, 1, field);
  }

  bool ReadU32(uint32_t *value, const char *field) {
    std::array<uint8_t, 4> bytes{};
    if (!ReadRaw(bytes.data(), bytes.size(), field)) {
      return false;
    }
    *value = uint32_t(bytes[0]) | (uint32_t(bytes[1]) << 8) |
             (uint32_t(bytes[2]) << 16) | (uint32_t(bytes[3]) << 24);
    return true;
  }

  bool ReadI32(int32_t *value, const char *field) {
    uint32_t bits = 0;
    if (!ReadU32(&bits, field)) {
      return false;
    }
    std::memcpy(value, &bits, sizeof(bits));
    return true;
  }

  bool ReadU64(uint64_t *value, const char *field) {
    std::array<uint8_t, 8> bytes{};
    if (!ReadRaw(bytes.data(), bytes.size(), field)) {
      return false;
    }
    *value = uint64_t(bytes[0]) | (uint64_t(bytes[1]) << 8) |
             (uint64_t(bytes[2]) << 16) | (uint64_t(bytes[3]) << 24) |
             (uint64_t(bytes[4]) << 32) | (uint64_t(bytes[5]) << 40) |
             (uint64_t(bytes[6]) << 48) | (uint64_t(bytes[7]) << 56);
    return true;
  }

  bool ReadI64(int64_t *value, const char *field) {
    uint64_t bits = 0;
    if (!ReadU64(&bits, field)) {
      return false;
    }
    std::memcpy(value, &bits, sizeof(bits));
    return true;
  }

  bool ReadFloatVector(uint64_t count, std::vector<float> *values,
                       const char *field) {
    uint64_t byteCount = 0;
    if (!values || !CheckedMultiply(count, 4, &byteCount) ||
        byteCount > Remaining() || count > std::numeric_limits<size_t>::max()) {
      return Fail(std::string(field) + " length exceeds file bounds");
    }
    try {
      values->resize(static_cast<size_t>(count));
    } catch (...) {
      return Fail(std::string(field) + " allocation failed");
    }

    std::array<uint8_t, 64 * 1024> bytes{};
    uint64_t written = 0;
    while (written < count) {
      const uint64_t chunkValues =
          std::min<uint64_t>(count - written, bytes.size() / 4);
      const size_t chunkBytes = static_cast<size_t>(chunkValues * 4);
      if (!ReadRaw(bytes.data(), chunkBytes, field)) {
        return false;
      }
      for (uint64_t index = 0; index < chunkValues; ++index) {
        const size_t offset = static_cast<size_t>(index * 4);
        const uint32_t bits = uint32_t(bytes[offset]) |
                              (uint32_t(bytes[offset + 1]) << 8) |
                              (uint32_t(bytes[offset + 2]) << 16) |
                              (uint32_t(bytes[offset + 3]) << 24);
        float value = 0.0f;
        std::memcpy(&value, &bits, sizeof(value));
        if (!std::isfinite(value)) {
          return Fail(std::string(field) + " contains a non-finite FP32 value");
        }
        (*values)[static_cast<size_t>(written + index)] = value;
      }
      written += chunkValues;
    }
    return true;
  }

  bool ReadIdVector(uint64_t count, std::vector<int64_t> *values,
                    const char *field) {
    uint64_t byteCount = 0;
    if (!values || !CheckedMultiply(count, 8, &byteCount) ||
        byteCount > Remaining() || count > std::numeric_limits<size_t>::max()) {
      return Fail(std::string(field) + " length exceeds file bounds");
    }
    try {
      values->resize(static_cast<size_t>(count));
    } catch (...) {
      return Fail(std::string(field) + " allocation failed");
    }
    for (uint64_t index = 0; index < count; ++index) {
      if (!ReadI64(&(*values)[static_cast<size_t>(index)], field)) {
        return false;
      }
    }
    return true;
  }

private:
  bool ReadRaw(void *destination, size_t byteCount, const char *field) {
    if (!m_good) {
      return false;
    }
    if (byteCount > Remaining() ||
        byteCount >
            static_cast<size_t>(std::numeric_limits<std::streamsize>::max())) {
      return Fail(std::string(field) + " is truncated or out of bounds");
    }
    if (byteCount == 0) {
      return true;
    }
    m_stream.read(static_cast<char *>(destination),
                  static_cast<std::streamsize>(byteCount));
    if (!m_stream ||
        m_stream.gcount() != static_cast<std::streamsize>(byteCount)) {
      return Fail(std::string(field) + " is truncated");
    }
    m_offset += byteCount;
    return true;
  }

  bool Fail(std::string message) {
    if (m_good) {
      SetError(m_error, std::move(message));
    }
    m_good = false;
    return false;
  }

  std::ifstream m_stream;
  uint64_t m_fileSize = 0;
  uint64_t m_offset = 0;
  std::string *m_error = nullptr;
  bool m_good = true;
};

struct IndexHeader {
  uint32_t dimensions = 0;
  uint64_t total = 0;
  bool trained = false;
  int32_t metric = 0;
};

bool ReadIndexHeader(LittleEndianReader *reader, IndexHeader *header,
                     const char *owner, std::string *error) {
  int32_t dimensions = 0;
  int64_t total = 0;
  int64_t dummy0 = 0;
  int64_t dummy1 = 0;
  uint8_t trained = 0;
  int32_t metric = 0;
  if (!reader || !header || !reader->ReadI32(&dimensions, "index dimension") ||
      !reader->ReadI64(&total, "index ntotal") ||
      !reader->ReadI64(&dummy0, "index legacy dummy 0") ||
      !reader->ReadI64(&dummy1, "index legacy dummy 1") ||
      !reader->ReadU8(&trained, "index is_trained") ||
      !reader->ReadI32(&metric, "index metric")) {
    return false;
  }
  if (dimensions <= 0 ||
      static_cast<uint32_t>(dimensions) > kMaximumDimensions) {
    SetError(error, std::string(owner) + " dimension is out of bounds");
    return false;
  }
  if (total < 0) {
    SetError(error, std::string(owner) + " ntotal is negative");
    return false;
  }
  if (dummy0 != kHeaderDummy || dummy1 != kHeaderDummy) {
    SetError(error, std::string(owner) +
                        " uses an unsupported Faiss index-header layout");
    return false;
  }
  if (trained > 1) {
    SetError(error, std::string(owner) + " has an invalid is_trained flag");
    return false;
  }
  if (metric != kMetricL2) {
    SetError(error, std::string(owner) + " must use squared L2 distance");
    return false;
  }
  header->dimensions = static_cast<uint32_t>(dimensions);
  header->total = static_cast<uint64_t>(total);
  header->trained = trained != 0;
  header->metric = metric;
  return true;
}

float SquaredL2(const float *lhs, const float *rhs, uint32_t dimensions) {
  double sum = 0.0;
  for (uint32_t index = 0; index < dimensions; ++index) {
    const double difference =
        static_cast<double>(lhs[index]) - static_cast<double>(rhs[index]);
    sum += difference * difference;
  }
  if (sum > std::numeric_limits<float>::max()) {
    return std::numeric_limits<float>::infinity();
  }
  return static_cast<float>(sum);
}

} // namespace

size_t RVCRetrievalList::Size(uint32_t dimensions) const noexcept {
  if (dimensions == 0 || vectors.size() % dimensions != 0) {
    return 0;
  }
  return vectors.size() / dimensions;
}

RVCRetrievalSearchWorkspace::RVCRetrievalSearchWorkspace(
    const RVCRetrievalIndex &index, size_t topK, std::string *error) {
  Configure(index, topK, error);
}

bool RVCRetrievalSearchWorkspace::CandidateBefore(
    const Candidate &lhs, const Candidate &rhs) noexcept {
  if (lhs.distance != rhs.distance) {
    return lhs.distance < rhs.distance;
  }
  return lhs.id < rhs.id;
}

bool RVCRetrievalSearchWorkspace::Configure(const RVCRetrievalIndex &index,
                                            size_t topK, std::string *error) {
  if (error) {
    error->clear();
  }
  if (index.m_dimensions == 0 || index.m_lists.empty() ||
      index.m_centroids.size() !=
          index.m_lists.size() * static_cast<size_t>(index.m_dimensions) ||
      index.m_totalVectors == 0) {
    SetError(error, "retrieval index is not loaded");
    return false;
  }
  if (topK == 0 || topK > kMaximumTopK || topK > index.m_totalVectors) {
    SetError(error, "topK is out of bounds");
    return false;
  }

  std::vector<std::pair<float, size_t>> centroidDistances;
  std::vector<Candidate> candidates;
  std::vector<double> weights;
  std::vector<float> aliasedQuery;
  try {
    centroidDistances.resize(index.m_lists.size());
    candidates.reserve(topK);
    weights.resize(topK);
    aliasedQuery.resize(index.m_dimensions);
  } catch (...) {
    SetError(error, "retrieval workspace allocation failed");
    return false;
  }

  m_centroidDistances = std::move(centroidDistances);
  m_candidates = std::move(candidates);
  m_weights = std::move(weights);
  m_aliasedQuery = std::move(aliasedQuery);
  m_owner = &index;
  m_generation = index.m_generation;
  m_dimensions = index.m_dimensions;
  m_listCount = index.m_lists.size();
  m_topK = topK;
  return true;
}

void RVCRetrievalSearchWorkspace::Reset() noexcept {
  m_owner = nullptr;
  m_generation = 0;
  m_dimensions = 0;
  m_listCount = 0;
  m_topK = 0;
  std::vector<std::pair<float, size_t>>().swap(m_centroidDistances);
  std::vector<Candidate>().swap(m_candidates);
  std::vector<double>().swap(m_weights);
  std::vector<float>().swap(m_aliasedQuery);
}

void RVCRetrievalIndex::Reset() noexcept {
  ++m_generation;
  if (m_generation == 0) {
    ++m_generation;
  }
  m_dimensions = 0;
  m_totalVectors = 0;
  m_probeCount = 0;
  m_centroids.clear();
  m_lists.clear();
}

bool RVCRetrievalIndex::Load(const std::filesystem::path &path,
                             std::string *error) {
  return LoadImpl(path, 0, true, error);
}

bool RVCRetrievalIndex::Load(const std::filesystem::path &path,
                             uint32_t expectedDimensions, std::string *error) {
  if (expectedDimensions == 0) {
    Reset();
    SetError(error, "expected retrieval dimension must be non-zero");
    return false;
  }
  return LoadImpl(path, expectedDimensions, false, error);
}

bool RVCRetrievalIndex::LoadImpl(const std::filesystem::path &path,
                                 uint32_t expectedDimensions,
                                 bool requireRVCContentDimensions,
                                 std::string *error) {
  Reset();
  if (error) {
    error->clear();
  }

  std::error_code filesystemError;
  const uint64_t fileSize = std::filesystem::file_size(path, filesystemError);
  if (filesystemError) {
    SetError(error,
             "cannot stat retrieval index: " + filesystemError.message());
    return false;
  }
  if (fileSize == 0 || fileSize > kMaximumIndexBytes) {
    SetError(error, "retrieval index file size is out of bounds");
    return false;
  }

  LittleEndianReader reader(path, fileSize, error);
  IndexHeader ivfHeader;
  if (!reader.Good() || !reader.ReadFourCC("IwFl", "root index type") ||
      !ReadIndexHeader(&reader, &ivfHeader, "IndexIVFFlat", error)) {
    Reset();
    return false;
  }
  if (!ivfHeader.trained) {
    SetError(error, "IndexIVFFlat must be trained");
    Reset();
    return false;
  }
  if ((requireRVCContentDimensions && ivfHeader.dimensions != 256 &&
       ivfHeader.dimensions != 768) ||
      (!requireRVCContentDimensions &&
       ivfHeader.dimensions != expectedDimensions)) {
    SetError(error, "IndexIVFFlat dimension does not match the RVC model");
    Reset();
    return false;
  }

  uint64_t nlist = 0;
  uint64_t nprobe = 0;
  if (!reader.ReadU64(&nlist, "IVF nlist") ||
      !reader.ReadU64(&nprobe, "IVF nprobe")) {
    Reset();
    return false;
  }
  if (nlist == 0 || nlist > kMaximumLists || nprobe == 0 || nprobe > nlist ||
      nlist > std::numeric_limits<size_t>::max()) {
    SetError(error, "IVF nlist/nprobe values are out of bounds");
    Reset();
    return false;
  }

  uint64_t codeSize = 0;
  if (!CheckedMultiply(ivfHeader.dimensions, 4, &codeSize)) {
    SetError(error, "IVF code_size overflow");
    Reset();
    return false;
  }
  uint64_t minimumVectorBytes = 0;
  if (!CheckedAdd(codeSize, 8, &minimumVectorBytes) ||
      (ivfHeader.total != 0 &&
       ivfHeader.total > fileSize / minimumVectorBytes)) {
    SetError(error, "IndexIVFFlat ntotal exceeds file bounds");
    Reset();
    return false;
  }

  IndexHeader quantizerHeader;
  if (!reader.ReadFourCC("IxF2", "coarse quantizer type") ||
      !ReadIndexHeader(&reader, &quantizerHeader, "IndexFlatL2 quantizer",
                       error)) {
    Reset();
    return false;
  }
  if (!quantizerHeader.trained ||
      quantizerHeader.dimensions != ivfHeader.dimensions ||
      quantizerHeader.total != nlist) {
    SetError(error, "IndexFlatL2 quantizer header does not match IVF nlist/d");
    Reset();
    return false;
  }

  uint64_t expectedCentroidValues = 0;
  uint64_t serializedCentroidValues = 0;
  if (!CheckedMultiply(nlist, ivfHeader.dimensions, &expectedCentroidValues) ||
      !reader.ReadU64(&serializedCentroidValues,
                      "IndexFlatL2 centroid vector length") ||
      serializedCentroidValues != expectedCentroidValues ||
      !reader.ReadFloatVector(serializedCentroidValues, &m_centroids,
                              "IVF centroids")) {
    if (reader.Good()) {
      SetError(error, "IndexFlatL2 centroid length does not equal nlist * d");
    }
    Reset();
    return false;
  }

  uint8_t directMapType = 0;
  uint64_t directMapArrayLength = 0;
  if (!reader.ReadU8(&directMapType, "direct-map type") ||
      !reader.ReadU64(&directMapArrayLength, "direct-map array length")) {
    Reset();
    return false;
  }
  if (directMapType != 0 || directMapArrayLength != 0) {
    SetError(error, "only DirectMap::NoMap is accepted");
    Reset();
    return false;
  }

  uint64_t invertedNList = 0;
  uint64_t invertedCodeSize = 0;
  if (!reader.ReadFourCC("ilar", "inverted-list type") ||
      !reader.ReadU64(&invertedNList, "ArrayInvertedLists nlist") ||
      !reader.ReadU64(&invertedCodeSize, "ArrayInvertedLists code_size")) {
    Reset();
    return false;
  }
  if (invertedNList != nlist || invertedCodeSize != codeSize) {
    SetError(error, "ArrayInvertedLists nlist/code_size does not match IVF");
    Reset();
    return false;
  }

  std::array<char, 4> listType{};
  {
    // ReadFourCC intentionally validates one exact value, so inspect the
    // four bytes through two guarded attempts is not possible. Read them
    // as a little-endian scalar and compare official fourcc constants.
    uint32_t type = 0;
    if (!reader.ReadU32(&type, "ArrayInvertedLists size encoding")) {
      Reset();
      return false;
    }
    listType[0] = static_cast<char>(type & 0xff);
    listType[1] = static_cast<char>((type >> 8) & 0xff);
    listType[2] = static_cast<char>((type >> 16) & 0xff);
    listType[3] = static_cast<char>((type >> 24) & 0xff);
  }

  std::vector<uint64_t> listSizes;
  try {
    listSizes.assign(static_cast<size_t>(nlist), 0);
  } catch (...) {
    SetError(error, "ArrayInvertedLists size allocation failed");
    Reset();
    return false;
  }

  uint64_t encodedSizeCount = 0;
  if (!reader.ReadU64(&encodedSizeCount,
                      "ArrayInvertedLists size vector length")) {
    Reset();
    return false;
  }
  const bool full = std::equal(listType.begin(), listType.end(), "full");
  const bool sparse = std::equal(listType.begin(), listType.end(), "sprs");
  if (!full && !sparse) {
    SetError(error, "ArrayInvertedLists sizes must use full or sprs encoding");
    Reset();
    return false;
  }
  if ((full && encodedSizeCount != nlist) ||
      (sparse && (encodedSizeCount % 2 != 0 || encodedSizeCount > nlist * 2))) {
    SetError(error, "ArrayInvertedLists size vector length is invalid");
    Reset();
    return false;
  }

  std::vector<uint8_t> sparseSeen;
  if (sparse) {
    try {
      sparseSeen.assign(static_cast<size_t>(nlist), 0);
    } catch (...) {
      SetError(error, "sparse list validation allocation failed");
      Reset();
      return false;
    }
  }
  uint64_t listedVectors = 0;
  for (uint64_t index = 0; index < encodedSizeCount;) {
    uint64_t listIndex = index;
    uint64_t size = 0;
    if (sparse) {
      if (!reader.ReadU64(&listIndex, "sparse list number") ||
          !reader.ReadU64(&size, "sparse list size")) {
        Reset();
        return false;
      }
      index += 2;
      if (listIndex >= nlist ||
          sparseSeen[static_cast<size_t>(listIndex)] != 0 || size == 0) {
        SetError(error,
                 "sparse list number is duplicate/out of range or empty");
        Reset();
        return false;
      }
      sparseSeen[static_cast<size_t>(listIndex)] = 1;
    } else {
      if (!reader.ReadU64(&size, "full list size")) {
        Reset();
        return false;
      }
      ++index;
    }
    uint64_t newTotal = 0;
    if (!CheckedAdd(listedVectors, size, &newTotal) ||
        newTotal > ivfHeader.total) {
      SetError(error, "ArrayInvertedLists list sizes exceed ntotal");
      Reset();
      return false;
    }
    listedVectors = newTotal;
    listSizes[static_cast<size_t>(listIndex)] = size;
  }
  if (listedVectors != ivfHeader.total || listedVectors == 0) {
    SetError(
        error,
        "ArrayInvertedLists list sizes must exactly equal non-zero ntotal");
    Reset();
    return false;
  }

  try {
    m_lists.resize(static_cast<size_t>(nlist));
  } catch (...) {
    SetError(error, "ArrayInvertedLists allocation failed");
    Reset();
    return false;
  }
  std::vector<uint8_t> idSeen;
  try {
    idSeen.assign(static_cast<size_t>(ivfHeader.total), 0);
  } catch (...) {
    SetError(error, "retrieval id validation allocation failed");
    Reset();
    return false;
  }

  uint64_t parsedVectors = 0;
  for (uint64_t listIndex = 0; listIndex < nlist; ++listIndex) {
    const uint64_t size = listSizes[static_cast<size_t>(listIndex)];
    uint64_t floatCount = 0;
    if (!CheckedMultiply(size, ivfHeader.dimensions, &floatCount)) {
      SetError(error, "ArrayInvertedLists vector length overflow");
      Reset();
      return false;
    }
    auto &list = m_lists[static_cast<size_t>(listIndex)];
    if (!reader.ReadFloatVector(floatCount, &list.vectors,
                                "ArrayInvertedLists codes") ||
        !reader.ReadIdVector(size, &list.ids, "ArrayInvertedLists ids")) {
      Reset();
      return false;
    }
    for (int64_t id : list.ids) {
      if (id < 0 || static_cast<uint64_t>(id) >= ivfHeader.total ||
          idSeen[static_cast<size_t>(id)] != 0) {
        SetError(error, "ArrayInvertedLists ids must be unique 0...ntotal-1");
        Reset();
        return false;
      }
      idSeen[static_cast<size_t>(id)] = 1;
    }
    parsedVectors += size;
  }
  if (parsedVectors != ivfHeader.total ||
      std::find(idSeen.begin(), idSeen.end(), uint8_t{0}) != idSeen.end() ||
      !reader.AtEnd()) {
    if (reader.Good()) {
      SetError(error, "ArrayInvertedLists ids do not cover exactly ntotal");
    }
    Reset();
    return false;
  }

  m_dimensions = ivfHeader.dimensions;
  m_totalVectors = ivfHeader.total;
  m_probeCount = nprobe;
  return true;
}

bool RVCRetrievalIndex::SearchBlend(const float *queryFrames, size_t frameCount,
                                    float *outputFrames, size_t topK,
                                    float indexRate, std::string *error) const {
  RVCRetrievalSearchWorkspace workspace;
  if (!workspace.Configure(*this, topK, error)) {
    return false;
  }
  return SearchBlend(queryFrames, frameCount, outputFrames, workspace, topK,
                     indexRate, error);
}

bool RVCRetrievalIndex::SearchBlend(const float *queryFrames, size_t frameCount,
                                    float *outputFrames,
                                    RVCRetrievalSearchWorkspace &workspace,
                                    size_t topK, float indexRate,
                                    std::string *error) const {
  if (error) {
    error->clear();
  }
  if (m_dimensions == 0 || m_lists.empty() ||
      m_centroids.size() != m_lists.size() * m_dimensions ||
      m_totalVectors == 0) {
    SetError(error, "retrieval index is not loaded");
    return false;
  }
  if ((!queryFrames || !outputFrames) && frameCount != 0) {
    SetError(error, "query/output frame pointer is null");
    return false;
  }
  if (topK == 0 || topK > kMaximumTopK || topK > m_totalVectors) {
    SetError(error, "topK is out of bounds");
    return false;
  }
  if (workspace.m_owner != this || workspace.m_generation != m_generation ||
      workspace.m_dimensions != m_dimensions ||
      workspace.m_listCount != m_lists.size() || workspace.m_topK != topK ||
      workspace.m_centroidDistances.size() != m_lists.size() ||
      workspace.m_candidates.capacity() < topK ||
      workspace.m_weights.size() != topK ||
      workspace.m_aliasedQuery.size() != m_dimensions) {
    SetError(error, "retrieval workspace does not match this index generation, "
                    "shape, and topK");
    return false;
  }
  if (!std::isfinite(indexRate) || indexRate < 0.0f || indexRate > 1.0f) {
    SetError(error, "indexRate must be finite and within 0...1");
    return false;
  }
  if (frameCount > std::numeric_limits<size_t>::max() / m_dimensions) {
    SetError(error, "query frame shape overflows address space");
    return false;
  }
  for (size_t valueIndex = 0;
       valueIndex < frameCount * static_cast<size_t>(m_dimensions);
       ++valueIndex) {
    if (!std::isfinite(queryFrames[valueIndex])) {
      SetError(error, "query contains a non-finite value");
      return false;
    }
  }
  if (indexRate == 0.0f || frameCount == 0) {
    if (frameCount != 0 && outputFrames != queryFrames) {
      std::copy_n(queryFrames, frameCount * static_cast<size_t>(m_dimensions),
                  outputFrames);
    }
    return true;
  }

  auto &centroidDistances = workspace.m_centroidDistances;
  auto &candidates = workspace.m_candidates;
  auto &weights = workspace.m_weights;
  auto &aliasedQuery = workspace.m_aliasedQuery;
  for (size_t frame = 0; frame < frameCount; ++frame) {
    const float *sourceQuery =
        queryFrames + frame * static_cast<size_t>(m_dimensions);
    float *output = outputFrames + frame * static_cast<size_t>(m_dimensions);
    const float *query = sourceQuery;
    if (queryFrames == outputFrames) {
      std::copy_n(sourceQuery, m_dimensions, aliasedQuery.data());
      query = aliasedQuery.data();
    }

    for (size_t listIndex = 0; listIndex < m_lists.size(); ++listIndex) {
      centroidDistances[listIndex] = {
          SquaredL2(query, m_centroids.data() + listIndex * m_dimensions,
                    m_dimensions),
          listIndex};
    }
    const size_t probes = std::min<size_t>(static_cast<size_t>(m_probeCount),
                                           centroidDistances.size());
    std::partial_sort(
        centroidDistances.begin(), centroidDistances.begin() + probes,
        centroidDistances.end(), [](const auto &lhs, const auto &rhs) {
          if (lhs.first != rhs.first) {
            return lhs.first < rhs.first;
          }
          return lhs.second < rhs.second;
        });

    candidates.clear();
    for (size_t probe = 0; probe < probes; ++probe) {
      const auto &list = m_lists[centroidDistances[probe].second];
      for (size_t row = 0; row < list.ids.size(); ++row) {
        RVCRetrievalSearchWorkspace::Candidate candidate;
        candidate.values = list.vectors.data() + row * m_dimensions;
        candidate.distance = SquaredL2(query, candidate.values, m_dimensions);
        candidate.id = list.ids[row];
        if (candidates.size() < topK) {
          candidates.push_back(candidate);
          std::push_heap(candidates.begin(), candidates.end(),
                         RVCRetrievalSearchWorkspace::CandidateBefore);
        } else if (RVCRetrievalSearchWorkspace::CandidateBefore(
                       candidate, candidates.front())) {
          std::pop_heap(candidates.begin(), candidates.end(),
                        RVCRetrievalSearchWorkspace::CandidateBefore);
          candidates.back() = candidate;
          std::push_heap(candidates.begin(), candidates.end(),
                         RVCRetrievalSearchWorkspace::CandidateBefore);
        }
      }
    }
    if (candidates.size() != topK) {
      SetError(error, "selected IVF lists contain fewer than topK vectors");
      return false;
    }
    std::sort(candidates.begin(), candidates.end(),
              RVCRetrievalSearchWorkspace::CandidateBefore);

    size_t exactCount = 0;
    while (exactCount < candidates.size() &&
           candidates[exactCount].distance == 0.0f) {
      ++exactCount;
    }
    std::fill_n(output, m_dimensions, 0.0f);
    if (exactCount != 0) {
      const double weight = 1.0 / static_cast<double>(exactCount);
      for (size_t index = 0; index < exactCount; ++index) {
        for (uint32_t dimension = 0; dimension < m_dimensions; ++dimension) {
          output[dimension] += static_cast<float>(
              static_cast<double>(candidates[index].values[dimension]) *
              weight);
        }
      }
    } else {
      const double minimumDistance = candidates.front().distance;
      double weightSum = 0.0;
      for (size_t index = 0; index < candidates.size(); ++index) {
        // Algebraically equivalent to (1 / distance)^2 after
        // normalization, but scaled to avoid overflow/underflow.
        const double ratio = minimumDistance / candidates[index].distance;
        weights[index] = ratio * ratio;
        weightSum += weights[index];
      }
      if (!std::isfinite(weightSum) || weightSum <= 0.0) {
        SetError(error, "retrieval weights are not numerically valid");
        return false;
      }
      for (size_t index = 0; index < candidates.size(); ++index) {
        const double weight = weights[index] / weightSum;
        for (uint32_t dimension = 0; dimension < m_dimensions; ++dimension) {
          output[dimension] += static_cast<float>(
              static_cast<double>(candidates[index].values[dimension]) *
              weight);
        }
      }
    }
    for (uint32_t dimension = 0; dimension < m_dimensions; ++dimension) {
      output[dimension] =
          output[dimension] * indexRate + query[dimension] * (1.0f - indexRate);
    }
  }
  return true;
}

bool RVCRetrievalIndex::SearchBlend(const std::vector<float> &queryFrames,
                                    std::vector<float> *outputFrames,
                                    size_t topK, float indexRate,
                                    std::string *error) const {
  if (!outputFrames) {
    SetError(error, "output vector is null");
    return false;
  }
  if (m_dimensions == 0 || queryFrames.size() % m_dimensions != 0) {
    SetError(error, "query vector length is not a whole frame count");
    return false;
  }
  try {
    outputFrames->resize(queryFrames.size());
  } catch (...) {
    SetError(error, "output vector allocation failed");
    return false;
  }
  return SearchBlend(queryFrames.data(), queryFrames.size() / m_dimensions,
                     outputFrames->data(), topK, indexRate, error);
}

} // namespace auralis
