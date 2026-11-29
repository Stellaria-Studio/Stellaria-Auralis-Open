#include "NeuralAssetLocator.h"

#if defined(_WIN32)
#define NOMINMAX
#include <Windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#include <pwd.h>
#include <sys/types.h>
#include <unistd.h>
#else
#include <pwd.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include <array>
#include <cstdlib>
#include <limits>
#include <sstream>
#include <string_view>

namespace auralis {
namespace {

bool Fail(std::string value, std::string *error) {
  if (error)
    *error = std::move(value);
  return false;
}

bool IsRegularFileWithoutSymlinkComponents(
    const std::filesystem::path &candidate) {
  std::error_code filesystemError;
  const auto absolute =
      std::filesystem::absolute(candidate, filesystemError).lexically_normal();
  if (filesystemError || absolute.empty() || !absolute.is_absolute())
    return false;

  std::filesystem::path inspected = absolute.root_path();
  for (const auto &component : absolute.relative_path()) {
    inspected /= component;
    const auto status =
        std::filesystem::symlink_status(inspected, filesystemError);
    if (filesystemError || std::filesystem::is_symlink(status))
      return false;
  }
  const auto status = std::filesystem::status(absolute, filesystemError);
  return !filesystemError && std::filesystem::is_regular_file(status);
}

std::filesystem::path ExecutablePath() {
#if defined(_WIN32)
  std::vector<wchar_t> bytes(512u, L'\0');
  for (;;) {
    const DWORD length = GetModuleFileNameW(
        nullptr, bytes.data(), static_cast<DWORD>(bytes.size()));
    if (length == 0u)
      return {};
    if (length + 1u < bytes.size()) {
      std::error_code error;
      return std::filesystem::absolute(
          std::filesystem::path(bytes.data(), bytes.data() + length), error)
          .lexically_normal();
    }
    if (bytes.size() >= 32768u)
      return {};
    bytes.resize(std::min<size_t>(bytes.size() * 2u, 32768u), L'\0');
  }
#elif defined(__APPLE__)
  uint32_t capacity = 0;
  (void)_NSGetExecutablePath(nullptr, &capacity);
  if (capacity == 0 ||
      capacity > static_cast<uint32_t>(
                     std::numeric_limits<int32_t>::max())) {
    return {};
  }
  std::vector<char> bytes(capacity + 1u, '\0');
  if (_NSGetExecutablePath(bytes.data(), &capacity) != 0)
    return {};
  std::error_code error;
  return std::filesystem::absolute(bytes.data(), error).lexically_normal();
#else
  std::vector<char> bytes(512u, '\0');
  for (;;) {
    const ssize_t length = readlink("/proc/self/exe", bytes.data(),
                                    bytes.size() - 1u);
    if (length < 0)
      return {};
    if (static_cast<size_t>(length) < bytes.size() - 1u) {
      bytes[static_cast<size_t>(length)] = '\0';
      std::error_code error;
      return std::filesystem::absolute(bytes.data(), error).lexically_normal();
    }
    if (bytes.size() >= 32768u)
      return {};
    bytes.resize(std::min<size_t>(bytes.size() * 2u, 32768u), '\0');
  }
#endif
}

void AppendUnique(std::vector<std::filesystem::path> *paths,
                  const std::filesystem::path &path) {
  if (!paths || path.empty())
    return;
  const auto normalized = path.lexically_normal();
  for (const auto &existing : *paths) {
    if (existing == normalized)
      return;
  }
  paths->push_back(normalized);
}

void AppendEnvironmentRoot(std::vector<std::filesystem::path> *roots,
                           const char *name) {
  const char *value = std::getenv(name);
  if (value && value[0] != '\0')
    AppendUnique(roots, std::filesystem::path(value));
}

std::filesystem::path FirstMatching(
    const std::vector<std::filesystem::path> &roots,
    const std::vector<std::filesystem::path> &relativeCandidates,
    std::string *rootLabel) {
  for (const auto &root : roots) {
    for (const auto &relative : relativeCandidates) {
      const auto candidate = root / relative;
      if (!IsRegularFileWithoutSymlinkComponents(candidate))
        continue;
      std::error_code error;
      const auto absolute =
          std::filesystem::absolute(candidate, error).lexically_normal();
      if (error)
        continue;
      if (rootLabel)
        *rootLabel = root.string();
      return absolute;
    }
  }
  return {};
}

std::filesystem::path ExplicitEnvironmentFile(const char *name) {
  const char *value = std::getenv(name);
  if (!value || value[0] == '\0')
    return {};
  const std::filesystem::path candidate(value);
  if (!IsRegularFileWithoutSymlinkComponents(candidate))
    return {};
  std::error_code error;
  return std::filesystem::absolute(candidate, error).lexically_normal();
}

} // namespace

std::filesystem::path NeuralAssetLocator::DefaultApplicationSupportRoot() {
#if defined(_WIN32)
  const wchar_t *localAppData = _wgetenv(L"LOCALAPPDATA");
  if (!localAppData || localAppData[0] == L'\0')
    return {};
  return std::filesystem::path(localAppData) / "Stellaria Studio" /
         "Stellaria Auralis";
#elif defined(__APPLE__)
  const passwd *entry = getpwuid(getuid());
  if (!entry || !entry->pw_dir || entry->pw_dir[0] == '\0')
    return {};
  return std::filesystem::path(entry->pw_dir) / "Library" /
         "Application Support" / "Stellaria Auralis";
#else
  if (const char *xdg = std::getenv("XDG_DATA_HOME"); xdg && xdg[0] != '\0')
    return std::filesystem::path(xdg) / "Stellaria Auralis";
  const passwd *entry = getpwuid(getuid());
  if (!entry || !entry->pw_dir || entry->pw_dir[0] == '\0')
    return {};
  return std::filesystem::path(entry->pw_dir) / ".local" / "share" /
         "Stellaria Auralis";
#endif
}

std::filesystem::path NeuralAssetLocator::DefaultCanonicalCacheRoot() {
  const auto support = DefaultApplicationSupportRoot();
  return support.empty() ? std::filesystem::path{}
                         : support / "RuntimeAssets";
}

bool NeuralAssetLocator::Resolve(const NeuralAssetLocatorOptions &options,
                                 NeuralAssetLocations *locations,
                                 std::string *error) const {
  if (!locations)
    return Fail("neural asset output is null", error);

  NeuralAssetLocations resolved;
  resolved.canonicalCacheRoot = DefaultCanonicalCacheRoot();

  std::vector<std::filesystem::path> roots;
  for (const auto &root : options.additionalRoots)
    AppendUnique(&roots, root);

  if (options.inspectEnvironment) {
    AppendEnvironmentRoot(&roots, "AURALIS_AUXILIARY_ASSET_ROOT");
  }

  if (options.inspectApplicationSupport) {
    const auto support = DefaultApplicationSupportRoot();
    AppendUnique(&roots, support / "NeuralModels");
    AppendUnique(&roots, support);
  }

  if (options.inspectBundleResources) {
    const auto executable = ExecutablePath();
    if (!executable.empty()) {
      const auto resources =
          executable.parent_path().parent_path() / "Resources";
      AppendUnique(&roots, resources / "NeuralModels");
      AppendUnique(&roots, resources);
    }
  }

  if (options.inspectEnvironment)
    AppendEnvironmentRoot(&roots, "AURALIS_RVCMAX_ROOT");

  if (options.inspectDevelopmentTree) {
    const auto sourceRoot =
        std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
    AppendUnique(&roots, sourceRoot.parent_path() / "RVCMAX_Nvidia_xiaoyuan");

    std::error_code errorCode;
    auto current = std::filesystem::current_path(errorCode);
    for (uint32_t depth = 0; !errorCode && depth < 5u && !current.empty();
         ++depth) {
      AppendUnique(&roots, current / "RVCMAX_Nvidia_xiaoyuan");
      const auto parent = current.parent_path();
      if (parent == current)
        break;
      current = parent;
    }
  }

  std::string huBERTRoot;
  std::string fcpeRoot;
  std::string rmvpeRoot;
  if (options.inspectEnvironment)
    resolved.huBERTCheckpoint =
        ExplicitEnvironmentFile("AURALIS_HUBERT_CHECKPOINT");
  if (resolved.huBERTCheckpoint.empty()) {
    resolved.huBERTCheckpoint = FirstMatching(
        roots,
        {"hubert_base.pt", "hubert/hubert_base.pt",
         "RVC_Core/assets/hubert/hubert_base.pt",
         "NeuralModels/hubert/hubert_base.pt"},
        &huBERTRoot);
  } else {
    huBERTRoot = "AURALIS_HUBERT_CHECKPOINT";
  }

  if (options.inspectEnvironment)
    resolved.fcpeCheckpoint =
        ExplicitEnvironmentFile("AURALIS_FCPE_CHECKPOINT");
  if (resolved.fcpeCheckpoint.empty()) {
    resolved.fcpeCheckpoint = FirstMatching(
        roots,
        {"fcpe_c_v001.pt", "fcpe/fcpe_c_v001.pt",
         "Runtime/Lib/site-packages/torchfcpe/assets/fcpe_c_v001.pt",
         "NeuralModels/fcpe/fcpe_c_v001.pt"},
        &fcpeRoot);
  } else {
    fcpeRoot = "AURALIS_FCPE_CHECKPOINT";
  }

  if (options.inspectEnvironment)
    resolved.rmvpeModel = ExplicitEnvironmentFile("AURALIS_RMVPE_MODEL");
  if (resolved.rmvpeModel.empty()) {
    resolved.rmvpeModel = FirstMatching(
        roots,
        {"rmvpe.onnx", "rmvpe/rmvpe.onnx",
         "RVC_Core/assets/rmvpe/rmvpe.onnx",
         "NeuralModels/rmvpe/rmvpe.onnx"},
        &rmvpeRoot);
  } else {
    rmvpeRoot = "AURALIS_RMVPE_MODEL";
  }

  std::vector<std::string> missing;
  if (resolved.huBERTCheckpoint.empty())
    missing.emplace_back("HuBERT/ContentVec");
  if (resolved.fcpeCheckpoint.empty())
    missing.emplace_back("FCPE");
  if (resolved.rmvpeModel.empty())
    missing.emplace_back("RMVPE");
  if (!missing.empty()) {
    std::ostringstream message;
    message << "missing local auxiliary neural asset";
    if (missing.size() != 1u)
      message << 's';
    message << ": ";
    for (size_t index = 0; index < missing.size(); ++index) {
      if (index != 0)
        message << ", ";
      message << missing[index];
    }
    message
        << ". Install them under the app's NeuralModels directory or set "
           "AURALIS_HUBERT_CHECKPOINT, AURALIS_FCPE_CHECKPOINT, and "
           "AURALIS_RMVPE_MODEL. No Windows runtime is loaded.";
    return Fail(message.str(), error);
  }

  std::ostringstream summary;
  summary << "HuBERT=" << huBERTRoot << " · FCPE=" << fcpeRoot
          << " · RMVPE=" << rmvpeRoot;
  resolved.resolutionSummary = summary.str();
  *locations = std::move(resolved);
  if (error)
    error->clear();
  return true;
}

} // namespace auralis
