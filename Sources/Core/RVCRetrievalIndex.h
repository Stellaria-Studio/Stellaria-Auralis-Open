#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace auralis {

class RVCRetrievalIndex;

// Caller-owned scratch storage for allocation-free realtime retrieval queries.
// A workspace is bound to one loaded index generation and one topK value.
// Configure it outside the audio path, then reuse it for every SearchBlend
// call made by that caller. Concurrent callers must use separate workspaces.
class RVCRetrievalSearchWorkspace {
public:
  RVCRetrievalSearchWorkspace() = default;
  RVCRetrievalSearchWorkspace(const RVCRetrievalIndex &index, size_t topK,
                              std::string *error = nullptr);

  bool Configure(const RVCRetrievalIndex &index, size_t topK,
                 std::string *error = nullptr);
  void Reset() noexcept;

  bool IsConfigured() const noexcept { return m_owner != nullptr; }
  size_t TopK() const noexcept { return m_topK; }

private:
  struct Candidate {
    float distance = 0.0f;
    int64_t id = -1;
    const float *values = nullptr;
  };

  static bool CandidateBefore(const Candidate &lhs,
                              const Candidate &rhs) noexcept;

  const RVCRetrievalIndex *m_owner = nullptr;
  uint64_t m_generation = 0;
  uint32_t m_dimensions = 0;
  size_t m_listCount = 0;
  size_t m_topK = 0;
  std::vector<std::pair<float, size_t>> m_centroidDistances;
  std::vector<Candidate> m_candidates;
  std::vector<double> m_weights;
  std::vector<float> m_aliasedQuery;

  friend class RVCRetrievalIndex;
};

// One ArrayInvertedLists list from a Faiss IndexIVFFlat file. Vectors are
// retained as row-major FP32 values and ids are the original Faiss labels.
struct RVCRetrievalList {
  std::vector<float> vectors;
  std::vector<int64_t> ids;

  size_t Size(uint32_t dimensions) const noexcept;
};

// Safe, dependency-free reader for the exact Faiss serialization subset used
// by standard RVC indices:
//   IndexIVFFlat ("IwFl"), IndexFlatL2 ("IxF2"), DirectMap::NoMap,
//   ArrayInvertedLists ("ilar"), with either "full" or "sprs" sizes.
//
// This is format compatibility, not copied Faiss implementation. Unsupported
// index families, metrics, direct maps, inverted-list backends, host-native
// layouts, or trailing data are rejected instead of being interpreted.
class RVCRetrievalIndex {
public:
  // Production RVC entry point. Only ContentVec dimensions used by RVC v1
  // and v2 (256 and 768) are accepted.
  bool Load(const std::filesystem::path &path, std::string *error);

  // Exact-dimension entry point for callers that already know the model
  // contract and for small deterministic tests. expectedDimensions must be
  // non-zero and is cross-validated against both IVF and quantizer headers.
  bool Load(const std::filesystem::path &path, uint32_t expectedDimensions,
            std::string *error);

  void Reset() noexcept;

  uint32_t Dimensions() const noexcept { return m_dimensions; }
  uint64_t TotalVectors() const noexcept { return m_totalVectors; }
  uint64_t ListCount() const noexcept { return m_lists.size(); }
  uint64_t ProbeCount() const noexcept { return m_probeCount; }
  const std::vector<float> &Centroids() const noexcept { return m_centroids; }
  const std::vector<RVCRetrievalList> &Lists() const noexcept {
    return m_lists;
  }

  // Reproduces the RVC retrieval blend for row-major query frames:
  //   weight = (1 / squared_l2_distance)^2; normalize(weight)
  //   output = retrieved * indexRate + query * (1 - indexRate)
  //
  // IVF list selection honors the serialized nprobe value. The function
  // requires at least topK candidates, as Faiss would otherwise return -1
  // labels and the RVC realtime pipeline declines the blend. Exact-distance
  // ties use their well-defined limiting value (uniform exact-match weight)
  // instead of producing inf/inf NaNs.
  bool SearchBlend(const float *queryFrames, size_t frameCount,
                   float *outputFrames, size_t topK = 8, float indexRate = 1.0f,
                   std::string *error = nullptr) const;

  // Realtime overload. Configure workspace for this index and the same topK
  // before entering the audio path. A stale, foreign, or shape-mismatched
  // workspace is rejected before outputFrames is modified.
  bool SearchBlend(const float *queryFrames, size_t frameCount,
                   float *outputFrames, RVCRetrievalSearchWorkspace &workspace,
                   size_t topK = 8, float indexRate = 1.0f,
                   std::string *error = nullptr) const;

  bool SearchBlend(const std::vector<float> &queryFrames,
                   std::vector<float> *outputFrames, size_t topK = 8,
                   float indexRate = 1.0f, std::string *error = nullptr) const;

private:
  bool LoadImpl(const std::filesystem::path &path, uint32_t expectedDimensions,
                bool requireRVCContentDimensions, std::string *error);

  uint32_t m_dimensions = 0;
  uint64_t m_totalVectors = 0;
  uint64_t m_probeCount = 0;
  std::vector<float> m_centroids;
  std::vector<RVCRetrievalList> m_lists;
  uint64_t m_generation = 1;

  friend class RVCRetrievalSearchWorkspace;
};

} // namespace auralis
