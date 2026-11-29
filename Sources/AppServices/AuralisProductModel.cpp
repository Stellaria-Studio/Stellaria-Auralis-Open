#include "AuralisProductModel.h"

#include "PlatformAudioDeviceCatalog.h"
#include "VoiceAdapterPackage.h"

#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QSaveFile>
#include <QStandardPaths>
#include <QUuid>
#include <QVariantMap>

#include <algorithm>
#include <cmath>
#include <filesystem>

namespace auralis {
namespace {

QVariantMap Item(QString id, QString title, QString subtitle, QString glyph) {
  return {{QStringLiteral("id"), std::move(id)},
          {QStringLiteral("title"), std::move(title)},
          {QStringLiteral("subtitle"), std::move(subtitle)},
          {QStringLiteral("glyph"), std::move(glyph)}};
}

QString RequestPath(const QVariantMap &request, const QString &key) {
  const QVariant value = request.value(key);
  if (value.canConvert<QUrl>()) {
    const QUrl url = value.toUrl();
    if (url.isLocalFile()) return QDir::cleanPath(url.toLocalFile());
  }
  const QString raw = value.toString().trimmed();
  const QUrl url(raw);
  if (url.isLocalFile()) return QDir::cleanPath(url.toLocalFile());
  return QDir::cleanPath(raw);
}

bool SupportedAudioInput(const QString &path) {
  const QFileInfo file(path);
  static const QStringList extensions{
      QStringLiteral("wav"), QStringLiteral("flac"), QStringLiteral("aif"),
      QStringLiteral("aiff"), QStringLiteral("mp3"), QStringLiteral("ogg"),
      QStringLiteral("m4a")};
  return file.isAbsolute() && file.isFile() && !file.isSymLink() &&
         extensions.contains(file.suffix().toLower());
}

bool SupportedOutput(const QString &path) {
  const QFileInfo file(path);
  static const QStringList extensions{QStringLiteral("wav"),
                                      QStringLiteral("flac")};
  return file.isAbsolute() && !file.isSymLink() &&
         extensions.contains(file.suffix().toLower()) &&
         QFileInfo(file.absolutePath()).isDir();
}

std::filesystem::path FileSystemPath(const QString &path) {
#if defined(_WIN32)
  return std::filesystem::path(path.toStdWString());
#else
  return std::filesystem::path(path.toStdString());
#endif
}

bool SafeRuntimeRelativePath(const QString &relative) {
  if (relative.isEmpty() || QDir::isAbsolutePath(relative) ||
      relative.contains(QChar::Null) || relative.contains(QLatin1Char(':')) ||
      relative.contains(QLatin1Char('\\'))) {
    return false;
  }
  const QString clean = QDir::cleanPath(relative);
  return clean == relative && clean != QStringLiteral(".") &&
         clean != QStringLiteral("..") &&
         !clean.startsWith(QStringLiteral("../"));
}

bool ResolveRuntimeAsset(const QString &weightsRoot, const QString &relative,
                         std::filesystem::path *resolved, QString *error,
                         bool allowDirectory = false) {
  if (!resolved || !SafeRuntimeRelativePath(relative)) {
    if (error) *error = QStringLiteral("Runtime Set 包含不安全路径");
    return false;
  }
  const QFileInfo rootInfo(weightsRoot);
  const QFileInfo assetInfo(QDir(weightsRoot).filePath(relative));
  const bool validKind = assetInfo.isFile() ||
                         (allowDirectory && assetInfo.isDir());
  if (!rootInfo.isDir() || rootInfo.isSymLink() || !validKind ||
      assetInfo.isSymLink() ||
      (assetInfo.isFile() && assetInfo.size() <= 0)) {
    if (error)
      *error = QStringLiteral("Runtime Set 资产缺失、为空或为符号链接：%1")
                   .arg(relative);
    return false;
  }
  const QString canonicalRoot = QDir::fromNativeSeparators(
      rootInfo.canonicalFilePath());
  const QString canonicalAsset = QDir::fromNativeSeparators(
      assetInfo.canonicalFilePath());
  if (canonicalRoot.isEmpty() || canonicalAsset.isEmpty() ||
      !canonicalAsset.startsWith(canonicalRoot + QLatin1Char('/'),
                                 Qt::CaseInsensitive)) {
    if (error) *error = QStringLiteral("Runtime Set 资产越出权重目录");
    return false;
  }
  *resolved = FileSystemPath(canonicalAsset);
  return true;
}

bool BuildNativeRvcConfiguration(
    const ModelComponentState &component, const BasicXStatus &basicX,
    const AuralisRealtimeSettings &settings,
    RVCNativeRuntimeConfiguration *configuration, QString *error) {
  if (!configuration || !component.nativeRuntimeSetReady ||
      component.runtimeSetManifest.isEmpty()) {
    if (error) *error = QStringLiteral("RVC Runtime Set 尚未完整安装");
    return false;
  }
  const QString weightsRoot =
      QDir(component.installPath).filePath(QStringLiteral("weights"));
  QString runtimeSetRelative = component.runtimeSetManifest;
  if (!runtimeSetRelative.startsWith(QStringLiteral("weights/"))) {
    if (error) *error = QStringLiteral("RVC Runtime Set 清单路径无效");
    return false;
  }
  runtimeSetRelative.remove(0, 8);
  std::filesystem::path runtimeSetPath;
  if (!ResolveRuntimeAsset(weightsRoot, runtimeSetRelative, &runtimeSetPath,
                           error))
    return false;
  QFile file(QString::fromStdWString(runtimeSetPath.wstring()));
  if (!file.open(QIODevice::ReadOnly)) {
    if (error) *error = QStringLiteral("无法读取 RVC Runtime Set 清单");
    return false;
  }
  QJsonParseError parseError;
  const QJsonDocument document =
      QJsonDocument::fromJson(file.read(1024 * 1024 + 1), &parseError);
  if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
    if (error) *error = QStringLiteral("RVC Runtime Set JSON 无效");
    return false;
  }
  const QJsonObject manifest = document.object();
  const QJsonObject pitch = manifest.value(QStringLiteral("pitch")).toObject();
  const QJsonObject targetPacks =
      manifest.value(QStringLiteral("targetPacks")).toObject();
  if (manifest.value(QStringLiteral("schema")).toString() !=
          QStringLiteral("com.stellaria.auralis.rvc-runtime-set.v1") ||
      manifest.value(QStringLiteral("componentId")).toString() !=
          QStringLiteral("rvc")) {
    if (error) *error = QStringLiteral("RVC Runtime Set 身份无效");
    return false;
  }

