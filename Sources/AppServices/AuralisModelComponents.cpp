#include "AuralisModelComponents.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QStandardPaths>

#include <array>

namespace auralis {
namespace {

constexpr qint64 kMaximumManifestBytes = 256 * 1024;

struct ModelComponentDefinition {
  const char *id;
  const char *name;
  const char *description;
  bool builtIn;
  std::array<const char *, 2> features;
  std::array<const char *, 2> executionModes;
};

constexpr std::array<ModelComponentDefinition, 5> kDefinitions{{
    {"auralis-voice-foundation", "Auralis Voice Foundation",
     "软件内置的声线基础架构与模型包契约", true,
     {"voice-foundation", nullptr}, {nullptr, nullptr}},
    {"rvc", "RVC", "实时变声与离线 RVC 推理", false,
     {"realtime-rvc", "offline-rvc"}, {"realtime-rvc", "offline-rvc"}},
    {"tts", "TTS", "文本转语音模型推理", false,
     {"tts", nullptr}, {"tts", nullptr}},
    {"svc", "SVC", "离线歌声转换模型推理", false,
     {"svc", nullptr}, {"svc", nullptr}},
    {"midi-singing", "MIDI 演唱", "由 MIDI 驱动的歌声合成",
     false, {"midi-singing", nullptr}, {"midi-singing", nullptr}},
}};

const ModelComponentDefinition *DefinitionForId(const QString &id) {
  for (const auto &definition : kDefinitions) {
    if (id == QString::fromLatin1(definition.id)) return &definition;
  }
  return nullptr;
}

bool ReadJsonObject(const QString &path, QJsonObject *object) {
  const QFileInfo info(path);
  if (!info.isFile() || info.isSymLink() || info.size() <= 0 ||
      info.size() > kMaximumManifestBytes)
    return false;
  QFile file(path);
  if (!object || !file.open(QIODevice::ReadOnly))
    return false;
  QJsonParseError parseError;
  const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
  if (parseError.error != QJsonParseError::NoError || !document.isObject())
    return false;
  *object = document.object();
  return true;
}

bool IsSafeRelativePath(const QString &value) {
  if (value.trimmed().isEmpty() || value.contains(QChar::Null) ||
      QDir::isAbsolutePath(value))
    return false;
  const QString normalized = QDir::fromNativeSeparators(value);
  const QStringList parts = normalized.split(QLatin1Char('/'), Qt::SkipEmptyParts);
  if (parts.contains(QStringLiteral(".")) || parts.contains(QStringLiteral("..")))
    return false;
  const QString cleaned = QDir::cleanPath(normalized);
  return cleaned != QStringLiteral(".") && cleaned != QStringLiteral("..") &&
         !cleaned.startsWith(QStringLiteral("../")) &&
         !cleaned.startsWith(QLatin1Char('/')) &&
         !cleaned.contains(QLatin1Char(':'));
}

bool IsRegularPayloadFile(const QString &root, const QString &relative) {
  if (!IsSafeRelativePath(relative)) return false;
  const QFileInfo rootInfo(root);
  if (!rootInfo.isDir() || rootInfo.isSymLink()) return false;

  QDir cursor(root);
  const QStringList parts = QDir::fromNativeSeparators(relative).split(
      '/', Qt::SkipEmptyParts);
  for (int index = 0; index + 1 < parts.size(); ++index) {
    const QFileInfo directory(cursor.filePath(parts[index]));
    if (!directory.isDir() || directory.isSymLink()) return false;
    if (!cursor.cd(parts[index])) return false;
  }
  const QFileInfo payload(QDir(root).filePath(relative));
  return payload.isFile() && !payload.isSymLink() && payload.size() > 0;
}

bool ReadUniqueStrings(const QJsonValue &value, QStringList *strings,
                       bool allowEmpty = false) {
  if (!strings || !value.isArray()) return false;
  strings->clear();
  for (const QJsonValue &entry : value.toArray()) {
    if (!entry.isString()) return false;
    const QString text = entry.toString().trimmed();
    if (text.isEmpty() || strings->contains(text)) {
      strings->clear();
      return false;
    }
    strings->push_back(text);
  }
  return allowEmpty || !strings->isEmpty();
}

QStringList RequiredExecutionModes(const ModelComponentDefinition &definition) {
  QStringList result;
  for (const char *mode : definition.executionModes) {
    if (mode) result.push_back(QString::fromLatin1(mode));
  }
  return result;
}

bool HasExactValues(const QStringList &actual, const QStringList &required) {
  if (actual.size() != required.size()) return false;
  for (const QString &value : required) {
    if (!actual.contains(value)) return false;
  }
  return true;
}

bool IsDeclarativeNativePayload(const QString &relative) {
  if (!IsSafeRelativePath(relative)) return false;
  static const QStringList forbiddenExtensions{
      QStringLiteral(".py"), QStringLiteral(".pyc"), QStringLiteral(".exe"),
      QStringLiteral(".dll"), QStringLiteral(".so"),
      QStringLiteral(".dylib"), QStringLiteral(".bat"),
      QStringLiteral(".cmd"), QStringLiteral(".ps1"),
      QStringLiteral(".sh")};
  const QString lowered = relative.toLower();
  for (const QString &extension : forbiddenExtensions) {
    if (lowered.endsWith(extension)) return false;
  }
  return true;
}

bool NativePlanReady(const QString &componentRoot, const QString &componentId,
                     const QString &relativePath,
                     QStringList *resolvedArtifactKeys) {
  if (!IsRegularPayloadFile(componentRoot, relativePath)) return false;
  QJsonObject plan;
  if (!ReadJsonObject(QDir(componentRoot).filePath(relativePath), &plan) ||
      plan.value(QStringLiteral("schema")).toString() !=
          QStringLiteral("com.stellaria.auralis.native-plan.v1") ||
      plan.value(QStringLiteral("componentId")).toString() != componentId ||
      plan.value(QStringLiteral("artifactRuntime")).toString() !=
          QString::fromLatin1(ModelComponentCatalog::kStSLArtifactAbi) ||
      plan.value(QStringLiteral("realizationPolicy")).toString() !=
          QStringLiteral("device-local-prewarm") ||
      plan.value(QStringLiteral("nativeCoverage")).toDouble(-1.0) != 1.0 ||
      !plan.value(QStringLiteral("fallbackOperators")).isArray() ||
      !plan.value(QStringLiteral("fallbackOperators")).toArray().isEmpty())
    return false;

  QStringList artifactKeys;
  QStringList compilePhases;
  if (!ReadUniqueStrings(plan.value(QStringLiteral("artifactKeys")),
                         &artifactKeys) ||
      !ReadUniqueStrings(plan.value(QStringLiteral("compilePhases")),
                         &compilePhases) ||
      !compilePhases.contains(QStringLiteral("prewarm")) ||
      compilePhases.contains(QStringLiteral("audio-realtime")) ||
      compilePhases.contains(QStringLiteral("render-critical")) ||
      compilePhases.contains(QStringLiteral("captured-graph")))
    return false;

  static const QRegularExpression artifactKeyPattern(
      QStringLiteral("^[0-9a-f]{64}$"));
  for (const QString &key : artifactKeys) {
    if (!artifactKeyPattern.match(key).hasMatch()) return false;
  }
  if (resolvedArtifactKeys) *resolvedArtifactKeys = artifactKeys;
  return true;
}

bool NativePackReady(const QString &componentRoot,
                     const QJsonObject &manifest,
                     const ModelComponentDefinition &definition,
                     ModelComponentState *state) {
  if (!state || manifest.contains(QStringLiteral("runtime"))) return false;
  const QJsonObject abi = manifest.value(QStringLiteral("abi")).toObject();
  if (abi.value(QStringLiteral("auralis")).toString() !=
          QString::fromLatin1(ModelComponentCatalog::kAuralisPackAbi) ||
      abi.value(QStringLiteral("basicx")).toString() !=
          QString::fromLatin1(ModelComponentCatalog::kBasicXModelAbi) ||
      abi.value(QStringLiteral("spx")).toString() !=
          QString::fromLatin1(ModelComponentCatalog::kSPXGraphAbi) ||
      abi.value(QStringLiteral("stsl")).toString() !=
          QString::fromLatin1(ModelComponentCatalog::kStSLArtifactAbi))
    return false;

  if (!ReadUniqueStrings(manifest.value(QStringLiteral("supportedTasks")),
                         &state->supportedTasks) ||
      !HasExactValues(state->supportedTasks,
                      RequiredExecutionModes(definition)) ||
      !ReadUniqueStrings(
          manifest.value(QStringLiteral("supportedModelFormats")),
          &state->supportedModelFormats) ||
      !ReadUniqueStrings(manifest.value(QStringLiteral("modelImporters")),
                         &state->modelImporters) ||
      !ReadUniqueStrings(manifest.value(QStringLiteral("nodeTypes")),
                         &state->nodeTypes) ||
      !ReadUniqueStrings(manifest.value(QStringLiteral("uiContributions")),
                         &state->uiContributions) ||
      !ReadUniqueStrings(manifest.value(QStringLiteral("requiredOperators")),
                         &state->requiredOperators) ||
      !ReadUniqueStrings(
          manifest.value(QStringLiteral("requiredCapabilities")),
          &state->requiredCapabilities) ||
      !ReadUniqueStrings(manifest.value(QStringLiteral("precisionProfiles")),
                         &state->precisionProfiles))
    return false;

  const QJsonObject provenance =
      manifest.value(QStringLiteral("provenance")).toObject();
  if (manifest.value(QStringLiteral("version")).toString().trimmed().isEmpty() ||
      provenance.value(QStringLiteral("license")).toString().trimmed().isEmpty() ||
      provenance.value(QStringLiteral("source")).toString().trimmed().isEmpty() ||
      !provenance.value(QStringLiteral("rightsConfirmed")).isBool() ||
      !provenance.value(QStringLiteral("rightsConfirmed")).toBool())
    return false;

  const QJsonObject execution =
      manifest.value(QStringLiteral("execution")).toObject();
  const QString nativePlan =
      execution.value(QStringLiteral("nativePlan")).toString();
  if (execution.value(QStringLiteral("kind")).toString() !=
          QStringLiteral("native-basicx") ||
      execution.value(QStringLiteral("modelIR")).toString() !=
          QString::fromLatin1(ModelComponentCatalog::kBasicXModelAbi) ||
      execution.value(QStringLiteral("graphIR")).toString() !=
          QString::fromLatin1(ModelComponentCatalog::kSPXGraphAbi) ||
      execution.value(QStringLiteral("artifactRuntime")).toString() !=
          QString::fromLatin1(ModelComponentCatalog::kStSLArtifactAbi) ||
      !IsDeclarativeNativePayload(nativePlan))
    return false;

  const QJsonArray payloadFiles =
      manifest.value(QStringLiteral("payloadFiles")).toArray();
  if (payloadFiles.isEmpty()) return false;
  bool nativePlanDeclared = false;
  for (const QJsonValue &entry : payloadFiles) {
    if (!entry.isString()) return false;
    const QString relative = entry.toString();
    if (!IsDeclarativeNativePayload(relative) ||
        !IsRegularPayloadFile(componentRoot, relative))
      return false;
    if (relative == nativePlan) nativePlanDeclared = true;
  }
  return nativePlanDeclared &&
         NativePlanReady(componentRoot, state->id, nativePlan,
                         &state->nativeArtifactKeys);
}

bool RuntimePayloadReady(const QString &componentRoot,
                         const QJsonObject &manifest) {
  const QFileInfo componentInfo(componentRoot);
  if (!componentInfo.isDir() || componentInfo.isSymLink()) return false;
  const QJsonObject runtime = manifest.value(QStringLiteral("runtime")).toObject();
  const QString entrypoint = runtime.value(QStringLiteral("entrypoint")).toString();
  const QJsonArray payloadFiles =
      manifest.value(QStringLiteral("payloadFiles")).toArray();
  if (!IsSafeRelativePath(entrypoint) || payloadFiles.isEmpty()) return false;

  bool entrypointDeclared = false;
  for (const QJsonValue &entry : payloadFiles) {
    if (!entry.isString()) return false;
    const QString path = entry.toString();
    if (path == entrypoint) entrypointDeclared = true;
    if (!IsRegularPayloadFile(componentRoot, path)) return false;
  }
  return entrypointDeclared && IsRegularPayloadFile(componentRoot, entrypoint);
}

bool RVCNativeRuntimeSetReady(const QString &weightsRoot,
                              const QString &componentId,
                              const QString &relativeManifest,
                              const QStringList &declaredFiles) {
  if (componentId != QStringLiteral("rvc") ||
      !declaredFiles.contains(relativeManifest) ||
      !IsRegularPayloadFile(weightsRoot, relativeManifest))
    return false;
  QJsonObject manifest;
  if (!ReadJsonObject(QDir(weightsRoot).filePath(relativeManifest), &manifest) ||
      manifest.value(QStringLiteral("schema")).toString() !=
          QStringLiteral("com.stellaria.auralis.rvc-runtime-set.v1") ||
      manifest.value(QStringLiteral("componentId")).toString() != componentId)
    return false;

  const QString rvcPackage =
      manifest.value(QStringLiteral("rvcPackage")).toString();
  const QString huBERTCheckpoint =
      manifest.value(QStringLiteral("huBERTCheckpoint")).toString();
  const QJsonObject pitch = manifest.value(QStringLiteral("pitch")).toObject();
  const QJsonObject targetPacks =
      manifest.value(QStringLiteral("targetPacks")).toObject();
  const QString pitchAlgorithm =
      pitch.value(QStringLiteral("algorithm")).toString();
  const QString pitchCheckpoint =
      pitch.value(QStringLiteral("checkpoint")).toString();
  const QString pitchTargetPack =
      pitch.value(QStringLiteral("targetPack")).toString();
  const QString huBERTTargetPack =
      targetPacks.value(QStringLiteral("huBERT")).toString();
  const QString rvcTargetPack =
      targetPacks.value(QStringLiteral("rvc")).toString();
  QStringList required{relativeManifest, huBERTCheckpoint,
                       pitchCheckpoint, pitchTargetPack, huBERTTargetPack,
                       rvcTargetPack};
  const QString retrievalIndex =
      manifest.value(QStringLiteral("retrievalIndex")).toString();
  if (!retrievalIndex.isEmpty()) required.push_back(retrievalIndex);
  if (pitch.size() != 3 || targetPacks.size() != 2 ||
      (pitchAlgorithm != QStringLiteral("fcpe") &&
       pitchAlgorithm != QStringLiteral("rmvpe")) ||
      !rvcPackage.endsWith(QStringLiteral(".auralis"),
                           Qt::CaseInsensitive))
    return false;
  const QFileInfo packageInfo(QDir(weightsRoot).filePath(rvcPackage));
  if (!IsSafeRelativePath(rvcPackage) || packageInfo.isSymLink()) return false;
  if (packageInfo.isFile()) {
    if (!declaredFiles.contains(rvcPackage) || packageInfo.size() <= 0)
      return false;
  } else if (packageInfo.isDir()) {
    int packageFiles = 0;
    QDirIterator iterator(packageInfo.absoluteFilePath(),
                          QDir::AllEntries | QDir::NoDotAndDotDot,
                          QDirIterator::Subdirectories);
    while (iterator.hasNext()) {
      iterator.next();
      const QFileInfo entry = iterator.fileInfo();
      if (entry.isSymLink()) return false;
      if (!entry.isFile()) continue;
      if (++packageFiles > 8192 || entry.size() <= 0) return false;
      const QString relative = QDir::fromNativeSeparators(
          QDir(weightsRoot).relativeFilePath(entry.absoluteFilePath()));
      if (!declaredFiles.contains(relative)) return false;
    }
    if (packageFiles == 0) return false;
  } else {
    return false;
  }
  for (const QString &relative : required) {
    if (!declaredFiles.contains(relative) ||
        !IsRegularPayloadFile(weightsRoot, relative))
      return false;
  }
  return true;
}

bool WeightSetReady(const QString &componentRoot, const QString &componentId,
                    QString *runtimeSetManifest = nullptr,
                    bool *runtimeSetReady = nullptr) {
  if (runtimeSetManifest) runtimeSetManifest->clear();
  if (runtimeSetReady) *runtimeSetReady = false;
  const QString weightsRoot = QDir(componentRoot).filePath(QStringLiteral("weights"));
  QJsonObject manifest;
  if (!ReadJsonObject(QDir(weightsRoot).filePath(QStringLiteral("weight-set.json")),
                      &manifest) ||
      manifest.value(QStringLiteral("schema")).toString() !=
          QStringLiteral("com.stellaria.auralis.weight-set.v1") ||
      manifest.value(QStringLiteral("componentId")).toString() != componentId)
    return false;

  const QJsonArray files = manifest.value(QStringLiteral("files")).toArray();
  if (files.isEmpty()) return false;
  QStringList declaredFiles;
  for (const QJsonValue &entry : files) {
    if (!entry.isString() ||
        !IsRegularPayloadFile(weightsRoot, entry.toString()))
      return false;
    if (declaredFiles.contains(entry.toString())) return false;
    declaredFiles.push_back(entry.toString());
  }
  const QString runtimeSet =
      manifest.value(QStringLiteral("runtimeSet")).toString();
  if (!runtimeSet.isEmpty()) {
    if (!IsSafeRelativePath(runtimeSet)) return false;
    if (runtimeSetManifest)
      *runtimeSetManifest =
          QStringLiteral("weights/") + QDir::cleanPath(runtimeSet);
    if (runtimeSetReady)
      *runtimeSetReady = RVCNativeRuntimeSetReady(
          weightsRoot, componentId, runtimeSet, declaredFiles);
  }
  return true;
}

bool ExecutionContractReady(const QJsonObject &runtime,
                            const ModelComponentDefinition &definition,
                            QString *protocol, QStringList *declaredModes) {
  if (!protocol || !declaredModes) return false;
  *protocol = runtime.value(QStringLiteral("protocol")).toString();
  declaredModes->clear();

  const QJsonValue modesValue = runtime.value(QStringLiteral("modes"));
  if (!modesValue.isArray()) return false;
  const QJsonArray modes = modesValue.toArray();
  int requiredModeCount = 0;
  for (const char *required : definition.executionModes) {
    if (required) ++requiredModeCount;
  }
  if (requiredModeCount == 0 || modes.size() != requiredModeCount)
    return false;

  for (const QJsonValue &entry : modes) {
    if (!entry.isString()) {
      declaredModes->clear();
      return false;
    }
    const QString mode = entry.toString();
    bool allowed = false;
    for (const char *required : definition.executionModes) {
      if (required && mode == QString::fromLatin1(required)) {
        allowed = true;
        break;
      }
    }
    if (!allowed || declaredModes->contains(mode)) {
      declaredModes->clear();
      return false;
    }
    declaredModes->push_back(mode);
  }
  for (const char *required : definition.executionModes) {
    if (required && !declaredModes->contains(QString::fromLatin1(required))) {
      declaredModes->clear();
      return false;
    }
  }
  return *protocol == QString::fromLatin1(ModelComponentCatalog::kProcessProtocol);
}

ModelComponentState InspectDefinition(const QString &root,
                                      const ModelComponentDefinition &definition) {
  ModelComponentState state;
  state.id = QString::fromLatin1(definition.id);
  state.name = QString::fromUtf8(definition.name);
  state.description = QString::fromUtf8(definition.description);
  state.builtIn = definition.builtIn;
  state.installPath = QDir(root).filePath(state.id);
  state.packageKind = QStringLiteral("not-installed");

  if (state.builtIn) {
    state.packageKind = QStringLiteral("built-in-capability");
    state.manifestPresent = true;
    state.componentInstalled = true;
    state.runtimeCompatible = true;
    state.weightsReady = true;
    state.enabled = true;
    state.executionReady = false;
    state.nativeBasicX = true;
    state.status = QStringLiteral("软件内置 · 等待 Native TensorSession 接入");
    return state;
  }

  const QString manifestPath =
      QDir(state.installPath).filePath(QStringLiteral("component.json"));
  state.manifestPresent = QFileInfo::exists(manifestPath);
  QJsonObject manifest;
  if (!state.manifestPresent || !ReadJsonObject(manifestPath, &manifest)) {
    state.status = state.manifestPresent
                       ? QStringLiteral("组件清单无效")
                       : QStringLiteral("请手动安装 Native Capability Pack");
    return state;
  }
  const QString schema = manifest.value(QStringLiteral("schema")).toString();
  if (manifest.value(QStringLiteral("id")).toString() != state.id ||
      (schema != QString::fromLatin1(ModelComponentCatalog::kNativePackSchema) &&
       schema != QStringLiteral("com.stellaria.auralis.model-component.v1"))) {
    state.status = QStringLiteral("组件身份无效");
    return state;
  }

  state.componentInstalled = true;
  if (schema == QString::fromLatin1(ModelComponentCatalog::kNativePackSchema)) {
    state.packageKind = QStringLiteral("native-capability-pack");
    state.nativeBasicX = true;
    state.nativeContractReady =
        NativePackReady(state.installPath, manifest, definition, &state);
    state.runtimeCompatible = state.nativeContractReady;
    state.releaseArchitectureReady = state.nativeContractReady;
    if (!state.nativeContractReady) {
      state.status = QStringLiteral(
          "已拒绝 · Native Pack ABI、声明或 StSL 预热计划无效");
      return state;
    }
    state.executionModes = state.supportedTasks;
    state.weightsReady =
        WeightSetReady(state.installPath, state.id,
                       &state.runtimeSetManifest,
                       &state.nativeRuntimeSetReady);
    if (!state.weightsReady) {
      state.status = QStringLiteral("Native Pack 已验证 · 请选择模型权重");
      return state;
    }
    state.weightsManifest = QStringLiteral("weights/weight-set.json");
    state.enabled = true;
    // Auralis has admitted the pack and may expose settings. Execution stays
    // fail-closed until the native BasicX TensorSession task bridge exists.
    state.executionReady = false;
    state.status = state.nativeRuntimeSetReady
                       ? QStringLiteral(
                             "Native Runtime Set 已验证 · 等待设备预热")
                       : QStringLiteral(
                             "Native Pack 契约就绪 · 请选择完整 Runtime Set");
    return state;
  }

  state.packageKind = QStringLiteral("migration-validation");
  state.migrationReference = true;
  const QJsonObject runtime = manifest.value(QStringLiteral("runtime")).toObject();
  state.runtimeCompatible =
      runtime.value(QStringLiteral("abi")).toString() ==
          QString::fromLatin1(ModelComponentCatalog::kRuntimeAbi) &&
      runtime.value(QStringLiteral("distribution")).toString() ==
          QString::fromLatin1(ModelComponentCatalog::kRuntimeDistribution) &&
      RuntimePayloadReady(state.installPath, manifest);
  if (!state.runtimeCompatible) {
    state.status = QStringLiteral("已拒绝 · 需要完整的 For BasicXRuntime 组件");
    return state;
  }
  state.entrypoint = runtime.value(QStringLiteral("entrypoint")).toString();

  state.weightsReady = WeightSetReady(state.installPath, state.id);
  if (!state.weightsReady) {
    state.status = QStringLiteral("请选择并下载模型权重");
    return state;
  }
  state.weightsManifest = QStringLiteral("weights/weight-set.json");
  state.enabled = true;
  const bool migrationContractReady = ExecutionContractReady(
      runtime, definition, &state.executionProtocol, &state.executionModes);
  // Legacy process manifests remain useful as migration fixtures, but are not
  // an execution authority. Product execution is admitted exclusively through
  // a verified Native Capability Pack -> BasicX Native Task registration.
  state.executionReady = false;
  state.status = migrationContractReady
                     ? QStringLiteral("迁移验证契约完整 · Release 禁止执行")
                     : QStringLiteral("迁移组件参考 · 进程协议未就绪");
  return state;
}

} // namespace

QVariantMap ModelComponentState::ToVariant() const {
  const bool settingsVisible = enabled && !migrationReference;
  return {{QStringLiteral("id"), id},
          {QStringLiteral("name"), name},
          {QStringLiteral("description"), description},
          {QStringLiteral("packageKind"), packageKind},
          {QStringLiteral("builtIn"), builtIn},
          {QStringLiteral("manifestPresent"), manifestPresent},
          {QStringLiteral("componentInstalled"), componentInstalled},
          {QStringLiteral("runtimeCompatible"), runtimeCompatible},
          {QStringLiteral("weightsReady"), weightsReady},
          {QStringLiteral("enabled"), enabled},
          {QStringLiteral("settingsVisible"), settingsVisible},
          {QStringLiteral("executionReady"), executionReady},
          {QStringLiteral("executionProtocol"), executionProtocol},
          {QStringLiteral("executionModes"), executionModes},
          {QStringLiteral("supportedTasks"), supportedTasks},
          {QStringLiteral("supportedModelFormats"), supportedModelFormats},
          {QStringLiteral("modelImporters"), modelImporters},
          {QStringLiteral("nodeTypes"), nodeTypes},
          {QStringLiteral("uiContributions"), uiContributions},
          {QStringLiteral("requiredOperators"), requiredOperators},
          {QStringLiteral("requiredCapabilities"), requiredCapabilities},
          {QStringLiteral("precisionProfiles"), precisionProfiles},
          {QStringLiteral("nativeArtifactKeys"), nativeArtifactKeys},
          {QStringLiteral("nativeBasicX"), nativeBasicX},
          {QStringLiteral("migrationReference"), migrationReference},
          {QStringLiteral("nativeContractReady"), nativeContractReady},
          {QStringLiteral("nativeTaskRegistered"), nativeTaskRegistered},
          {QStringLiteral("releaseArchitectureReady"),
           releaseArchitectureReady},
          {QStringLiteral("entrypoint"), entrypoint},
          {QStringLiteral("weightsManifest"), weightsManifest},
          {QStringLiteral("runtimeSetManifest"), runtimeSetManifest},
          {QStringLiteral("nativeRuntimeSetReady"), nativeRuntimeSetReady},
          {QStringLiteral("runtimeLabel"),
           nativeBasicX
               ? QStringLiteral("Native BasicX · SPX · StSL")
               : (migrationReference
                      ? QStringLiteral("Migration Validation · BasicX process")
                      : QStringLiteral("Native Capability Pack required"))},
          {QStringLiteral("status"), status},
          {QStringLiteral("installPath"), installPath}};
}

ModelComponentCatalog::ModelComponentCatalog(QString root)
    : root_(root.trimmed().isEmpty() ? DefaultRoot()
                                     : QDir::cleanPath(std::move(root))) {}

QString ModelComponentCatalog::DefaultRoot() {
  return QDir(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation))
      .filePath(QStringLiteral("ModelComponents"));
}

std::vector<ModelComponentState> ModelComponentCatalog::Inspect() const {
  std::vector<ModelComponentState> result;
  result.reserve(kDefinitions.size());
  for (const auto &definition : kDefinitions)
    result.push_back(InspectDefinition(root_, definition));
  return result;
}

QVariantList ModelComponentCatalog::InspectVariants() const {
  QVariantList result;
  for (const ModelComponentState &state : Inspect())
    result.push_back(state.ToVariant());
  return result;
}

std::optional<ModelComponentState>
ModelComponentCatalog::Inspect(const QString &id) const {
  const auto *definition = DefinitionForId(id);
  if (!definition) return std::nullopt;
  return InspectDefinition(root_, *definition);
}

bool ModelComponentCatalog::FeatureAvailable(const QString &featureId) const {
  for (const auto &definition : kDefinitions) {
    bool providesFeature = false;
    for (const char *feature : definition.features) {
      if (feature && featureId == QString::fromLatin1(feature)) {
        providesFeature = true;
        break;
      }
    }
    if (providesFeature)
      return InspectDefinition(root_, definition).enabled;
  }
  return false;
}

} // namespace auralis
