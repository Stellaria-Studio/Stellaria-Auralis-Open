#pragma once

#include <QString>
#include <QStringList>
#include <QVariantList>

#include <optional>
#include <vector>

namespace auralis {

// Auralis ships the Voice Foundation implementation, while model families are
// installed separately. Native packs declare Auralis/BasicX/SPX/StSL ABIs and
// remain fail-closed until a user-selected weight set and native TensorSession
// task bridge are available. The process schema is migration-only.
struct ModelComponentState {
  QString id;
  QString name;
  QString description;
  QString packageKind;
  QString installPath;
  QString entrypoint;
  QString weightsManifest;
  QString runtimeSetManifest;
  QString executionProtocol;
  QStringList executionModes;
  QStringList supportedTasks;
  QStringList supportedModelFormats;
  QStringList modelImporters;
  QStringList nodeTypes;
  QStringList uiContributions;
  QStringList requiredOperators;
  QStringList requiredCapabilities;
  QStringList precisionProfiles;
  QStringList nativeArtifactKeys;
  QString status;
  bool builtIn = false;
  bool manifestPresent = false;
  bool componentInstalled = false;
  bool runtimeCompatible = false;
  bool weightsReady = false;
  bool enabled = false;
  bool executionReady = false;
  bool nativeBasicX = false;
  bool migrationReference = false;
  bool nativeContractReady = false;
  bool nativeRuntimeSetReady = false;
  bool nativeTaskRegistered = false;
  bool releaseArchitectureReady = false;

  QVariantMap ToVariant() const;
};

class ModelComponentCatalog final {
public:
  static constexpr const char *kRuntimeAbi = "basicx-runtime-v1";
  static constexpr const char *kRuntimeDistribution = "For BasicXRuntime";
  static constexpr const char *kProcessProtocol =
      "com.stellaria.auralis.basicx-process.v1";
  static constexpr const char *kNativePackSchema =
      "com.stellaria.auralis.capability-pack.v2";
  static constexpr const char *kAuralisPackAbi =
      "auralis-capability-pack-v1";
  static constexpr const char *kBasicXModelAbi = "basicx-model-ir-v1";
  static constexpr const char *kSPXGraphAbi = "spx-graph-ir-v1";
  static constexpr const char *kStSLArtifactAbi =
      "stsl-artifact-runtime-v2";

  explicit ModelComponentCatalog(QString root = {});

  static QString DefaultRoot();
  const QString &Root() const { return root_; }
  std::vector<ModelComponentState> Inspect() const;
  QVariantList InspectVariants() const;
  std::optional<ModelComponentState> Inspect(const QString &id) const;
  bool FeatureAvailable(const QString &featureId) const;

private:
  QString root_;
};

} // namespace auralis