  RVCNativeRuntimeConfiguration resolved;
  if (!ResolveRuntimeAsset(
          weightsRoot, manifest.value(QStringLiteral("rvcPackage")).toString(),
          &resolved.rvcPackage, error, true) ||
      !ResolveRuntimeAsset(
          weightsRoot,
          manifest.value(QStringLiteral("huBERTCheckpoint")).toString(),
          &resolved.huBERTCheckpoint, error) ||
      !ResolveRuntimeAsset(
          weightsRoot, pitch.value(QStringLiteral("checkpoint")).toString(),
          &resolved.pitchCheckpoint, error) ||
      !ResolveRuntimeAsset(
          weightsRoot, targetPacks.value(QStringLiteral("huBERT")).toString(),
          &resolved.huBERTTargetPack, error) ||
      !ResolveRuntimeAsset(
          weightsRoot, pitch.value(QStringLiteral("targetPack")).toString(),
          &resolved.pitchTargetPack, error) ||
      !ResolveRuntimeAsset(
          weightsRoot, targetPacks.value(QStringLiteral("rvc")).toString(),
          &resolved.rvcTargetPack, error)) {
    return false;
  }
  const QString retrieval =
      manifest.value(QStringLiteral("retrievalIndex")).toString();
  if (!retrieval.isEmpty() &&
      !ResolveRuntimeAsset(weightsRoot, retrieval, &resolved.retrievalIndex,
                           error))
    return false;
  resolved.pitchAlgorithm =
      pitch.value(QStringLiteral("algorithm")).toString() ==
              QStringLiteral("fcpe")
          ? RealtimePitchAlgorithm::FCPE
          : RealtimePitchAlgorithm::RMVPE;
  resolved.backend = RealtimeConversionBackend::SP12;
#if defined(_WIN32)
  resolved.deviceContext.kind =
      Stellaria::BasicX::TensorPhysicalDeviceKind::Cuda;
#elif defined(__APPLE__)
  resolved.deviceContext.kind =
      Stellaria::BasicX::TensorPhysicalDeviceKind::Metal;
#else
  resolved.deviceContext.kind =
      Stellaria::BasicX::TensorPhysicalDeviceKind::Auto;
#endif
  resolved.deviceContext.ordinal = 0u;
  resolved.deviceCacheKey = basicX.deviceKey.toStdString();
  resolved.resolveWindowsRealtimeShape = true;
  resolved.blockMilliseconds =
      static_cast<uint32_t>(std::lround(settings.blockMilliseconds()));
  resolved.crossfadeMilliseconds =
      static_cast<uint32_t>(std::lround(settings.crossfadeMilliseconds()));
  resolved.extraContextMilliseconds =
      static_cast<uint32_t>(std::lround(settings.extraContextMilliseconds()));
  // Keep the decoder at its neutral synthesis extent so the existing live
  // spectral-envelope formant path remains adjustable without recompilation.
  resolved.formantSemitones = 0.0f;
  resolved.canonicalizationDirectory = FileSystemPath(
      QDir(QStandardPaths::writableLocation(QStandardPaths::CacheLocation))
          .filePath(QStringLiteral("NativeRVC/%1")
                        .arg(QUuid::createUuid().toString(
                            QUuid::WithoutBraces))));
  resolved.expectedArtifactKeys.reserve(
      static_cast<size_t>(component.nativeArtifactKeys.size()));
  for (const QString &key : component.nativeArtifactKeys)
    resolved.expectedArtifactKeys.push_back(key.toStdString());
  *configuration = std::move(resolved);
  return true;
}

QString ModeForStudioJob(const QString &kind) {
  const QString normalized = kind.trimmed().toLower();
  if (normalized.contains(QStringLiteral("midi")))
    return QStringLiteral("midi-singing");
  if (normalized.contains(QStringLiteral("tts")) ||
      normalized.contains(QStringLiteral("text-to-speech")) ||
      normalized.contains(QStringLiteral("speech synthesis")))
    return QStringLiteral("tts");
  if (normalized.contains(QStringLiteral("rvc")))
    return QStringLiteral("offline-rvc");
  if (normalized.contains(QStringLiteral("svc")) ||
      normalized.contains(QStringLiteral("voice conversion")))
    return QStringLiteral("svc");
  return {};
}

} // namespace

