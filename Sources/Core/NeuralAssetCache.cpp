#include "NeuralAssetCache.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <iomanip>
#include <sstream>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace auralis {
namespace {

constexpr uint32_t kMaximumMatchingCacheEntries = 64u;
std::atomic<uint64_t> g_cacheNameSequence{1u};

bool Fail(std::string value, std::string *error) {
  if (error)
    *error = std::move(value);
  return false;
}

bool HasNoSymlinkComponent(const std::filesystem::path &path,
                           std::string *error) {
  std::error_code filesystemError;
  const auto absolute =
      std::filesystem::absolute(path, filesystemError).lexically_normal();
  if (filesystemError || absolute.empty() || !absolute.is_absolute())
    return Fail("cannot resolve RuntimeAssets cache path", error);

  std::filesystem::path inspected = absolute.root_path();
  for (const auto &component : absolute.relative_path()) {
    inspected /= component;
    const auto status =
        std::filesystem::symlink_status(inspected, filesystemError);
    if (!filesystemError && std::filesystem::is_symlink(status)) {
      return Fail("symbolic link in RuntimeAssets cache path rejected",
                  error);
    }
    if (filesystemError &&
        filesystemError !=
            std::make_error_code(std::errc::no_such_file_or_directory)) {
      return Fail("cannot inspect RuntimeAssets cache path", error);
    }
    filesystemError.clear();
  }
  return true;
}

bool EnsurePrivateCacheRoot(const std::filesystem::path &root,
                            std::string *error) {
  if (root.empty())
    return Fail("RuntimeAssets cache root is empty", error);
  if (!HasNoSymlinkComponent(root, error))
    return false;

  std::error_code filesystemError;
  std::filesystem::create_directories(root, filesystemError);
  if (filesystemError)
    return Fail("cannot create RuntimeAssets cache root", error);

  const auto status = std::filesystem::symlink_status(root, filesystemError);
  if (filesystemError || std::filesystem::is_symlink(status) ||
      !std::filesystem::is_directory(status)) {
    return Fail("RuntimeAssets cache root is not a regular directory",
                error);
  }
  struct stat nativeStatus {};
  if (lstat(root.c_str(), &nativeStatus) != 0 ||
      nativeStatus.st_uid != getuid() ||
      (nativeStatus.st_mode & 0022) != 0) {
    return Fail(
        "RuntimeAssets cache root must be owned by this user and not "
        "group/world writable",
        error);
  }
  return true;
}

std::vector<std::filesystem::path> ExistingEntries(
    const std::filesystem::path &root, std::string_view prefix,
    std::string *error) {
  std::vector<std::filesystem::path> entries;
  std::error_code filesystemError;
  for (std::filesystem::directory_iterator iterator(root, filesystemError),
       end;
       !filesystemError && iterator != end; iterator.increment(filesystemError)) {
    const auto name = iterator->path().filename().string();
    if (!std::string_view(name).starts_with(prefix))
      continue;
    if (entries.size() >= kMaximumMatchingCacheEntries) {
      if (error)
        *error = "RuntimeAssets cache entry bound exceeded";
      return {};
    }
    const auto status =
        std::filesystem::symlink_status(iterator->path(), filesystemError);
    if (filesystemError)
      break;
    if (!std::filesystem::is_symlink(status) &&
        std::filesystem::is_directory(status)) {
      entries.push_back(iterator->path());
    }
  }
  if (filesystemError) {
    if (error)
      *error = "cannot enumerate RuntimeAssets cache";
    return {};
  }
  std::sort(entries.begin(), entries.end(), std::greater<>());
  return entries;
}

std::filesystem::path UniqueDestination(
    const std::filesystem::path &root, std::string_view prefix) {
  const uint64_t now = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
  const uint64_t sequence =
      g_cacheNameSequence.fetch_add(1u, std::memory_order_relaxed);
  std::ostringstream name;
  name << prefix << std::hex << now << '-' << static_cast<uint64_t>(getpid())
       << '-' << sequence;
  return root / name.str();
}

} // namespace

bool NeuralAssetCache::PrepareFCPE(
    const std::filesystem::path &checkpoint,
    const std::filesystem::path &cacheRoot,
    NeuralCanonicalCacheResult<FCPEWeightCanonicalizationResult> *result,
    std::string *error) const {
  return PrepareFCPE(checkpoint, cacheRoot, 12u, result, error);
}

