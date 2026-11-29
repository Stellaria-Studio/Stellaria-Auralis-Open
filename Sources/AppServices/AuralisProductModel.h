#pragma once

#include "AuralisComponentProcess.h"
#include "AuralisModelComponents.h"
#include "AuralisNativeTaskRegistry.h"
#include "AuralisRealtimeSettings.h"
#include "BasicXService.h"
#include "RealtimeAudioEngine.h"
#include "RVCNativeRuntime.h"
#include "RVCOfflineJob.h"
#include "LocalAudioServices.h"
#include "AppearanceSettings.h"

#include <QObject>
#include <QString>
#include <QTimer>
#include <QUrl>
#include <QVariantList>

#include <atomic>
#include <memory>

namespace auralis {

class AuralisProductModel final : public QObject {
  Q_OBJECT
  Q_PROPERTY(QString currentPage READ currentPage WRITE setCurrentPage
                 NOTIFY currentPageChanged)
  Q_PROPERTY(auralis::LocalAudioServices* audioServices READ audioServices CONSTANT)
  Q_PROPERTY(auralis::AppearanceSettings* appearance READ appearance CONSTANT)
  Q_PROPERTY(QString audioBackend READ audioBackend CONSTANT)
  Q_PROPERTY(QString deviceSummary READ deviceSummary NOTIFY deviceChanged)
  Q_PROPERTY(QString deviceName READ deviceName NOTIFY deviceChanged)
  Q_PROPERTY(QString computeProfile READ computeProfile WRITE setComputeProfile
                 NOTIFY computeProfileChanged)
  Q_PROPERTY(QString notification READ notification NOTIFY notificationChanged)
  Q_PROPERTY(bool engineRunning READ engineRunning NOTIFY engineRunningChanged)
  Q_PROPERTY(double inputLevel READ inputLevel NOTIFY metersChanged)
  Q_PROPERTY(double outputLevel READ outputLevel NOTIFY metersChanged)
  Q_PROPERTY(double realtimeLatencyMilliseconds READ realtimeLatencyMilliseconds
                 NOTIFY metersChanged)
  Q_PROPERTY(qulonglong realtimeXruns READ realtimeXruns NOTIFY metersChanged)
  Q_PROPERTY(double jobProgress READ jobProgress NOTIFY jobsChanged)
  Q_PROPERTY(bool offlineJobRunning READ offlineJobRunning NOTIFY jobsChanged)
  Q_PROPERTY(QVariantList navigation READ navigation CONSTANT)
  Q_PROPERTY(QVariantList models READ models NOTIFY modelsChanged)
  Q_PROPERTY(QVariantList modelComponents READ modelComponents
                 NOTIFY modelComponentsChanged)
  Q_PROPERTY(bool realtimeRvcAvailable READ realtimeRvcAvailable
                 NOTIFY modelComponentsChanged)
  Q_PROPERTY(bool realtimeExecutionReady READ realtimeExecutionReady
                 NOTIFY modelComponentsChanged)
  Q_PROPERTY(bool realtimePrepareAvailable READ realtimePrepareAvailable
                 NOTIFY modelComponentsChanged)
  Q_PROPERTY(auralis::AuralisRealtimeSettings *realtimeSettings
                 READ realtimeSettings CONSTANT)
  Q_PROPERTY(bool offlineRvcAvailable READ offlineRvcAvailable
                 NOTIFY modelComponentsChanged)
  Q_PROPERTY(bool offlineRvcExecutionReady READ offlineRvcExecutionReady
                 NOTIFY modelComponentsChanged)
  Q_PROPERTY(bool ttsAvailable READ ttsAvailable
                 NOTIFY modelComponentsChanged)
  Q_PROPERTY(bool ttsExecutionReady READ ttsExecutionReady
                 NOTIFY modelComponentsChanged)
  Q_PROPERTY(bool svcAvailable READ svcAvailable
                 NOTIFY modelComponentsChanged)
  Q_PROPERTY(bool svcExecutionReady READ svcExecutionReady
                 NOTIFY modelComponentsChanged)
  Q_PROPERTY(bool midiSingingAvailable READ midiSingingAvailable
                 NOTIFY modelComponentsChanged)
  Q_PROPERTY(bool midiSingingExecutionReady READ midiSingingExecutionReady
                 NOTIFY modelComponentsChanged)
  Q_PROPERTY(QVariantList jobs READ jobs NOTIFY jobsChanged)
  Q_PROPERTY(QVariantList timelineTracks READ timelineTracks NOTIFY timelineTracksChanged)
  Q_PROPERTY(QVariantList graphNodes READ graphNodes CONSTANT)
  Q_PROPERTY(QVariantList inputDevices READ inputDevices NOTIFY deviceChanged)
  Q_PROPERTY(QVariantList outputDevices READ outputDevices NOTIFY deviceChanged)

public:
  explicit AuralisProductModel(QObject *parent = nullptr,
                               QString modelComponentRoot = {});
  ~AuralisProductModel() override;

