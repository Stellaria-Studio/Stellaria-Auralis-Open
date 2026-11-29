#pragma once

#include <QJsonObject>
#include <QObject>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QTimer>

namespace auralis {

struct ComponentProcessLaunch {
  QString componentId;
  QString mode;
  QString sessionId;
  QString entrypoint;
  QString componentDirectory;
  QString weightsManifest;
  QString executionProtocol;
  QStringList executionModes;
  QJsonObject configuration;
  int maximumLineBytes = 64 * 1024;
  int readyTimeoutMilliseconds = 5000;
  int stopGraceMilliseconds = 500;
  int terminateGraceMilliseconds = 500;
  int killWaitMilliseconds = 500;
};

// Strict host for com.stellaria.auralis.basicx-process.v1 JSONL components.
// It never invokes a shell. Static component admission remains the catalog's
// responsibility; this class independently rechecks the paths it executes.
class AuralisComponentProcess final : public QObject {
  Q_OBJECT
  Q_PROPERTY(State state READ state NOTIFY stateChanged)
  Q_PROPERTY(double progress READ progress NOTIFY progressChanged)
  Q_PROPERTY(QString diagnostic READ diagnostic NOTIFY diagnosticChanged)
  Q_PROPERTY(QString sessionId READ sessionId NOTIFY sessionChanged)
  Q_PROPERTY(QString componentId READ componentId NOTIFY sessionChanged)
  Q_PROPERTY(QString mode READ mode NOTIFY sessionChanged)

public:
  enum class State {
    Idle,
    Starting,
    AwaitingReady,
    Ready,
    Running,
    Stopping,
    Stopped,
    Completed,
    Failed,
  };
  Q_ENUM(State)

  static constexpr const char *kProtocol =
      "com.stellaria.auralis.basicx-process.v1";

  explicit AuralisComponentProcess(QObject *parent = nullptr);
  ~AuralisComponentProcess() override;

  State state() const { return state_; }
  double progress() const { return progress_; }
  QString diagnostic() const { return diagnostic_; }
  QString sessionId() const { return launch_.sessionId; }
  QString componentId() const { return launch_.componentId; }
  QString mode() const { return launch_.mode; }
  bool isActive() const;

  bool Start(const ComponentProcessLaunch &launch, QString *error = nullptr);
  Q_INVOKABLE void Stop();

signals:
  void stateChanged();
  void progressChanged();
  void diagnosticChanged();
  void sessionChanged();
  void ready();
  // Realtime providers publish measured levels in dBFS.  Latency is the
  // worker's measured end-to-end block latency, not a configured estimate.
  void meters(double inputLevelDb, double outputLevelDb,
              double latencyMilliseconds, quint64 xruns);
  void completed(const QJsonObject &result);
  void failed(const QString &diagnostic);

private:
  bool ValidateLaunch(const ComponentProcessLaunch &launch,
                      QString *canonicalEntrypoint,
                      QString *canonicalComponentDirectory,
                      QString *error) const;
  void OnStarted();
  void OnStdout();
  void OnStderr();
  void OnFinished(int exitCode, QProcess::ExitStatus exitStatus);
  void OnProcessError(QProcess::ProcessError error);
  void OnReadyTimeout();
  void OnStopTimeout();
  void ConsumeOutput(QByteArray chunk);
  void ConsumeLine(const QByteArray &line);
  void ProtocolFailure(QString diagnostic);
  void SetState(State state);
  void SetProgress(double progress);
  void SetDiagnostic(QString diagnostic);
  void ResetSession();
  bool WriteJsonLine(const QJsonObject &object);

  QProcess process_;
  QTimer readyTimer_;
  QTimer stopTimer_;
  ComponentProcessLaunch launch_;
  QByteArray lineBuffer_;
  QByteArray stderrBuffer_;
  QString canonicalEntrypoint_;
  QString canonicalComponentDirectory_;
  QString diagnostic_;
  State state_ = State::Idle;
  double progress_ = 0.0;
  int stopPhase_ = 0;
  bool readyReceived_ = false;
  bool completionReceived_ = false;
  bool protocolFailed_ = false;
};

} // namespace auralis
