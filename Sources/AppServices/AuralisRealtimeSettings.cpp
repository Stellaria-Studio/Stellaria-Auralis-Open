#include "AuralisRealtimeSettings.h"

#include <QtGlobal>

#include <algorithm>
#include <cmath>

namespace auralis {
namespace {

bool Changed(double left, double right) {
  return std::abs(left - right) > 0.000001;
}

double FiniteClamp(double value, double minimum, double maximum,
                   double fallback) {
  return std::isfinite(value) ? std::clamp(value, minimum, maximum) : fallback;
}

} // namespace

AuralisRealtimeSettings::AuralisRealtimeSettings(QObject *parent)
    : QObject(parent) {}

void AuralisRealtimeSettings::setPitchSemitones(double value) {
  value = FiniteClamp(value, -24.0, 24.0, 0.0);
  if (!Changed(pitchSemitones_, value)) return;
  pitchSemitones_ = value;
  emit parametersChanged();
}

void AuralisRealtimeSettings::setFormantSemitones(double value) {
  value = FiniteClamp(value, -12.0, 12.0, 0.0);
  if (!Changed(formantSemitones_, value)) return;
  formantSemitones_ = value;
  emit parametersChanged();
}

void AuralisRealtimeSettings::setIndexRate(double value) {
  value = FiniteClamp(value, 0.0, 1.0, 0.5);
  if (!Changed(indexRate_, value)) return;
  indexRate_ = value;
  emit parametersChanged();
}

void AuralisRealtimeSettings::setRmsMix(double value) {
  value = FiniteClamp(value, 0.0, 1.0, 0.5);
  if (!Changed(rmsMix_, value)) return;
  rmsMix_ = value;
  emit parametersChanged();
}

bool AuralisRealtimeSettings::rejectStructuralChange(const QString &label) {
  if (!structureLocked_) return false;
  emit settingRejected(QStringLiteral("请停止实时变声后再调整%1").arg(label));
  return true;
}

void AuralisRealtimeSettings::setBlockMilliseconds(double value) {
  value = FiniteClamp(value, 20.0, 1500.0, 210.0);
  value = std::round(value / 10.0) * 10.0;
  if (!Changed(blockMilliseconds_, value) || rejectStructuralChange("块长"))
    return;
  blockMilliseconds_ = value;
  emit parametersChanged();
}

void AuralisRealtimeSettings::setExtraContextMilliseconds(double value) {
  value = FiniteClamp(value, 50.0, 5000.0, 2500.0);
  value = std::round(value / 10.0) * 10.0;
  if (!Changed(extraContextMilliseconds_, value) ||
      rejectStructuralChange("额外上下文"))
    return;
  extraContextMilliseconds_ = value;
  emit parametersChanged();
}

void AuralisRealtimeSettings::setCrossfadeMilliseconds(double value) {
  value = FiniteClamp(value, 10.0, 150.0, 80.0);
  value = std::round(value / 10.0) * 10.0;
  if (!Changed(crossfadeMilliseconds_, value) ||
      rejectStructuralChange("交叉淡化"))
    return;
  crossfadeMilliseconds_ = value;
  emit parametersChanged();
}

void AuralisRealtimeSettings::setNoiseGateDb(double value) {
  value = FiniteClamp(value, -60.0, 0.0, -60.0);
  value = std::round(value);
  if (!Changed(noiseGateDb_, value)) return;
  noiseGateDb_ = value;
  emit parametersChanged();
}

void AuralisRealtimeSettings::setPitchAlgorithm(int value) {
  value = value == 1 ? 1 : 0;
  if (pitchAlgorithm_ == value || rejectStructuralChange("F0 提取器")) return;
  pitchAlgorithm_ = value;
  emit parametersChanged();
}

#define AURALIS_BOOL_SETTER(method, field)                                      \
  void AuralisRealtimeSettings::method(bool value) {                           \
    if (field == value) return;                                                 \
    field = value;                                                              \
    emit parametersChanged();                                                   \
  }

AURALIS_BOOL_SETTER(setInputDenoise, inputDenoise_)
AURALIS_BOOL_SETTER(setOutputDenoise, outputDenoise_)
AURALIS_BOOL_SETTER(setPhaseVocoder, phaseVocoder_)
AURALIS_BOOL_SETTER(setMonitoring, monitoring_)
AURALIS_BOOL_SETTER(setBypass, bypass_)

#undef AURALIS_BOOL_SETTER

QString AuralisRealtimeSettings::SafeDeviceId(const QString &value) {
  QString result = value;
  result.remove(QChar::Null);
  return result.left(4096);
}

#define AURALIS_DEVICE_SETTER(method, field)                                    \
  void AuralisRealtimeSettings::method(const QString &value) {                  \
    const QString safe = SafeDeviceId(value);                                   \
    if (field == safe) return;                                                   \
    if (structureLocked_) {                                                      \
      emit settingRejected(QStringLiteral("请停止实时变声后再切换音频设备"));       \
      return;                                                                    \
    }                                                                            \
    field = safe;                                                                \
    emit routingChanged();                                                       \
  }

AURALIS_DEVICE_SETTER(setInputDeviceId, inputDeviceId_)
AURALIS_DEVICE_SETTER(setOutputDeviceId, outputDeviceId_)
AURALIS_DEVICE_SETTER(setMonitorOutputDeviceId, monitorOutputDeviceId_)

#undef AURALIS_DEVICE_SETTER

void AuralisRealtimeSettings::setStructureLocked(bool value) {
  if (structureLocked_ == value) return;
  structureLocked_ = value;
  emit structureLockedChanged();
}

QVariantMap AuralisRealtimeSettings::executionConfiguration() const {
  return {{QStringLiteral("schema"),
           QStringLiteral("com.stellaria.auralis.realtime-rvc-settings.v1")},
          {QStringLiteral("pitchSemitones"), pitchSemitones_},
          {QStringLiteral("formantSemitones"), formantSemitones_},
          {QStringLiteral("indexRate"), indexRate_},
          {QStringLiteral("rmsMix"), rmsMix_},
          {QStringLiteral("blockMilliseconds"), blockMilliseconds_},
          {QStringLiteral("extraContextMilliseconds"),
           extraContextMilliseconds_},
          {QStringLiteral("crossfadeMilliseconds"), crossfadeMilliseconds_},
          {QStringLiteral("noiseGateDb"), noiseGateDb_},
          {QStringLiteral("pitchAlgorithm"),
           pitchAlgorithm_ == 0 ? QStringLiteral("fcpe")
                                : QStringLiteral("rmvpe")},
          {QStringLiteral("inputDenoise"), inputDenoise_},
          {QStringLiteral("outputDenoise"), outputDenoise_},
          {QStringLiteral("phaseVocoder"), phaseVocoder_},
          {QStringLiteral("monitoring"), monitoring_},
          {QStringLiteral("bypass"), bypass_},
          {QStringLiteral("inputDeviceId"), inputDeviceId_},
          {QStringLiteral("outputDeviceId"), outputDeviceId_},
          {QStringLiteral("monitorOutputDeviceId"), monitorOutputDeviceId_}};
}

} // namespace auralis
