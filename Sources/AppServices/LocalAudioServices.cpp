#include "LocalAudioServices.h"
#include "SafeRVCImporter.h"
#include <QAudioOutput>
#include <QAudioDecoder>
#include <QAudioDevice>
#include <QMediaDevices>
#include <QCryptographicHash>
#include <QMediaPlayer>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <QSettings>
#include <QSet>
#include <QTimer>
#include <QUrl>
#include <QStandardPaths>
#include <QProcessEnvironment>
#include <QDateTime>
#include <QLockFile>
#include <QUuid>
#include <cmath>
#include <filesystem>
#include <algorithm>

namespace auralis {
namespace {
constexpr auto HistoryKey = "audio-services/result-history-v1";
constexpr int HistoryLimit = 32;
constexpr int HistoryBytes = 256 * 1024;
QString PreviewDeviceKey(const QAudioDevice& device) {
  const auto format=device.preferredFormat();
  return QString::fromLatin1(device.id().toHex())+QStringLiteral("/%1/%2/%3/%4")
      .arg(format.sampleRate()).arg(format.channelCount()).arg(int(format.sampleFormat()))
      .arg(quint32(device.channelConfiguration()));
}
bool ReadHistory(const QByteArray& bytes, QVariantList* entries) {
  entries->clear();
  if (bytes.isEmpty()) return true;
  if (bytes.size()>HistoryBytes) return false;
  QJsonParseError error;
  const auto document=QJsonDocument::fromJson(bytes,&error);
  const auto object=document.object();
  if (error.error!=QJsonParseError::NoError || object.value("schema")!="auralis.result-history.v1" ||
      !object.value("entries").isArray() || object.value("entries").toArray().size()>HistoryLimit) return false;
  QSet<QString> ids;
  QVariantList validated;
  for (const auto& value:object.value("entries").toArray()) {
    const auto entry=value.toObject(); const auto id=entry.value("id").toString();
    const auto request=entry.value("request").toObject();
    if (QUuid(id).isNull() || ids.contains(id) ||
        !QStringList{"separate","separate-roformer","offline-rvc","tts","audio-to-midi"}.contains(entry.value("service").toString()) ||
        !QDir::isAbsolutePath(entry.value("directory").toString()) ||
        !QDateTime::fromString(entry.value("completedAt").toString(),Qt::ISODateWithMs).isValid() ||
        !request.value("input").isString() || !request.value("parameters").isObject() ||
        !request.value("outputDirectory").isString() || !entry.value("outputs").isArray()) return false;
    const auto outputs=entry.value("outputs").toArray();
    if (outputs.isEmpty() || outputs.size()>128) return false;
    QSet<QString> paths;
    for (const auto& item:outputs) {
      const auto output=item.toObject(); const auto path=output.value("path").toString();
      const auto hash=output.value("sha256").toString(); const auto size=output.value("size").toDouble();
      if (!QDir::isAbsolutePath(path) || paths.contains(path) ||
          output.value("name").toString()!=QFileInfo(path).fileName() ||
          !output.value("size").isDouble() || size<=0 || size>9007199254740991. || size!=std::floor(size) ||
          hash.size()!=64 || std::any_of(hash.cbegin(),hash.cend(),[](QChar c) {
            return !QStringLiteral("0123456789abcdef").contains(c);
          })) return false;
      paths.insert(path);
    }
    ids.insert(id); validated.push_back(entry.toVariantMap());
  }
  *entries=validated;
  return true;
}
QByteArray HistoryData(const QVariantList& entries) {
  return QJsonDocument(QJsonObject{{"schema","auralis.result-history.v1"},
      {"entries",QJsonArray::fromVariantList(entries)}}).toJson(QJsonDocument::Compact);
}
bool SettingsHistory(QSettings& settings, QVariantList* entries) {
  entries->clear();
  const auto bytes=settings.value(HistoryKey).toByteArray();
  // A present value of the wrong QVariant type must not look like an absent
  // index and be silently overwritten with a new history.
  if (settings.contains(HistoryKey) && bytes.isEmpty()) return false;
  return ReadHistory(bytes,entries);
}
QString LocalPath(const QString& value) {
  const QUrl url(value);
  return url.isLocalFile() ? url.toLocalFile() : value;
}
bool FileReady(const QString& path) {
  const QFileInfo info(path);
  return info.isAbsolute() && info.isFile() && !info.isSymLink() && info.size()>0;
}
bool InterpreterReady(const QString& path) {
  const QFileInfo info(path);
  return info.isAbsolute() && info.isFile() && info.isExecutable();
}
QProcessEnvironment AudioProcessEnvironment() {
  auto environment = QProcessEnvironment::systemEnvironment();
  environment.insert(QStringLiteral("PYTHONUTF8"), QStringLiteral("1"));
  environment.insert(QStringLiteral("PYTHONIOENCODING"), QStringLiteral("utf-8"));
  return environment;
}
std::filesystem::path NativePath(const QString& path) {
#ifdef Q_OS_WIN
  return std::filesystem::path(path.toStdWString());
#else
  const auto bytes=path.toUtf8();
  return std::filesystem::u8path(bytes.constBegin(),bytes.constEnd());
#endif
}
QVariantMap InspectVoice(const QString& path) {
  const QFileInfo file(path);
  RVCModelInfo info; std::string error;
  SafeRVCImporter importer;
  const bool exists=FileReady(path);
  const bool compatible=exists && importer.Inspect(NativePath(path),&info,&error);
  return {{"name",file.completeBaseName()},{"path",path},{"compatible",compatible},
      {"version",QString::fromStdString(info.version)},
      {"sampleRate",QString::fromStdString(info.sampleRate)},
      {"status",!exists ? QStringLiteral("文件缺失，请重新导入") : compatible ?
          QStringLiteral("结构已验证 · 尚未执行载入") :
          QStringLiteral("模型不兼容：%1").arg(QString::fromStdString(error))},
      {"subtitle",compatible ? QStringLiteral("RVC %1 · %2 Hz").arg(
          QString::fromStdString(info.version),QString::fromStdString(info.sampleRate).replace("k","000")) : QStringLiteral("不可用于转换")}};
}
// Never destroy a running QProcess: its destructor waits. A killed helper
// owns no GUI objects and deletes itself only after the OS reports its exit.
void KillAndReap(QProcess* process) {
  if (!process) return;
  process->setParent(nullptr);
  if (process->state()==QProcess::NotRunning) { process->deleteLater(); return; }
  QObject::connect(process, &QProcess::started, process, &QProcess::kill);
  QObject::connect(process, qOverload<int,QProcess::ExitStatus>(&QProcess::finished),
                   process, &QObject::deleteLater);
  QObject::connect(process, &QProcess::errorOccurred, process, [process](QProcess::ProcessError error) {
    if (error==QProcess::FailedToStart) process->deleteLater();
  });
  process->kill();
}
}
LocalAudioServices::LocalAudioServices(QObject* parent, LocalAudioFileTimeouts timeouts)
    : QObject(parent), process_(new QProcess(this)), fileTimeouts_(timeouts) {
  process_->setProcessChannelMode(QProcess::MergedChannels);
  connect(process_, &QProcess::readyReadStandardOutput, this,
          &LocalAudioServices::consumeOutput);
  connect(process_, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
    if (e == QProcess::FailedToStart) {
      running_ = false;
      taskState_=QStringLiteral("failed"); pendingOutputs_.clear();
      status_ = QStringLiteral("任务客户端无法启动：%1").arg(process_->errorString());
      temporary_.reset();
      emit changed();
    }
  });
  connect(process_, qOverload<int,QProcess::ExitStatus>(&QProcess::finished),
          this, [this](int code, QProcess::ExitStatus exit) {
    consumeOutput();
    if (cancelled_) {
      const bool unconfirmed=cancellationExitUnconfirmed_;
      taskState_=unconfirmed ? QStringLiteral("failed") : QStringLiteral("cancelled");
      outputs_.clear(); progress_=0;
      if (!unconfirmed) status_ = QStringLiteral("任务已取消");
    } else if (code == 0 && exit == QProcess::NormalExit && !failureSeen_ && !pendingOutputs_.isEmpty()) {
      // Disk access can wait on permissions or a disconnected volume. Keep it
      // off the GUI thread, and expose no files until the complete set passes.
      taskState_=QStringLiteral("verifying");
      status_=QStringLiteral("正在核验结果文件…");
      QJsonArray paths;
      for (const auto& row:pendingOutputs_) paths.append(row.toMap().value("path").toString());
      pendingOutputs_.clear(); temporary_.reset();
      startFileOperation(FileOperation::Verify, {{"operation","verify"},
          {"directory",outputDirectory_},{"paths",paths}});
      emit changed(); return;
    } else {
      taskState_=QStringLiteral("failed");
      outputs_.clear(); progress_=0;
      if (!status_.startsWith(QStringLiteral("任务失败")))
        status_=QStringLiteral("任务失败 · 查看输入、服务状态和日志后重试");
    }
    running_=false; pendingOutputs_.clear(); temporary_.reset(); emit changed();
  });
  fileDeadline_.setSingleShot(true);
  previewDeadline_.setSingleShot(true);
  connect(&previewDeadline_,&QTimer::timeout,this,[this] {
    failPreview(previewGeneration_,QStringLiteral("试听准备超时，请检查音频文件后重试"));
  });
  connect(&fileDeadline_,&QTimer::timeout,this,[this] {
    finishFileOperation(false,{},fileOperation_==FileOperation::Export ?
        QStringLiteral("另存超时，请检查磁盘或选择本地保存位置后重试") :
        QStringLiteral("结果文件核验超时，请检查文件访问权限或重新选择保存位置"));
  });
  refresh();
  loadResultHistory();
}
LocalAudioServices::~LocalAudioServices() {
  fileDeadline_.stop();
  stopPreview();
  player_.reset(); previewAudio_.reset();
  if (fileProcess_) { disconnect(fileProcess_,nullptr,this,nullptr); KillAndReap(fileProcess_); }
  disconnect(process_,nullptr,this,nullptr); KillAndReap(process_);
}
bool LocalAudioServices::startFileOperation(FileOperation operation, const QJsonObject& parameters) {
  Q_ASSERT(fileOperation_==FileOperation::None);
  fileOperation_=operation; fileResponse_.clear();
  fileTemporary_=std::make_unique<QTemporaryDir>();
  QJsonObject request=parameters;
  request.insert("schema","auralis.file-operation.v1");
  const auto path=fileTemporary_->filePath("file-operation.json");
  QSaveFile file(path);
  if (!fileTemporary_->isValid() || !file.open(QIODevice::WriteOnly) ||
      file.write(QJsonDocument(request).toJson())<0 || !file.commit()) {
    finishFileOperation(false,{},QStringLiteral("无法准备文件操作，请检查临时磁盘空间")); return false;
  }
  fileProcess_=new QProcess(this);
  fileProcess_->setProcessEnvironment(AudioProcessEnvironment());
  connect(fileProcess_,&QProcess::readyReadStandardOutput,this,[this] {
    fileResponse_+=fileProcess_->readAllStandardOutput();
    if (fileResponse_.size()>65536) finishFileOperation(false,{},QStringLiteral("文件操作返回的数据过多"));
  });
  connect(fileProcess_,&QProcess::errorOccurred,this,[this](QProcess::ProcessError error) {
    if (error==QProcess::FailedToStart)
      finishFileOperation(false,{},QStringLiteral("文件操作客户端无法启动，请检查本机服务安装"));
  });
  connect(fileProcess_,qOverload<int,QProcess::ExitStatus>(&QProcess::finished),this,
      [this](int code,QProcess::ExitStatus exit) {
    fileResponse_+=fileProcess_->readAllStandardOutput();
    const auto result=QJsonDocument::fromJson(fileResponse_).object();
    const bool success=code==0 && exit==QProcess::NormalExit && result.value("ok").toBool();
    finishFileOperation(success,result,result.value("error").toString(
        QStringLiteral("文件操作失败，请检查本机服务版本、文件权限及保存位置")));
  });
  fileDeadline_.start(qMax(1,operation==FileOperation::Export ? fileTimeouts_.exportMs : fileTimeouts_.verificationMs));
  fileProcess_->start(config_.value("python").toString(),
      {config_.value("client").toString(),"--file-operation",path});
  return true;
}
void LocalAudioServices::finishFileOperation(bool success,const QJsonObject& result,
                                            const QString& error,bool cancelled) {
  const auto operation=fileOperation_;
  if (operation==FileOperation::None) return;
  fileDeadline_.stop(); fileOperation_=FileOperation::None;
  if (fileProcess_) {
    disconnect(fileProcess_,nullptr,this,nullptr);
    KillAndReap(fileProcess_); fileProcess_=nullptr;
  }
  fileTemporary_.reset(); fileResponse_.clear();
  if (operation==FileOperation::Export) {
    exportStatus_=cancelled ? QStringLiteral("另存已取消") : success ? QStringLiteral("另存完成") :
        QStringLiteral("另存失败：%1").arg(error);
    emit exportChanged(); return;
  }
  if (operation==FileOperation::Restore) {
    const auto verified=result.value("outputs").toArray().toVariantList();
    if (cancelled || !success || verified.isEmpty() || verified!=restoringResult_.value("outputs").toList()) {
      historyStatus_=cancelled ? QStringLiteral("已取消找回，当前结果保持不变") :
          QStringLiteral("无法找回作品：%1；当前结果保持不变").arg(error);
    } else {
      stopPreview(); previewIndex_=-1; emit previewChanged();
      outputs_=verified; activeRequest_=restoringResult_.value("request").toMap();
      activeService_=restoringResult_.value("service").toString();
      activeResultId_=restoringResult_.value("id").toString();
      outputDirectory_=QFileInfo(outputs_.front().toMap().value("path").toString()).absolutePath();
      taskState_=QStringLiteral("completed"); progress_=1; submissionError_.clear();
      status_=QStringLiteral("已找回作品 · %1 个结果通过检查").arg(outputs_.size());
      exportStatus_.clear(); emit exportChanged(); historyStatus_=status_;
    }
    restoringResult_.clear(); emit changed(); return;
  }
  running_=false; outputs_.clear();
  const auto verified=result.value("outputs").toArray().toVariantList();
  if (cancelled) {
    progress_=0; taskState_=QStringLiteral("cancelled"); status_=QStringLiteral("任务已取消");
  } else if (!success || verified.isEmpty()) {
    progress_=0; taskState_=QStringLiteral("failed"); status_=QStringLiteral("结果文件无法验证：%1").arg(error);
  } else {
    outputs_=verified; taskState_=QStringLiteral("completed"); progress_=1;
    outputDirectory_=QFileInfo(outputs_.front().toMap().value("path").toString()).absolutePath();
    status_=QStringLiteral("处理完成 · %1 个结果已导出").arg(outputs_.size());
    activeResultId_=QUuid::createUuid().toString(QUuid::WithoutBraces);
    if (!rememberResult()) status_ += QStringLiteral(" · ") + historyStatus_;
  }
  emit changed();
}
void LocalAudioServices::refresh() {
  if (running_) return;
  const auto defaultRoot=QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
  const auto path=qEnvironmentVariable("AURALIS_LOCAL_SERVICES_CONFIG",
      defaultRoot+QStringLiteral("/Stellaria Auralis/AudioServices/config.json"));
  config_={}; QFile file(path);
  if (FileReady(path) && file.size()<256*1024 && file.open(QIODevice::ReadOnly))
    config_=QJsonDocument::fromJson(file.readAll()).object();
  const bool host=config_.value("schema").toString()=="auralis.local-audio-services.v1" &&
      InterpreterReady(config_.value("python").toString()) && FileReady(config_.value("client").toString()) &&
      FileReady(config_.value("worker").toString()) && InterpreterReady(config_.value("basicxServer").toString()) &&
      InterpreterReady(config_.value("ffmpeg").toString()) &&
      FileReady(QDir(config_.value("basicxPython").toString()).filePath("basicx_workload/process_client.py"));
  services_.clear();
  const QJsonObject installed=config_.value("services").toObject();
  for (const auto& definition : {qMakePair(QStringLiteral("separate"),QStringLiteral("六轨分离")),
                                 qMakePair(QStringLiteral("separate-roformer"),QStringLiteral("人声与伴奏分离")),
                                 qMakePair(QStringLiteral("audio-to-midi"),QStringLiteral("歌曲转 MIDI")),
                                 qMakePair(QStringLiteral("offline-rvc"),QStringLiteral("离线音色转换")),
                                 qMakePair(QStringLiteral("tts"),QStringLiteral("参考音色语音合成"))}) {
    const QJsonObject entry=installed.value(definition.first).toObject();
    bool ready=host && entry.value("validated").toBool() && InterpreterReady(entry.value("python").toString());
    const QJsonArray files=entry.value("requiredFiles").toArray();
    ready=ready && !files.isEmpty();
    for (const auto& f:files) ready=ready && FileReady(f.toString());
    services_.push_back(QVariantMap{{"id",definition.first},{"name",definition.second},
        {"ready",ready},{"backend",entry.value("backend").toString()},
        {"status",ready?QStringLiteral("已安装并通过本机功能测试"):QStringLiteral("服务尚未安装或验证")}});
  }
  voiceModels_.clear();
  QSettings settings;
  QStringList models=settings.value("voice-library/models").toStringList();
  const auto defaultModel=installed.value("offline-rvc").toObject().value("model").toString();
  if (FileReady(defaultModel)) models.prepend(defaultModel);
  QSet<QString> seen;
  for (const auto& path:models) {
    QFileInfo info(path);
    const auto identity=info.exists()?info.canonicalFilePath():info.absoluteFilePath();
    if (seen.contains(identity)) continue;
    seen.insert(identity);
    QString cover;
    for (const auto& name:{info.completeBaseName()+".png",info.completeBaseName()+".jpg",QString("cover.png"),QString("cover.jpg")}) {
      const auto candidate=info.dir().filePath(name);
      if (FileReady(candidate)) {cover=QUrl::fromLocalFile(candidate).toString();break;}
    }
    const bool bundled=path==defaultModel && path.contains("saisho-rvc");
    auto row=InspectVoice(path);
    if (bundled) row["name"]=QStringLiteral("Saisho Utane");
    row["cover"]=cover; row["index"]=voiceModels_.size();
    voiceModels_.push_back(row);
  }
  const auto selected=settings.value("voice-library/selected").toString();
  selectedVoiceIndex_=-1;
  for (int i=0;i<voiceModels_.size();++i)
    if (voiceModels_[i].toMap().value("compatible").toBool() &&
        ((selected.isEmpty() && selectedVoiceIndex_<0) || voiceModels_[i].toMap().value("path").toString()==selected)) selectedVoiceIndex_=i;
  emit changed();
}
void LocalAudioServices::setSelectedVoiceIndex(int index) {
  if (index<0 || index>=voiceModels_.size() || running_ || !voiceModels_[index].toMap().value("compatible").toBool()) return;
  selectedVoiceIndex_=index;
  QSettings settings;settings.setValue("voice-library/selected",voiceModels_[index].toMap().value("path"));
  emit changed();
}
bool LocalAudioServices::addVoiceModel(const QString& value) {
  const QString path=LocalPath(value);
  if (running_) return false;
  const auto inspected=InspectVoice(path);
  if (!inspected.value("compatible").toBool()) {
    status_=inspected.value("status").toString(); emit changed(); return false;
  }
  QSettings settings;
  auto models=settings.value("voice-library/models").toStringList();
  if (!models.contains(path)) models.push_back(path);
  settings.setValue("voice-library/models",models);settings.setValue("voice-library/selected",path);
  refresh();return true;
}
QString LocalAudioServices::selectedVoicePath() const {
  return selectedVoiceIndex_>=0 && selectedVoiceIndex_<voiceModels_.size() ?
      voiceModels_[selectedVoiceIndex_].toMap().value("path").toString() : QString{};
}
QVariantList LocalAudioServices::filteredVoices(const QString& query,const QString& category) const {
  QVariantList result;
  for (const auto& voice:voiceModels_) {
    const auto row=voice.toMap(); const bool ready=row.value("compatible").toBool();
    if ((category=="compatible" && !ready) || (category=="unavailable" && ready)) continue;
    if (!row.value("name").toString().contains(query.trimmed(),Qt::CaseInsensitive) &&
        !row.value("path").toString().contains(query.trimmed(),Qt::CaseInsensitive)) continue;
    result.push_back(row);
  }
  return result;
}
bool LocalAudioServices::available(const QString& service) const {
  for (const auto& row:services_) if (row.toMap().value("id")==service)
    return row.toMap().value("ready").toBool();
  return false;
}
QString LocalAudioServices::blockingReason() const {
  if (restoring()) return QStringLiteral("正在检查作品文件，请完成或取消找回后再操作");
  return activityGuard_ ? activityGuard_() : QString{};
}
void LocalAudioServices::setActivityGuard(std::function<QString()> guard) {
  activityGuard_ = std::move(guard);
  emit changed();
}
void LocalAudioServices::notifyActivityChanged() { emit changed(); }
bool LocalAudioServices::prepareOutputInput(int index, const QString& target, QString* error) {
  const auto reject = [&](const QString& message) {
    if (error) *error = message;
    return false;
  };
  if (running_ || exporting() || !blockingReason().isEmpty())
    return reject(QStringLiteral("请先完成当前音频任务或另存操作"));
  if (target != "offline-rvc" && target != "audio-to-midi")
    return reject(QStringLiteral("此结果暂不能发送到该功能"));
  if (target == activeService_ || taskState_ != "completed" || index < 0 || index >= outputs_.size())
    return reject(QStringLiteral("请选择已完成并通过检查的音频结果"));
  if (!available(target)) return reject(QStringLiteral("目标音频服务尚未就绪，请先检查服务"));
  const auto source = outputs_[index].toMap().value("path").toString();
  if (!FileReady(source) || !QStringList{"wav", "flac"}.contains(QFileInfo(source).suffix().toLower()))
    return reject(QStringLiteral("结果音频已移动、缺失或格式不支持，请重新生成"));
  auto saved = draft(target);
  auto directory = saved.value("output").toString();
  if (!QFileInfo(LocalPath(directory)).isDir())
    directory = activeRequest_.value("outputDirectory").toString();
  if (!QFileInfo(LocalPath(directory)).isDir()) directory = QFileInfo(source).absolutePath();
  // Reference the verified artifact; do not copy it or start a second model.
  // Keep the target's model/pitch settings and the source task's result intact.
  saveDraft(target, source, directory, saved.value("parameters").toMap());
  emit inputPrepared(target);
  return true;
}
bool LocalAudioServices::submit(const QString& service,const QString& input,const QString& output,
                                const QVariantMap& parameters) {
  const auto reject = [&](const QString& message) {
    submissionError_ = {{"service", service}, {"message", message}};
    emit changed();
    return false;
  };
  if (running_ || exporting()) return reject(QStringLiteral("请先完成当前音频任务或另存操作"));
  const auto blocked = blockingReason();
  if (!blocked.isEmpty()) return reject(blocked);
  refresh();
  const QString source=QFileInfo(LocalPath(input)).absoluteFilePath();
  const QString directory=QFileInfo(LocalPath(output)).absoluteFilePath();
  if (!available(service) || input.trimmed().isEmpty() || !FileReady(source) ||
      output.trimmed().isEmpty() || !QFileInfo(directory).isDir() || QFileInfo(directory).isSymLink()) {
    return reject(QStringLiteral("请选择有效音频、已有输出文件夹，并确认服务已就绪"));
  }
  QJsonObject options;
  if (service=="offline-rvc") {
    const auto requestedModel=parameters.value("model").toString().trimmed();
    const auto model=requestedModel.isEmpty() ? selectedVoicePath() : LocalPath(requestedModel);
    bool pitchOk=false; const double pitchValue=parameters.value("pitch",0).toDouble(&pitchOk);
    const int pitch=pitchOk && std::isfinite(pitchValue) && pitchValue>=-24 && pitchValue<=24 ? int(pitchValue) : 100;
    if (!InspectVoice(model).value("compatible").toBool() || pitch < -24 || pitch > 24 || pitch!=pitchValue) {
      return reject(QStringLiteral("请选择有效的 RVC .pth 音色模型，移调范围为 -24 至 +24 半音"));
    }
    options={{"model",model},{"pitch",pitch}};
  } else if (service=="tts") {
    const auto text=parameters.value("text").toString().trimmed();
    const auto prompt=parameters.value("prompt").toString().trimmed();
    const auto language=parameters.value("language").toString();
    const auto promptLanguage=parameters.value("promptLanguage").toString();
    const QStringList languages={"all_zh","en","all_ja","all_yue","all_ko"};
    const double speed=parameters.value("speed",1.).toDouble();
    if (text.isEmpty() || text.size()>1000 || prompt.isEmpty() || prompt.size()>2000 ||
        !languages.contains(language) || !languages.contains(promptLanguage) || !(speed>=.5 && speed<=2.)) {
      return reject(QStringLiteral("请填写 1–1000 字的合成文本、参考转写及对应语言，语速范围为 0.5–2 倍"));
    }
    options={{"text",text},{"prompt",prompt},{"language",language},{"promptLanguage",promptLanguage},{"speed",speed}};
  }
  auto prepared = std::make_unique<QTemporaryDir>();
  if (!prepared->isValid()) return reject(QStringLiteral("无法创建任务目录"));
  const auto requestPath=prepared->filePath("request.json");
  QSaveFile request(requestPath);
  if (!request.open(QIODevice::WriteOnly)) {
    return reject(QStringLiteral("无法准备任务文件，请检查磁盘空间后重试"));
  }
  const auto data=QJsonDocument(QJsonObject{{"service",service},{"input",source},
      {"outputDirectory",directory},{"parameters",options},{"config",config_}}).toJson();
  if (request.write(data)!=data.size() || !request.commit()) {
    return reject(QStringLiteral("无法保存任务文件，请检查磁盘空间后重试"));
  }
  // Only a validated, fully prepared request may replace the current result.
  // Rejections keep the old task identity, preview and export state intact.
  temporary_=std::move(prepared);
  submissionError_.clear();
  exportStatus_.clear(); emit exportChanged();
  stopPreview(); previewIndex_=-1; emit previewChanged();
  outputs_.clear(); pendingOutputs_.clear(); buffer_.clear(); progress_=0; cancelled_=false;cancellationExitUnconfirmed_=false;failureSeen_=false;running_=true;
  activeService_=service;
  activeResultId_.clear();
  taskState_=QStringLiteral("queued");
  activeRequest_={{"input",source},{"outputDirectory",directory},{"parameters",options.toVariantMap()}};
  outputDirectory_=directory;status_=QStringLiteral("正在连接 BasicX 并提交任务…");
  ++submission_;
  process_->setProcessEnvironment(AudioProcessEnvironment());
  process_->start(config_.value("python").toString(),{config_.value("client").toString(),requestPath});
  emit changed();return true;
}
QVariantMap LocalAudioServices::draft(const QString& service) const {
  QSettings settings;
  settings.beginGroup(QStringLiteral("audio-services/")+service);
  return {{"input",settings.value("input")},{"output",settings.value("output")},
          {"parameters",settings.value("parameters")}};
}
void LocalAudioServices::saveDraft(const QString& service,const QString& input,const QString& output,
                                  const QVariantMap& parameters) {
  if(service!="separate" && service!="separate-roformer" && service!="audio-to-midi" && service!="offline-rvc" && service!="tts") return;
  QSettings settings;
  settings.beginGroup(QStringLiteral("audio-services/")+service);
  settings.setValue("input",input);settings.setValue("output",output);settings.setValue("parameters",parameters);
}
void LocalAudioServices::consumeOutput() {
  buffer_+=process_->readAllStandardOutput();
  if (buffer_.size()>1024*1024) buffer_=buffer_.right(64*1024);
  for (int end;(end=buffer_.indexOf('\n'))>=0;) {
    const QByteArray line=buffer_.left(end);buffer_.remove(0,end+1);
    const auto event=QJsonDocument::fromJson(line).object();
    if (event.isEmpty()) continue;
    if (cancelled_) {
      if (event.value("stage")=="cancel-pending") {
        cancellationExitUnconfirmed_=true;
        taskState_=QStringLiteral("cancelling");
        status_=event.value("message").toString().left(600);
      }
      continue;
    }
    if (event.contains("progress")) progress_=qBound(0.,event.value("progress").toDouble(),0.99);
    if (event.contains("message")) status_=event.value("message").toString().left(600);
    const auto stage=event.value("stage").toString();
    if (QStringList{"queued","loading","decoding","running","exporting","failed"}.contains(stage)) taskState_=stage;
    if (stage=="failed") { failureSeen_=true; status_=QStringLiteral("任务失败：")+status_; }
    if (event.value("stage")=="complete") {
      taskState_=QStringLiteral("verifying");status_=QStringLiteral("正在核验结果文件…");
      QVariantList candidates;
      for (const auto& output:event.value("outputs").toArray()) {
        const QFileInfo info(output.toString());
        if (!info.isAbsolute()) { candidates.clear(); break; }
        candidates.push_back(QVariantMap{{"name",info.fileName()},{"path",info.absoluteFilePath()}});
      }
      pendingOutputs_=candidates;
    }
  }
  emit changed();
}
void LocalAudioServices::cancel() {
  if (fileOperation_!=FileOperation::None) {
    cancelled_=running_;
    finishFileOperation(false,{},QString{},true); return;
  }
  if (!running_) return;
  cancelled_=true;status_=QStringLiteral("正在取消并等待 BasicX 释放任务…");
  taskState_=QStringLiteral("cancelling");
  process_->terminate();
  const auto generation=submission_;
  QTimer::singleShot(20000,this,[this,generation]{
    if(generation==submission_ && cancelled_&&process_->state()!=QProcess::NotRunning) {
      cancellationExitUnconfirmed_=true;
      taskState_=QStringLiteral("cancelling");
      status_=QStringLiteral("取消等待超时，后台退出尚未确认；请检查服务后重试");
      process_->kill(); emit changed();
    }
  });
  emit changed();
}
void LocalAudioServices::openOutput(int index) {
  if(index>=0&&index<outputs_.size()) QDesktopServices::openUrl(QUrl::fromLocalFile(outputs_[index].toMap().value("path").toString()));
}
void LocalAudioServices::openOutputFolder() {
  if(QFileInfo(outputDirectory_).isDir()) QDesktopServices::openUrl(QUrl::fromLocalFile(outputDirectory_));
}
QString LocalAudioServices::fileName(const QString& path) const {
  return path.isEmpty() ? QStringLiteral("尚未选择") : QFileInfo(LocalPath(path)).fileName();
}
QUrl LocalAudioServices::inputPreviewUrl(const QString& value) const {
  const QString path=LocalPath(value.trimmed());
  const QFileInfo info(path);
  if (!FileReady(path) || !info.isReadable() ||
      !QStringList{"wav","flac","mp3","m4a","ogg"}.contains(info.suffix().toLower())) return {};
  return QUrl::fromLocalFile(info.absoluteFilePath());
}
void LocalAudioServices::openDirectory(const QString& value) {
  const QString path=LocalPath(value);
  if (QFileInfo(path).isDir()) QDesktopServices::openUrl(QUrl::fromLocalFile(path));
}
QString LocalAudioServices::defaultOutputDirectory() const {
  // Suggest an existing parent only. The established task client creates a
  // unique result directory on explicit submission; opening a page writes no files.
  for (const auto& path : {QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation), QDir::homePath()}) {
    const QFileInfo info(path);
    if (info.isDir() && !info.isSymLink() && info.isWritable()) return path;
  }
  return {};
}
bool LocalAudioServices::previewPlaying() const { return player_ && player_->isPlaying(); }
qint64 LocalAudioServices::previewPosition() const { return player_ ? player_->position() : 0; }
qint64 LocalAudioServices::previewDuration() const { return player_ ? player_->duration() : 0; }
void LocalAudioServices::togglePreview(int index) {
  if (running_ || !blockingReason().isEmpty() || index<0 || index>=outputs_.size()) return;
  const auto path=outputs_[index].toMap().value("path").toString();
  if (!QStringList{"wav","flac","mp3","m4a","ogg"}.contains(QFileInfo(path).suffix().toLower()) ) {
    stopPreview(); previewStatus_=QStringLiteral("音频不存在或不可试听"); emit previewChanged(); return;
  }
  const auto source=inputPreviewUrl(path);
  if (source.isEmpty()) { stopPreview(); previewStatus_=QStringLiteral("音频不存在或不可试听"); emit previewChanged(); return; }
  requestPreview(source,index);
}
void LocalAudioServices::toggleInputPreview(const QString& path) {
  if (running_ || !blockingReason().isEmpty()) return;
  const auto source=inputPreviewUrl(path);
  if (source.isEmpty()) { stopPreview(); previewStatus_=QStringLiteral("原音频不存在或不可试听"); emit previewChanged(); return; }
  requestPreview(source,-2);
}
void LocalAudioServices::ensurePreviewPlayer() {
  if (!player_) {
    previewAudio_=std::make_unique<QAudioOutput>(); previewAudio_->setVolume(.5);
    previewAudio_->setDevice(QMediaDevices::defaultAudioOutput());
    previewDeviceKey_=PreviewDeviceKey(QMediaDevices::defaultAudioOutput());
    player_=std::make_unique<QMediaPlayer>(); player_->setAudioOutput(previewAudio_.get());
    connect(player_.get(),&QMediaPlayer::positionChanged,this,&LocalAudioServices::previewChanged);
    connect(player_.get(),&QMediaPlayer::durationChanged,this,&LocalAudioServices::previewChanged);
    connect(player_.get(),&QMediaPlayer::playbackStateChanged,this,[this] {
      previewStatus_=player_->isPlaying()?QStringLiteral("正在试听 · 系统默认输出"):QStringLiteral("试听已暂停或停止");
      emit previewChanged();
    });
    connect(player_.get(),&QMediaPlayer::errorOccurred,this,[this](QMediaPlayer::Error,const QString& error) {
      previewKey_.clear();
      previewStatus_=QStringLiteral("试听失败：%1").arg(error); emit previewChanged();
    });
    auto* devices=new QMediaDevices(this);
    connect(devices,&QMediaDevices::audioOutputsChanged,this,[this] {
      const auto device=QMediaDevices::defaultAudioOutput();
      if (PreviewDeviceKey(device)==previewDeviceKey_) return;
      stopPreview(); previewKey_.clear(); previewDeviceKey_=PreviewDeviceKey(device);
      previewAudio_->setDevice(device);
      previewStatus_=QStringLiteral("声音输出已变化，请重新点击试听"); emit previewChanged();
    });
  }
}
void LocalAudioServices::requestPreview(const QUrl& source,int index) {
  ensurePreviewPlayer();
  const auto device=QMediaDevices::defaultAudioOutput();
  if (device.isNull() || !device.preferredFormat().isValid()) {
    stopPreview(); previewStatus_=QStringLiteral("没有可用的声音输出设备"); emit previewChanged(); return;
  }
  const QFileInfo info(source.toLocalFile());
  const auto identity=(info.canonicalFilePath()+QStringLiteral("/%1/%2/").arg(info.size())
      .arg(info.lastModified().toMSecsSinceEpoch())+PreviewDeviceKey(device)).toUtf8();
  const auto key=QString::fromLatin1(QCryptographicHash::hash(identity,QCryptographicHash::Sha256).toHex());
  if (previewIndex_==index && previewSource_==source && previewPreparing_) { stopPreview(); return; }
  if (previewIndex_==index && previewKey_==key && !previewPreparing_) {
    if (player_->isPlaying()) player_->pause(); else player_->play();
    emit previewChanged(); return;
  }
  stopPreview(); previewKey_.clear(); player_->setSource({});
  previewSource_=source; previewIndex_=index; previewPreparing_=true;
  previewDeviceKey_=PreviewDeviceKey(device); previewAudio_->setDevice(device);
  previewStatus_=QStringLiteral("正在准备试听…");
  const auto generation=previewGeneration_;
  previewDeadline_.start(30000); emit previewChanged();
  for (const auto& cache:previewCache_) {
    if (cache.key==key && FileReady(cache.source.toLocalFile())) {
      finishPreview(generation,key,cache.source,cache.directory); return;
    }
  }
  probePreview(generation,key,source);
}
void LocalAudioServices::probePreview(quint64 generation,const QString& key,const QUrl& source,
                                     std::shared_ptr<QTemporaryDir> directory) {
  if (generation!=previewGeneration_) return;
  auto* decoder=new QAudioDecoder(this); previewDecoder_=decoder;
  connect(decoder,&QAudioDecoder::bufferReady,this,[this,decoder,generation,key,source,directory] {
    if (generation!=previewGeneration_ || previewDecoder_!=decoder || !decoder->bufferAvailable()) return;
    const auto buffer=decoder->read(); if (!buffer.isValid() || buffer.frameCount()==0) return;
    auto sinkFormat=buffer.format();
    const auto device=QMediaDevices::defaultAudioOutput();
    // Match Qt 6.8's actual renderer format, including device channel layout.
    sinkFormat.setChannelConfig(device.channelConfiguration());
    previewDecoder_=nullptr; disconnect(decoder,nullptr,this,nullptr); decoder->stop(); decoder->deleteLater();
    if (device.isFormatSupported(sinkFormat)) finishPreview(generation,key,source,directory);
    else if (!directory) convertPreview(generation,key);
    else failPreview(generation,QStringLiteral("当前声音输出无法播放此音频"));
  });
  connect(decoder,QOverload<QAudioDecoder::Error>::of(&QAudioDecoder::error),this,
      [this,decoder,generation] { if (previewDecoder_==decoder) failPreview(generation,QStringLiteral("音频无法解码：%1").arg(decoder->errorString())); });
  connect(decoder,&QAudioDecoder::finished,this,[this,decoder,generation] {
    if (previewDecoder_==decoder) failPreview(generation,QStringLiteral("音频没有可播放的数据"));
  });
  decoder->setSource(source); decoder->start();
}
void LocalAudioServices::convertPreview(quint64 generation,const QString& key) {
  if (generation!=previewGeneration_) return;
  const auto ffmpeg=config_.value("ffmpeg").toString();
  const auto format=QMediaDevices::defaultAudioOutput().preferredFormat();
  QString codec;
  switch (format.sampleFormat()) {
    case QAudioFormat::Float: codec="pcm_f32le"; break;
    case QAudioFormat::Int16: codec="pcm_s16le"; break;
    case QAudioFormat::Int32: codec="pcm_s32le"; break;
    case QAudioFormat::UInt8: codec="pcm_u8"; break;
    default: break;
  }
  if (!InterpreterReady(ffmpeg) || codec.isEmpty()) {
    failPreview(generation,QStringLiteral("试听格式准备工具不可用，请检查音频组件")); return;
  }
  auto directory=std::make_shared<QTemporaryDir>();
  if (!directory->isValid()) { failPreview(generation,QStringLiteral("无法创建试听临时文件")); return; }
  const auto path=directory->filePath("preview.wav");
  auto* process=new QProcess(this); previewProcess_=process;
  process->setWorkingDirectory(directory->path());
  auto errors=std::make_shared<QByteArray>();
  connect(process,&QProcess::readyReadStandardError,this,[process,errors] {
    const auto bytes=process->readAllStandardError();
    if (errors->size()<4096) errors->append(bytes.left(4096-errors->size()));
  });
  // Keep the directory alive until the helper actually exits, even on cancel.
  connect(process,qOverload<int,QProcess::ExitStatus>(&QProcess::finished),process,[directory](int,QProcess::ExitStatus) {});
  connect(process,&QProcess::errorOccurred,this,[this,process,generation] (QProcess::ProcessError error) {
    if (previewProcess_==process && error==QProcess::FailedToStart)
      failPreview(generation,QStringLiteral("试听准备工具无法启动"));
  });
  connect(process,qOverload<int,QProcess::ExitStatus>(&QProcess::finished),this,
      [this,process,generation,key,path,directory,errors](int code,QProcess::ExitStatus exit) {
    if (generation!=previewGeneration_ || previewProcess_!=process) return;
    previewProcess_=nullptr; process->deleteLater();
    if (code!=0 || exit!=QProcess::NormalExit || !FileReady(path) || QFileInfo(path).size()<=44) {
      failPreview(generation,QStringLiteral("无法准备试听音频：%1").arg(QString::fromUtf8(*errors).trimmed().left(300))); return;
    }
    probePreview(generation,key,QUrl::fromLocalFile(path),directory);
  });
  process->start(ffmpeg,{"-nostdin","-hide_banner","-loglevel","error","-xerror","-threads","1","-y",
      "-i",previewSource_.toLocalFile(),"-map","0:a:0","-vn","-ar",QString::number(format.sampleRate()),
      "-ac",QString::number(format.channelCount()),"-c:a",codec,path});
}
void LocalAudioServices::finishPreview(quint64 generation,const QString& key,QUrl source,
                                      std::shared_ptr<QTemporaryDir> directory) {
  if (generation!=previewGeneration_) return;
  previewDeadline_.stop(); previewPreparing_=false; previewKey_=key;
  player_->setSource(source);
  for (auto it=previewCache_.begin();it!=previewCache_.end();++it) {
    if (it->key==key) { previewCache_.erase(it); break; }
  }
  previewCache_.push_back({key,source,std::move(directory)});
  while (previewCache_.size()>2) previewCache_.pop_front();
  emit previewChanged();
  if (generation==previewGeneration_) player_->play();
}
void LocalAudioServices::failPreview(quint64 generation,const QString& reason) {
  if (generation!=previewGeneration_) return;
  stopPreview(); previewKey_.clear(); previewStatus_=reason; emit previewChanged();
}
void LocalAudioServices::stopPreview() {
  ++previewGeneration_; previewDeadline_.stop(); previewPreparing_=false;
  if (previewDecoder_) {
    auto* decoder=previewDecoder_; previewDecoder_=nullptr;
    disconnect(decoder,nullptr,this,nullptr); decoder->stop(); decoder->deleteLater();
  }
  if (previewProcess_) {
    auto* process=previewProcess_; previewProcess_=nullptr;
    disconnect(process,nullptr,this,nullptr); KillAndReap(process);
  }
  if (player_) player_->stop();
  previewStatus_=QStringLiteral("试听已停止"); emit previewChanged();
}
void LocalAudioServices::seekPreview(qint64 position) {
  if (player_ && player_->isSeekable()) player_->setPosition(qBound(qint64(0),position,player_->duration()));
}
bool LocalAudioServices::exportOutput(int index,const QString& value) {
  if (running_ || exporting() || restoring() || index<0 || index>=outputs_.size()) return false;
  const auto source=outputs_[index].toMap().value("path").toString();
  const auto destination=LocalPath(value); const QFileInfo target(destination);
  if (!target.isAbsolute() ||
      target.suffix().compare(QFileInfo(source).suffix(),Qt::CaseInsensitive)!=0) {
    exportStatus_=QStringLiteral("请选择同格式的新文件名；已有文件不会覆盖"); emit exportChanged(); return false;
  }
  QJsonValue attribution(QJsonValue::Null);
  const auto attributionPath=QFileInfo(source).absoluteDir().filePath("voice-attribution.txt");
  for (const auto& output:outputs_) {
    const auto row=output.toMap();
    if (row.value("path").toString()==attributionPath)
      attribution=QJsonObject::fromVariantMap(row);
  }
  exportStatus_=QStringLiteral("正在另存…");
  const bool started=startFileOperation(FileOperation::Export,
      {{"operation","export"},{"source",source},{"destination",destination},
       {"expected",QJsonObject::fromVariantMap(outputs_[index].toMap())},
       {"expectedAttribution",attribution}});
  emit exportChanged(); return started;
}

