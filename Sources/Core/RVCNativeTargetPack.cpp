#include "RVCNativeTargetPack.h"

#if __has_include("BasicX/BasicXStSLExecutionContract.h")
#include "BasicX/BasicXStSLExecutionContract.h"
#define AURALIS_HAS_STSL_CONTRACT_BRIDGE 1
#else
#define AURALIS_HAS_STSL_CONTRACT_BRIDGE 0
#endif

#include <QByteArray>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>

#include <algorithm>
#include <array>
#include <cctype>
#include <set>
#include <span>
#include <string_view>
#include <utility>

namespace auralis {
namespace {

using ArtifactABI = Stellaria::BasicX::TensorKernelArtifactABI;

struct ArtifactContract {
  std::string_view family;
  std::string_view entry;
  std::string_view abiName;
  ArtifactABI abi;
};

// Explicit Metal-v2-only candidate; the original CUDA/v1 table is unchanged.
constexpr ArtifactContract kMetalTiledConv1DContract = {
    "Conv1D", "rvc_conv1d_nct_tiled16", "stsl-structured-conv1d-nct-f16",
    ArtifactABI::StSLMetalConv1DOutputTile16x16F16};

constexpr ArtifactContract kMetalWideConv1DContract = {
    "Conv1D", "rvc_conv1d_nct_tiled32", "stsl-structured-conv1d-nct-f16",
    ArtifactABI::StSLMetalConv1DOutputTile32x32F16};

constexpr ArtifactContract kMetalCachedLayerNormLastContract = {
    "LayerNorm", "hubert_layer_norm_last_cached", "stsl-structured-layer-norm-last-f16",
    ArtifactABI::StSLMetalLayerNormLastRowReductionF16};

constexpr ArtifactContract kMetalWideLinearContract = {
    "Linear", "rvc_linear_tiled32", "stsl-structured-linear-f16",
    ArtifactABI::StSLMetalLinearOutputTile32x32F16};

constexpr ArtifactContract kMetalWideStackedLinearContract = {
    "StackedLinear3", "hubert_stacked_linear3_tiled32", "stsl-structured-stacked-linear3-f16",
    ArtifactABI::StSLMetalStackedLinear3OutputTile32x32F16};

constexpr ArtifactContract kMetalParallelAttentionCoreContract = {
    "RelativeSelfAttentionCore", "rvc_relative_self_attention_core_parallel",
    "stsl-structured-relative-attention-core-f16",
    ArtifactABI::StSLMetalRelativeAttentionOutputLanesF16};

constexpr std::array<ArtifactContract, 26> kContracts = {{
    {"Add", "rvc_add_broadcast", "stsl-structured-broadcast-f16",
     ArtifactABI::StSLStructuredBroadcastF16},
    {"Multiply", "rvc_multiply_broadcast", "stsl-structured-broadcast-f16",
     ArtifactABI::StSLStructuredBroadcastF16},
    {"ReLU", "rvc_relu", "stsl-structured-unary-f16",
     ArtifactABI::StSLStructuredUnaryF16},
    {"Subtract", "rvc_subtract_broadcast", "stsl-structured-broadcast-f16",
     ArtifactABI::StSLStructuredBroadcastF16},
    {"Divide", "rvc_divide_broadcast", "stsl-structured-broadcast-f16",
     ArtifactABI::StSLStructuredBroadcastF16},
    {"Exp", "rvc_exp", "stsl-structured-unary-f16",
     ArtifactABI::StSLStructuredUnaryF16},
    {"Identity", "rvc_identity", "stsl-structured-unary-f16",
     ArtifactABI::StSLStructuredUnaryF16},
    {"Tanh", "rvc_tanh", "stsl-structured-unary-f16",
     ArtifactABI::StSLStructuredUnaryF16},
    {"LeakyReLU", "rvc_leaky_relu", "stsl-structured-unary-scalar-f16",
     ArtifactABI::StSLStructuredUnaryScalarF16},
    {"Cast", "rvc_cast_f16_f32", "stsl-structured-cast-f16-f32",
     ArtifactABI::StSLStructuredCastF16ToF32},
    {"Concat", "rvc_concat_axis1", "stsl-structured-concat-axis1-f16",
     ArtifactABI::StSLStructuredConcatAxis1F16},
    {"Flip", "rvc_flip_axis1", "stsl-structured-flip-axis1-f16",
     ArtifactABI::StSLStructuredFlipAxis1F16},
    {"Interpolate1DLinear", "rvc_identity", "stsl-structured-unary-f16",
     ArtifactABI::StSLStructuredUnaryF16},
    {"Transpose", "rvc_transpose_021", "stsl-structured-transpose-021-f16",
     ArtifactABI::StSLStructuredTranspose021F16},
    {"FusedAddTanhSigmoid", "rvc_fused_add_tanh_sigmoid",
     "stsl-structured-fused-gate-f16", ArtifactABI::StSLStructuredFusedGateF16},
    {"Pad", "rvc_pad_constant", "stsl-structured-pad-f16",
     ArtifactABI::StSLStructuredPadF16},
    {"SequenceMask", "rvc_sequence_mask", "stsl-structured-sequence-mask-f16",
     ArtifactABI::StSLStructuredSequenceMaskF16},
    {"Slice", "rvc_slice_units16", "stsl-structured-slice-units16",
     ArtifactABI::StSLStructuredSliceUnits16},
    {"Split", "rvc_split_axis1_units16", "stsl-structured-split-axis1-units16",
     ArtifactABI::StSLStructuredSplitAxis1Units16},
    {"Embedding", "rvc_embedding", "stsl-structured-embedding-f16",
     ArtifactABI::StSLStructuredEmbeddingF16},
    {"Linear", "rvc_linear", "stsl-structured-linear-f16",
     ArtifactABI::StSLStructuredLinearF16},
    {"LayerNorm", "rvc_layer_norm_axis1", "stsl-structured-layer-norm-axis1-f16",
     ArtifactABI::StSLStructuredLayerNormAxis1F16},
    {"Conv1D", "rvc_conv1d_nct", "stsl-structured-conv1d-nct-f16",
     ArtifactABI::StSLStructuredConv1DNCTF16},
    {"ConvTranspose1D", "rvc_conv_transpose1d_nct",
     "stsl-structured-conv-transpose1d-nct-f16",
     ArtifactABI::StSLStructuredConvTranspose1DNCTF16},
    {"NSFSource", "rvc_nsf_source", "stsl-structured-nsf-source-f16",
     ArtifactABI::StSLStructuredNSFSourceF16},
    {"RelativeSelfAttentionCore", "rvc_relative_self_attention_core",
     "stsl-structured-relative-attention-core-f16",
     ArtifactABI::StSLStructuredRelativeSelfAttentionCoreF16},
}};

constexpr std::array<ArtifactContract, 15> kHuBERTContracts = {{
    {"Add", "rvc_add_broadcast", "stsl-structured-broadcast-f16",
     ArtifactABI::StSLStructuredBroadcastF16},
    {"Concat", "hubert_concat_axis2", "stsl-structured-concat-axis2-f16",
     ArtifactABI::StSLStructuredConcatAxis2F16},
    {"Conv1D", "rvc_conv1d_nct", "stsl-structured-conv1d-nct-f16",
     ArtifactABI::StSLStructuredConv1DNCTF16},
    {"GELU", "hubert_gelu", "stsl-structured-unary-f16",
     ArtifactABI::StSLStructuredUnaryF16},
    {"GroupNorm", "hubert_group_norm_nct",
     "stsl-structured-group-norm-nct-f16",
     ArtifactABI::StSLStructuredGroupNormNCTF16},
    {"Interpolate1DNearest", "hubert_interpolate_nearest_nct",
     "stsl-structured-interpolate-nearest-nct-f16",
     ArtifactABI::StSLStructuredInterpolate1DNearestNCTF16},
    {"LayerNorm", "hubert_layer_norm_last",
     "stsl-structured-layer-norm-last-f16",
     ArtifactABI::StSLStructuredLayerNormLastF16},
    {"Linear", "rvc_linear", "stsl-structured-linear-f16",
     ArtifactABI::StSLStructuredLinearF16},
    {"MatMul", "hubert_batched_matmul",
     "stsl-structured-batched-matmul-f16",
     ArtifactABI::StSLStructuredBatchedMatMulF16},
    {"Mul", "hubert_multiply_tensor_scalar",
     "stsl-structured-tensor-scalar-multiply-f16",
     ArtifactABI::StSLStructuredTensorScalarMultiplyF16},
    {"Reshape", "rvc_identity", "stsl-structured-view-copy-f16",
     ArtifactABI::StSLStructuredViewCopyF16},
    {"Slice", "rvc_slice_units16", "stsl-structured-slice-units16",
     ArtifactABI::StSLStructuredSliceUnits16},
    {"Softmax", "hubert_softmax_last", "stsl-structured-softmax-last-f16",
     ArtifactABI::StSLStructuredSoftmaxLastF16},
    {"StackedLinear3", "hubert_stacked_linear3",
     "stsl-structured-stacked-linear3-f16",
     ArtifactABI::StSLStructuredStackedLinear3F16},
    {"Transpose", "hubert_transpose_permute",
     "stsl-structured-transpose-permute-f16",
     ArtifactABI::StSLStructuredTransposePermuteF16},
}};

constexpr std::array<ArtifactContract, 11> kFCPEContracts = {{
    {"Add", "rvc_add_broadcast", "stsl-structured-broadcast-f16",
     ArtifactABI::StSLStructuredBroadcastF16},
    {"Conv1D", "rvc_conv1d_nct", "stsl-structured-conv1d-nct-f16",
     ArtifactABI::StSLStructuredConv1DNCTF16},
    {"GroupNorm", "hubert_group_norm_nct",
     "stsl-structured-group-norm-nct-f16",
     ArtifactABI::StSLStructuredGroupNormNCTF16},
    {"LayerNorm", "hubert_layer_norm_last",
     "stsl-structured-layer-norm-last-f16",
     ArtifactABI::StSLStructuredLayerNormLastF16},
    {"LeakyReLU", "rvc_leaky_relu", "stsl-structured-unary-scalar-f16",
     ArtifactABI::StSLStructuredUnaryScalarF16},
    {"Linear", "rvc_linear", "stsl-structured-linear-f16",
     ArtifactABI::StSLStructuredLinearF16},
    {"PointwiseConv1DGLU", "fcpe_pointwise_conv1d_glu",
     "stsl-structured-pointwise-conv1d-glu-f16",
     ArtifactABI::StSLStructuredPointwiseConv1DGLUF16},
    {"Sigmoid", "fcpe_sigmoid", "stsl-structured-unary-f16",
     ArtifactABI::StSLStructuredUnaryF16},
    {"Swish", "fcpe_swish", "stsl-structured-unary-f16",
     ArtifactABI::StSLStructuredUnaryF16},
    {"Transpose", "hubert_transpose_permute",
     "stsl-structured-transpose-permute-f16",
     ArtifactABI::StSLStructuredTransposePermuteF16},
    {"WeightNormMaterialize", "fcpe_weight_norm_materialize",
     "stsl-structured-weight-norm-materialize-f16",
     ArtifactABI::StSLStructuredWeightNormMaterializeF16},
}};

constexpr std::array<ArtifactContract, 14> kRMVPEContracts = {{
    {"Add", "rmvpe_add_broadcast_rank4",
     "stsl-structured-broadcast-rank4-f16",
     ArtifactABI::StSLStructuredBroadcastRank4F16},
    {"AveragePool2D", "rmvpe_average_pool2d_nchw",
     "stsl-structured-average-pool2d-nchw-f16",
     ArtifactABI::StSLStructuredAveragePool2DNCHWF16},
    {"BatchNormalization", "rmvpe_batch_norm_nchw",
     "stsl-structured-batch-normalization-nchw-f16",
     ArtifactABI::StSLStructuredBatchNormalizationNCHWF16},
    {"Concat", "rmvpe_concat_axis1_nchw",
     "stsl-structured-concat-axis1-nchw-f16",
     ArtifactABI::StSLStructuredConcatAxis1NCHWF16},
    {"Conv2D", "rmvpe_conv2d_nchw", "stsl-structured-conv2d-nchw-f16",
     ArtifactABI::StSLStructuredConv2DNCHWF16},
    {"ConvTranspose2D", "rmvpe_conv_transpose2d_nchw",
     "stsl-structured-conv-transpose2d-nchw-f16",
     ArtifactABI::StSLStructuredConvTranspose2DNCHWF16},
    {"GRU", "rmvpe_bidirectional_gru",
     "stsl-structured-bidirectional-gru-f16",
     ArtifactABI::StSLStructuredBidirectionalGRUF16},
    {"MatMul", "rmvpe_matmul_3d_2d",
     "stsl-structured-matmul-3d-2d-f16",
     ArtifactABI::StSLStructuredMatMul3Dx2DF16},
    {"Pad", "rvc_identity", "stsl-structured-view-copy-f16",
     ArtifactABI::StSLStructuredViewCopyF16},
    {"ReLU", "rvc_relu", "stsl-structured-unary-f16",
     ArtifactABI::StSLStructuredUnaryF16},
    {"Reshape", "rvc_identity", "stsl-structured-view-copy-f16",
     ArtifactABI::StSLStructuredViewCopyF16},
    {"Sigmoid", "fcpe_sigmoid", "stsl-structured-unary-f16",
     ArtifactABI::StSLStructuredUnaryF16},
    {"Transpose", "hubert_transpose_permute",
     "stsl-structured-transpose-permute-f16",
     ArtifactABI::StSLStructuredTransposePermuteF16},
    {"Unsqueeze", "rvc_identity", "stsl-structured-view-copy-f16",
     ArtifactABI::StSLStructuredViewCopyF16},
}};

constexpr std::array<ArtifactContract, 5> kAVFContracts = {{
    {"Add", "rvc_add_broadcast", "stsl-structured-broadcast-f16",
     ArtifactABI::StSLStructuredBroadcastF16},
    {"Clamp", "avf_clamp", "stsl-structured-clamp-f16",
     ArtifactABI::StSLStructuredClampF16},
    {"Conv1D", "rvc_conv1d_nct", "stsl-structured-conv1d-nct-f16",
     ArtifactABI::StSLStructuredConv1DNCTF16},
    {"FusedAddTanhSigmoid", "rvc_fused_add_tanh_sigmoid",
     "stsl-structured-fused-gate-f16", ArtifactABI::StSLStructuredFusedGateF16},
    {"Pad", "rvc_pad_constant", "stsl-structured-pad-f16",
     ArtifactABI::StSLStructuredPadF16},
}};

constexpr qint64 kMaximumManifestBytes = 1 << 20;
constexpr qint64 kMaximumArtifactBytes = 8 << 20;
constexpr qint64 kMaximumTargetPackBytes = 128 << 20;

bool Fail(std::string* error, std::string message) {
  if (error) *error = std::move(message);
  return false;
}

bool IsLowerHexSHA256(std::string_view value) {
  return value.size() == 64u &&
         std::all_of(value.begin(), value.end(), [](unsigned char character) {
           return (character >= '0' && character <= '9') ||
                  (character >= 'a' && character <= 'f');
         });
}

bool IsSafeDeviceCacheKey(std::string_view value) {
  return !value.empty() && value.size() <= 256u &&
         std::all_of(value.begin(), value.end(), [](unsigned char character) {
           return std::isalnum(character) || character == '-' ||
                  character == '_' || character == '.';
         });
}

std::string SHA256(const QByteArray& bytes) {
  return QCryptographicHash::hash(bytes, QCryptographicHash::Sha256)
      .toHex().toStdString();
}

QByteArray Quoted(std::string_view value) {
  return QByteArray("\"") + QByteArray(value.data(),
      static_cast<qsizetype>(value.size())) + '"';
}

QByteArray ArtifactIdentity(const ArtifactContract& contract,
                            std::string_view codeHash,
                            std::string_view packDigest) {
  QByteArray value("{\"abi\":");
  value += Quoted(contract.abiName);
  value += ",\"codeSHA256\":";
  value += Quoted(codeHash);
  value += ",\"entryPoint\":";
  value += Quoted(contract.entry);
  value += ",\"opFamily\":";
  value += Quoted(contract.family);
  value += ",\"schema\":\"com.stellaria.stsl.tensor-artifact.identity.v1\"";
  value += ",\"targetPackDigest\":";
  value += Quoted(packDigest);
  value += '}';
  return value;
}

QByteArray TargetPackIdentity(
    const std::vector<std::pair<const ArtifactContract*, std::string>>& records,
    std::string_view identitySchema) {
  QByteArray value("{\"profile\":\"sm_6_0\",\"records\":[");
  for (size_t index = 0u; index < records.size(); ++index) {
    if (index) value += ',';
    const auto& [contract, codeHash] = records[index];
    value += "{\"abi\":";
    value += Quoted(contract->abiName);
    value += ",\"codeSHA256\":";
    value += Quoted(codeHash);
    value += ",\"entryPoint\":";
    value += Quoted(contract->entry);
    value += ",\"opFamily\":";
    value += Quoted(contract->family);
    value += '}';
  }
  value += "],\"schema\":";
  value += Quoted(identitySchema);
  value += ",\"target\":\"cuda-ptx\"}";
  return value;
}

QByteArray RealizationIdentity(std::string_view artifactKey,
                               std::string_view deviceCacheKey,
                               std::string_view packDigest) {
  QByteArray value("{\"artifactKey\":");
  value += Quoted(artifactKey);
  value += ",\"backend\":\"basicx-tensor-session-native-v6\"";
  value += ",\"deviceCacheKey\":";
  value += Quoted(deviceCacheKey);
  value += ",\"profile\":\"sm_6_0\"";
  value += ",\"schema\":\"com.stellaria.basicx.tensor-realization.identity.v1\"";
  value += ",\"target\":\"cuda-ptx\"";
  value += ",\"targetPackDigest\":";
  value += Quoted(packDigest);
  value += '}';
  return value;
}

bool HasExactKeys(const QJsonObject& object,
                  std::initializer_list<const char*> names) {
  if (object.size() != static_cast<qsizetype>(names.size())) return false;
  return std::all_of(names.begin(), names.end(),
                     [&object](const char* name) { return object.contains(name); });
}

const ArtifactContract* FindContract(
    std::string_view family,
    std::span<const ArtifactContract> contracts) {
  const auto found = std::find_if(
      contracts.begin(), contracts.end(), [family](const auto& contract) {
        return contract.family == family;
      });
  return found == contracts.end() ? nullptr : &*found;
}

#include "RVCMetalTargetPack.inc"

bool LoadNativeTargetPack(
    const std::filesystem::path& manifestPath,
    std::string deviceCacheKey,
    RVCNativeTargetPack* targetPack,
    std::string* error,
    const std::vector<std::string>& expectedArtifactKeys,
    std::span<const ArtifactContract> contracts,
    std::string_view documentSchema,
    std::string_view identitySchema) {
  if (!targetPack)
    return Fail(error, "RVC target-pack output is null");
  if (!IsSafeDeviceCacheKey(deviceCacheKey))
    return Fail(error, "invalid BasicX device cache key");

  const QString requested = QDir::cleanPath(
      QString::fromStdWString(manifestPath.wstring()));
  const QFileInfo manifestInfo(requested);
  if (!manifestInfo.exists() || !manifestInfo.isFile() ||
      manifestInfo.isSymLink() || manifestInfo.size() <= 0 ||
      manifestInfo.size() > kMaximumManifestBytes)
    return Fail(error, "RVC target-pack manifest is missing, linked, or oversized");
  const QFileInfo requestedRoot(manifestInfo.absolutePath());
  const QFileInfo requestedArtifacts(
      QDir(manifestInfo.absolutePath()).filePath(QStringLiteral("artifacts")));
  if (!requestedRoot.isDir() || requestedRoot.isSymLink() ||
      !requestedArtifacts.isDir() || requestedArtifacts.isSymLink())
    return Fail(error, "RVC target-pack directory is missing or linked");
  const QString canonicalManifest = manifestInfo.canonicalFilePath();
  const QString canonicalRoot = manifestInfo.dir().canonicalPath();
  if (canonicalManifest.isEmpty() || canonicalRoot.isEmpty())
    return Fail(error, "RVC target-pack manifest cannot be canonicalized");

  QFile manifest(canonicalManifest);
  if (!manifest.open(QIODevice::ReadOnly))
    return Fail(error, "RVC target-pack manifest cannot be opened");
  const QByteArray bytes = manifest.read(kMaximumManifestBytes + 1);
  if (bytes.isEmpty() || bytes.size() > kMaximumManifestBytes)
    return Fail(error, "RVC target-pack manifest could not be read safely");
  QJsonParseError parseError;
  const QJsonDocument document = QJsonDocument::fromJson(bytes, &parseError);
  if (parseError.error != QJsonParseError::NoError || !document.isObject())
    return Fail(error, "invalid RVC target-pack JSON");
  const QJsonObject root = document.object();
  // AVF is deliberately outside the new Metal adaptation scope.
  if (root.value("schema").toString().toStdString() == PackSchemaV2(documentSchema) &&
      documentSchema != "com.stellaria.stsl.avf-target-pack.v1") {
    return LoadMetalNativeTargetPack(root, canonicalManifest, canonicalRoot,
        deviceCacheKey, targetPack, error, expectedArtifactKeys, contracts,
        documentSchema, identitySchema);
  }
  if (!HasExactKeys(root, {"artifactCount", "artifacts", "profile", "schema",
                           "target", "targetPackDigest"}))
    return Fail(error, "RVC target-pack root contract is not exact");
  if (root.value("schema").toString().toStdString() != documentSchema ||
      root.value("target").toString() != QStringLiteral("cuda-ptx") ||
      root.value("profile").toString() != QStringLiteral("sm_6_0") ||
      !root.value("artifactCount").isDouble() ||
      root.value("artifactCount").toInt(-1) !=
          static_cast<int>(contracts.size()) ||
      !root.value("artifacts").isArray())
    return Fail(error, "RVC target-pack header contract mismatch");
  const std::string declaredPackDigest =
      root.value("targetPackDigest").toString().toStdString();
  if (!IsLowerHexSHA256(declaredPackDigest))
    return Fail(error, "RVC target-pack digest is not lowercase SHA-256");

  const QJsonArray artifactArray = root.value("artifacts").toArray();
  if (artifactArray.size() != static_cast<qsizetype>(contracts.size()))
    return Fail(error, "RVC target-pack artifact count mismatch");
  std::set<std::string> seenFamilies;
  std::set<std::string> seenKeys;
  std::vector<std::pair<const ArtifactContract*, std::string>> identities;
  std::vector<Stellaria::BasicX::TensorKernelArtifact> artifacts;
  identities.reserve(contracts.size());
  artifacts.reserve(contracts.size());
  qint64 totalBytes = 0;
  for (const QJsonValue& value : artifactArray) {
    if (!value.isObject())
      return Fail(error, "RVC target-pack artifact is not an object");
    const QJsonObject object = value.toObject();
    if (!HasExactKeys(object,
        {"abi", "artifactKey", "code", "codeSHA256", "entryPoint",
         "genericStSLFallback", "inlinePtxSpecialization", "opFamily"}))
      return Fail(error, "RVC target-pack artifact contract is not exact");
    const std::string family = object.value("opFamily").toString().toStdString();
    const ArtifactContract* contract = FindContract(family, contracts);
    if (!contract || !seenFamilies.insert(family).second)
      return Fail(error, "RVC target-pack contains an unknown or duplicate family");
    const std::string entry = object.value("entryPoint").toString().toStdString();
    const std::string abiName = object.value("abi").toString().toStdString();
    const std::string codeHash = object.value("codeSHA256").toString().toStdString();
    const std::string artifactKey = object.value("artifactKey").toString().toStdString();
    const std::string expectedCode = "artifacts/" + entry + ".ptx";
    if (entry != contract->entry || abiName != contract->abiName ||
        object.value("code").toString().toStdString() != expectedCode ||
        !IsLowerHexSHA256(codeHash) || !IsLowerHexSHA256(artifactKey) ||
        !object.value("genericStSLFallback").isBool() ||
        !object.value("genericStSLFallback").toBool() ||
        !object.value("inlinePtxSpecialization").isBool() ||
        object.value("inlinePtxSpecialization").toBool())
      return Fail(error, "RVC target-pack artifact ABI or policy mismatch: " + family);
    if (!seenKeys.insert(artifactKey).second)
      return Fail(error, "RVC target-pack contains a duplicate artifact key");

    const QString artifactPath = QDir(canonicalRoot).filePath(
        QString::fromStdString(expectedCode));
    const QFileInfo artifactInfo(artifactPath);
    if (!artifactInfo.exists() || !artifactInfo.isFile() ||
        artifactInfo.isSymLink() || artifactInfo.size() <= 0 ||
        artifactInfo.size() > kMaximumArtifactBytes)
      return Fail(error, "RVC PTX is missing, linked, empty, or oversized: " + family);
    const QString canonicalArtifact = QDir::fromNativeSeparators(
        artifactInfo.canonicalFilePath());
    const QString rootPrefix =
        QDir::fromNativeSeparators(canonicalRoot) + '/';
    if (canonicalArtifact.isEmpty() ||
        !canonicalArtifact.startsWith(rootPrefix, Qt::CaseInsensitive))
      return Fail(error, "RVC PTX escapes its target-pack root: " + family);
    totalBytes += artifactInfo.size();
    if (totalBytes > kMaximumTargetPackBytes)
      return Fail(error, "RVC target-pack exceeds its total size limit");
    QFile artifactFile(canonicalArtifact);
    if (!artifactFile.open(QIODevice::ReadOnly))
      return Fail(error, "RVC PTX cannot be opened: " + family);
    const QByteArray ptx = artifactFile.read(kMaximumArtifactBytes + 1);
    if (ptx.size() != artifactInfo.size() || SHA256(ptx) != codeHash)
      return Fail(error, "RVC PTX content hash mismatch: " + family);

    identities.emplace_back(contract, codeHash);
    Stellaria::BasicX::TensorKernelArtifact artifact;
    artifact.opFamily = family;
    artifact.entryPoint = entry;
    artifact.artifactKey = artifactKey;
    artifact.targetPackDigest = declaredPackDigest;
    artifact.deviceCacheKey = deviceCacheKey;
    artifact.abi = contract->abi;
    artifact.ptx.assign(ptx.begin(), ptx.end());
    artifact.genericStSLFallback = 1u;
    artifact.inlinePtxSpecialization = 0u;
    artifacts.push_back(std::move(artifact));
  }
  if (seenFamilies.size() != contracts.size())
    return Fail(error, "RVC target-pack operator allowlist is incomplete");
  if (SHA256(TargetPackIdentity(identities, identitySchema)) != declaredPackDigest)
    return Fail(error, "RVC target-pack aggregate identity mismatch");
  for (size_t index = 0u; index < artifacts.size(); ++index) {
    const auto& [contract, codeHash] = identities[index];
    if (SHA256(ArtifactIdentity(*contract, codeHash, declaredPackDigest)) !=
        artifacts[index].artifactKey)
      return Fail(error, "RVC artifact identity mismatch: " +
                         artifacts[index].opFamily);
    artifacts[index].realizationKey = SHA256(RealizationIdentity(
        artifacts[index].artifactKey, deviceCacheKey, declaredPackDigest));
  }
  if (!expectedArtifactKeys.empty()) {
    std::set<std::string> expected(expectedArtifactKeys.begin(),
                                   expectedArtifactKeys.end());
    if (expected.size() != expectedArtifactKeys.size() || expected != seenKeys)
      return Fail(error, "RVC target-pack does not match the capability plan keys");
  }

  RVCNativeTargetPack result;
  result.manifestPath = std::filesystem::path(canonicalManifest.toStdWString());
  result.target = "cuda-ptx";
  result.profile = "sm_6_0";
  result.targetPackDigest = declaredPackDigest;
  result.artifacts = std::move(artifacts);
  *targetPack = std::move(result);
  return true;
}

} // namespace

bool LoadRVCNativeTargetPack(
    const std::filesystem::path& manifestPath,
    std::string deviceCacheKey,
    RVCNativeTargetPack* targetPack,
    std::string* error,
    const std::vector<std::string>& expectedArtifactKeys) {
  return LoadNativeTargetPack(
      manifestPath, std::move(deviceCacheKey), targetPack, error,
      expectedArtifactKeys, kContracts,
      "com.stellaria.stsl.rvc-target-pack.v1",
      "com.stellaria.stsl.rvc-target-pack.identity.v1");
}

bool LoadHuBERTNativeTargetPack(
    const std::filesystem::path& manifestPath,
    std::string deviceCacheKey,
    HuBERTNativeTargetPack* targetPack,
    std::string* error,
    const std::vector<std::string>& expectedArtifactKeys) {
  if (!targetPack)
    return Fail(error, "HuBERT target-pack output is null");
  RVCNativeTargetPack loaded;
  if (!LoadNativeTargetPack(
          manifestPath, std::move(deviceCacheKey), &loaded, error,
          expectedArtifactKeys, kHuBERTContracts,
          "com.stellaria.stsl.hubert-target-pack.v1",
          "com.stellaria.stsl.hubert-target-pack.identity.v1")) {
    return false;
  }
  HuBERTNativeTargetPack result;
  result.manifestPath = std::move(loaded.manifestPath);
  result.target = std::move(loaded.target);
  result.profile = std::move(loaded.profile);
  result.targetPackDigest = std::move(loaded.targetPackDigest);
  result.artifacts = std::move(loaded.artifacts);
  *targetPack = std::move(result);
  return true;
}

bool LoadFCPENativeTargetPack(
    const std::filesystem::path& manifestPath,
    std::string deviceCacheKey,
    FCPENativeTargetPack* targetPack,
    std::string* error,
    const std::vector<std::string>& expectedArtifactKeys) {
  if (!targetPack)
    return Fail(error, "FCPE target-pack output is null");
  RVCNativeTargetPack loaded;
  if (!LoadNativeTargetPack(
          manifestPath, std::move(deviceCacheKey), &loaded, error,
          expectedArtifactKeys, kFCPEContracts,
          "com.stellaria.stsl.fcpe-target-pack.v1",
          "com.stellaria.stsl.fcpe-target-pack.identity.v1")) {
    return false;
  }
  FCPENativeTargetPack result;
  result.manifestPath = std::move(loaded.manifestPath);
  result.target = std::move(loaded.target);
  result.profile = std::move(loaded.profile);
  result.targetPackDigest = std::move(loaded.targetPackDigest);
  result.artifacts = std::move(loaded.artifacts);
  *targetPack = std::move(result);
  return true;
}

bool LoadRMVPENativeTargetPack(
    const std::filesystem::path& manifestPath,
    std::string deviceCacheKey,
    RMVPENativeTargetPack* targetPack,
    std::string* error,
    const std::vector<std::string>& expectedArtifactKeys) {
  if (!targetPack)
    return Fail(error, "RMVPE target-pack output is null");
  RVCNativeTargetPack loaded;
  if (!LoadNativeTargetPack(
          manifestPath, std::move(deviceCacheKey), &loaded, error,
          expectedArtifactKeys, kRMVPEContracts,
          "com.stellaria.stsl.rmvpe-target-pack.v1",
          "com.stellaria.stsl.rmvpe-target-pack.identity.v1")) {
    return false;
  }
  RMVPENativeTargetPack result;
  result.manifestPath = std::move(loaded.manifestPath);
  result.target = std::move(loaded.target);
  result.profile = std::move(loaded.profile);
  result.targetPackDigest = std::move(loaded.targetPackDigest);
  result.artifacts = std::move(loaded.artifacts);
  *targetPack = std::move(result);
  return true;
}

bool LoadAVFNativeTargetPack(
    const std::filesystem::path& manifestPath,
    std::string deviceCacheKey,
    AVFNativeTargetPack* targetPack,
    std::string* error,
    const std::vector<std::string>& expectedArtifactKeys) {
  if (!targetPack)
    return Fail(error, "AVF target-pack output is null");
  RVCNativeTargetPack loaded;
  if (!LoadNativeTargetPack(
          manifestPath, std::move(deviceCacheKey), &loaded, error,
          expectedArtifactKeys, kAVFContracts,
          "com.stellaria.stsl.avf-target-pack.v1",
          "com.stellaria.stsl.avf-target-pack.identity.v1")) {
    return false;
  }
  AVFNativeTargetPack result;
  result.manifestPath = std::move(loaded.manifestPath);
  result.target = std::move(loaded.target);
  result.profile = std::move(loaded.profile);
  result.targetPackDigest = std::move(loaded.targetPackDigest);
  result.artifacts = std::move(loaded.artifacts);
  *targetPack = std::move(result);
  return true;
}

} // namespace auralis