AuralisProductModel::AuralisProductModel(QObject *parent,
                                         QString modelComponentRoot)
    : QObject(parent),
      modelComponentCatalog_(std::move(modelComponentRoot)) {
  audioServices_.setActivityGuard([this] {
    if (engineRunning_ || audioEngine_.IsRunning())
      return QStringLiteral("请先停止实时音频，再开始离线处理");
    if (offlineJobRunning()) return QStringLiteral("请先完成或取消当前原生音频任务");
    return QString{};
  });
  connect(this, &AuralisProductModel::engineRunningChanged,
          &audioServices_, &LocalAudioServices::notifyActivityChanged);
  connect(this, &AuralisProductModel::jobsChanged,
          &audioServices_, &LocalAudioServices::notifyActivityChanged);
  audioBackend_ = QString::fromLatin1(audio::PlatformAudioDeviceCatalog::BackendName());
  basicX_ = BasicXService{}.InspectDevice();
  navigation_ = {
      Item("home", "工作台", "工作区状态", "⌂"),
      Item("works", "作品库", "成品、工程与导出", "▤"),
      Item("cover", "翻唱制作", "离线 RVC 翻唱", "◆"),
      Item("singer", "MIDI 歌手", "歌声合成与演唱参数", "♪"),
      Item("transcribe", "歌曲转 MIDI", "音符与表情转录", "♬"),
      Item("compose", "音乐生成", "描述、参考与候选生成", "✧"),
      Item("production", "人声处理", "分离、转换与混音", "◈"),
      Item("tts", "语音合成", "本地参考音色语音合成", "◐"),
      Item("timeline", "歌曲工程", "时间线编排与编辑", "≋"),
      Item("graph", "模块工作流", "可视化节点编排", "⌘"),
      Item("realtime", "实时变声", "实时采集与转换", "◉"),
      Item("models", "音色库", "音色与能力包", "▦"),
      Item("tune", "实时调音", "音高、音色与延迟参数", "⌁"),
      Item("training", "训练音色", "AVF 数据与训练向导", "◇"),
      Item("settings", "设备与设置", "设备、计算与偏好", "⚙"),
      Item("components", "模型组件", "BasicXRuntime 模型引擎", "⬡")};
  models_ = {}; // Only imported/created records may appear; no example voices.
  graphNodes_ = {
      QVariantMap{{"title", "Microphone"}, {"type", "Audio Input"},
                  {"x", 58}, {"y", 92}, {"color", "#6f63da"}},
      QVariantMap{{"title", "Pitch + Content"}, {"type", "BasicX Frontend"},
                  {"x", 302}, {"y", 58}, {"color", "#3a9abf"}},
      QVariantMap{{"title", "Auralis Voice"}, {"type", "SPX GraphIR"},
                  {"x", 556}, {"y", 126}, {"color", "#d45eaa"}},
      QVariantMap{{"title", "Output"}, {"type", "WASAPI/CoreAudio"},
                  {"x", 808}, {"y", 82}, {"color", "#5eae81"}}};
  // Jobs are populated only by a real BasicX job runtime. Do not seed demo
  // rows that can be mistaken for completed local inference.
  jobs_ = {};
  timelineTracks_ = {}; // No fabricated clips or waveform data.
  refreshModelComponents();
  refreshDevices();
  connect(&realtimeSettings_, &AuralisRealtimeSettings::settingRejected,
          this, &AuralisProductModel::setNotification);
  syncRealtimeParameters();
  connect(&realtimeSettings_, &AuralisRealtimeSettings::parametersChanged,
          this, &AuralisProductModel::syncRealtimeParameters);
  connect(&realtimeProcess_, &AuralisComponentProcess::ready, this, [this] {
    engineRunning_ = true;
    realtimeSettings_.setStructureLocked(true);
    setNotification(QStringLiteral(
        "迁移验证 RVC 子进程已完成握手并开始接管音频 · 非 Release 路径"));
    emit engineRunningChanged();
  });
  connect(&realtimeProcess_, &AuralisComponentProcess::meters, this,
          [this](double inputDb, double outputDb, double latencyMilliseconds,
                 quint64 xruns) {
            const auto normalizedLevel = [](double db) {
              return std::clamp(std::pow(10.0, db / 20.0), 0.0, 1.0);
            };
            inputLevel_ = normalizedLevel(inputDb);
            outputLevel_ = normalizedLevel(outputDb);
            realtimeLatencyMilliseconds_ = latencyMilliseconds;
            realtimeXruns_ = xruns;
            emit metersChanged();
          });
  connect(&realtimeProcess_, &AuralisComponentProcess::completed, this,
          [this](const QJsonObject &) {
            engineRunning_ = false;
            realtimeSettings_.setStructureLocked(false);
            setNotification(QStringLiteral("实时 BasicX RVC 会话已完成"));
            emit engineRunningChanged();
          });
  connect(&realtimeProcess_, &AuralisComponentProcess::failed, this,
          [this](const QString &diagnostic) {
            engineRunning_ = false;
            realtimeSettings_.setStructureLocked(false);
            setNotification(QStringLiteral("实时 BasicX RVC 会话失败：%1")
                                .arg(diagnostic));
            emit engineRunningChanged();
          });
  connect(&realtimeProcess_, &AuralisComponentProcess::stateChanged, this,
          [this] {
            if (realtimeProcess_.state() ==
                    AuralisComponentProcess::State::Stopped &&
                engineRunning_) {
              engineRunning_ = false;
              realtimeSettings_.setStructureLocked(false);
              setNotification(QStringLiteral("实时 BasicX RVC 会话已停止"));
              emit engineRunningChanged();
            }
          });
  connect(&offlineProcess_, &AuralisComponentProcess::ready, this, [this] {
    updateOfflineJob(QStringLiteral("Running"), 0.0,
                     QStringLiteral("BasicX Provider 已完成握手"));
  });
  connect(&offlineProcess_, &AuralisComponentProcess::progressChanged, this,
          [this] {
            updateOfflineJob(QStringLiteral("Running"),
                             offlineProcess_.progress(),
                             offlineProcess_.diagnostic());
          });
  connect(&offlineProcess_, &AuralisComponentProcess::completed, this,
          [this](const QJsonObject &result) {
            const QString reported = QDir::cleanPath(
                result.value(QStringLiteral("output")).toString());
            const QFileInfo artifact(reported);
            const bool accepted = artifact.isAbsolute() && artifact.isFile() &&
                !artifact.isSymLink() && artifact.size() > 0 &&
                QFileInfo(reported).absoluteFilePath() ==
                    QFileInfo(activeOfflineOutput_).absoluteFilePath();
            if (!accepted) {
              updateOfflineJob(QStringLiteral("Failed"),
                               offlineProcess_.progress(),
                               QStringLiteral("Provider 未提交约定的输出文件"));
              setNotification(QStringLiteral(
                  "BasicX 离线任务被拒绝：输出工件缺失或路径不匹配"));
              return;
            }
            updateOfflineJob(QStringLiteral("Completed"), 1.0,
                             QStringLiteral("已验证并提交 %1").arg(reported));
            setNotification(QStringLiteral("BasicX 离线任务已完成：%1")
                                .arg(reported));
          });
  connect(&offlineProcess_, &AuralisComponentProcess::failed, this,
          [this](const QString &diagnostic) {
            updateOfflineJob(QStringLiteral("Failed"),
                             offlineProcess_.progress(), diagnostic);
            setNotification(QStringLiteral("BasicX 离线任务失败：%1")
                                .arg(diagnostic));
          });
  timer_.setInterval(80);
  connect(&timer_, &QTimer::timeout, this, &AuralisProductModel::tick);
  timer_.start();
}

AuralisProductModel::~AuralisProductModel() {
  realtimeProcess_.Stop();
  offlineProcess_.Stop();
  audioEngine_.Stop();
  if (nativeOfflineJob_) {
    nativeOfflineJob_->Cancel();
    nativeOfflineJob_->Wait();
  }
}

void AuralisProductModel::setCurrentPage(const QString &page) {
  if (currentPage_ == page) return;
  const auto found = std::find_if(navigation_.cbegin(), navigation_.cend(),
                                 [&](const QVariant &entry) {
    return entry.toMap().value(QStringLiteral("id")).toString() == page;
  });
  // Character Voice and the original Studio remain addressable as internal
  // routes, but are intentionally not first-level sidebar destinations.
  if (found == navigation_.cend() && page != QStringLiteral("character") &&
      page != QStringLiteral("studio"))
    return;
  currentPage_ = page;
  emit currentPageChanged();
}

void AuralisProductModel::setComputeProfile(const QString &profile) {
  static const QStringList profiles{"Auto", "Quality", "Balanced", "Performance"};
  if (!profiles.contains(profile) || computeProfile_ == profile) return;
  computeProfile_ = profile;
  setNotification(QStringLiteral("BasicX policy changed to %1").arg(profile));
  emit computeProfileChanged();
}