QUrl LocalAudioServices::exportSuggestion(int index) const {
  if (index<0 || index>=outputs_.size()) return {};
  return QUrl::fromLocalFile(QDir(QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation))
      .filePath(outputs_[index].toMap().value("name").toString()));
}
void LocalAudioServices::loadResultHistory() {
  QSettings settings;
  historyReadable_=SettingsHistory(settings,&resultHistory_);
  if (!historyReadable_)
    historyStatus_=QStringLiteral("作品记录损坏或版本不兼容，已保留原记录；不会覆盖或扫描磁盘");
}
bool LocalAudioServices::rememberResult() {
  QVariantMap entry{{"id",activeResultId_},{"service",activeService_},
      {"completedAt",QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)},
      {"directory",activeRequest_.value("outputDirectory")},{"request",activeRequest_},{"outputs",outputs_}};
  QVariantList checked;
  if (!ReadHistory(HistoryData({entry}),&checked)) {
    historyStatus_=QStringLiteral("本次结果可用，但未能保存作品记录：文件身份信息不完整"); return false;
  }
  QSettings settings;
  // Coordinate only small metadata writes. No lock or scan of user audio.
  auto lockPath=settings.fileName()+QStringLiteral(".result-history.lock");
#ifdef Q_OS_WIN
  // NativeFormat names a registry key on Windows, not a filesystem path.
  if (settings.format()==QSettings::NativeFormat)
    lockPath=QDir(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation))
        .filePath(QStringLiteral("result-history.lock"));