bool NeuralAssetCache::PrepareFCPE(
    const std::filesystem::path &checkpoint,
    const std::filesystem::path &cacheRoot,
    uint32_t fixedFrameCount,
    NeuralCanonicalCacheResult<FCPEWeightCanonicalizationResult> *result,
    std::string *error) const {
  if (!result)
    return Fail("FCPE cache result is null", error);
  if (fixedFrameCount == 0u ||
      fixedFrameCount > kFCPEMaximumFrameLimit) {
    return Fail("FCPE fixed frame count is out of bounds", error);
  }
  const auto root = cacheRoot / "FCPE";
  if (!EnsurePrivateCacheRoot(root, error))
    return false;

  FCPEWeightCanonicalizationOptions options;
  options.importOptions.fixedFrameCount = fixedFrameCount;
  options.importOptions.maximumFrameCount = fixedFrameCount;
  const std::string prefix =
      "fcpe-v1-t" + std::to_string(fixedFrameCount) + "-";
  uint32_t rejected = 0u;
  std::string entryError;
  const auto entries = ExistingEntries(root, prefix, &entryError);
  if (!entryError.empty())
    return Fail(entryError, error);
  for (const auto &entry : entries) {
    FCPEWeightCanonicalizationResult opened;
    if (FCPEWeightCanonicalizer{}.OpenExisting(
            checkpoint, options, entry, &opened, &entryError)) {
      NeuralCanonicalCacheResult<FCPEWeightCanonicalizationResult> prepared;
      prepared.canonical = std::move(opened);
      prepared.reusedExisting = true;
      prepared.rejectedExistingEntries = rejected;
      *result = std::move(prepared);
      if (error)
        error->clear();
      return true;
    }
    ++rejected;
  }

  FCPEWeightCanonicalizationResult canonical;
  const auto destination = UniqueDestination(root, prefix);
  if (!FCPEWeightCanonicalizer{}.Canonicalize(
          checkpoint, options, destination, &canonical, error)) {
    return false;
  }
  NeuralCanonicalCacheResult<FCPEWeightCanonicalizationResult> prepared;
  prepared.canonical = std::move(canonical);
  prepared.rejectedExistingEntries = rejected;
  *result = std::move(prepared);
  if (error)
    error->clear();
  return true;
}

bool NeuralAssetCache::PrepareRMVPE(
    const std::filesystem::path &source,
    const std::filesystem::path &cacheRoot,
    NeuralCanonicalCacheResult<RMVPEWeightCanonicalizationResult> *result,
    std::string *error) const {
  return PrepareRMVPE(source, cacheRoot, 32u, result, error);
}

bool NeuralAssetCache::PrepareRMVPE(
    const std::filesystem::path &source,
    const std::filesystem::path &cacheRoot,
    uint32_t fixedFrameCount,
    NeuralCanonicalCacheResult<RMVPEWeightCanonicalizationResult> *result,
    std::string *error) const {
  if (!result)
    return Fail("RMVPE cache result is null", error);
  if (fixedFrameCount == 0u || fixedFrameCount > 4096u) {
    return Fail("RMVPE fixed frame count is out of bounds", error);
  }
  const auto root = cacheRoot / "RMVPE";
  if (!EnsurePrivateCacheRoot(root, error))
    return false;

  RMVPEWeightCanonicalizationOptions options;
  options.importOptions.fixedInputShapes.push_back(
      {"input", {1, 128, static_cast<int64_t>(fixedFrameCount)}});
  const std::string prefix =
      "rmvpe-v1-t" + std::to_string(fixedFrameCount) + "-";
  uint32_t rejected = 0u;
  std::string entryError;
  const auto entries = ExistingEntries(root, prefix, &entryError);
  if (!entryError.empty())
    return Fail(entryError, error);
  for (const auto &entry : entries) {
    RMVPEWeightCanonicalizationResult opened;
    if (RMVPEWeightCanonicalizer{}.OpenExisting(
            source, options, entry, &opened, &entryError)) {
      NeuralCanonicalCacheResult<RMVPEWeightCanonicalizationResult> prepared;
      prepared.canonical = std::move(opened);
      prepared.reusedExisting = true;
      prepared.rejectedExistingEntries = rejected;
      *result = std::move(prepared);
      if (error)
        error->clear();
      return true;
    }
    ++rejected;
  }

  RMVPEWeightCanonicalizationResult canonical;
  const auto destination = UniqueDestination(root, prefix);
  if (!RMVPEWeightCanonicalizer{}.Canonicalize(
          source, options, destination, &canonical, error)) {
    return false;
  }
  NeuralCanonicalCacheResult<RMVPEWeightCanonicalizationResult> prepared;
  prepared.canonical = std::move(canonical);
  prepared.rejectedExistingEntries = rejected;
  *result = std::move(prepared);
  if (error)
    error->clear();
  return true;
}

} // namespace auralis