void AuralisProductModel::toggleEngine() {
  if (audioEngine_.IsRunning()) {
    audioEngine_.Stop();
    engineRunning_ = false;
    realtimeSettings_.setStructureLocked(false);
    setNotification(QStringLiteral("实时 BasicX RVC 会话已停止"));
    emit engineRunningChanged();
    return;
  }
  if (audioServices_.running() || audioServices_.exporting() || audioServices_.restoring() || offlineJobRunning()) {
    setNotification(QStringLiteral("请先结束当前离线任务，再启动实时变声"));
    return;
  }
  audioServices_.stopPreview();
  if (!realtimeRvcAvailable()) {
    setNotification(QStringLiteral(
        "实时 RVC 尚未启用：请安装 Native Capability Pack 并选择模型权重"));
    return;
  }
  QString preparationError;
  if (!prepareNativeRvc(&preparationError)) {
    setNotification(QStringLiteral("实时 BasicX RVC 预热失败：%1")
                        .arg(preparationError));
    return;
  }

  const auto runtime = nativeRvcRuntime_;
  std::string error;
  if (!audioEngine_.SetBlockProcessor(
          [this, runtime](const float *input, size_t inputFrames,
                          float *output, size_t outputCapacity,
                          const audio::RealtimeAudioBlockContext &context,
                          audio::RealtimeAudioBlockResult *audioResult,
                          std::string *diagnostic) {
            if (realtimeBypass_.load(std::memory_order_relaxed)) {
              if (outputCapacity < inputFrames) {
                if (diagnostic) *diagnostic = "bypass output is undersized";
                return false;
              }
              std::copy_n(input, inputFrames, output);
              if (audioResult) audioResult->processingMilliseconds = 0.0f;
              return true;
            }
            RealtimeConversionProcessParameters parameters;
            parameters.pitchSemitones =
                realtimePitchSemitones_.load(std::memory_order_relaxed);
            parameters.formantSemitones =
                realtimeFormantSemitones_.load(std::memory_order_relaxed);
            parameters.indexRate =
                realtimeIndexRate_.load(std::memory_order_relaxed);
            parameters.rmsMix =
                realtimeRmsMix_.load(std::memory_order_relaxed);
            parameters.crossfadeMilliseconds =
                realtimeCrossfadeMilliseconds_.load(
                    std::memory_order_relaxed);
            parameters.phaseVocoder =
                realtimePhaseVocoder_.load(std::memory_order_relaxed);
            parameters.enqueueMonotonicNs = context.enqueueMonotonicNs;
            parameters.observedXrunDelta = context.observedXrunDelta;
            RealtimeConversionProcessResult result;
            const bool completed = runtime->Process(
                input, inputFrames, output, outputCapacity, parameters,
                &result, diagnostic);
            if (audioResult)
              audioResult->processingMilliseconds =
                  result.totalWallMilliseconds;
            return completed;
          },
          runtime->InputFrames(), &error)) {
    setNotification(QStringLiteral("实时音频工作进程配置失败：%1")
                        .arg(QString::fromStdString(error)));
    return;
  }
  if (!audioEngine_.Start(realtimeSettings_.inputDeviceId().toStdString(),
                          realtimeSettings_.outputDeviceId().toStdString(),
                          &error)) {
    setNotification(QStringLiteral("实时音频设备启动失败：%1")
                        .arg(QString::fromStdString(error)));
    return;
  }
  engineRunning_ = true;
  realtimeSettings_.setStructureLocked(true);
  setNotification(QStringLiteral(
      "实时 BasicX RVC 已启动 · HuBERT/F0/RVC 全图零回退"));
  emit engineRunningChanged();
}

void AuralisProductModel::refreshDevices() {
  std::string error;
  const auto devices = audio::PlatformAudioDeviceCatalog::Enumerate(&error);
  inputDevices_.clear();
  outputDevices_.clear();
  defaultInputDeviceId_.clear();
  defaultOutputDeviceId_.clear();
  for (const auto &device : devices) {
    QVariantMap item{{"id", QString::fromStdString(device.id)},
                     {"name", QString::fromStdString(device.name)},
                     {"default", device.isDefault}};
    (device.flow == audio::DeviceFlow::Input ? inputDevices_ : outputDevices_)
        .push_back(std::move(item));
    if (device.isDefault && device.flow == audio::DeviceFlow::Input)
      defaultInputDeviceId_ = QString::fromStdString(device.id);
    if (device.isDefault && device.flow == audio::DeviceFlow::Output)
      defaultOutputDeviceId_ = QString::fromStdString(device.id);
  }
  if (devices.empty() && !error.empty())
    setNotification(QString::fromStdString(error));
  if (realtimeSettings_.inputDeviceId().isEmpty())
    realtimeSettings_.setInputDeviceId(defaultInputDeviceId_);
  if (realtimeSettings_.outputDeviceId().isEmpty())
    realtimeSettings_.setOutputDeviceId(defaultOutputDeviceId_);
  if (realtimeSettings_.monitorOutputDeviceId().isEmpty())
    realtimeSettings_.setMonitorOutputDeviceId(defaultOutputDeviceId_);
  emit deviceChanged();
}

void AuralisProductModel::selectModel(int index) {
  if (index < 0 || index >= models_.size()) return;
  const QString componentId =
      models_[index].toMap().value(QStringLiteral("componentId")).toString();
  if (componentId == QStringLiteral("rvc") &&
      !componentSettingsVisible(componentId)) {
    setNotification(QStringLiteral(
        "RVC 模型尚未启用：请安装 Native Capability Pack 并选择权重"));
    return;
  }
  selectedModel_ = index;
  for (int row = 0; row < models_.size(); ++row) {
    auto map = models_[row].toMap();
    map["selected"] = row == index;
    models_[row] = map;
  }
  setNotification(QStringLiteral("已选择 %1；执行载入状态以实际任务为准")
                      .arg(models_[index].toMap().value("name").toString()));
  emit modelsChanged();
}

void AuralisProductModel::queueStudioJob(const QString &kind) {
  queueStudioJobRequest(kind, {});
}

