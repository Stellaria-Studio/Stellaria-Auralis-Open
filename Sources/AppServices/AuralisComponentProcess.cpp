#include "AuralisComponentProcess.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QRegularExpression>

#include <algorithm>
#include <cmath>

namespace auralis {
namespace {

constexpr int kMinimumLineBytes = 1024;
constexpr int kMaximumLineBytes = 1024 * 1024;
constexpr int kMinimumTimeoutMilliseconds = 50;
constexpr int kMaximumTimeoutMilliseconds = 30 * 1000;
constexpr int kMaximumReadyTimeoutMilliseconds = 5 * 60 * 1000;
constexpr int kMaximumDiagnosticCharacters = 4096;
constexpr int kMaximumStderrBytes = 16 * 1024;

int BoundedTimeout(int value) {
  return std::clamp(value, kMinimumTimeoutMilliseconds,
                    kMaximumTimeoutMilliseconds);
}

int BoundedReadyTimeout(int value) {
  return std::clamp(value, kMinimumTimeoutMilliseconds,
                    kMaximumReadyTimeoutMilliseconds);
}

bool SafeRelativePath(const QString &value) {
  if (value.trimmed().isEmpty() || value.contains(QChar::Null) ||
      QDir::isAbsolutePath(value))
    return false;
  const QString normalized = QDir::fromNativeSeparators(value);
  const QStringList parts = normalized.split(QLatin1Char('/'), Qt::SkipEmptyParts);
  if (parts.isEmpty() || parts.contains(QStringLiteral(".")) ||
      parts.contains(QStringLiteral("..")))
    return false;
  const QString cleaned = QDir::cleanPath(normalized);
  return cleaned != QStringLiteral(".") && cleaned != QStringLiteral("..") &&
         !cleaned.startsWith(QStringLiteral("../")) &&
         !cleaned.startsWith(QLatin1Char('/')) &&
         !cleaned.contains(QLatin1Char(':'));
}

bool SafeIdentifier(const QString &value) {
  static const QRegularExpression expression(
      QStringLiteral("^[A-Za-z0-9][A-Za-z0-9._-]{0,127}$"));
  return expression.match(value).hasMatch();
}

bool ModeAllowed(const QString &componentId, const QString &mode) {
  if (componentId == QStringLiteral("rvc"))
    return mode == QStringLiteral("realtime-rvc") ||
           mode == QStringLiteral("offline-rvc");
  if (componentId == QStringLiteral("tts"))
    return mode == QStringLiteral("tts");
  if (componentId == QStringLiteral("svc"))
    return mode == QStringLiteral("svc");
  if (componentId == QStringLiteral("midi-singing"))
    return mode == QStringLiteral("midi-singing");
  return false;
}

bool CompleteModeContract(const QString &componentId,
                          const QStringList &declaredModes) {
  QStringList required;
  if (componentId == QStringLiteral("rvc"))
    required = {QStringLiteral("realtime-rvc"), QStringLiteral("offline-rvc")};
  else if (componentId == QStringLiteral("tts"))
    required = {QStringLiteral("tts")};
  else if (componentId == QStringLiteral("svc"))
    required = {QStringLiteral("svc")};
  else if (componentId == QStringLiteral("midi-singing"))
    required = {QStringLiteral("midi-singing")};
  else
    return false;
  if (declaredModes.size() != required.size()) return false;
  for (const QString &mode : declaredModes) {
    if (!required.contains(mode) || declaredModes.count(mode) != 1) return false;
  }
  return true;
}

bool RegularContainedFile(const QString &root, const QString &relative,
                          QString *canonicalFile) {
  if (!SafeRelativePath(relative)) return false;
  const QFileInfo rootInfo(root);
  if (!rootInfo.isAbsolute() || !rootInfo.isDir() || rootInfo.isSymLink())
    return false;
  const QString canonicalRoot = rootInfo.canonicalFilePath();
  if (canonicalRoot.isEmpty()) return false;

  QDir cursor(canonicalRoot);
  const QStringList parts = QDir::fromNativeSeparators(relative).split(
      QLatin1Char('/'), Qt::SkipEmptyParts);
  for (int index = 0; index + 1 < parts.size(); ++index) {
    const QFileInfo directory(cursor.filePath(parts[index]));
    if (!directory.isDir() || directory.isSymLink() || !cursor.cd(parts[index]))
      return false;
  }

  const QFileInfo file(QDir(canonicalRoot).filePath(relative));
  if (!file.isAbsolute() || !file.isFile() || file.isSymLink() || file.size() <= 0)
    return false;
  const QString canonical = file.canonicalFilePath();
  if (canonical.isEmpty()) return false;
  const QString within = QDir(canonicalRoot).relativeFilePath(canonical);
  if (!SafeRelativePath(within)) return false;
  if (canonicalFile) *canonicalFile = canonical;
  return true;
}

QString ProcessErrorText(QProcess::ProcessError error) {
  switch (error) {
    case QProcess::FailedToStart:
      return QStringLiteral("BasicX 组件进程无法启动");
    case QProcess::Crashed:
      return QStringLiteral("BasicX 组件进程异常退出");
    case QProcess::Timedout:
      return QStringLiteral("BasicX 组件进程操作超时");
    case QProcess::WriteError:
      return QStringLiteral("无法向 BasicX 组件进程写入协议消息");
    case QProcess::ReadError:
      return QStringLiteral("无法读取 BasicX 组件进程协议消息");
    case QProcess::UnknownError:
      return QStringLiteral("BasicX 组件进程发生未知错误");
  }
  return QStringLiteral("BasicX 组件进程错误");
}

} // namespace

AuralisComponentProcess::AuralisComponentProcess(QObject *parent)
    : QObject(parent) {
  readyTimer_.setSingleShot(true);
  stopTimer_.setSingleShot(true);
  connect(&process_, &QProcess::started, this,
          &AuralisComponentProcess::OnStarted);
  connect(&process_, &QProcess::readyReadStandardOutput, this,
          &AuralisComponentProcess::OnStdout);
  connect(&process_, &QProcess::readyReadStandardError, this,
          &AuralisComponentProcess::OnStderr);
  connect(&process_, qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
          this, &AuralisComponentProcess::OnFinished);
  connect(&process_, &QProcess::errorOccurred, this,
          &AuralisComponentProcess::OnProcessError);
  connect(&readyTimer_, &QTimer::timeout, this,
          &AuralisComponentProcess::OnReadyTimeout);
  connect(&stopTimer_, &QTimer::timeout, this,
          &AuralisComponentProcess::OnStopTimeout);
}

AuralisComponentProcess::~AuralisComponentProcess() {
  readyTimer_.stop();
  stopTimer_.stop();
  if (process_.state() == QProcess::NotRunning) return;
  const QJsonObject stop{{"protocol", QString::fromLatin1(kProtocol)},
                         {"sessionId", launch_.sessionId},
                         {"type", "command"},
                         {"command", "stop"}};
  WriteJsonLine(stop);
  process_.closeWriteChannel();
  if (!process_.waitForFinished(BoundedTimeout(launch_.stopGraceMilliseconds))) {
    process_.terminate();
    if (!process_.waitForFinished(
            BoundedTimeout(launch_.terminateGraceMilliseconds))) {
      process_.kill();
      process_.waitForFinished(BoundedTimeout(launch_.killWaitMilliseconds));
    }
  }
}

bool AuralisComponentProcess::isActive() const {
  return state_ == State::Starting || state_ == State::AwaitingReady ||
         state_ == State::Ready || state_ == State::Running ||
         state_ == State::Stopping;
}

bool AuralisComponentProcess::ValidateLaunch(
    const ComponentProcessLaunch &launch, QString *canonicalEntrypoint,
    QString *canonicalComponentDirectory, QString *error) const {
  auto reject = [&](const QString &message) {
    if (error) *error = message;
    return false;
  };
  if (!SafeIdentifier(launch.componentId) ||
      !ModeAllowed(launch.componentId, launch.mode))
    return reject(QStringLiteral("组件 ID 或执行模式不受支持"));
  if (launch.executionProtocol != QString::fromLatin1(kProtocol) ||
      !CompleteModeContract(launch.componentId, launch.executionModes) ||
      !launch.executionModes.contains(launch.mode))
    return reject(QStringLiteral("组件未提供完整且匹配的静态 BasicX 执行契约"));
  if (!SafeIdentifier(launch.sessionId))
    return reject(QStringLiteral("会话 ID 格式无效"));

  const QFileInfo componentInfo(launch.componentDirectory);
  if (!componentInfo.isAbsolute() || !componentInfo.isDir() ||
      componentInfo.isSymLink())
    return reject(QStringLiteral("组件目录必须是非符号链接的绝对目录"));
  const QString root = componentInfo.canonicalFilePath();
  if (root.isEmpty()) return reject(QStringLiteral("无法解析组件目录"));

  const QFileInfo entryInfo(launch.entrypoint);
  if (!entryInfo.isAbsolute())
    return reject(QStringLiteral("组件入口必须是绝对路径"));
  const QString relativeEntrypoint = QDir(root).relativeFilePath(
      QDir::cleanPath(entryInfo.absoluteFilePath()));
  QString entrypoint;
  if (!RegularContainedFile(root, relativeEntrypoint, &entrypoint))
    return reject(QStringLiteral("组件入口缺失、越界、为空或经过符号链接"));

  QString weights;
  if (!RegularContainedFile(root, launch.weightsManifest, &weights))
    return reject(QStringLiteral("权重清单缺失、越界、为空或经过符号链接"));

  const int maximumLineBytes =
      std::clamp(launch.maximumLineBytes, kMinimumLineBytes, kMaximumLineBytes);
  QJsonObject hello{{"protocol", QString::fromLatin1(kProtocol)},
                    {"componentId", launch.componentId},
                    {"mode", launch.mode},
                    {"sessionId", launch.sessionId},
                    {"weightsManifest", launch.weightsManifest},
                    {"configuration", launch.configuration},
                    {"type", "hello"}};
  if (QJsonDocument(hello).toJson(QJsonDocument::Compact).size() + 1 >
      maximumLineBytes)
    return reject(QStringLiteral("hello 消息超过会话行长度上限"));

  *canonicalEntrypoint = entrypoint;
  *canonicalComponentDirectory = root;
  return true;
}

bool AuralisComponentProcess::Start(const ComponentProcessLaunch &launch,
                                    QString *error) {
  if (isActive() || process_.state() != QProcess::NotRunning) {
    if (error) *error = QStringLiteral("已有 BasicX 组件会话正在运行");
    return false;
  }
  QString entrypoint;
  QString componentDirectory;
  if (!ValidateLaunch(launch, &entrypoint, &componentDirectory, error))
    return false;

  ResetSession();
  launch_ = launch;
  launch_.maximumLineBytes = std::clamp(
      launch.maximumLineBytes, kMinimumLineBytes, kMaximumLineBytes);
  launch_.readyTimeoutMilliseconds = BoundedReadyTimeout(
      launch.readyTimeoutMilliseconds);
  launch_.stopGraceMilliseconds = BoundedTimeout(
      launch.stopGraceMilliseconds);
  launch_.terminateGraceMilliseconds = BoundedTimeout(
      launch.terminateGraceMilliseconds);
  launch_.killWaitMilliseconds = BoundedTimeout(launch.killWaitMilliseconds);
  canonicalEntrypoint_ = std::move(entrypoint);
  canonicalComponentDirectory_ = std::move(componentDirectory);
  emit sessionChanged();

  process_.setProcessChannelMode(QProcess::SeparateChannels);
  process_.setProgram(canonicalEntrypoint_);
  process_.setArguments({});
  process_.setWorkingDirectory(canonicalComponentDirectory_);
  SetState(State::Starting);
  readyTimer_.start(launch_.readyTimeoutMilliseconds);
  process_.start(QIODevice::ReadWrite);
  return true;
}

void AuralisComponentProcess::Stop() {
  if (process_.state() == QProcess::NotRunning) {
    readyTimer_.stop();
    stopTimer_.stop();
    if (state_ != State::Completed && state_ != State::Failed)
      SetState(State::Stopped);
    return;
  }
  if (state_ == State::Stopping) return;
  readyTimer_.stop();
  const QJsonObject stop{{"protocol", QString::fromLatin1(kProtocol)},
                         {"sessionId", launch_.sessionId},
                         {"type", "command"},
                         {"command", "stop"}};
  if (!WriteJsonLine(stop)) {
    ProtocolFailure(QStringLiteral("无法发送有界 stop 命令"));
    return;
  }
  SetState(State::Stopping);
  stopPhase_ = 0;
  stopTimer_.start(launch_.stopGraceMilliseconds);
}

void AuralisComponentProcess::OnStarted() {
  if (state_ != State::Starting) return;
  const QJsonObject hello{{"protocol", QString::fromLatin1(kProtocol)},
                          {"componentId", launch_.componentId},
                          {"mode", launch_.mode},
                          {"sessionId", launch_.sessionId},
                          {"weightsManifest", launch_.weightsManifest},
                          {"configuration", launch_.configuration},
                          {"type", "hello"}};
  if (!WriteJsonLine(hello)) {
    ProtocolFailure(QStringLiteral("无法发送 BasicX hello 消息"));
    return;
  }
  SetState(State::AwaitingReady);
  readyTimer_.start(launch_.readyTimeoutMilliseconds);
}

void AuralisComponentProcess::OnStdout() {
  ConsumeOutput(process_.readAllStandardOutput());
}

void AuralisComponentProcess::OnStderr() {
  const QByteArray chunk = process_.readAllStandardError();
  const int remaining = kMaximumStderrBytes - stderrBuffer_.size();
  if (remaining > 0) stderrBuffer_.append(chunk.first(remaining));
}

void AuralisComponentProcess::OnFinished(int exitCode,
                                         QProcess::ExitStatus exitStatus) {
  readyTimer_.stop();
  stopTimer_.stop();
  if (!lineBuffer_.isEmpty() && !protocolFailed_) {
    ProtocolFailure(QStringLiteral("组件进程以不完整 JSONL 行结束"));
    return;
  }
  if (state_ == State::Stopping) {
    SetState(State::Stopped);
    return;
  }
  if (protocolFailed_ || state_ == State::Failed || completionReceived_)
    return;
  QString detail = QStringLiteral("组件进程在 completed 前退出（code=%1）")
                       .arg(exitCode);
  if (exitStatus == QProcess::CrashExit)
    detail += QStringLiteral(" · crash");
  if (!stderrBuffer_.isEmpty()) {
    detail += QStringLiteral(" · stderr: ") +
              QString::fromUtf8(stderrBuffer_).left(kMaximumDiagnosticCharacters);
  }
  ProtocolFailure(std::move(detail));
}

void AuralisComponentProcess::OnProcessError(QProcess::ProcessError error) {
  if (state_ == State::Stopping && error == QProcess::Crashed) return;
  if (completionReceived_ && error == QProcess::Crashed) return;
  ProtocolFailure(ProcessErrorText(error) + QStringLiteral(": ") +
                  process_.errorString());
}

void AuralisComponentProcess::OnReadyTimeout() {
  if (state_ == State::Starting || state_ == State::AwaitingReady)
    ProtocolFailure(QStringLiteral("BasicX 组件 ready 握手超时"));
}

void AuralisComponentProcess::OnStopTimeout() {
  if (state_ != State::Stopping) return;
  if (process_.state() == QProcess::NotRunning) {
    SetState(State::Stopped);
    return;
  }
  if (stopPhase_ == 0) {
    ++stopPhase_;
    process_.terminate();
    stopTimer_.start(launch_.terminateGraceMilliseconds);
    return;
  }
  if (stopPhase_ == 1) {
    ++stopPhase_;
    process_.kill();
    stopTimer_.start(launch_.killWaitMilliseconds);
    return;
  }
  ProtocolFailure(QStringLiteral("BasicX 组件进程在 kill 后仍未退出"));
}

void AuralisComponentProcess::ConsumeOutput(QByteArray chunk) {
  while (!chunk.isEmpty() && !protocolFailed_) {
    if (completionReceived_) {
      ProtocolFailure(QStringLiteral("BasicX 组件在 completed 后继续输出"));
      return;
    }
    const qsizetype newline = chunk.indexOf('\n');
    if (newline < 0) {
      if (lineBuffer_.size() + chunk.size() > launch_.maximumLineBytes) {
        ProtocolFailure(QStringLiteral("BasicX JSONL 行超过长度上限"));
        return;
      }
      lineBuffer_.append(chunk);
      return;
    }
    if (lineBuffer_.size() + newline > launch_.maximumLineBytes) {
      ProtocolFailure(QStringLiteral("BasicX JSONL 行超过长度上限"));
      return;
    }
    lineBuffer_.append(chunk.constData(), newline);
    chunk.remove(0, newline + 1);
    if (lineBuffer_.endsWith('\r')) lineBuffer_.chop(1);
    const QByteArray line = std::move(lineBuffer_);
    lineBuffer_.clear();
    ConsumeLine(line);
  }
}

void AuralisComponentProcess::ConsumeLine(const QByteArray &line) {
  if (line.isEmpty()) {
    ProtocolFailure(QStringLiteral("BasicX 组件发送了空 JSONL 行"));
    return;
  }
  QJsonParseError parseError;
  const QJsonDocument document = QJsonDocument::fromJson(line, &parseError);
  if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
    ProtocolFailure(QStringLiteral("BasicX 组件发送了非法 JSON 消息"));
    return;
  }
  const QJsonObject message = document.object();
  if (message.value(QStringLiteral("protocol")).toString() !=
          QString::fromLatin1(kProtocol) ||
      message.value(QStringLiteral("sessionId")).toString() != launch_.sessionId ||
      message.value(QStringLiteral("componentId")).toString() !=
          launch_.componentId ||
      message.value(QStringLiteral("mode")).toString() != launch_.mode) {
    ProtocolFailure(QStringLiteral("BasicX 消息协议、会话、组件或模式不匹配"));
    return;
  }
  const QJsonValue typeValue = message.value(QStringLiteral("type"));
  if (!typeValue.isString()) {
    ProtocolFailure(QStringLiteral("BasicX 消息缺少字符串 type"));
    return;
  }
  const QString type = typeValue.toString();
  if (type == QStringLiteral("ready")) {
    if (state_ != State::AwaitingReady || readyReceived_) {
      ProtocolFailure(QStringLiteral("BasicX ready 消息顺序无效"));
      return;
    }
    readyTimer_.stop();
    readyReceived_ = true;
    SetState(State::Ready);
    emit ready();
    return;
  }
  if (type == QStringLiteral("progress")) {
    if (!readyReceived_ || completionReceived_ ||
        (state_ != State::Ready && state_ != State::Running)) {
      ProtocolFailure(QStringLiteral("BasicX progress 消息顺序无效"));
      return;
    }
    const QJsonValue progressValue = message.value(QStringLiteral("progress"));
    const double progress = progressValue.toDouble(-1.0);
    if (!progressValue.isDouble() || !std::isfinite(progress) || progress < 0.0 ||
        progress > 1.0 || progress + 1e-12 < progress_) {
      ProtocolFailure(QStringLiteral("BasicX progress 值无效或发生回退"));
      return;
    }
    SetProgress(progress);
    SetState(State::Running);
    const QJsonValue diagnostic = message.value(QStringLiteral("diagnostic"));
    if (diagnostic.isString()) SetDiagnostic(diagnostic.toString());
    return;
  }
  if (type == QStringLiteral("meters")) {
    if (!readyReceived_ || completionReceived_ ||
        (state_ != State::Ready && state_ != State::Running)) {
      ProtocolFailure(QStringLiteral("BasicX meters 消息顺序无效"));
      return;
    }
    const QJsonValue inputValue =
        message.value(QStringLiteral("inputLevelDb"));
    const QJsonValue outputValue =
        message.value(QStringLiteral("outputLevelDb"));
    const QJsonValue latencyValue =
        message.value(QStringLiteral("latencyMilliseconds"));
    const QJsonValue xrunsValue = message.value(QStringLiteral("xruns"));
    const double input = inputValue.toDouble(-1000.0);
    const double output = outputValue.toDouble(-1000.0);
    const double latency = latencyValue.toDouble(-1.0);
    const double xruns = xrunsValue.toDouble(-1.0);
    if (!inputValue.isDouble() || !outputValue.isDouble() ||
        !latencyValue.isDouble() || !xrunsValue.isDouble() ||
        !std::isfinite(input) || !std::isfinite(output) ||
        !std::isfinite(latency) || !std::isfinite(xruns) ||
        input < -160.0 || input > 24.0 || output < -160.0 ||
        output > 24.0 || latency < 0.0 || latency > 10000.0 || xruns < 0.0 ||
        xruns > 9007199254740991.0 || std::floor(xruns) != xruns) {
      ProtocolFailure(QStringLiteral("BasicX meters 数值无效"));
      return;
    }
    if (state_ == State::Ready) SetState(State::Running);
    emit meters(input, output, latency, static_cast<quint64>(xruns));
    return;
  }
  if (type == QStringLiteral("completed")) {
    if (!readyReceived_ || completionReceived_ ||
        (state_ != State::Ready && state_ != State::Running)) {
      ProtocolFailure(QStringLiteral("BasicX completed 消息顺序无效"));
      return;
    }
    const QJsonValue resultValue = message.value(QStringLiteral("result"));
    if (!resultValue.isUndefined() && !resultValue.isObject()) {
      ProtocolFailure(QStringLiteral("BasicX completed.result 必须是对象"));
      return;
    }
    completionReceived_ = true;
    SetProgress(1.0);
    SetState(State::Completed);
    process_.closeWriteChannel();
    emit completed(resultValue.toObject());
    return;
  }
  if (type == QStringLiteral("error")) {
    const QJsonValue diagnostic = message.value(QStringLiteral("diagnostic"));
    if (!diagnostic.isString() || diagnostic.toString().trimmed().isEmpty()) {
      ProtocolFailure(QStringLiteral("BasicX error 消息缺少诊断"));
      return;
    }
    ProtocolFailure(diagnostic.toString());
    return;
  }
  ProtocolFailure(QStringLiteral("BasicX 消息 type 不受支持"));
}

