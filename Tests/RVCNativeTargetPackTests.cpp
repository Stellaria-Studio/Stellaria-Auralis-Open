#include "RVCNativeTargetPack.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace {

bool Require(bool condition, const std::string& message) {
  if (!condition)
    std::cerr << "[RVCNativeTargetPackTests] " << message << '\n';
  return condition;
}

bool IsSHA256(const std::string& value) {
  return value.size() == 64u &&
         std::all_of(value.begin(), value.end(), [](unsigned char character) {
           return (character >= '0' && character <= '9') ||
                  (character >= 'a' && character <= 'f');
         });
}

struct TemporaryDirectory {
  std::filesystem::path path;
  ~TemporaryDirectory() {
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }
};

} // namespace

int main(int argc, char** argv) {
  if (argc == 4 && std::string_view(argv[1]) == "--metal") {
    using ABI = Stellaria::BasicX::TensorKernelArtifactABI;
    constexpr char device[] = "apple-metal-runtime";
    auralis::RVCNativeTargetPack rvc;
    auralis::HuBERTNativeTargetPack hubert;
    std::string error;
    if (!Require(auralis::LoadRVCNativeTargetPack(argv[2], device, &rvc, &error), error) ||
        !Require(auralis::LoadHuBERTNativeTargetPack(argv[3], device, &hubert, &error), error))
      return 1;

    const auto expectABI = [](const auto& pack, std::string_view family, ABI abi) {
      return pack.target == "metal" && std::any_of(pack.artifacts.begin(), pack.artifacts.end(),
          [family, abi](const auto& artifact) {
            return artifact.opFamily == family && artifact.abi == abi;
          });
    };
    if (!Require(expectABI(rvc, "Conv1D", ABI::StSLMetalConv1DOutputTile32x32F16),
                 "RVC Conv1D launch ABI is incorrect") ||
        !Require(expectABI(rvc, "Linear", ABI::StSLMetalLinearOutputTile32x32F16),
                 "RVC Linear launch ABI is incorrect") ||
        !Require(expectABI(rvc, "RelativeSelfAttentionCore", ABI::StSLMetalRelativeAttentionOutputLanesF16),
                 "RVC relative attention launch ABI is incorrect") ||
        !Require(expectABI(hubert, "LayerNorm", ABI::StSLMetalLayerNormLastRowReductionF16),
                 "HuBERT row reduction launch ABI is incorrect") ||
        !Require(expectABI(hubert, "StackedLinear3", ABI::StSLMetalStackedLinear3OutputTile32x32F16),
                 "HuBERT stacked projection launch ABI is incorrect"))
      return 1;
    std::cout << "[RVCNativeTargetPackTests] Metal launch ABIs validated for both packs\n";
    return 0;
  }

#if !defined(AURALIS_STSL_RVC_TARGET_PACK_MANIFEST)
  std::cout << "[RVCNativeTargetPackTests] SKIP: no StSL target pack configured\n";
  return 77;
#else
  const std::filesystem::path manifest =
      AURALIS_STSL_RVC_TARGET_PACK_MANIFEST;
  if (!std::filesystem::is_regular_file(manifest)) {
    std::cout << "[RVCNativeTargetPackTests] SKIP: build the StSL RVC target pack\n";
    return 77;
  }
  constexpr char kDeviceKey[] = "nvidia-10de-sm89-driver12080";
  auralis::RVCNativeTargetPack pack;
  std::string error;
  if (!Require(auralis::LoadRVCNativeTargetPack(
                   manifest, kDeviceKey, &pack, &error), error) ||
      !Require(pack.target == "cuda-ptx" && pack.profile == "sm_6_0",
               "target/profile mismatch") ||
      !Require(IsSHA256(pack.targetPackDigest), "pack digest is invalid") ||
      !Require(pack.artifacts.size() == 26u, "artifact count mismatch")) {
    return 1;
  }
  std::set<std::string> families;
  std::set<std::string> keys;
  std::vector<std::string> expectedKeys;
  for (const auto& artifact : pack.artifacts) {
    families.insert(artifact.opFamily);
    keys.insert(artifact.artifactKey);
    expectedKeys.push_back(artifact.artifactKey);
    if (!Require(IsSHA256(artifact.artifactKey) &&
                     IsSHA256(artifact.realizationKey) &&
                     artifact.targetPackDigest == pack.targetPackDigest &&
                     artifact.deviceCacheKey == kDeviceKey &&
                     !artifact.ptx.empty(),
                 "loaded artifact identity is incomplete")) {
      return 1;
    }
  }
  if (!Require(families.size() == 26u && keys.size() == 26u,
               "operator families or artifact identities are not unique"))
    return 1;

  auralis::RVCNativeTargetPack reloaded;
  if (!Require(auralis::LoadRVCNativeTargetPack(
                   manifest, kDeviceKey, &reloaded, &error, expectedKeys), error) ||
      !Require(reloaded.artifacts.front().realizationKey ==
                   pack.artifacts.front().realizationKey,
               "realization identity is not deterministic")) {
    return 1;
  }
  expectedKeys.front() = std::string(64u, '0');
  if (!Require(!auralis::LoadRVCNativeTargetPack(
                   manifest, kDeviceKey, &reloaded, &error, expectedKeys),
               "capability plan key mismatch was accepted")) {
    return 1;
  }

  TemporaryDirectory temporary;
  temporary.path = std::filesystem::temp_directory_path() /
      ("auralis-rvc-target-pack-" + std::to_string(
          std::chrono::steady_clock::now().time_since_epoch().count()));
  const std::filesystem::path copiedRoot = temporary.path / "pack";
  std::error_code copyError;
  std::filesystem::create_directories(temporary.path, copyError);
  if (!Require(!copyError, "could not create target-pack temporary directory"))
    return 1;
  std::filesystem::copy(manifest.parent_path(), copiedRoot,
                        std::filesystem::copy_options::recursive, copyError);
  if (!Require(!copyError, "could not create target-pack corruption fixture"))
    return 1;
  const std::filesystem::path copiedManifest = copiedRoot / "target-pack.json";
  const std::filesystem::path corrupted =
      copiedRoot / "artifacts" / "rvc_add_broadcast.ptx";
  {
    std::fstream stream(corrupted, std::ios::binary | std::ios::in | std::ios::out);
    char byte = 0;
    stream.read(&byte, 1);
    byte ^= 0x01;
    stream.seekp(0);
    stream.write(&byte, 1);
    if (!Require(static_cast<bool>(stream), "could not corrupt PTX fixture"))
      return 1;
  }
  if (!Require(!auralis::LoadRVCNativeTargetPack(
                   copiedManifest, kDeviceKey, &reloaded, &error),
               "corrupted PTX was accepted")) {
    return 1;
  }
  std::cout << "[RVCNativeTargetPackTests] verified 26 content-addressed "
               "artifacts and fail-closed corruption handling\n";
  return 0;
#endif
}