bool AuralisProductModel::queueStudioJobRequest(
    const QString &kind, const QVariantMap &request) {
  if (offlineJobRunning() || audioServices_.running() || audioServices_.exporting() || audioServices_.restoring() || engineRunning_) {
    setNotification(QStringLiteral("已有 BasicX 离线任务正在运行"));
    return false;
  }
  const QString componentId = componentForStudioJob(kind);
  const QString mode = ModeForStudioJob(kind);
  const auto component = modelComponentCatalog_.Inspect(componentId);
  const bool nativeOfflineRvc =
      component && mode == QStringLiteral("offline-rvc") &&
      component->nativeBasicX && component->nativeContractReady &&
      component->nativeRuntimeSetReady &&
      nativeTaskRegistry_.ContainsMode(QStringLiteral("offline-rvc"));
  if (!component || mode.isEmpty() ||
      (!nativeOfflineRvc &&
       (!component->executionReady ||
        !component->executionModes.contains(mode)))) {
    setNotification(QStringLiteral(
        "%1 尚未执行就绪：请安装 Native Capability Pack、选择权重并完成 TensorSession 接入")
                        .arg(kind));
    return false;
  }

  const QString output = RequestPath(request, QStringLiteral("output"));
  if (!SupportedOutput(output)) {
    setNotification(QStringLiteral("请选择现有目录中的 WAV 或 FLAC 输出路径"));
    return false;
  }
  QJsonObject configuration{
      {QStringLiteral("schema"),
       QStringLiteral("com.stellaria.auralis.offline-job.v1")},
      {QStringLiteral("output"), output},
      {QStringLiteral("computeProfile"), computeProfile_},
      {QStringLiteral("deviceKey"), basicX_.deviceKey}};

  if (mode == QStringLiteral("tts")) {
    const QString text = request.value(QStringLiteral("text")).toString().trimmed();
    if (text.isEmpty() || text.size() > 10000) {
      setNotification(QStringLiteral("TTS 文本必须为 1 到 10000 个字符"));
      return false;
    }
    configuration.insert(QStringLiteral("text"), text);
    configuration.insert(QStringLiteral("language"),
                         request.value(QStringLiteral("language"),
                                       QStringLiteral("ja")).toString());
  } else if (mode == QStringLiteral("midi-singing")) {
    const QString midi = RequestPath(request, QStringLiteral("midi"));
    const QFileInfo midiInfo(midi);
    const QString lyrics =
        request.value(QStringLiteral("lyrics")).toString().trimmed();
    if (!midiInfo.isAbsolute() || !midiInfo.isFile() || midiInfo.isSymLink() ||
        !QStringList{QStringLiteral("mid"), QStringLiteral("midi")}.contains(
            midiInfo.suffix().toLower()) || lyrics.isEmpty() ||
        lyrics.size() > 10000) {
      setNotification(QStringLiteral("请选择有效 MIDI 并提供 1 到 10000 字歌词"));
      return false;
    }
    configuration.insert(QStringLiteral("midi"), midi);
    configuration.insert(QStringLiteral("lyrics"), lyrics);
    configuration.insert(QStringLiteral("language"),
                         request.value(QStringLiteral("language"),
                                       QStringLiteral("ja")).toString());
  } else {
    const QString input = RequestPath(request, QStringLiteral("input"));
    if (!SupportedAudioInput(input) ||
        QFileInfo(input).absoluteFilePath() == QFileInfo(output).absoluteFilePath()) {
      setNotification(QStringLiteral("请选择有效且不同于输出路径的音频输入"));
      return false;
    }
    configuration.insert(QStringLiteral("input"), input);
    configuration.insert(QStringLiteral("transcript"),
                         request.value(QStringLiteral("transcript")).toString());
    configuration.insert(QStringLiteral("pitchSemitones"),
                         request.value(QStringLiteral("pitchSemitones"), 0).toInt());
  }

  if (nativeOfflineRvc) {
    if (engineRunning_) {
      setNotification(QStringLiteral("请先停止实时变声再提交离线 RVC"));
      return false;
    }
    if (QFileInfo(output).suffix().compare(QStringLiteral("wav"),
                                           Qt::CaseInsensitive) != 0) {
      setNotification(QStringLiteral("当前原生离线 RVC 事务输出仅支持 WAV"));
      return false;
    }
    const QString nativeInput =
        configuration.value(QStringLiteral("input")).toString();
    if (QFileInfo(nativeInput).suffix().compare(QStringLiteral("wav"),
                                                Qt::CaseInsensitive) != 0) {
      setNotification(QStringLiteral("当前原生离线 RVC 解码仅支持 WAV"));
      return false;
    }
    RVCNativeRuntimeConfiguration runtimeConfiguration;
    QString configurationError;
    if (!BuildNativeRvcConfiguration(*component, basicX_, realtimeSettings_,
                                     &runtimeConfiguration,
                                     &configurationError)) {
      setNotification(QStringLiteral("离线 RVC Runtime Set 无效：%1")
                          .arg(configurationError));
      return false;
    }
    RVCOfflineJobRequest nativeRequest;
    nativeRequest.identifier =
        QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
    nativeRequest.inputAudio = FileSystemPath(nativeInput);
    nativeRequest.outputAudio = FileSystemPath(output);
    nativeRequest.runtime = std::move(runtimeConfiguration);
    nativeRequest.parameters.pitchSemitones =
        static_cast<float>(configuration.value(
            QStringLiteral("pitchSemitones")).toInt());
    nativeRequest.parameters.formantSemitones =
        realtimeFormantSemitones_.load(std::memory_order_relaxed);
    nativeRequest.parameters.indexRate =
        realtimeIndexRate_.load(std::memory_order_relaxed);
    nativeRequest.parameters.rmsMix =
        realtimeRmsMix_.load(std::memory_order_relaxed);
    nativeRequest.parameters.crossfadeMilliseconds =
        realtimeCrossfadeMilliseconds_.load(std::memory_order_relaxed);
    nativeRequest.parameters.phaseVocoder =
        realtimePhaseVocoder_.load(std::memory_order_relaxed);

    const QString nativeJobId =
        QString::fromStdString(nativeRequest.identifier);
    nativeOfflineJob_ = std::make_unique<RVCOfflineJob>();
    std::string diagnostic;
    if (!nativeOfflineJob_->Start(std::move(nativeRequest), &diagnostic)) {
      nativeOfflineJob_.reset();
      setNotification(QStringLiteral("BasicX 离线 RVC 队列拒绝任务：%1")
                          .arg(QString::fromStdString(diagnostic)));
      return false;
    }
    activeOfflineJobId_ = nativeJobId;
    activeOfflineOutput_ = output;
    jobs_.prepend(QVariantMap{{QStringLiteral("id"), activeOfflineJobId_},
                              {QStringLiteral("name"), kind},
                              {QStringLiteral("mode"), mode},
                              {QStringLiteral("status"),
                               QStringLiteral("Preparing")},
                              {QStringLiteral("progress"), 0.0},
                              {QStringLiteral("detail"),
                               QStringLiteral("BasicX JobRuntime 正在预热 Native DAG")},
                              {QStringLiteral("output"), output}});
    jobProgress_ = 0.0;
    emit jobsChanged();
    setNotification(QStringLiteral("离线 RVC 已进入 BasicX 原生任务队列"));
    return true;
  }

  ComponentProcessLaunch launch;
  launch.componentId = component->id;
  launch.mode = mode;
  launch.sessionId = QUuid::createUuid().toString(QUuid::WithoutBraces);
  launch.componentDirectory = component->installPath;
  launch.entrypoint = QDir(component->installPath).filePath(component->entrypoint);
  launch.weightsManifest = component->weightsManifest;
  launch.executionProtocol = component->executionProtocol;
  launch.executionModes = component->executionModes;
  launch.configuration = configuration;
  launch.readyTimeoutMilliseconds = 30000;

  activeOfflineJobId_ = launch.sessionId;
  activeOfflineOutput_ = output;
  jobs_.prepend(QVariantMap{{QStringLiteral("id"), activeOfflineJobId_},
                            {QStringLiteral("name"), kind},
                            {QStringLiteral("mode"), mode},
                            {QStringLiteral("status"), QStringLiteral("Starting")},
                            {QStringLiteral("progress"), 0.0},
                            {QStringLiteral("detail"),
                             QStringLiteral("等待 BasicX Provider 握手")},
                            {QStringLiteral("output"), output}});
  jobProgress_ = 0.0;
  emit jobsChanged();

  QString error;
  if (!offlineProcess_.Start(launch, &error)) {
    updateOfflineJob(QStringLiteral("Failed"), 0.0, error);
    setNotification(QStringLiteral("BasicX 离线任务启动被拒绝：%1").arg(error));
    return false;
  }
  setNotification(QStringLiteral("正在启动 %1 BasicX 离线任务").arg(kind));
  return true;
}

