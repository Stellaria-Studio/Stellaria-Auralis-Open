#include "LocalAudioServices.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSettings>
#include <QThread>
#include <QProcess>
#include <QUrl>
#include <QtEndian>
#include <functional>
#include <limits>
#include <iostream>
#include <csignal>

namespace {
volatile std::sig_atomic_t pendingCancelSignal = 0;
void Require(bool value, const char* message) {
  if (!value) { std::cerr << message << '\n'; std::exit(1); }
}
void Write(const QString& path, const QByteArray& content) {
  QFile file(path); Require(file.open(QIODevice::WriteOnly), "fixture write failed");
  file.write(content);
}
QByteArray WaveFixture() {
  QByteArray bytes(44+1600,'\0');
  bytes.replace(0,4,"RIFF"); bytes.replace(8,4,"WAVE"); bytes.replace(12,4,"fmt "); bytes.replace(36,4,"data");
  auto u32=[&](int offset,quint32 value){qToLittleEndian(value,reinterpret_cast<uchar*>(bytes.data()+offset));};
  auto u16=[&](int offset,quint16 value){qToLittleEndian(value,reinterpret_cast<uchar*>(bytes.data()+offset));};
  u32(4,bytes.size()-8);u32(16,16);u16(20,1);u16(22,1);u32(24,8000);u32(28,16000);u16(32,2);u16(34,16);u32(40,1600);
  return bytes;
}
void Wait(const std::function<bool()>& predicate) {
  QElapsedTimer timer; timer.start();
  while (!predicate() && timer.elapsed()<10000) {
    QCoreApplication::processEvents(QEventLoop::AllEvents,20); QThread::msleep(5);
  }
  Require(predicate(), "asynchronous service timed out");
}
int FileChild(const QString& requestPath) {
  QFile request(requestPath); Require(request.open(QIODevice::ReadOnly), "file request unavailable");
  const auto data=QJsonDocument::fromJson(request.readAll()).object();
  const auto behavior=qEnvironmentVariable("AURALIS_TEST_FILE_BEHAVIOR");
  if (behavior=="stall") {
    Write(qEnvironmentVariable("AURALIS_TEST_FILE_MARKER"),"started");
    QThread::msleep(1500);
    Write(qEnvironmentVariable("AURALIS_TEST_FILE_MARKER")+".late","must not run after cancellation");
  }
  QJsonObject result{{"ok",true}};
  if (data.value("operation")=="verify") {
    const auto prefix=QDir(data.value("directory").toString()).canonicalPath()+"/";
    QJsonArray outputs;
    for (const auto& value:data.value("paths").toArray()) {
      QFileInfo info(value.toString());QFile source(info.absoluteFilePath());
      if (!info.canonicalFilePath().startsWith(prefix) || !source.open(QIODevice::ReadOnly)) {
        result={{"ok",false},{"error","invalid result"}};break;
      }
      const auto content=source.readAll();
      if (!content.startsWith("RIFF")) { result={{"ok",false},{"error","invalid result"}};break; }
      outputs.append(QJsonObject{{"name",info.fileName()},{"path",info.absoluteFilePath()},
          {"size",content.size()},{"sha256",QString::fromLatin1(QCryptographicHash::hash(content,QCryptographicHash::Sha256).toHex())}});
    }
    if (data.contains("expected") && outputs!=data.value("expected").toArray())
      result={{"ok",false},{"error","changed result"}};
    if (result.value("ok").toBool()) result["outputs"]=outputs;
  } else if (!data.value("expected").isObject() ||
             data.value("expected").toObject().value("path") != data.value("source") ||
             data.value("expected").toObject().value("sha256").toString().size()!=64) {
    result={{"ok",false},{"error","export omitted verified identity"}};
  } else {
    QFile source(data.value("source").toString());
    const auto expected=data.value("expected").toObject();
    if (!source.open(QIODevice::ReadOnly)) result={{"ok",false},{"error","missing export source"}};
    else {
      const auto bytes=source.readAll();
      if (expected.value("size").toDouble()!=bytes.size() ||
          expected.value("sha256").toString()!=QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex()))
        result={{"ok",false},{"error","changed result"}};
      else if (!QFile::copy(source.fileName(),data.value("destination").toString()))
        result={{"ok",false},{"error","copy refused"}};
    }
  }
  std::cout << QJsonDocument(result).toJson(QJsonDocument::Compact).constData() << '\n' << std::flush;
  return result.value("ok").toBool()?0:1;
}
int Child(const QString& requestPath) {
  QFile request(requestPath); Require(request.open(QIODevice::ReadOnly), "child request unavailable");
  const auto data=QJsonDocument::fromJson(request.readAll()).object();
  const auto config=data.value("config").toObject();
  const auto mode=config.value("testMode").toString();
  if (mode=="cancel" || mode=="cancel-pending") {
    if (mode=="cancel-pending") std::signal(SIGTERM, [](int) { pendingCancelSignal=1; });
    std::cout << "{\"stage\":\"running\",\"message\":\"child started\",\"progress\":0.25}\n" << std::flush;
    if (mode=="cancel-pending") {
      for (int i=0;i<800 && !pendingCancelSignal;++i) QThread::msleep(10);
      std::cout << "{\"stage\":\"cancel-pending\",\"message\":\"backend exit unconfirmed\"}\n" << std::flush;
      return 130;
    }
    QThread::msleep(8000); return 0;
  }
  const auto output=mode=="outside" ? config.value("outside").toString() :
      QDir(data.value("outputDirectory").toString()).filePath("result.wav");
  Write(output,mode=="invalid" ? QByteArray("not audio") : WaveFixture());
  if (mode=="declared-failure")
    std::cout << "{\"stage\":\"failed\",\"message\":\"declared error\"}\n" << std::flush;
  const QJsonObject result{{"stage","complete"},{"progress",1},{"outputs",QJsonArray{output}}};
  std::cout << QJsonDocument(result).toJson(QJsonDocument::Compact).constData() << '\n' << std::flush;
  if (mode=="early") QThread::msleep(300);
  return mode=="failed" || mode=="early" ? 2 : 0;
}
}