  QString currentPage() const { return currentPage_; }
  LocalAudioServices* audioServices() { return &audioServices_; }
  AppearanceSettings* appearance() { return &appearance_; }
  QString audioBackend() const { return audioBackend_; }
  QString deviceSummary() const { return basicX_.summary; }
  QString deviceName() const { return basicX_.deviceName; }
  QString computeProfile() const { return computeProfile_; }
  QString notification() const { return notification_; }
  bool engineRunning() const { return engineRunning_; }
  double inputLevel() const { return inputLevel_; }
  double outputLevel() const { return outputLevel_; }
  double realtimeLatencyMilliseconds() const {
    return realtimeLatencyMilliseconds_;
  }
  qulonglong realtimeXruns() const { return realtimeXruns_; }
  double jobProgress() const { return jobProgress_; }
  bool offlineJobRunning() const {
    return offlineProcess_.isActive() ||
           (nativeOfflineJob_ && nativeOfflineJob_->IsActive());
  }
  QVariantList navigation() const { return navigation_; }
  QVariantList models() const { return models_; }
  QVariantList modelComponents() const { return modelComponents_; }
  bool realtimeRvcAvailable() const;
  bool realtimeExecutionReady() const;
  bool realtimePrepareAvailable() const;
  AuralisRealtimeSettings *realtimeSettings() { return &realtimeSettings_; }
  bool offlineRvcAvailable() const;
  bool offlineRvcExecutionReady() const;
  bool ttsAvailable() const;
  bool ttsExecutionReady() const;
  bool svcAvailable() const;
  bool svcExecutionReady() const;
  bool midiSingingAvailable() const;
  bool midiSingingExecutionReady() const;
  QVariantList jobs() const { return jobs_; }
  QVariantList timelineTracks() const { return timelineTracks_; }
  QVariantList graphNodes() const { return graphNodes_; }
  QVariantList inputDevices() const { return inputDevices_; }
  QVariantList outputDevices() const { return outputDevices_; }

  void setCurrentPage(const QString &page);
  void setComputeProfile(const QString &profile);

  Q_INVOKABLE void toggleEngine();
  Q_INVOKABLE void refreshDevices();
  Q_INVOKABLE void selectModel(int index);
  Q_INVOKABLE void queueStudioJob(const QString &kind);
  Q_INVOKABLE bool queueStudioJobRequest(const QString &kind,
                                         const QVariantMap &request);
  Q_INVOKABLE void cancelStudioJob();
  Q_INVOKABLE bool continueWithOutput(int index, const QString &targetService);
  Q_INVOKABLE void analyzeGraph();
  Q_INVOKABLE void addTimelineTrack();
  Q_INVOKABLE bool importTimelineAudio(const QUrl &url);
  Q_INVOKABLE bool exportTimeline(const QUrl &url);
  Q_INVOKABLE bool openCapabilityPackFolder();
  Q_INVOKABLE void refreshModelComponents();
  Q_INVOKABLE bool openModelComponentFolder(const QString &id);
  Q_INVOKABLE bool featureAvailable(const QString &featureId) const;
  Q_INVOKABLE bool featureExecutionReady(const QString &featureId) const;
  Q_INVOKABLE bool componentSettingsVisible(const QString &id) const;
  Q_INVOKABLE void createCharacterVoice(const QString &name,
                                         const QString &sourceKind);
  Q_INVOKABLE bool importVoiceAdapter(const QUrl &url);
  Q_INVOKABLE QString capabilitySummary() const;

signals:
  void currentPageChanged();
  void deviceChanged();
  void computeProfileChanged();
  void notificationChanged();
  void engineRunningChanged();
  void metersChanged();
  void modelsChanged();
  void modelComponentsChanged();
  void jobsChanged();
  void timelineTracksChanged();

private:
  void setNotification(QString message);
  QString componentForStudioJob(const QString &kind) const;
  void updateOfflineJob(const QString &status, double progress,
                        const QString &detail = {});
  bool prepareNativeRvc(QString *error);
  void syncRealtimeParameters() noexcept;
  void tick();

  QString currentPage_ = QStringLiteral("home");
  QString audioBackend_;
  QString computeProfile_ = QStringLiteral("Auto");
  QString notification_ = QStringLiteral("Auralis One is ready");
  BasicXStatus basicX_;
  LocalAudioServices audioServices_;
  AppearanceSettings appearance_;
  ModelComponentCatalog modelComponentCatalog_;
  AuralisNativeTaskRegistry nativeTaskRegistry_;
  AuralisRealtimeSettings realtimeSettings_;
  AuralisComponentProcess realtimeProcess_;
  AuralisComponentProcess offlineProcess_;
  audio::RealtimeAudioEngine audioEngine_;
  std::shared_ptr<RVCNativeRuntime> nativeRvcRuntime_;
  std::unique_ptr<RVCOfflineJob> nativeOfflineJob_;
  std::atomic<float> realtimePitchSemitones_{0.0f};
  std::atomic<float> realtimeFormantSemitones_{0.0f};
  std::atomic<float> realtimeIndexRate_{0.5f};
  std::atomic<float> realtimeRmsMix_{0.5f};
  std::atomic<uint32_t> realtimeCrossfadeMilliseconds_{80u};
  std::atomic<bool> realtimePhaseVocoder_{false};
  std::atomic<bool> realtimeBypass_{false};
  QString defaultInputDeviceId_;
  QString defaultOutputDeviceId_;
  bool engineRunning_ = false;
  double inputLevel_ = 0.08;
  double outputLevel_ = 0.04;
  double realtimeLatencyMilliseconds_ = 0.0;
  qulonglong realtimeXruns_ = 0;
  double jobProgress_ = 0.0;
  int selectedModel_ = 0;
  quint64 meterTick_ = 0;
  QString activeOfflineJobId_;
  QString activeOfflineOutput_;
  QVariantList navigation_;
  QVariantList models_;
  QVariantList modelComponents_;
  QVariantList jobs_;
  QVariantList timelineTracks_;
  QVariantList graphNodes_;
  QVariantList inputDevices_;
  QVariantList outputDevices_;
  QTimer timer_;
};

} // namespace auralis