void AuralisProductModel::cancelStudioJob() {
  if (nativeOfflineJob_ && nativeOfflineJob_->IsActive()) {
    updateOfflineJob(QStringLiteral("Cancelling"), jobProgress_,
                     QStringLiteral("正在请求 BasicX JobRuntime 协作取消"));
    nativeOfflineJob_->Cancel();
    return;
  }
  if (!offlineProcess_.isActive()) return;
  updateOfflineJob(QStringLiteral("Cancelling"), offlineProcess_.progress(),
                   QStringLiteral("正在请求 Provider 安全停止"));
  offlineProcess_.Stop();
  updateOfflineJob(QStringLiteral("Cancelled"), offlineProcess_.progress(),
                   QStringLiteral("任务已停止"));
}

void AuralisProductModel::analyzeGraph() {
  setNotification(QStringLiteral(
      "当前为节点布局示意，尚未执行 BasicX 图分析"));
}

bool AuralisProductModel::continueWithOutput(int index, const QString &target) {
  const auto page = target == QStringLiteral("offline-rvc") ? QStringLiteral("cover") :
                    target == QStringLiteral("audio-to-midi") ? QStringLiteral("transcribe") : QString{};
  QString error;
  if (page.isEmpty() || !audioServices_.prepareOutputInput(index, target, &error)) {
    setNotification(error.isEmpty() ? QStringLiteral("此结果暂不能发送到该功能") : error);
    return false;
  }
  audioServices_.stopPreview();
  setCurrentPage(page);
  setNotification(QStringLiteral("已带入结果音频；确认参数后开始处理"));
  return true;
}

void AuralisProductModel::addTimelineTrack() {
  static const QStringList colors{"#7b65df", "#d466a8", "#4399bd", "#5daa82"};
  const int number = timelineTracks_.size() + 1;
  timelineTracks_.push_back(QVariantMap{
      {"name", QStringLiteral("Track %1").arg(number)},
      {"color", colors[(number - 1) % colors.size()]},
      {"clips", QVariantList{}}});
  setNotification(QStringLiteral("Timeline track %1 created").arg(number));
  emit timelineTracksChanged();
}

bool AuralisProductModel::importTimelineAudio(const QUrl &url) {
  Q_UNUSED(url);
  setNotification(QStringLiteral(
      "时间线音频解码与片段编辑尚未接入；请通过翻唱或人声处理页导入音频"));
  return false;
}

bool AuralisProductModel::exportTimeline(const QUrl &url) {
  if (!url.isLocalFile()) {
    setNotification(QStringLiteral("Choose a local export destination"));
    return false;
  }
  QSaveFile output(url.toLocalFile());
  if (!output.open(QIODevice::WriteOnly)) {
    setNotification(QStringLiteral("Timeline export could not be opened"));
    return false;
  }
  const QVariantMap document{
      {"schema", "stellaria.auralis.timeline.v1"},
      {"tracks", timelineTracks_},
      {"computeProfile", computeProfile_},
      {"audioBackend", audioBackend_}};
  output.write(QJsonDocument::fromVariant(document).toJson(QJsonDocument::Indented));
  if (!output.commit()) {
    setNotification(QStringLiteral("Timeline export could not be committed"));
    return false;
  }
  setNotification(QStringLiteral("Timeline project exported safely"));
  return true;
}

bool AuralisProductModel::openCapabilityPackFolder() {
  const QUrl folder = QUrl::fromLocalFile(
      QCoreApplication::applicationDirPath() +
#if defined(__APPLE__)
      QStringLiteral("/../Resources/CapabilityPacks"));
#else
      QStringLiteral("/CapabilityPacks"));
#endif
  const bool opened = QDesktopServices::openUrl(folder);
  setNotification(opened ? QStringLiteral("Opened capability pack folder")
                         : QStringLiteral("Capability pack folder is unavailable"));
  return opened;
}

bool AuralisProductModel::prepareNativeRvc(QString *error) {
  if (nativeRvcRuntime_ && nativeRvcRuntime_->IsPrepared()) return true;
  if (!basicX_.ready) {
    if (error) *error = QStringLiteral("没有可用的 BasicX 原生 GPU 设备");
    return false;
  }
  const auto component = modelComponentCatalog_.Inspect(QStringLiteral("rvc"));
  if (!component || !component->nativeBasicX ||
      !component->nativeContractReady || !component->weightsReady ||
      !component->nativeRuntimeSetReady ||
      !nativeTaskRegistry_.ContainsMode(QStringLiteral("realtime-rvc"))) {
    if (error)
      *error = QStringLiteral(
          "Capability Pack、权重、Runtime Set 或 Native Task 注册不完整");
    return false;
  }
  RVCNativeRuntimeConfiguration configuration;
  if (!BuildNativeRvcConfiguration(*component, basicX_, realtimeSettings_,
                                   &configuration, error))
    return false;
  auto runtime = std::make_shared<RVCNativeRuntime>();
  std::string diagnostic;
  if (!runtime->Prepare(configuration, &diagnostic)) {
    if (error) *error = QString::fromStdString(diagnostic);
    return false;
  }
  nativeRvcRuntime_ = std::move(runtime);
  for (QVariant &entry : modelComponents_) {
    QVariantMap value = entry.toMap();
    if (value.value(QStringLiteral("id")).toString() !=
        QStringLiteral("rvc"))
      continue;
    value.insert(QStringLiteral("executionReady"), true);
    value.insert(QStringLiteral("status"),
                 QStringLiteral("BasicX TensorSession 已预热 · 零回退"));
    entry = value;
  }
  emit modelComponentsChanged();
  return true;
}

void AuralisProductModel::syncRealtimeParameters() noexcept {
  realtimePitchSemitones_.store(
      static_cast<float>(realtimeSettings_.pitchSemitones()),
      std::memory_order_relaxed);
  realtimeFormantSemitones_.store(
      static_cast<float>(realtimeSettings_.formantSemitones()),
      std::memory_order_relaxed);
  realtimeIndexRate_.store(static_cast<float>(realtimeSettings_.indexRate()),
                           std::memory_order_relaxed);
  realtimeRmsMix_.store(static_cast<float>(realtimeSettings_.rmsMix()),
                        std::memory_order_relaxed);
  realtimeCrossfadeMilliseconds_.store(
      static_cast<uint32_t>(
          std::lround(realtimeSettings_.crossfadeMilliseconds())),
      std::memory_order_relaxed);
  realtimePhaseVocoder_.store(realtimeSettings_.phaseVocoder(),
                              std::memory_order_relaxed);
  realtimeBypass_.store(realtimeSettings_.bypass(),
                        std::memory_order_relaxed);
}

