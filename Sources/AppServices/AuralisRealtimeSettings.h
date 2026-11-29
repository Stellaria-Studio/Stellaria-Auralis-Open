#pragma once

#include <QObject>
#include <QString>
#include <QVariantMap>

namespace auralis {

// Product-facing realtime RVC settings.  This object deliberately owns only
// validated control state; an admitted Native Capability Pack snapshots these
// values into its BasicX TensorSession worker without exposing kernel policy to
// QML. The serialized form remains available to migration diagnostics.
class AuralisRealtimeSettings final : public QObject {
  Q_OBJECT
  Q_PROPERTY(double pitchSemitones READ pitchSemitones WRITE setPitchSemitones
                 NOTIFY parametersChanged)
  Q_PROPERTY(double formantSemitones READ formantSemitones
                 WRITE setFormantSemitones NOTIFY parametersChanged)
  Q_PROPERTY(double indexRate READ indexRate WRITE setIndexRate
                 NOTIFY parametersChanged)
  Q_PROPERTY(double rmsMix READ rmsMix WRITE setRmsMix
                 NOTIFY parametersChanged)
  Q_PROPERTY(double blockMilliseconds READ blockMilliseconds
                 WRITE setBlockMilliseconds NOTIFY parametersChanged)
  Q_PROPERTY(double extraContextMilliseconds READ extraContextMilliseconds
                 WRITE setExtraContextMilliseconds NOTIFY parametersChanged)
  Q_PROPERTY(double crossfadeMilliseconds READ crossfadeMilliseconds
                 WRITE setCrossfadeMilliseconds NOTIFY parametersChanged)
  Q_PROPERTY(double noiseGateDb READ noiseGateDb WRITE setNoiseGateDb
                 NOTIFY parametersChanged)
  Q_PROPERTY(int pitchAlgorithm READ pitchAlgorithm WRITE setPitchAlgorithm
                 NOTIFY parametersChanged)
  Q_PROPERTY(bool inputDenoise READ inputDenoise WRITE setInputDenoise
                 NOTIFY parametersChanged)
  Q_PROPERTY(bool outputDenoise READ outputDenoise WRITE setOutputDenoise
                 NOTIFY parametersChanged)
  Q_PROPERTY(bool phaseVocoder READ phaseVocoder WRITE setPhaseVocoder
                 NOTIFY parametersChanged)
  Q_PROPERTY(bool monitoring READ monitoring WRITE setMonitoring
                 NOTIFY parametersChanged)
  Q_PROPERTY(bool bypass READ bypass WRITE setBypass NOTIFY parametersChanged)
  Q_PROPERTY(QString inputDeviceId READ inputDeviceId WRITE setInputDeviceId
                 NOTIFY routingChanged)
  Q_PROPERTY(QString outputDeviceId READ outputDeviceId WRITE setOutputDeviceId
                 NOTIFY routingChanged)
  Q_PROPERTY(QString monitorOutputDeviceId READ monitorOutputDeviceId
                 WRITE setMonitorOutputDeviceId NOTIFY routingChanged)
  Q_PROPERTY(bool structureLocked READ structureLocked NOTIFY structureLockedChanged)

public:
  explicit AuralisRealtimeSettings(QObject *parent = nullptr);

  double pitchSemitones() const { return pitchSemitones_; }
  double formantSemitones() const { return formantSemitones_; }
  double indexRate() const { return indexRate_; }
  double rmsMix() const { return rmsMix_; }
  double blockMilliseconds() const { return blockMilliseconds_; }
  double extraContextMilliseconds() const { return extraContextMilliseconds_; }
  double crossfadeMilliseconds() const { return crossfadeMilliseconds_; }
  double noiseGateDb() const { return noiseGateDb_; }
  int pitchAlgorithm() const { return pitchAlgorithm_; }
  bool inputDenoise() const { return inputDenoise_; }
  bool outputDenoise() const { return outputDenoise_; }
  bool phaseVocoder() const { return phaseVocoder_; }
  bool monitoring() const { return monitoring_; }
  bool bypass() const { return bypass_; }
  QString inputDeviceId() const { return inputDeviceId_; }
  QString outputDeviceId() const { return outputDeviceId_; }
  QString monitorOutputDeviceId() const { return monitorOutputDeviceId_; }
  bool structureLocked() const { return structureLocked_; }

  void setPitchSemitones(double value);
  void setFormantSemitones(double value);
  void setIndexRate(double value);
  void setRmsMix(double value);
  void setBlockMilliseconds(double value);
  void setExtraContextMilliseconds(double value);
  void setCrossfadeMilliseconds(double value);
  void setNoiseGateDb(double value);
  void setPitchAlgorithm(int value);
  void setInputDenoise(bool value);
  void setOutputDenoise(bool value);
  void setPhaseVocoder(bool value);
  void setMonitoring(bool value);
  void setBypass(bool value);
  void setInputDeviceId(const QString &value);
  void setOutputDeviceId(const QString &value);
  void setMonitorOutputDeviceId(const QString &value);
  void setStructureLocked(bool value);

  Q_INVOKABLE QVariantMap executionConfiguration() const;

signals:
  void parametersChanged();
  void routingChanged();
  void structureLockedChanged();
  void settingRejected(const QString &message);

private:
  bool rejectStructuralChange(const QString &label);
  static QString SafeDeviceId(const QString &value);

  double pitchSemitones_ = 0.0;
  double formantSemitones_ = 0.0;
  double indexRate_ = 0.5;
  double rmsMix_ = 0.5;
  double blockMilliseconds_ = 210.0;
  double extraContextMilliseconds_ = 2500.0;
  double crossfadeMilliseconds_ = 80.0;
  double noiseGateDb_ = -60.0;
  int pitchAlgorithm_ = 0;
  bool inputDenoise_ = false;
  bool outputDenoise_ = false;
  bool phaseVocoder_ = false;
  bool monitoring_ = true;
  bool bypass_ = false;
  QString inputDeviceId_;
  QString outputDeviceId_;
  QString monitorOutputDeviceId_;
  bool structureLocked_ = false;
};

} // namespace auralis
