#pragma once
#include <QGuiApplication>
#include <QAudioDecoder>
#include <QAudioDevice>
#include <QAudioOutput>
#include <QMediaDevices>
#include <QMediaPlayer>
#include <QStandardPaths>
#include <cmath>

namespace auralis {
// Test-only access keeps silent automation out of the product's UI contract.
struct LocalAudioPreviewTestAccess {
  static void mute(LocalAudioServices& s) { s.ensurePreviewPlayer(); s.previewAudio_->setMuted(true); }
  static QUrl source(LocalAudioServices& s) { return s.player_->source(); }
  static size_t cache(LocalAudioServices& s) { return s.previewCache_.size(); }
  static void result(LocalAudioServices& s,const QString& path) {
    s.outputs_={QVariantMap{{"name",QFileInfo(path).fileName()},{"path",path}}};
  }
};
}
int TestAudioPreview(int argc,char** argv) {
  QGuiApplication app(argc,argv);
  const auto device=QMediaDevices::defaultAudioOutput();
  auto ffmpeg=qEnvironmentVariable("AURALIS_TEST_FFMPEG");
  if (ffmpeg.isEmpty()) ffmpeg=QStandardPaths::findExecutable("ffmpeg");
  if (ffmpeg.isEmpty() || device.isNull()) { std::cerr << "SKIP: FFmpeg/default output unavailable\n"; return 77; }
  QTemporaryDir temporary;
  Require(temporary.isValid(),"preview test directory unavailable");
  app.setOrganizationName("Stellaria Preview Tests");app.setApplicationName("isolated");
  QSettings::setDefaultFormat(QSettings::IniFormat);
  QSettings::setPath(QSettings::IniFormat,QSettings::UserScope,temporary.path());
  const auto manifest=temporary.filePath("config.json");
  Write(manifest,QJsonDocument(QJsonObject{{"schema","auralis.local-audio-services.v1"},{"ffmpeg",ffmpeg}}).toJson());
  qputenv("AURALIS_LOCAL_SERVICES_CONFIG",manifest.toUtf8());
  auto pump=[](int ms) { QElapsedTimer t;t.start();while(t.elapsed()<ms){QCoreApplication::processEvents(QEventLoop::AllEvents,20);QThread::msleep(5);} };
  auto decode=[&](const QUrl& source) {
    QAudioDecoder decoder; QAudioBuffer buffer; bool failed=false;
    QObject::connect(&decoder,&QAudioDecoder::bufferReady,&app,[&]{if(!buffer.isValid()) buffer=decoder.read();});
    QObject::connect(&decoder,QOverload<QAudioDecoder::Error>::of(&QAudioDecoder::error),&app,[&]{failed=true;});
    decoder.setSource(source);decoder.start();
    Wait([&]{return buffer.isValid()||failed;});decoder.stop();
    Require(!failed && buffer.isValid(),"played source failed silent decode");
    auto format=buffer.format();format.setChannelConfig(device.channelConfiguration());
    Require(device.isFormatSupported(format),"played source has unsupported renderer format");
    bool nonzero=false;
    const auto* samples=buffer.constData<char>();
    for(int i=0;i<buffer.sampleCount();++i) {
      const float value=buffer.format().normalizedSampleValue(samples+i*buffer.format().bytesPerSample());
      Require(std::isfinite(value),"non-finite preview samples");nonzero|=std::abs(value)>0.001;
    }
    Require(nonzero,"preview unexpectedly silent");
    return buffer.format();
  };
  struct Fixture {const char* name;int rate,channels;const char* codec;};
  const Fixture fixtures[]={{"22k.wav",22050,1,"pcm_s16le"},{"32k.wav",32000,1,"pcm_s16le"},
    {"44k.wav",44100,2,"pcm_s16le"},{"48k.wav",48000,1,"pcm_s16le"},{"96k.wav",96000,2,"pcm_s16le"},
    {"sample.flac",44100,1,"flac"},{"sample.mp3",44100,2,"libmp3lame"},
    {"sample.m4a",48000,1,"aac"},{"sample.ogg",48000,2,"libvorbis"}};
  QStringList paths,temporaryPreviews;
  auto digest=[](const QString& path){QFile f(path);Require(f.open(QIODevice::ReadOnly),"hash input unavailable");return QCryptographicHash::hash(f.readAll(),QCryptographicHash::Sha256);};
  {
    auralis::LocalAudioServices service;
    using Access=auralis::LocalAudioPreviewTestAccess;
    Access::mute(service); // Set before ANY play call: never emit audible test audio.
    for(const auto& fixture:fixtures) {
      const auto path=temporary.filePath(QString::fromUtf8(fixture.name));paths.append(path);
      QProcess generator;
      generator.start(ffmpeg,{"-nostdin","-hide_banner","-loglevel","error","-y","-f","lavfi","-i",
        QString("sine=frequency=440:sample_rate=%1:duration=2").arg(fixture.rate),"-ac",QString::number(fixture.channels),"-c:a",fixture.codec,path});
      Require(generator.waitForFinished(10000)&&generator.exitCode()==0,"audio fixture generation failed");
      const auto before=digest(path);
      service.toggleInputPreview(path);
      Wait([&]{return !service.previewPreparing();});
      Wait([&]{return service.previewPlaying() && service.previewPosition()>0;});
      const auto played=Access::source(service); const auto format=decode(played);
      Require(service.previewingInput(),"original playback ownership lost");
      if(fixture.rate<device.minimumSampleRate()||fixture.rate>device.maximumSampleRate()) {
        Require(played.toLocalFile()!=path,"unsupported sample rate played directly");
        Require(format.sampleRate()==device.preferredFormat().sampleRate(),"preview not adapted to device preference");
      }
      if(played.toLocalFile()!=path) temporaryPreviews.append(played.toLocalFile());
      Require(digest(path)==before,"original modified by preview");
      Require(Access::cache(service)<=2,"unbounded preview cache");
      service.toggleInputPreview(path);Require(!service.previewPlaying(),"pause failed");
      service.seekPreview(600);service.toggleInputPreview(path);
      Wait([&]{return service.previewPlaying();});
      std::cout << fixture.name << ": muted playback, supported format " << format.sampleRate() << " Hz; "
                << (played.toLocalFile()==path?"direct":"temporary preview") << "; input SHA unchanged\n";
      service.stopPreview();
    }
    // Existing result entry and original share preparation/playback without resetting task data.
    Access::result(service,paths[1]);service.togglePreview(0);
    Wait([&]{return !service.previewPreparing()&&service.previewPlaying()&&service.previewPosition()>0;});
    decode(Access::source(service));Require(service.previewIndex()==0,"result ownership lost");
    service.toggleInputPreview(paths[0]);
    Wait([&]{return !service.previewPreparing()&&service.previewPlaying();});
    Require(service.outputs().size()==1,"preview cleared task results");
    service.stopPreview();
    service.toggleInputPreview(paths[4]);service.stopPreview();pump(250);
    Require(!service.previewPreparing()&&!service.previewPlaying(),"cancelled preparation played late");
    service.toggleInputPreview(paths[0]);
    Wait([&]{return !service.previewPreparing()&&service.previewPlaying()&&service.previewPosition()>0;});
    decode(Access::source(service));service.stopPreview();
    service.toggleInputPreview(paths[0]);service.toggleInputPreview(paths[1]);
    Wait([&]{return !service.previewPreparing()&&service.previewPlaying();});
    Require(Access::source(service).toLocalFile()!=paths[0],"superseded source played");
    const auto broken=temporary.filePath("broken.wav");Write(broken,"not audio");
    service.toggleInputPreview(broken);Wait([&]{return !service.previewPreparing();});pump(100);
    Require(!service.previewPlaying()&&service.previewStatus().contains(QStringLiteral("无法解码")),"bad audio not reported");
    service.toggleInputPreview(paths[3]);
    Wait([&]{return !service.previewPreparing()&&service.previewPlaying();});
    Require(service.outputs().size()==1,"failed preview removed old results");
    service.toggleInputPreview(temporary.filePath("missing.wav"));
    Require(!service.previewPlaying()&&!service.previewPreparing(),"missing source left previous playback running");
    service.stopPreview();
  }
  pump(150);
  for(const auto& path:temporaryPreviews) Require(!QFile::exists(path),"temporary preview leaked");
  std::cout << "9 formats + shared result playback + pause/seek + cancellation/supersession/error recovery + bounded cleanup: PASS (muted; no human audibility assertion)\n";
  return 0;
}