#include "LocalAudioHistoryConcurrency.h"
#include "LocalAudioPreviewTests.h"

int main(int argc,char** argv) {
  if (argc==2 && QString::fromLocal8Bit(argv[1])=="--preview-compat") return TestAudioPreview(argc,argv);
  QCoreApplication app(argc,argv);
  if (argc==3 && QString::fromLocal8Bit(argv[1])=="--history-writer") return HistoryWriter(app,QString::fromLocal8Bit(argv[2]));
  if (argc>=2 && QString::fromLocal8Bit(argv[1])=="--history-concurrency") return TestHistoryConcurrency(app,argc==3?QString::fromLocal8Bit(argv[2]):QString());
  if (argc==4 && QString::fromLocal8Bit(argv[2])=="--file-operation") return FileChild(QString::fromLocal8Bit(argv[3]));
  if (argc==3) return Child(QString::fromLocal8Bit(argv[2]));
  if (argc==6 && QString::fromLocal8Bit(argv[1])=="--file-exit-probe") {
    app.setOrganizationName("Stellaria Audio Service Tests"); app.setApplicationName("exit-probe");
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat,QSettings::UserScope,QFileInfo(QString::fromLocal8Bit(argv[2])).absolutePath());
    qputenv("AURALIS_LOCAL_SERVICES_CONFIG",QByteArray(argv[2]));
    const auto input=QString::fromLocal8Bit(argv[3]),directory=QString::fromLocal8Bit(argv[4]);
    const bool exporting=QString::fromLocal8Bit(argv[5])=="export";
    if (!exporting) qputenv("AURALIS_TEST_FILE_BEHAVIOR","stall");
    auralis::LocalAudioServices disposable;
    Require(disposable.submit("separate",input,directory,{}),"exit probe submit rejected");
    if (exporting) {
      Wait([&]{return !disposable.running();});
      qputenv("AURALIS_TEST_FILE_BEHAVIOR","stall");
      Require(disposable.exportOutput(0,QDir(directory).filePath("exit.wav")),"exit probe export rejected");
    }
    Wait([&]{return QFile::exists(qEnvironmentVariable("AURALIS_TEST_FILE_MARKER"));});
    return 0;
  }
  app.setOrganizationName("Stellaria Audio Service Tests"); app.setApplicationName("isolated");
  QTemporaryDir temporary; Require(temporary.isValid(),"temporary fixture unavailable");
  QDir root(temporary.path()); root.mkpath("basicx/basicx_workload"); root.mkdir("exports");
  const auto script=root.filePath("client.py"),worker=root.filePath("worker.py"),input=root.filePath("input.wav");
  for (const auto& path:{script,worker,input,root.filePath("basicx/basicx_workload/process_client.py")}) Write(path,"fixture");
  QSettings::setDefaultFormat(QSettings::IniFormat);
  QSettings::setPath(QSettings::IniFormat,QSettings::UserScope,temporary.path());
  const auto executable=QCoreApplication::applicationFilePath(),manifest=root.filePath("config.json");
  QJsonObject config{{"schema","auralis.local-audio-services.v1"},{"python",executable},
      {"client",script},{"worker",worker},{"basicxServer",executable},{"ffmpeg",executable},
      {"basicxPython",root.filePath("basicx")},{"outside",root.filePath("outside.wav")},
      {"services",QJsonObject{{"separate",QJsonObject{{"python",executable},{"validated",true},
          {"requiredFiles",QJsonArray{input}}}}}}};
  Write(manifest,QJsonDocument(config).toJson()); qputenv("AURALIS_LOCAL_SERVICES_CONFIG",manifest.toUtf8());
  auralis::LocalAudioServices service;
  Require(service.inputPreviewUrl(input)==QUrl::fromLocalFile(input),"local preview URL changed");
  Require(service.inputPreviewUrl(QUrl::fromLocalFile(input).toString())==QUrl::fromLocalFile(input),"file URL preview changed");
  Require(service.inputPreviewUrl("https://example.com/input.wav").isEmpty(),"remote preview accepted");
  Require(service.inputPreviewUrl(root.filePath("missing.wav")).isEmpty(),"missing preview accepted");
  Require(service.inputPreviewUrl(script).isEmpty(),"non-audio preview accepted");
  const auto unicodeInput=root.filePath(QString::fromUtf8("干声 sample.wav"));
  Write(unicodeInput,WaveFixture());
  Require(service.inputPreviewUrl(QUrl::fromLocalFile(unicodeInput).toString()).toLocalFile()==unicodeInput,
          "Unicode preview URL changed");
  bool prematureResult=false,unknownTaskState=false;
  QObject::connect(&service,&auralis::LocalAudioServices::changed,[&] {
    if(service.running() && !service.outputs().isEmpty()) prematureResult=true;
    if (!QStringList{"idle","queued","loading","decoding","running","exporting","verifying",
                     "cancelling","completed","cancelled","failed"}.contains(service.taskState())) unknownTaskState=true;
  });
  Require(service.available("separate"),"validated service should be available");
  Require(!service.submit("separate",root.filePath("missing.wav"),root.filePath("exports"),{}),"missing input accepted");
  Require(service.activeRequest().isEmpty(),"invalid request retained task metadata");
  Require(!service.running(),"invalid request started a process");
  Require(service.taskState()=="idle" && service.submissionError().value("service")=="separate",
      "rejected initial request became a failed task or lost its diagnostic");
  auto definitions = config.value("services").toObject();
  definitions.insert("offline-rvc", definitions.value("separate"));
  definitions.insert("audio-to-midi", definitions.value("separate"));
  definitions.insert("tts", definitions.value("separate"));
  config.insert("services", definitions);
  service.setActivityGuard([] { return QStringLiteral("another engine is running"); });
  Require(!service.submit("separate",input,root.filePath("exports"),{}),"external activity bypassed service admission");
  Require(service.submissionError().value("message")=="another engine is running" &&
      !service.running() && service.taskState()=="idle","external activity rejection was not explained independently of task state");
  service.setActivityGuard({});

  for (const auto& mode:{QString("success"),QString("outside"),QString("failed"),QString("invalid"),QString("declared-failure"),QString("early"),QString("cancel")}) {
    config.insert("testMode",mode); Write(manifest,QJsonDocument(config).toJson());
    Require(service.submit("separate",input,root.filePath("exports"),{}),"valid task rejected");
    Require(service.submissionError().isEmpty(),"accepted request retained a prior rejection");
    Require(service.exportStatus().isEmpty(),"accepted task retained the previous result's export message");
    Require(service.activeRequest().value("input").toString()==input,"task input snapshot missing");
    const auto runningRequest=service.activeRequest();
    service.saveDraft("separate","another draft.wav","another output",{{"pitch",12}});
    Require(service.activeRequest()==runningRequest && service.running(),
        "editing a draft mutated the running task snapshot");
    Require(!service.submit("separate",input,root.filePath("exports"),{}),"second task replaced a live task");
    if (mode=="cancel") { Wait([&]{return service.status()=="child started";}); service.cancel(); }
    Wait([&]{return !service.running();});
    Require(service.outputs().size()==(mode=="success"?1:0),"unverified, failed or cancelled output advertised");
    Require(!prematureResult,"output advertised before successful process termination");
    if (mode=="cancel") Require(service.progress()==0 && service.status().contains("取消"),"cancel state did not settle");
    Require(service.taskState()==(mode=="success"?"completed":mode=="cancel"?"cancelled":"failed"),"task terminal state disagrees with process");
    if (mode=="success") {
      const auto retainedOutputs=service.outputs();
      const auto retainedRequest=service.activeRequest();
      const auto retainedStatus=service.status();
      const auto retainedProgress=service.progress();
      auto rejected=[&](const QString& target,const QString& source,const QString& directory,const QVariantMap& options) {
        Require(!service.submit(target,source,directory,options),"invalid replacement request accepted");
        Require(service.outputs()==retainedOutputs && service.activeRequest()==retainedRequest &&
            service.activeService()=="separate" && service.taskState()=="completed" &&
            service.status()==retainedStatus && service.progress()==retainedProgress && !service.running(),
            "rejected replacement destroyed the previous completed task");
        Require(service.submissionError().value("service")==target &&
            !service.submissionError().value("message").toString().isEmpty(),"rejection not addressed to its workspace");
      };
      rejected("separate",root.filePath("missing.wav"),root.filePath("exports"),{});
      rejected("separate",input,root.filePath("missing-directory"),{});
      rejected("unknown-service",input,root.filePath("exports"),{});
      rejected("tts",input,root.filePath("exports"),{{"text",""},{"prompt","reference"},{"language","en"},{"promptLanguage","en"}});
      for(double speed:{.499,2.001,std::numeric_limits<double>::quiet_NaN(),std::numeric_limits<double>::infinity()})
        rejected("tts",input,root.filePath("exports"),{{"text","hello"},{"prompt","reference"},{"language","en"},{"promptLanguage","en"},{"speed",speed}});
      const auto checkpoint=QString::fromUtf8(AURALIS_RVC_FIXTURES)+"/rvc-integer-rate.pth";
      rejected("offline-rvc",input,root.filePath("exports"),{{"model",checkpoint},{"pitch",29}});
      rejected("offline-rvc",input,root.filePath("exports"),{{"model",checkpoint},{"pitch",.5}});
      service.saveDraft("offline-rvc", "old input.wav", root.filePath("exports"), {{"pitch",7}});
      QString error;
      const auto sourceResult = service.outputs().front().toMap().value("path").toString();
      Require(service.prepareOutputInput(0,"offline-rvc",&error),"verified audio was not handed to offline RVC");
      Require(service.draft("offline-rvc").value("input").toString()==sourceResult &&
          service.draft("offline-rvc").value("parameters").toMap().value("pitch")==7,
          "handoff lost the artifact or target parameters");
      Require(service.outputs().size()==1 && service.activeService()=="separate" && !service.running(),
          "handoff destroyed the source result or started computation");
      Require(service.prepareOutputInput(0,"audio-to-midi",&error),"verified audio was not handed to MIDI");
      Require(service.draft("audio-to-midi").value("output").toString()==root.filePath("exports"),"handoff did not reuse the real output location");
      Require(!service.prepareOutputInput(-1,"offline-rvc",&error) && !service.prepareOutputInput(0,"tts",&error),"invalid handoff accepted");
      service.setActivityGuard([] { return QStringLiteral("busy"); });
      Require(!service.prepareOutputInput(0,"offline-rvc",&error),"handoff bypassed external activity guard");
      const auto previousRequest=service.activeRequest();
      Require(!service.submit("separate",input,root.filePath("exports"),{}) && service.activeRequest()==previousRequest && service.outputs().size()==1,
          "rejected activity replaced a verified result");
      service.setActivityGuard({});
      const auto copy=root.filePath("exports/另存.wav");
      Require(service.exportOutput(0,QUrl::fromLocalFile(copy).toString()),"result export rejected");
      Wait([&]{return !service.exporting() && service.exportStatus()=="另存完成";});
      QFile saved(copy);Require(saved.open(QIODevice::ReadOnly) && saved.readAll()==WaveFixture(),"exported audio changed");
      Require(service.exportOutput(0,copy),"existing-target check was not queued");
      Wait([&]{return !service.exporting();});
      Require(service.exportStatus().startsWith("另存失败"),"existing output reported as copied");
      saved.seek(0); Require(saved.readAll()==WaveFixture(),"existing output overwritten");
      Require(!service.exportOutput(0,root.filePath("wrong.mp3")),"export silently converted extension");
      Require(!service.exportOutput(-1,root.filePath("no.wav")),"invalid result index exported");
      auto modified=WaveFixture(); modified[modified.size()-1]='x';
      Write(sourceResult,modified);
      const auto changedExport=root.filePath("exports/changed-result.wav");
      Require(service.exportOutput(0,changedExport),"changed-result export was not sent to helper");
      Wait([&]{return !service.exporting();});
      Require(service.exportStatus().startsWith("另存失败") && !QFile::exists(changedExport) &&
          service.outputs()==retainedOutputs && service.activeRequest()==retainedRequest &&
          service.taskState()=="completed", "export failure lost task state or published changed result");
      Write(sourceResult,WaveFixture());
      Require(service.exportOutput(0,changedExport),"restored-result export retry rejected");
      Wait([&]{return !service.exporting();});
      Require(service.exportStatus()=="另存完成", "restored-result export retry failed");
      const auto resultExportStatus=service.exportStatus();
      Require(!service.submit("separate",root.filePath("missing.wav"),root.filePath("exports"),{}),"invalid retry accepted");
      Require(service.exportStatus()==resultExportStatus && service.outputs()==retainedOutputs &&
          service.taskState()=="completed","rejected retry changed the existing result's export context");
    }
  }
