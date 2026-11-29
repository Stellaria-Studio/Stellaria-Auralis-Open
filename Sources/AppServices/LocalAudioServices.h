#pragma once

#include <QObject>
#include <QProcess>
#include <QTemporaryDir>
#include <QJsonObject>
#include <QVariantList>
#include <QTimer>
#include <QUrl>
#include <memory>
#include <functional>
#include <deque>

class QMediaPlayer;
class QAudioOutput;
class QAudioDecoder;
namespace auralis {
struct LocalAudioFileTimeouts {
  int verificationMs = 30000;
  int exportMs = 120000;
};
class LocalAudioServices final : public QObject {
  Q_OBJECT
  Q_PROPERTY(QVariantList services READ services NOTIFY changed)
  Q_PROPERTY(bool running READ running NOTIFY changed)
  Q_PROPERTY(QString status READ status NOTIFY changed)
  Q_PROPERTY(double progress READ progress NOTIFY changed)
  Q_PROPERTY(QString taskState READ taskState NOTIFY changed)
  Q_PROPERTY(QVariantList outputs READ outputs NOTIFY changed)
  Q_PROPERTY(QString activeService READ activeService NOTIFY changed)
  Q_PROPERTY(QString blockingReason READ blockingReason NOTIFY changed)
  Q_PROPERTY(QVariantMap activeRequest READ activeRequest NOTIFY changed)
  Q_PROPERTY(QVariantMap submissionError READ submissionError NOTIFY changed)
  Q_PROPERTY(QVariantList voiceModels READ voiceModels NOTIFY changed)
  Q_PROPERTY(int selectedVoiceIndex READ selectedVoiceIndex WRITE setSelectedVoiceIndex NOTIFY changed)
  Q_PROPERTY(QString selectedVoicePath READ selectedVoicePath NOTIFY changed)
  Q_PROPERTY(bool previewPlaying READ previewPlaying NOTIFY previewChanged)
  Q_PROPERTY(bool previewPreparing READ previewPreparing NOTIFY previewChanged)
  Q_PROPERTY(bool previewingInput READ previewingInput NOTIFY previewChanged)
  Q_PROPERTY(int previewIndex READ previewIndex NOTIFY previewChanged)
  Q_PROPERTY(qint64 previewPosition READ previewPosition NOTIFY previewChanged)
  Q_PROPERTY(qint64 previewDuration READ previewDuration NOTIFY previewChanged)
  Q_PROPERTY(QString previewStatus READ previewStatus NOTIFY previewChanged)
  Q_PROPERTY(bool exporting READ exporting NOTIFY exportChanged)
  Q_PROPERTY(QString exportStatus READ exportStatus NOTIFY exportChanged)
  Q_PROPERTY(QVariantList resultHistory READ resultHistory NOTIFY changed)
  Q_PROPERTY(QString historyStatus READ historyStatus NOTIFY changed)
  Q_PROPERTY(bool restoring READ restoring NOTIFY changed)
  Q_PROPERTY(QString activeResultId READ activeResultId NOTIFY changed)
public:
  explicit LocalAudioServices(QObject* parent = nullptr,
                              LocalAudioFileTimeouts timeouts = {});
  ~LocalAudioServices() override;
  QVariantList services() const { return services_; }
  bool running() const { return running_; }
  QString status() const { return status_; }
  double progress() const { return progress_; }
  QString taskState() const { return taskState_; }
  QVariantList outputs() const { return outputs_; }
  QString activeService() const { return activeService_; }
  QString blockingReason() const;
  void setActivityGuard(std::function<QString()> guard);
  void notifyActivityChanged();
  bool prepareOutputInput(int index, const QString& targetService, QString* error = nullptr);
  QVariantMap activeRequest() const { return activeRequest_; }
  QVariantMap submissionError() const { return submissionError_; }
  QVariantList voiceModels() const { return voiceModels_; }
  int selectedVoiceIndex() const { return selectedVoiceIndex_; }
  QString selectedVoicePath() const;
  bool previewPlaying() const;
  bool previewPreparing() const { return previewPreparing_; }
  bool previewingInput() const { return previewIndex_==-2; }
  int previewIndex() const { return previewIndex_; }
  qint64 previewPosition() const;
  qint64 previewDuration() const;
  QString previewStatus() const { return previewStatus_; }
  bool exporting() const { return fileOperation_ == FileOperation::Export; }
  QString exportStatus() const { return exportStatus_; }
  QVariantList resultHistory() const { return resultHistory_; }
  QString historyStatus() const { return historyStatus_; }
  bool restoring() const { return fileOperation_ == FileOperation::Restore; }
  QString activeResultId() const { return activeResultId_; }
  void setSelectedVoiceIndex(int index);
  Q_INVOKABLE bool addVoiceModel(const QString& path);
  Q_INVOKABLE QVariantList filteredVoices(const QString& query, const QString& category) const;
  Q_INVOKABLE QString fileName(const QString& path) const;
  Q_INVOKABLE QUrl inputPreviewUrl(const QString& path) const;
  Q_INVOKABLE QString defaultOutputDirectory() const;
  Q_INVOKABLE void openDirectory(const QString& path);
  Q_INVOKABLE QVariantMap draft(const QString& service) const;
  Q_INVOKABLE void saveDraft(const QString& service, const QString& input,
                            const QString& outputDirectory, const QVariantMap& parameters);
  Q_INVOKABLE void refresh();
  Q_INVOKABLE bool available(const QString& service) const;
  Q_INVOKABLE bool submit(const QString& service, const QString& input,
                         const QString& outputDirectory, const QVariantMap& parameters);
  Q_INVOKABLE void cancel();
  Q_INVOKABLE void openOutput(int index);
  Q_INVOKABLE void openOutputFolder();
  Q_INVOKABLE void togglePreview(int index);
  Q_INVOKABLE void toggleInputPreview(const QString& path);
  Q_INVOKABLE void stopPreview();
  Q_INVOKABLE void seekPreview(qint64 position);
  Q_INVOKABLE bool exportOutput(int index, const QString& destination);
  Q_INVOKABLE QUrl exportSuggestion(int index) const;
  Q_INVOKABLE bool restoreResult(const QString& id);
signals:
  void inputPrepared(const QString& service);
  void changed();
  void previewChanged();
  void exportChanged();
private:
  friend struct LocalAudioPreviewTestAccess;
  void ensurePreviewPlayer();
  void requestPreview(const QUrl& source,int index);
  void probePreview(quint64 generation,const QString& key,const QUrl& source,
                    std::shared_ptr<QTemporaryDir> directory = {});
  void convertPreview(quint64 generation,const QString& key);
  void finishPreview(quint64 generation,const QString& key,QUrl source,
                     std::shared_ptr<QTemporaryDir> directory);
  void failPreview(quint64 generation,const QString& reason);
  enum class FileOperation { None, Verify, Export, Restore };
  void loadResultHistory();
  bool rememberResult();
  void consumeOutput();
  bool startFileOperation(FileOperation operation, const QJsonObject& request);
  void finishFileOperation(bool success, const QJsonObject& result,
                           const QString& error, bool cancelled = false);
  QJsonObject config_;
  QProcess* process_;
  QProcess* fileProcess_ = nullptr;
  std::unique_ptr<QTemporaryDir> temporary_;
  std::unique_ptr<QTemporaryDir> fileTemporary_;
  QTimer fileDeadline_;
  LocalAudioFileTimeouts fileTimeouts_;
  FileOperation fileOperation_ = FileOperation::None;
  QByteArray fileResponse_;
  QByteArray buffer_;
  QVariantList services_, outputs_, pendingOutputs_;
  QVariantList voiceModels_;
  int selectedVoiceIndex_ = 0;
  bool running_ = false, cancelled_ = false, failureSeen_ = false;
  bool cancellationExitUnconfirmed_ = false;
  double progress_ = 0;
  QString status_ = QStringLiteral("选择素材开始音频任务");
  QString outputDirectory_;
  QString activeService_;
  QVariantMap activeRequest_;
  QVariantMap submissionError_;
  QVariantList resultHistory_;
  QVariantMap restoringResult_;
  QString activeResultId_, historyStatus_;
  bool historyReadable_ = true;
  QString taskState_ = QStringLiteral("idle");
  std::unique_ptr<QMediaPlayer> player_;
  std::unique_ptr<QAudioOutput> previewAudio_;
  QAudioDecoder* previewDecoder_ = nullptr;
  QProcess* previewProcess_ = nullptr;
  QTimer previewDeadline_;
  quint64 previewGeneration_ = 0;
  bool previewPreparing_ = false;
  QUrl previewSource_;
  QString previewKey_, previewDeviceKey_;
  struct PreviewCacheEntry {
    QString key;
    QUrl source;
    std::shared_ptr<QTemporaryDir> directory;
  };
  std::deque<PreviewCacheEntry> previewCache_;
  int previewIndex_ = -1;
  QString previewStatus_, exportStatus_;
  quint64 submission_ = 0;
  std::function<QString()> activityGuard_;
};
}
