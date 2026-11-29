#pragma once
#include <QLockFile>
#include <QSaveFile>
#include <QSet>

namespace {
constexpr auto SharedHistoryKey="audio-services/result-history-v1";
void WriteHistoryJson(const QString& path,const QJsonObject& object) {
  QSaveFile file(path);
  Require(file.open(QIODevice::WriteOnly)&&file.write(QJsonDocument(object).toJson())>=0&&file.commit(),
          "history QA report write failed");
}
QJsonObject ReadHistoryJson(const QString& path) {
  QFile file(path);Require(file.open(QIODevice::ReadOnly),"history QA JSON missing");
  QJsonParseError error;const auto document=QJsonDocument::fromJson(file.readAll(),&error);
  Require(error.error==QJsonParseError::NoError&&document.isObject(),"history QA JSON invalid");
  return document.object();
}
QJsonArray HistoryIds(const QVariantList& rows) {
  QJsonArray ids;for(const auto& row:rows)ids.append(row.toMap().value("id").toString());return ids;
}
void HistorySettings(QCoreApplication& app,const QString& path) {
  app.setOrganizationName("Stellaria Audio Service Tests");app.setApplicationName("history-concurrency");
  QSettings::setDefaultFormat(QSettings::IniFormat);
  QSettings::setPath(QSettings::IniFormat,QSettings::UserScope,path);
}
int HistoryWriter(QCoreApplication& app,const QString& path) {
  const auto spec=ReadHistoryJson(path);
  Require(spec.value("schema")=="auralis.test-history-writer.v1","not a history QA specification");
  HistorySettings(app,spec.value("preferences").toString());
  qputenv("AURALIS_LOCAL_SERVICES_CONFIG",spec.value("config").toString().toUtf8());
  qunsetenv("AURALIS_TEST_FILE_BEHAVIOR");
  auralis::LocalAudioServices service;
  const auto loaded=HistoryIds(service.resultHistory());
  WriteHistoryJson(spec.value("ready").toString(),{{"pid",app.applicationPid()},{"loaded",loaded}});
  Wait([&]{return QFile::exists(spec.value("gate").toString());});
  Require(service.submit("separate",spec.value("input").toString(),spec.value("output").toString(),{}),
          "history writer fixture rejected");
  Wait([&]{return !service.running();});
  Require(service.taskState()=="completed"&&service.outputs().size()==1,"history writer fixture not completed");
  WriteHistoryJson(spec.value("report").toString(),{{"pid",app.applicationPid()},{"loaded",loaded},
      {"taskState",service.taskState()},{"resultId",service.activeResultId()},{"status",service.status()},
      {"historyStatus",service.historyStatus()},{"historyIds",HistoryIds(service.resultHistory())},
      {"outputs",QJsonArray::fromVariantList(service.outputs())}});
  return 0;
}
int TestHistoryConcurrency(QCoreApplication& app,const QString& evidence) {
  QTemporaryDir temporary;
  const auto directory=evidence.isEmpty()?temporary.path():QFileInfo(evidence).absoluteFilePath();
  Require(!directory.isEmpty(),"history QA temporary directory unavailable");
  if(!evidence.isEmpty())Require(!QFile::exists(directory)&&QDir().mkpath(directory),"history QA evidence directory must be new");
  QDir root(directory);root.mkpath("preferences");root.mkpath("basicx/basicx_workload");
  const auto executable=app.applicationFilePath(),client=root.filePath("client.fixture"),worker=root.filePath("worker.fixture");
  const auto input=root.filePath("input.wav"),config=root.filePath("config.json");
  Write(client,"synthetic client fixture; no BasicX or model is executed");Write(worker,"synthetic worker fixture");
  Write(input,WaveFixture());Write(root.filePath("basicx/basicx_workload/process_client.py"),"synthetic SDK fixture");
  WriteHistoryJson(config,{{"schema","auralis.local-audio-services.v1"},{"python",executable},
      {"client",client},{"worker",worker},{"basicxServer",executable},{"ffmpeg",executable},
      {"basicxPython",root.filePath("basicx")},{"testMode","success"},
      {"services",QJsonObject{{"separate",QJsonObject{{"python",executable},{"validated",true},{"requiredFiles",QJsonArray{input}}}}}}});
  HistorySettings(app,root.filePath("preferences"));
  qputenv("AURALIS_LOCAL_SERVICES_CONFIG",config.toUtf8());
  QSettings settings;settings.setValue("unrelated/sentinel","preserve-me");settings.sync();
  struct Writer {QProcess process;QString ready,gate,report,output,log;};
  auto launch=[&](const QString& name,const QString& commonGate=QString()) {
    auto writer=std::make_unique<Writer>();root.mkdir(name);QDir folder(root.filePath(name));folder.mkdir("outputs");
    writer->ready=folder.filePath("ready.json");writer->gate=commonGate.isEmpty()?folder.filePath("release"):commonGate;
    writer->report=folder.filePath("report.json");writer->output=folder.filePath("outputs");writer->log=folder.filePath("process.log");
    const auto spec=folder.filePath("spec.json");
    WriteHistoryJson(spec,{{"schema","auralis.test-history-writer.v1"},{"preferences",root.filePath("preferences")},
        {"config",config},{"input",input},{"output",writer->output},{"ready",writer->ready},{"gate",writer->gate},{"report",writer->report}});
    writer->process.setProcessChannelMode(QProcess::MergedChannels);
    writer->process.start(executable,{"--history-writer",spec});
    Wait([&]{return QFile::exists(writer->ready)||writer->process.state()==QProcess::NotRunning;});
    if(!QFile::exists(writer->ready))Write(writer->log,writer->process.readAll());
    Require(QFile::exists(writer->ready),"history writer did not reach read barrier");return writer;
  };
  auto finish=[&](Writer& writer) {
    Wait([&]{return writer.process.state()==QProcess::NotRunning;});
    Write(writer.log,writer.process.readAll());
    Require(writer.process.exitStatus()==QProcess::NormalExit&&writer.process.exitCode()==0,"history writer process failed");
    return ReadHistoryJson(writer.report);
  };
  auto readIndex=[&] {
    settings.sync();Require(settings.status()==QSettings::NoError,"shared history settings read failed");
    QJsonParseError error;const auto object=QJsonDocument::fromJson(settings.value(SharedHistoryKey).toByteArray(),&error).object();
    Require(error.error==QJsonParseError::NoError&&object.value("schema")=="auralis.result-history.v1","concurrent index corrupt");
    const auto entries=object.value("entries").toArray();QSet<QString> ids;
    for(const auto& entry:entries){const auto id=entry.toObject().value("id").toString();Require(!id.isEmpty()&&!ids.contains(id),"duplicate or missing history ID");ids.insert(id);}
    auralis::LocalAudioServices reader;
    Require(reader.resultHistory().size()==entries.size()&&entries.size()<=32,"saved index violates service schema or capacity");
    Require(settings.value("unrelated/sentinel").toString()=="preserve-me","history writer overwrote unrelated preferences");
    return ids;
  };
  auto saved=[&](const QJsonObject& report){return report.value("historyStatus").toString().startsWith(QStringLiteral("已保留最近"));};
  QJsonArray cases;
  // Both processes have cached an empty history. The second commit must reread
  // the first writer's entry rather than overwrite it from its initial snapshot.
  auto a=launch("stale-a"),b=launch("stale-b");
  Require(ReadHistoryJson(a->ready).value("loaded").toArray().isEmpty()&&ReadHistoryJson(b->ready).value("loaded").toArray().isEmpty(),"stale-read setup invalid");
  Write(a->gate,"release");const auto ar=finish(*a);Write(b->gate,"release");const auto br=finish(*b);
  Require(ar.value("status").toString()==QStringLiteral("处理完成 · 1 个结果已导出")&&br.value("status").toString()==ar.value("status").toString(),
          "ordinary completed status changed when history saved");
  const auto aid=ar.value("resultId").toString(),bid=br.value("resultId").toString();
  auto ids=readIndex();Require(saved(ar)&&saved(br)&&ids.size()==2&&ids.contains(aid)&&ids.contains(bid),"stale writer lost another process's record");
  cases.append(QJsonObject{{"name","two live stale readers commit sequentially"},{"passed",true},{"records",ids.size()}});
  // Actual parallel processes share a release barrier. A zero-wait lock may
  // serialize both writes or reject one; it must never silently lose a claimed save.
  const auto raceGate=root.filePath("race-release");auto c=launch("race-c",raceGate),d=launch("race-d",raceGate);
  Require(ReadHistoryJson(c->ready).value("loaded").toArray().size()==2&&ReadHistoryJson(d->ready).value("loaded").toArray().size()==2,"parallel-read setup invalid");
  Write(raceGate,"release both");const auto cr=finish(*c),dr=finish(*d);ids=readIndex();
  int accepted=0,rejected=0;
  for(const auto& report:{cr,dr}){
    const auto id=report.value("resultId").toString();
    if(saved(report)){++accepted;Require(ids.contains(id),"writer claimed a saved entry that disappeared");}
    else {++rejected;Require(report.value("historyStatus").toString().contains(QStringLiteral("另一个实例"))&&!ids.contains(id),"lock loser did not report save conflict accurately");}
    Require(QFile::exists(report.value("outputs").toArray().first().toObject().value("path").toString()),"parallel metadata write removed result file");
  }
  Require(accepted>=1&&accepted+rejected==2&&ids.size()==2+accepted&&ids.contains(aid)&&ids.contains(bid),"parallel writes lost prior history");
  cases.append(QJsonObject{{"name","parallel commit barrier"},{"passed",true},{"saved",accepted},{"explicitLockConflicts",rejected}});
  // A real lock held in this process forces the other process's conflict path.
  const auto before=settings.value(SharedHistoryKey).toByteArray();const auto previousIds=ids;
  QLockFile held(settings.fileName()+QStringLiteral(".result-history.lock"));Require(held.tryLock(0),"cannot hold deterministic conflict lock");
  auto e=launch("locked-e");Write(e->gate,"release");const auto er=finish(*e);settings.sync();
  Require(!saved(er)&&er.value("historyStatus").toString().contains(QStringLiteral("另一个实例"))&&settings.value(SharedHistoryKey).toByteArray()==before,
          "lock conflict overwrote index or falsely claimed a save");
  Require(er.value("status").toString().contains(er.value("historyStatus").toString()),
          "completed task status hides failed history-save warning");
  const auto unindexedOutput=er.value("outputs").toArray().first().toObject().value("path").toString();
  Require(QFile::exists(unindexedOutput),"history conflict deleted completed output");held.unlock();
  auto f=launch("after-unlock-f");Write(f->gate,"release");const auto fr=finish(*f);ids=readIndex();
  Require(saved(fr)&&ids.size()==previousIds.size()+1&&ids.contains(fr.value("resultId").toString())&&
          !ids.contains(er.value("resultId").toString())&&QFile::exists(unindexedOutput),"new writer failed after lock release or erased unindexed output");
  for(const auto& id:previousIds)Require(ids.contains(id),"lock recovery lost previous records");
  cases.append(QJsonObject{{"name","held lock rejects metadata only, then unlock permits new save"},{"passed",true},{"completedOutputRetained",true},{"oldIndexUnchangedDuringConflict",true}});
  WriteHistoryJson(root.filePath("validation.json"),{{"type","real multiprocess LocalAudioServices metadata writes; synthetic inference and file transport; no BasicX/models/native UI"},
      {"passed",true},{"cases",cases},{"sentinelPreserved",true},{"finalRecords",ids.size()},{"settingsFile",settings.fileName()}});
  std::cout<<"History concurrency: 3 cases passed; real writer processes, no models or BasicX\n";
  return 0;
}
}