void AuralisComponentProcess::ProtocolFailure(QString diagnostic) {
  if (protocolFailed_) return;
  protocolFailed_ = true;
  readyTimer_.stop();
  stopTimer_.stop();
  SetDiagnostic(diagnostic.left(kMaximumDiagnosticCharacters));
  SetState(State::Failed);
  emit failed(diagnostic_);
  if (process_.state() != QProcess::NotRunning) process_.kill();
}

void AuralisComponentProcess::SetState(State state) {
  if (state_ == state) return;
  state_ = state;
  emit stateChanged();
}

void AuralisComponentProcess::SetProgress(double progress) {
  if (std::fabs(progress_ - progress) <= 1e-12) return;
  progress_ = progress;
  emit progressChanged();
}

void AuralisComponentProcess::SetDiagnostic(QString diagnostic) {
  diagnostic = diagnostic.left(kMaximumDiagnosticCharacters);
  if (diagnostic_ == diagnostic) return;
  diagnostic_ = std::move(diagnostic);
  emit diagnosticChanged();
}

void AuralisComponentProcess::ResetSession() {
  readyTimer_.stop();
  stopTimer_.stop();
  lineBuffer_.clear();
  stderrBuffer_.clear();
  launch_ = {};
  canonicalEntrypoint_.clear();
  canonicalComponentDirectory_.clear();
  readyReceived_ = false;
  completionReceived_ = false;
  protocolFailed_ = false;
  stopPhase_ = 0;
  SetProgress(0.0);
  SetDiagnostic({});
  SetState(State::Idle);
}

bool AuralisComponentProcess::WriteJsonLine(const QJsonObject &object) {
  QByteArray line = QJsonDocument(object).toJson(QJsonDocument::Compact);
  line.append('\n');
  if (line.size() > launch_.maximumLineBytes ||
      process_.state() == QProcess::NotRunning)
    return false;
  return process_.write(line) == line.size();
}

} // namespace auralis