void AuralisProductModel::refreshModelComponents() {
  const std::vector<ModelComponentState> components =
      modelComponentCatalog_.Inspect();
  QString registryError;
  const bool registryReady =
      nativeTaskRegistry_.Refresh(components, &registryError);
  modelComponents_.clear();
  for (const ModelComponentState &component : components) {
    QVariantMap value = component.ToVariant();
    bool registered = !component.supportedTasks.isEmpty();
    for (const QString &mode : component.supportedTasks)
      registered = registered && nativeTaskRegistry_.ContainsMode(mode);
    value.insert(QStringLiteral("nativeTaskRegistered"), registered);
    const bool preparedRvc =
        component.id == QStringLiteral("rvc") && nativeRvcRuntime_ &&
        nativeRvcRuntime_->IsPrepared();
    if (preparedRvc) {
      value.insert(QStringLiteral("executionReady"), true);
      value.insert(QStringLiteral("status"),
                   QStringLiteral("BasicX TensorSession 已预热 · 零回退"));
    } else if (registered && !component.executionReady &&
               !component.nativeRuntimeSetReady) {
      value.insert(QStringLiteral("status"),
                   QStringLiteral("Native Task 已注册 · 等待完整 Runtime Set"));
    }
    modelComponents_.push_back(value);
  }
  if (!registryReady && !registryError.isEmpty())
    setNotification(QStringLiteral("Native Task Registry 拒绝组件：%1")
                        .arg(registryError));
  emit modelComponentsChanged();
}

bool AuralisProductModel::openModelComponentFolder(const QString &id) {
  const auto state = modelComponentCatalog_.Inspect(id);
  if (!state) {
    setNotification(QStringLiteral("未知的模型组件"));
    return false;
  }
  if (!QDir().mkpath(state->installPath)) {
    setNotification(QStringLiteral("模型组件目录不可用"));
    return false;
  }
  const bool opened = QDesktopServices::openUrl(QUrl::fromLocalFile(state->installPath));
  setNotification(opened ? QStringLiteral("已打开 %1 组件目录").arg(state->name)
                         : QStringLiteral("无法打开模型组件目录"));
  return opened;
}

bool AuralisProductModel::featureAvailable(const QString &featureId) const {
  for (const QVariant &entry : modelComponents_) {
    const QVariantMap component = entry.toMap();
    if (!component.value(QStringLiteral("settingsVisible")).toBool()) continue;
    const QString id = component.value(QStringLiteral("id")).toString();
    if ((id == QStringLiteral("auralis-voice-foundation") &&
         featureId == QStringLiteral("voice-foundation")) ||
        (id == QStringLiteral("rvc") &&
         (featureId == QStringLiteral("realtime-rvc") ||
          featureId == QStringLiteral("offline-rvc"))) ||
        id == featureId)
      return true;
  }
  return false;
}

bool AuralisProductModel::featureExecutionReady(
    const QString &featureId) const {
  for (const QVariant &entry : modelComponents_) {
    const QVariantMap component = entry.toMap();
    if (!component.value(QStringLiteral("executionReady")).toBool()) continue;
    const QString id = component.value(QStringLiteral("id")).toString();
    const QStringList modes =
        component.value(QStringLiteral("executionModes")).toStringList();
    if ((id == QStringLiteral("rvc") &&
         (featureId == QStringLiteral("realtime-rvc") ||
          featureId == QStringLiteral("offline-rvc")) &&
         modes.contains(featureId)) ||
        (id == featureId && modes.contains(featureId)))
      return true;
  }
  return false;
}

bool AuralisProductModel::componentSettingsVisible(const QString &id) const {
  for (const QVariant &entry : modelComponents_) {
    const QVariantMap component = entry.toMap();
    if (component.value(QStringLiteral("id")).toString() == id)
      return component.value(QStringLiteral("settingsVisible")).toBool();
  }
  return false;
}

bool AuralisProductModel::realtimeRvcAvailable() const {
  return featureAvailable(QStringLiteral("realtime-rvc"));
}

bool AuralisProductModel::realtimeExecutionReady() const {
  return featureExecutionReady(QStringLiteral("realtime-rvc"));
}

bool AuralisProductModel::realtimePrepareAvailable() const {
  for (const QVariant &entry : modelComponents_) {
    const QVariantMap component = entry.toMap();
    if (component.value(QStringLiteral("id")).toString() ==
            QStringLiteral("rvc") &&
        component.value(QStringLiteral("nativeRuntimeSetReady")).toBool() &&
        component.value(QStringLiteral("nativeTaskRegistered")).toBool())
      return true;
  }
  return false;
}

bool AuralisProductModel::offlineRvcAvailable() const {
  return featureAvailable(QStringLiteral("offline-rvc"));
}

bool AuralisProductModel::offlineRvcExecutionReady() const {
  // Offline BasicX jobs include a Prepare wave; a fully validated Runtime Set
  // can therefore enter the queue before a device session has been prewarmed.
  return featureExecutionReady(QStringLiteral("offline-rvc")) ||
         realtimePrepareAvailable();
}

bool AuralisProductModel::ttsAvailable() const {
  return featureAvailable(QStringLiteral("tts"));
}

bool AuralisProductModel::ttsExecutionReady() const {
  return featureExecutionReady(QStringLiteral("tts"));
}

bool AuralisProductModel::svcAvailable() const {
  return featureAvailable(QStringLiteral("svc"));
}

bool AuralisProductModel::svcExecutionReady() const {
  return featureExecutionReady(QStringLiteral("svc"));
}

bool AuralisProductModel::midiSingingAvailable() const {
  return featureAvailable(QStringLiteral("midi-singing"));
}

bool AuralisProductModel::midiSingingExecutionReady() const {
  return featureExecutionReady(QStringLiteral("midi-singing"));
}

void AuralisProductModel::createCharacterVoice(const QString &name,
                                                const QString &sourceKind) {
  const QString safeName = name.trimmed().isEmpty() ? "Untitled Voice" : name.trimmed();
  models_.prepend(QVariantMap{{"name", safeName}, {"kind", "Character Voice"},
                              {"tone", QStringLiteral("Source · %1").arg(sourceKind)},
                              {"selected", false}, {"accent", "#885fe2"},
                              {"componentId", "auralis-voice-foundation"},
                              {"runtimeLabel", "Native BasicX · SPX · StSL"}});
  setNotification(QStringLiteral("%1 created as a non-destructive draft").arg(safeName));
  emit modelsChanged();
}