#ifdef Q_OS_UNIX
  config.insert("testMode","cancel-pending");Write(manifest,QJsonDocument(config).toJson());
  Require(service.submit("separate",input,root.filePath("exports"),{}),"pending cancellation fixture rejected");
  Wait([&]{return service.status()=="child started";});service.cancel();
  Wait([&]{return !service.running();});
  Require(service.taskState()=="failed" && service.status()=="backend exit unconfirmed" && service.outputs().isEmpty(),
      "unconfirmed backend exit was advertised as fully cancelled");
  Require(!unknownTaskState,"internal cancellation cleanup state leaked into the UI-facing task contract");
#endif
  // A file helper that never returns must not hold cancellation, retries or
  // QObject destruction hostage. Only this test executable reads these flags.
  config.insert("testMode","success");Write(manifest,QJsonDocument(config).toJson());
  const auto marker=root.filePath("file-helper-started");
  qputenv("AURALIS_TEST_FILE_MARKER",marker.toUtf8());
  qputenv("AURALIS_TEST_FILE_BEHAVIOR","stall");
  Require(service.submit("separate",input,root.filePath("exports"),{}),"verification cancellation task rejected");
  Wait([&]{return QFile::exists(marker);});
  QElapsedTimer latency;latency.start();service.cancel();
  Require(!service.running() && service.taskState()=="cancelled" && latency.elapsed()<500,"verification cancellation waited on file I/O");
  Require(service.outputs().isEmpty(),"cancelled verification published output");
  qunsetenv("AURALIS_TEST_FILE_BEHAVIOR");
  Require(service.submit("separate",input,root.filePath("exports"),{}),"retry after verification cancellation rejected");
  Wait([&]{return !service.running();});
  Require(service.taskState()=="completed","retry after verification cancellation failed");
  QFile::remove(marker);
  qputenv("AURALIS_TEST_FILE_BEHAVIOR","stall");
  const auto cancelledExport=root.filePath("exports/cancelled.wav");
  Require(service.exportOutput(0,cancelledExport),"export cancellation task rejected");
  Wait([&]{return QFile::exists(marker);});
  latency.restart();service.cancel();
  Require(!service.exporting() && service.exportStatus()=="另存已取消" && latency.elapsed()<500,"export cancellation waited on file I/O");
  qunsetenv("AURALIS_TEST_FILE_BEHAVIOR");
  const auto retryExport=root.filePath("exports/retry.wav");
  Require(service.exportOutput(0,retryExport),"export retry rejected");
  Wait([&]{return !service.exporting();});
  Require(service.exportStatus()=="另存完成","export retry failed");
  QFile::remove(marker);
  {
    auralis::LocalAudioServices bounded(nullptr,{300,300});
    qputenv("AURALIS_TEST_FILE_BEHAVIOR","stall");
    Require(bounded.submit("separate",input,root.filePath("exports"),{}),"timeout task rejected");
    Wait([&]{return !bounded.running();});
    Require(bounded.taskState()=="failed" && bounded.status().contains("超时") && bounded.outputs().isEmpty(),"verification timeout was not a failure");
    qunsetenv("AURALIS_TEST_FILE_BEHAVIOR");
    Require(bounded.submit("separate",input,root.filePath("exports"),{}),"retry after timeout rejected");
    Wait([&]{return !bounded.running();});
    Require(bounded.taskState()=="completed","retry after timeout failed");
    QFile::remove(marker);qputenv("AURALIS_TEST_FILE_BEHAVIOR","stall");
    Require(bounded.exportOutput(0,root.filePath("exports/timeout.wav")),"export timeout task rejected");
    Wait([&]{return !bounded.exporting();});
    Require(bounded.exportStatus().contains("超时"),"export timeout reported success");
    qunsetenv("AURALIS_TEST_FILE_BEHAVIOR");
  }
  for (bool exporting:{false,true}) {
    QFile::remove(marker);qunsetenv("AURALIS_TEST_FILE_BEHAVIOR");
    auto disposable=std::make_unique<auralis::LocalAudioServices>();
    if (!exporting) qputenv("AURALIS_TEST_FILE_BEHAVIOR","stall");
    Require(disposable->submit("separate",input,root.filePath("exports"),{}),"shutdown task rejected");
    if (exporting) {
      Wait([&]{return !disposable->running();});
      qputenv("AURALIS_TEST_FILE_BEHAVIOR","stall");
      Require(disposable->exportOutput(0,root.filePath("exports/shutdown.wav")),"shutdown export rejected");
    }
    Wait([&]{return QFile::exists(marker);});
    latency.restart();disposable.reset();
    Require(latency.elapsed()<500,"service destructor waited for blocked file operation");
  }
  qunsetenv("AURALIS_TEST_FILE_BEHAVIOR");
  QElapsedTimer late;late.start();
  while(late.elapsed()<1700) { QCoreApplication::processEvents(QEventLoop::AllEvents,20);QThread::msleep(5); }
  Require(!QFile::exists(marker+".late") && !QFile::exists(cancelledExport),"cancelled helper ran late and published output");
  for (const auto& operation:{QString("verify"),QString("export")}) {
    QFile::remove(marker);
    QProcess probe;
    probe.start(executable,{"--file-exit-probe",manifest,input,root.filePath("exports"),operation});
    const bool exited=probe.waitForFinished(3000);
    if (!exited) {probe.kill();probe.waitForFinished(1000);}
    Require(exited && probe.exitStatus()==QProcess::NormalExit && probe.exitCode()==0,"application exit waited for blocked file helper");
  }
  service.saveDraft("separate",input,root.filePath("exports"),{{"pitch",7}});
  Require(service.draft("separate").value("parameters").toMap().value("pitch")==7,"parameter draft lost");
  const auto voice=root.filePath("local voice.pth");Write(voice,"voice fixture");
  Require(!service.addVoiceModel(QUrl::fromLocalFile(voice).toString()),"invalid pth accepted as a compatible model");
  QSettings settings;settings.setValue("voice-library/models",QStringList{voice});service.refresh();
  Require(service.voiceModels().size()==1 && !service.voiceModels()[0].toMap().value("compatible").toBool(),"invalid model not identified");
  Require(service.filteredVoices("local voice","unavailable").size()==1 && service.filteredVoices("local voice","compatible").isEmpty(),"voice search/category ignored");
  Require(service.filteredVoices("absent","all").isEmpty(),"voice search does not filter");
  const auto validVoice=root.filePath("有效音色.pth");
  Require(QFile::copy(QString::fromUtf8(AURALIS_RVC_FIXTURES)+"/rvc-integer-rate.pth",validVoice),"checkpoint fixture unavailable");
  Require(service.addVoiceModel(QUrl::fromLocalFile(validVoice).toString()),"valid model URL rejected");
  Require(service.selectedVoicePath()==validVoice && service.filteredVoices("有效","compatible").size()==1,"valid voice selection/filter lost");
  Require(service.addVoiceModel(validVoice) && service.voiceModels().size()==2,"duplicate model registered");
  Require(service.fileName(QUrl::fromLocalFile(voice).toString())=="local voice.pth","file URL label not decoded");
  Require(!service.addVoiceModel(input),"non-model asset registered as voice");
  QFile::remove(voice);QFile::remove(validVoice);service.refresh();
  Require(service.voiceModels().size()==2 && service.selectedVoicePath().isEmpty(),"missing voice remained selectable");
  definitions.insert("separate-roformer", definitions.value("separate"));
  config.insert("services",definitions); config.insert("testMode","success");
  Write(manifest,QJsonDocument(config).toJson());service.refresh();
  Require(service.available("separate-roformer"),"validated RoFormer service not recognized");
  Require(service.submit("separate-roformer",input,root.filePath("exports"),{}),"RoFormer service request rejected");
  Wait([&]{return !service.running();});
  Require(service.activeService()=="separate-roformer" && service.taskState()=="completed" && service.outputs().size()==1,
      "RoFormer contract did not preserve service identity and verified result");
  service.saveDraft("separate-roformer",input,root.filePath("exports"),{});
  Require(service.draft("separate-roformer").value("input").toString()==input,"RoFormer draft not saved");
  QFile::remove(worker);service.refresh();
  Require(!service.available("separate"),"missing worker still reported ready");

  // Durable metadata belongs to the service, not a page. Inference and the
  // helper transport here are explicit fixtures; the Python suite checks the
  // real file helper's digest and path behavior independently.
  Write(worker,"fixture");config.insert("testMode","success");Write(manifest,QJsonDocument(config).toJson());
  settings.remove("audio-services/result-history-v1");settings.sync();
  root.mkdir("history-a");root.mkdir("history-b");
  QString recordedId;
  QVariantList recordedOutputs;
  QVariantMap recordedRequest;
  {
    auralis::LocalAudioServices recorded;
    Require(recorded.resultHistory().isEmpty(),"new history not empty");
    Require(recorded.submit("separate",input,root.filePath("history-a"),{}),"history task rejected");
    Wait([&]{return !recorded.running();});
    Require(recorded.resultHistory().size()==1 && !recorded.activeResultId().isEmpty(),"completed result not recorded");
    recordedId=recorded.activeResultId();recordedOutputs=recorded.outputs();recordedRequest=recorded.activeRequest();
    config.insert("testMode","failed");Write(manifest,QJsonDocument(config).toJson());
    Require(recorded.submit("separate",input,root.filePath("history-b"),{}),"failure history probe rejected");
    Wait([&]{return !recorded.running();});
    Require(recorded.taskState()=="failed" && recorded.outputs().isEmpty() && recorded.resultHistory().size()==1,
        "failed task published history or destroyed an old entry");
    Require(recorded.restoreResult(recordedId) && recorded.restoring(),"history restore did not start");
    Require(!recorded.submit("separate",input,root.filePath("history-b"),{}) &&
        !recorded.exportOutput(0,root.filePath("no.wav")),"restore did not block conflicting operations");
    Wait([&]{return !recorded.restoring();});
    Require(recorded.taskState()=="completed" && recorded.outputs()==recordedOutputs &&
        recorded.activeRequest()==recordedRequest && recorded.activeResultId()==recordedId,
        "restore did not recover original task context");
  }
  {
    auralis::LocalAudioServices reopened;
    Require(reopened.resultHistory().size()==1 && reopened.outputs().isEmpty(),"restart trusted files without rechecking");
    Require(reopened.restoreResult(recordedId),"restart could not read history");
    Wait([&]{return !reopened.restoring();});
    Require(reopened.outputs()==recordedOutputs && reopened.activeRequest()==recordedRequest,
        "restart restore lost original result context");
    const auto retainedState=reopened.taskState();
    Write(root.filePath("history-a/result.wav"),WaveFixture()+"changed");
    Require(reopened.restoreResult(recordedId),"changed file was not submitted for checking");
    Wait([&]{return !reopened.restoring();});
    Require(reopened.historyStatus().contains("无法找回") && reopened.outputs()==recordedOutputs &&
        reopened.taskState()==retainedState && reopened.activeRequest()==recordedRequest,
        "failed restore replaced current results");
    Write(root.filePath("history-a/result.wav"),WaveFixture());
    QFile::remove(marker);qputenv("AURALIS_TEST_FILE_BEHAVIOR","stall");
    Require(reopened.restoreResult(recordedId),"cancellable restore rejected");
    Wait([&]{return QFile::exists(marker);});
    latency.restart();reopened.cancel();
    Require(!reopened.restoring() && latency.elapsed()<500 && reopened.outputs()==recordedOutputs &&
        reopened.historyStatus().contains("取消"),"restore cancel blocked or discarded current results");
    qunsetenv("AURALIS_TEST_FILE_BEHAVIOR");
    QFile::remove(root.filePath("history-a/result.wav"));
    Require(reopened.restoreResult(recordedId),"missing-file restore did not start checker");
    Wait([&]{return !reopened.restoring();});
    Require(reopened.historyStatus().contains("无法找回") && reopened.resultHistory().size()==1,
        "missing result was trusted or its record was deleted");
  }
  Write(root.filePath("history-a/result.wav"),WaveFixture());
  {
    auralis::LocalAudioServices timedRestore(nullptr,{50,50});
    QFile::remove(marker);qputenv("AURALIS_TEST_FILE_BEHAVIOR","stall");
    Require(timedRestore.restoreResult(recordedId),"timed restore rejected");
    Wait([&]{return !timedRestore.restoring();});
    Require(timedRestore.historyStatus().contains("超时") && timedRestore.taskState()=="idle" &&
        timedRestore.outputs().isEmpty(),"restore timeout published a task or trusted files");
    qunsetenv("AURALIS_TEST_FILE_BEHAVIOR");
  }
  // Bounded metadata, unknown schemas and malformed identities cannot turn
  // an index into a directory scan or overwrite a preserved record.
  const auto savedHistory=settings.value("audio-services/result-history-v1").toByteArray();
  auto historyObject=QJsonDocument::fromJson(savedHistory).object();
  auto malformed=historyObject;
  malformed["schema"]="future.unknown.schema";
  settings.setValue("audio-services/result-history-v1",QJsonDocument(malformed).toJson());settings.sync();
  {
    auralis::LocalAudioServices futureHistory;
    Require(futureHistory.resultHistory().isEmpty() && !futureHistory.restoreResult(recordedId),
        "unknown history schema was trusted");
  }
  auto entries=historyObject.value("entries").toArray();
  auto invalidEntry=entries.first().toObject();invalidEntry["id"]="not-an-id";entries.append(invalidEntry);
  malformed=historyObject;malformed["entries"]=entries;
  settings.setValue("audio-services/result-history-v1",QJsonDocument(malformed).toJson());settings.sync();
  {
    auralis::LocalAudioServices partialHistory;
    Require(partialHistory.resultHistory().isEmpty(),"partially invalid history leaked partial entries");
  }
  QJsonArray fullHistory;
  for (int i=0;i<32;++i) {
    auto entry=historyObject.value("entries").toArray().first().toObject();
    entry["id"]=QString("00000000-0000-4000-8000-%1").arg(i+1,12,10,QChar('0'));
    fullHistory.append(entry);
  }
  historyObject["entries"]=fullHistory;
  settings.setValue("audio-services/result-history-v1",QJsonDocument(historyObject).toJson());settings.sync();
  config.insert("testMode","success");Write(manifest,QJsonDocument(config).toJson());
  {
    auralis::LocalAudioServices boundedHistory;
    Require(boundedHistory.resultHistory().size()==32,"bounded history did not load");
    Require(boundedHistory.submit("separate",input,root.filePath("history-b"),{}),"bounded history task rejected");
    Wait([&]{return !boundedHistory.running();});
    Require(boundedHistory.resultHistory().size()==32 &&
        boundedHistory.resultHistory().front().toMap().value("id")==boundedHistory.activeResultId() &&
        QFile::exists(root.filePath("history-a/result.wav")),"history limit deleted audio or lost newest record");
  }
  settings.setValue("audio-services/result-history-v1",QVariantMap{{"wrong","type"}});settings.sync();
  {
    auralis::LocalAudioServices wrongType;
    Require(wrongType.resultHistory().isEmpty() && wrongType.historyStatus().contains("损坏"),
        "wrong metadata type looked like an absent index");
  }
  const QByteArray corrupt="{invalid preserved history";
  settings.setValue("audio-services/result-history-v1",corrupt);settings.sync();
  config.insert("testMode","success");Write(manifest,QJsonDocument(config).toJson());
  {
    auralis::LocalAudioServices corruptHistory;
    Require(corruptHistory.resultHistory().isEmpty() && corruptHistory.historyStatus().contains("损坏"),
        "corrupt metadata not reported");
    Require(!corruptHistory.restoreResult(recordedId),"corrupt metadata allowed restore");
    Require(corruptHistory.submit("separate",input,root.filePath("history-b"),{}),"corrupt history blocked audio work");
    Wait([&]{return !corruptHistory.running();});
    settings.sync();
    Require(corruptHistory.taskState()=="completed" && !corruptHistory.outputs().isEmpty() &&
        settings.value("audio-services/result-history-v1").toByteArray()==corrupt,
        "corrupt metadata was overwritten or audio work failed");
    Require(corruptHistory.status().contains(corruptHistory.historyStatus()),
        "completed task hid the preserved corrupt-history warning");
  }
  std::cout << "Audio service validation, output boundary, failure, cancellation and draft checks passed\n";
}