#endif
  const auto directory=QFileInfo(lockPath).absolutePath();
  if (!QDir().mkpath(directory)) {
    historyStatus_=QStringLiteral("本次结果可用，但作品记录目录不可写"); return false;
  }
  QLockFile lock(lockPath);
  if (!lock.tryLock(0)) {
    historyStatus_=QStringLiteral("本次结果可用，但另一个实例正在保存作品记录"); return false;
  }
  settings.sync();
  QVariantList saved;
  if (settings.status()!=QSettings::NoError || !SettingsHistory(settings,&saved)) {
    historyReadable_=false;
    historyStatus_=QStringLiteral("本次结果可用，但原作品记录无法读取；已保留原记录"); return false;
  }
  saved.prepend(entry);
  while (saved.size()>HistoryLimit) saved.removeLast();
  auto bytes=HistoryData(saved);
  while (bytes.size()>HistoryBytes && saved.size()>1) { saved.removeLast(); bytes=HistoryData(saved); }
  if (bytes.size()>HistoryBytes) {
    historyStatus_=QStringLiteral("本次结果可用，但作品记录过大，未写入"); return false;
  }
  settings.setValue(HistoryKey,bytes); settings.sync();
  if (settings.status()!=QSettings::NoError) {
    historyStatus_=QStringLiteral("本次结果可用，但作品记录保存失败，请检查磁盘和权限"); return false;
  }
  resultHistory_=saved; historyReadable_=true;
  historyStatus_=QStringLiteral("已保留最近 %1 份作品记录；原文件保持原位").arg(saved.size());
  return true;
}
bool LocalAudioServices::restoreResult(const QString& id) {
  auto reject=[&](const QString& reason) { historyStatus_=reason; emit changed(); return false; };
  if (running_ || exporting() || restoring() || !blockingReason().isEmpty())
    return reject(QStringLiteral("请先完成当前音频任务、文件操作或实时处理"));
  if (!historyReadable_) return reject(QStringLiteral("作品记录无法读取，已保留原数据"));
  const auto found=std::find_if(resultHistory_.cbegin(),resultHistory_.cend(),[&](const QVariant& value) {
    return value.toMap().value("id").toString()==id;
  });
  if (found==resultHistory_.cend()) return reject(QStringLiteral("作品记录不存在"));
  if (!InterpreterReady(config_.value("python").toString()) || !FileReady(config_.value("client").toString()))
    return reject(QStringLiteral("文件检查组件不可用，请检查本机音频服务安装"));
  restoringResult_=found->toMap();
  QJsonArray paths;
  for (const auto& row:restoringResult_.value("outputs").toList()) paths.append(row.toMap().value("path").toString());
  historyStatus_=QStringLiteral("正在检查作品文件…");
  const bool started=startFileOperation(FileOperation::Restore,{{"operation","verify"},
      {"directory",restoringResult_.value("directory").toString()}, {"paths",paths},
      {"expected",QJsonArray::fromVariantList(restoringResult_.value("outputs").toList())}});
  emit changed(); return started;
}
}