bool AuralisProductModel::importVoiceAdapter(const QUrl &url) {
  if (!url.isLocalFile()) {
    setNotification(QStringLiteral("Only local .ava packages are accepted"));
    return false;
  }
  VoiceAdapterPackage package;
  std::string error;
#ifdef _WIN32
  const std::filesystem::path path(url.toLocalFile().toStdWString());
#else
  const std::filesystem::path path(url.toLocalFile().toStdString());
#endif
  if (!LoadVoiceAdapterPackage(
          path, 256, &package, &error)) {
    setNotification(QStringLiteral("Voice import rejected: %1")
                        .arg(QString::fromStdString(error)));
    return false;
  }
  const QString name = package.character.empty()
      ? QStringLiteral("Imported AVF Voice")
      : QString::fromStdString(package.character);
  models_.prepend(QVariantMap{
      {"name", name}, {"kind", "AVF Voice"},
      {"tone", package.rightsConfirmed ? "Portable · rights confirmed"
                                        : "Local-only · rights unconfirmed"},
      {"selected", false}, {"accent", "#d768ac"},
      {"componentId", "auralis-voice-foundation"},
      {"runtimeLabel", "Native BasicX · SPX · StSL"}});
  setNotification(QStringLiteral("Imported %1 from a verified .ava package")
                      .arg(name));
  emit modelsChanged();
  return true;
}

QString AuralisProductModel::capabilitySummary() const {
  return QStringLiteral("UI=Qt/QML · Audio=%1 · Runtime=Native BasicX→SPX→StSL · Device=%2")
      .arg(audioBackend_, basicX_.deviceKey);
}

void AuralisProductModel::setNotification(QString message) {
  if (notification_ == message) return;
  notification_ = std::move(message);
  emit notificationChanged();
}

QString AuralisProductModel::componentForStudioJob(const QString &kind) const {
  const QString normalized = kind.trimmed().toLower();
  if (normalized.contains(QStringLiteral("midi")))
    return QStringLiteral("midi-singing");
  if (normalized.contains(QStringLiteral("tts")) ||
      normalized.contains(QStringLiteral("text-to-speech")) ||
      normalized.contains(QStringLiteral("speech synthesis")))
    return QStringLiteral("tts");
  if (normalized.contains(QStringLiteral("rvc")))
    return QStringLiteral("rvc");
  if (normalized.contains(QStringLiteral("svc")) ||
      normalized.contains(QStringLiteral("voice conversion")))
    return QStringLiteral("svc");
  return {};
}

void AuralisProductModel::updateOfflineJob(const QString &status,
                                           double progress,
                                           const QString &detail) {
  for (int index = 0; index < jobs_.size(); ++index) {
    QVariantMap job = jobs_[index].toMap();
    if (job.value(QStringLiteral("id")).toString() != activeOfflineJobId_)
      continue;
    job.insert(QStringLiteral("status"), status);
    job.insert(QStringLiteral("progress"), std::clamp(progress, 0.0, 1.0));
    if (!detail.isEmpty()) job.insert(QStringLiteral("detail"), detail);
    jobs_[index] = job;
    break;
  }
  jobProgress_ = std::clamp(progress, 0.0, 1.0);
  emit jobsChanged();
}

void AuralisProductModel::tick() {
  ++meterTick_;
  if (engineRunning_) {
    if (!audioEngine_.IsRunning()) {
      engineRunning_ = false;
      realtimeSettings_.setStructureLocked(false);
      setNotification(QStringLiteral("实时 BasicX RVC 会话意外停止"));
      emit engineRunningChanged();
    } else {
      inputLevel_ = audioEngine_.InputPeak();
      outputLevel_ = audioEngine_.OutputPeak();
      realtimeLatencyMilliseconds_ =
          audioEngine_.ProcessingLatencyMilliseconds();
      realtimeXruns_ = audioEngine_.Xruns();
      emit metersChanged();
    }
  }
  if (!engineRunning_) {
    // Decay only after the worker has stopped. While it is active, levels come
    // exclusively from measured BasicX protocol frames.
    inputLevel_ *= 0.82;
    outputLevel_ *= 0.80;
    if (inputLevel_ < 1e-6) inputLevel_ = 0.0;
    if (outputLevel_ < 1e-6) outputLevel_ = 0.0;
    emit metersChanged();
  }

  if (nativeOfflineJob_) {
    const RVCOfflineJobSnapshot snapshot = nativeOfflineJob_->Snapshot();
    const double taskBase = snapshot.totalTasks == 0u
        ? 0.0
        : static_cast<double>(snapshot.completedTasks) /
              static_cast<double>(snapshot.totalTasks);
    double progress = taskBase;
    if (snapshot.state == Stellaria::BasicX::JobState::Preparing)
      progress = 0.01;
    else if (snapshot.state == Stellaria::BasicX::JobState::Running &&
             snapshot.completedTasks == 1u && snapshot.totalTasks == 3u)
      progress = (1.0 + snapshot.inferenceProgress) / 3.0;
    progress = std::clamp(progress, 0.0, 0.99);
    if (snapshot.state == Stellaria::BasicX::JobState::Queued ||
        snapshot.state == Stellaria::BasicX::JobState::Preparing ||
        snapshot.state == Stellaria::BasicX::JobState::Running) {
      updateOfflineJob(
          snapshot.state == Stellaria::BasicX::JobState::Preparing
              ? QStringLiteral("Preparing")
              : QStringLiteral("Running"),
          progress,
          snapshot.completedTasks == 1u
              ? QStringLiteral("Native RVC 分块推理 · %1%")
                    .arg(qRound(snapshot.inferenceProgress * 100.0f))
              : QStringLiteral("BasicX JobRuntime · %1/3")
                    .arg(snapshot.completedTasks));
    } else {
      nativeOfflineJob_->Wait();
      const bool completed =
          snapshot.state == Stellaria::BasicX::JobState::Completed &&
          QFileInfo(activeOfflineOutput_).isFile() &&
          !QFileInfo(activeOfflineOutput_).isSymLink() &&
          QFileInfo(activeOfflineOutput_).size() > 44;
      if (completed) {
        updateOfflineJob(QStringLiteral("Completed"), 1.0,
                         QStringLiteral("已事务提交 %1")
                             .arg(activeOfflineOutput_));
        setNotification(QStringLiteral("BasicX 离线 RVC 已完成：%1")
                            .arg(activeOfflineOutput_));
      } else if (snapshot.state ==
                 Stellaria::BasicX::JobState::Cancelled) {
        updateOfflineJob(QStringLiteral("Cancelled"), progress,
                         QStringLiteral("任务已取消且未发布半成品"));
        setNotification(QStringLiteral("BasicX 离线 RVC 已取消"));
      } else {
        updateOfflineJob(QStringLiteral("Failed"), progress,
                         QString::fromStdString(snapshot.diagnostic));
        setNotification(QStringLiteral("BasicX 离线 RVC 失败：%1")
                            .arg(QString::fromStdString(snapshot.diagnostic)));
      }
      nativeOfflineJob_->Release();
      nativeOfflineJob_.reset();
    }
  }

}

} // namespace auralis
