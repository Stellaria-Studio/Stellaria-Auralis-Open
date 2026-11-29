#include "AuralisNativeTaskRegistry.h"

#include <utility>

namespace auralis {
namespace {

bool Fail(QString *error, QString message) {
  if (error) *error = std::move(message);
  return false;
}

Stellaria::BasicX::NativeTaskClass TaskClassForMode(const QString &mode) {
  return mode == QStringLiteral("realtime-rvc")
             ? Stellaria::BasicX::NativeTaskClass::AudioRealtime
             : Stellaria::BasicX::NativeTaskClass::OfflineInference;
}

} // namespace

bool AuralisNativeTaskRegistry::Refresh(
    const std::vector<ModelComponentState> &components, QString *error) {
  for (const QString &taskId : taskIdsByMode_)
    registry_.Unregister(taskId.toStdString());
  taskIdsByMode_.clear();
  artifactKeysByMode_.clear();

  for (const ModelComponentState &component : components) {
    if (!component.nativeBasicX || component.migrationReference ||
        !component.nativeContractReady || !component.weightsReady ||
        !component.enabled) {
      continue;
    }
    if (component.nativeArtifactKeys.isEmpty()) {
      return Fail(error, QStringLiteral("%1 Native Plan 未声明 ArtifactKey")
                             .arg(component.id));
    }
    for (const QString &mode : component.supportedTasks) {
      if (taskIdsByMode_.contains(mode)) {
        return Fail(error, QStringLiteral("Native Task 模式重复：%1")
                               .arg(mode));
      }
      Stellaria::BasicX::NativeTaskRegistration registration;
      registration.taskId =
          QStringLiteral("auralis.%1.%2").arg(component.id, mode).toStdString();
      registration.modelFamily =
          QStringLiteral("auralis.%1").arg(component.id).toStdString();
      registration.taskClass = TaskClassForMode(mode);
      for (const QString &key : component.nativeArtifactKeys)
        registration.requiredArtifactKeys.push_back(key.toStdString());
      std::string diagnostic;
      if (!registry_.Register(std::move(registration), &diagnostic)) {
        return Fail(error, QString::fromStdString(diagnostic));
      }
      taskIdsByMode_.insert(
          mode, QStringLiteral("auralis.%1.%2").arg(component.id, mode));
      artifactKeysByMode_.insert(mode, component.nativeArtifactKeys);
    }
  }
  return true;
}

bool AuralisNativeTaskRegistry::ContainsMode(const QString &mode) const {
  const QString taskId = taskIdsByMode_.value(mode);
  return !taskId.isEmpty() && registry_.Contains(taskId.toStdString());
}

QString AuralisNativeTaskRegistry::TaskIdForMode(const QString &mode) const {
  return taskIdsByMode_.value(mode);
}

bool AuralisNativeTaskRegistry::Prepare(
    const QString &mode,
    const Stellaria::BasicX::TensorSessionPackage &package,
    const Stellaria::BasicX::BasicXDeviceContext &device,
    const Stellaria::BasicX::TensorSessionPrepareOptionsV5 &options,
    std::unique_ptr<Stellaria::BasicX::BasicXNativeTask> *task,
    Stellaria::BasicX::NativeTaskPrepareReport *report,
    QString *error) const {
  const QString taskId = TaskIdForMode(mode);
  if (taskId.isEmpty())
    return Fail(error, QStringLiteral("Auralis Native Task 未注册：%1").arg(mode));
  Stellaria::BasicX::NativeTaskPrepareRequest request;
  request.taskId = taskId.toStdString();
  request.package = &package;
  request.device = device;
  request.sessionOptions = options;
  std::string diagnostic;
  if (!registry_.Prepare(request, task, report, &diagnostic))
    return Fail(error, QString::fromStdString(diagnostic));
  return true;
}

bool AuralisNativeTaskRegistry::PrepareRVC(
    const QString &mode, const RVCCompositeLoweringResult &lowered,
    const std::vector<Stellaria::BasicX::TensorKernelArtifact> &artifacts,
    const Stellaria::BasicX::BasicXDeviceContext &device,
    const Stellaria::BasicX::TensorSessionPrepareOptionsV5 &options,
    std::unique_ptr<Stellaria::BasicX::BasicXNativeTask> *task,
    RVCNativeTaskPackageCoverage *packageCoverage,
    Stellaria::BasicX::NativeTaskPrepareReport *prepareReport,
    QString *error) const {
  if (mode != QStringLiteral("realtime-rvc") &&
      mode != QStringLiteral("offline-rvc")) {
    return Fail(error, QStringLiteral("RVC Native Task 模式无效：%1").arg(mode));
  }
  Stellaria::BasicX::TensorSessionPackage package;
  std::string diagnostic;
  if (!RVCNativeTaskPackageBuilder{}.Build(
          lowered, artifacts, &package, packageCoverage, &diagnostic)) {
    return Fail(error, QString::fromStdString(diagnostic));
  }
  return Prepare(mode, package, device, options, task, prepareReport, error);
}

bool AuralisNativeTaskRegistry::PrepareRVCFromTargetPack(
    const QString &mode, const RVCCompositeLoweringResult &lowered,
    const std::filesystem::path &targetPackManifest,
    std::string deviceCacheKey,
    const Stellaria::BasicX::BasicXDeviceContext &device,
    const Stellaria::BasicX::TensorSessionPrepareOptionsV5 &options,
    std::unique_ptr<Stellaria::BasicX::BasicXNativeTask> *task,
    RVCNativeTaskPackageCoverage *packageCoverage,
    Stellaria::BasicX::NativeTaskPrepareReport *prepareReport,
    QString *error) const {
  const QStringList expected = artifactKeysByMode_.value(mode);
  if (expected.isEmpty() || !ContainsMode(mode))
    return Fail(error, QStringLiteral("RVC Native Plan 未注册：%1").arg(mode));
  std::vector<std::string> expectedKeys;
  expectedKeys.reserve(static_cast<size_t>(expected.size()));
  for (const QString &key : expected)
    expectedKeys.push_back(key.toStdString());
  RVCNativeTargetPack targetPack;
  std::string diagnostic;
  if (!LoadRVCNativeTargetPack(targetPackManifest, std::move(deviceCacheKey),
                               &targetPack, &diagnostic, expectedKeys)) {
    return Fail(error, QString::fromStdString(diagnostic));
  }
  return PrepareRVC(mode, lowered, targetPack.artifacts, device, options,
                    task, packageCoverage, prepareReport, error);
}

} // namespace auralis
