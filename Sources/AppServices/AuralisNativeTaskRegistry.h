#pragma once

#include "AuralisModelComponents.h"
#include "BasicX/BasicXNativeTaskRegistry.h"
#include "RVCNativeTaskPackage.h"
#include "RVCNativeTargetPack.h"

#include <QHash>
#include <QString>

#include <memory>
#include <filesystem>
#include <vector>

namespace auralis {

// Auralis owns task names and Capability Pack semantics. The actual registry,
// session admission, target-pack identity checks and execution remain BasicX.
class AuralisNativeTaskRegistry final {
public:
  bool Refresh(const std::vector<ModelComponentState> &components,
               QString *error = nullptr);
  bool ContainsMode(const QString &mode) const;
  QString TaskIdForMode(const QString &mode) const;

  bool Prepare(
      const QString &mode,
      const Stellaria::BasicX::TensorSessionPackage &package,
      const Stellaria::BasicX::BasicXDeviceContext &device,
      const Stellaria::BasicX::TensorSessionPrepareOptionsV5 &options,
      std::unique_ptr<Stellaria::BasicX::BasicXNativeTask> *task,
      Stellaria::BasicX::NativeTaskPrepareReport *report,
      QString *error = nullptr) const;

  bool PrepareRVC(
      const QString &mode, const RVCCompositeLoweringResult &lowered,
      const std::vector<Stellaria::BasicX::TensorKernelArtifact> &artifacts,
      const Stellaria::BasicX::BasicXDeviceContext &device,
      const Stellaria::BasicX::TensorSessionPrepareOptionsV5 &options,
      std::unique_ptr<Stellaria::BasicX::BasicXNativeTask> *task,
      RVCNativeTaskPackageCoverage *packageCoverage,
      Stellaria::BasicX::NativeTaskPrepareReport *prepareReport,
      QString *error = nullptr) const;

  // Product path for an installed StSL target pack. The native-plan
  // ArtifactKey set captured by Refresh must match the verified target pack
  // exactly before BasicX is allowed to prepare the RVC graph.
  bool PrepareRVCFromTargetPack(
      const QString &mode, const RVCCompositeLoweringResult &lowered,
      const std::filesystem::path &targetPackManifest,
      std::string deviceCacheKey,
      const Stellaria::BasicX::BasicXDeviceContext &device,
      const Stellaria::BasicX::TensorSessionPrepareOptionsV5 &options,
      std::unique_ptr<Stellaria::BasicX::BasicXNativeTask> *task,
      RVCNativeTaskPackageCoverage *packageCoverage,
      Stellaria::BasicX::NativeTaskPrepareReport *prepareReport,
      QString *error = nullptr) const;

private:
  Stellaria::BasicX::BasicXNativeTaskRegistry registry_;
  QHash<QString, QString> taskIdsByMode_;
  QHash<QString, QStringList> artifactKeysByMode_;
};

} // namespace auralis
