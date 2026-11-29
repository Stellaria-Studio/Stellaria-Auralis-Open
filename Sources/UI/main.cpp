#include "AuralisProductModel.h"
#include "WindowDiagnostics.h"

#include <QGuiApplication>
#include <QFont>
#include <QImage>
#include <QIcon>
#include <QQuickWindow>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QTimer>
#include <QDebug>
#include <QColor>
#include <QMap>
#include <QSettings>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QTemporaryDir>
#include <memory>
#include <cmath>

#ifdef Q_OS_MACOS
void ConfigureAuralisMacWindow(QWindow* window, QObject* theme);
#endif

int main(int argc, char *argv[]) {
  QQuickStyle::setStyle(QStringLiteral("Basic"));
  QGuiApplication application(argc, argv);
#ifdef Q_OS_MACOS
  QFont productFont(QStringLiteral("PingFang SC"));
  productFont.setPixelSize(13);
  application.setFont(productFont);
#endif
  QCoreApplication::setOrganizationName(QStringLiteral("Stellaria Studio"));
  QCoreApplication::setApplicationName(QStringLiteral("Stellaria Auralis"));
  QCoreApplication::setApplicationVersion(QStringLiteral("0.2.0"));
  QGuiApplication::setWindowIcon(
      QIcon(QStringLiteral(":/Resources/Icons/AuralisOne.png")));

  const auto arguments = application.arguments();
  const bool headerSmoke = arguments.contains(QStringLiteral("--header-smoke"));
  const bool coverSmoke = arguments.contains(QStringLiteral("--cover-workflow-smoke"));
  std::unique_ptr<QTemporaryDir> uiPreferences;
  if (headerSmoke || coverSmoke || arguments.contains(QStringLiteral("--ui-check"))) {
    uiPreferences = std::make_unique<QTemporaryDir>();
    if (!uiPreferences->isValid()) return 4;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, uiPreferences->path());
  }
  if (coverSmoke) {
    // UI-only metadata fixture: no inferred audio, real settings or model run.
    const QJsonObject record{{"id","ea834917-1450-4ac4-b08b-14d48c0af137"},
        {"service","separate"},{"completedAt","2026-11-05T00:00:00.000Z"},
        {"directory",uiPreferences->path()},
        {"request",QJsonObject{{"input",uiPreferences->filePath("input.wav")},
            {"outputDirectory",uiPreferences->path()},{"parameters",QJsonObject{}}}},
        {"outputs",QJsonArray{QJsonObject{{"name","result.wav"},{"path",uiPreferences->filePath("result.wav")},
            {"size",100},{"sha256",QString(64,'a')}}}}};
    QSettings settings;
    settings.setValue("audio-services/result-history-v1",QJsonDocument(QJsonObject{
        {"schema","auralis.result-history.v1"},{"entries",QJsonArray{record}}}).toJson(QJsonDocument::Compact));
  }
  auralis::AuralisProductModel product;
  if (headerSmoke) product.setCurrentPage(QStringLiteral("home"));
  const bool interactionSmoke = arguments.contains(QStringLiteral("--interaction-smoke"));
  if (interactionSmoke) product.setCurrentPage(QStringLiteral("production"));
  if (coverSmoke) product.setCurrentPage(QStringLiteral("cover"));
  const int pageIndex = arguments.indexOf(QStringLiteral("--page"));
  if (pageIndex >= 0 && pageIndex + 1 < arguments.size())
    product.setCurrentPage(arguments[pageIndex + 1]);
  const int previewThemeIndex = arguments.indexOf(QStringLiteral("--preview-theme"));
  const bool previewTheme = previewThemeIndex >= 0 && previewThemeIndex + 1 < arguments.size();
  const bool previewDark = previewTheme && arguments[previewThemeIndex + 1] == QStringLiteral("dark");
  // Keep the real selector in sync when the preview uses disposable preferences.
  if (previewTheme && uiPreferences) product.appearance()->setDarkMode(previewDark);
  QQmlApplicationEngine engine;
  engine.rootContext()->setContextProperty(QStringLiteral("Auralis"), &product);
  QObject::connect(&engine, &QQmlApplicationEngine::objectCreationFailed,
                   &application, [] { QCoreApplication::exit(1); },
                   Qt::QueuedConnection);
  engine.loadFromModule(QStringLiteral("Stellaria.Auralis"),
                        QStringLiteral("Main"));
  if (arguments.contains(QStringLiteral("--preview-sky"))) {
    if (auto* theme = engine.singletonInstance<QObject*>(QStringLiteral("Stellaria.StyleKit"), QStringLiteral("StellariaTheme")))
      theme->setProperty("starfieldPreview", true);
  }
  if (previewTheme && !uiPreferences) {
    if (auto* theme = engine.singletonInstance<QObject*>(QStringLiteral("Stellaria.StyleKit"), QStringLiteral("StellariaTheme")))
      theme->setProperty("darkMode", previewDark);
  }
  if (!engine.rootObjects().isEmpty())
    startWindowDiagnostics(qobject_cast<QQuickWindow*>(engine.rootObjects().front()),
        engine.singletonInstance<QObject*>(QStringLiteral("Stellaria.StyleKit"), QStringLiteral("StellariaTheme")), arguments);
#ifdef Q_OS_MACOS
  if (!engine.rootObjects().isEmpty())
    if (auto* window = qobject_cast<QQuickWindow*>(engine.rootObjects().front()))
      {
        auto* theme = engine.singletonInstance<QObject*>(QStringLiteral("Stellaria.StyleKit"), QStringLiteral("StellariaTheme"));
        const auto applyAppearance = [window, theme] {
          ConfigureAuralisMacWindow(window, theme);
        };
        applyAppearance();
        auto* appearanceTimer = new QTimer(window);
        appearanceTimer->setSingleShot(true);
        QObject::connect(appearanceTimer, &QTimer::timeout, window, applyAppearance);
        const auto refreshAppearance = [appearanceTimer] { appearanceTimer->start(0); };
        QObject::connect(window, &QQuickWindow::colorChanged, window, refreshAppearance);
        QObject::connect(window, &QQuickWindow::widthChanged, window, refreshAppearance);
        refreshAppearance();
      }
#endif
  if (headerSmoke) {
    const QStringList pages = {"home", "works", "cover", "singer", "transcribe", "compose", "production", "tts", "timeline", "graph", "realtime", "models", "tune", "training", "settings", "components", "character", "studio"};
    struct HeaderCheck { int index = 0; bool ok = true; QPointF origin; double baseline = 0; };
    auto state = std::make_shared<HeaderCheck>();
    auto* timer = new QTimer(&application);
    timer->setInterval(100);
    QObject::connect(timer, &QTimer::timeout, &application, [&, state, timer, pages] {
      const auto find = [](auto&& self, QQuickItem* parent, const QString& name) -> QQuickItem* {
        if (!parent || !parent->isVisible()) return nullptr;
        if (parent->objectName() == name) return parent;
        for (auto* child : parent->childItems()) if (auto* found = self(self, child, name)) return found;
        return nullptr;
      };
      auto* window = engine.rootObjects().isEmpty() ? nullptr : qobject_cast<QQuickWindow*>(engine.rootObjects().front());
      auto* header = find(find, window ? window->contentItem() : nullptr, QStringLiteral("pageHeader"));
      auto* heading = find(find, header, QStringLiteral("pageHeading"));
      const auto origin = header ? header->mapToScene(QPointF()) : QPointF();
      const double baseline = origin.y() + (header ? header->property("titleBaseline").toDouble() : 0);
      if (state->index == 0) { state->origin = origin; state->baseline = baseline; }
      const bool valid = header && heading && header->height() >= 64 &&
          heading->property("font").value<QFont>().pixelSize() == 28 &&
          std::abs(origin.x() - state->origin.x()) <= .5 && std::abs(origin.y() - state->origin.y()) <= .5 &&
          std::abs(baseline - state->baseline) <= .5;
      qInfo() << "Page header" << pages[state->index] << origin << "baseline" << baseline << (valid ? "PASS" : "FAIL");
      state->ok = state->ok && valid;
      if (++state->index >= pages.size()) {
        timer->stop();
        qInfo() << "All 18 page headers / origin, baseline and typography:" << (state->ok ? "PASS" : "FAIL");
        application.exit(state->ok ? 0 : 3); return;
      }
      product.setCurrentPage(pages[state->index]);
    });
    timer->start();
  }
  if (interactionSmoke) {
    QTimer::singleShot(300, &application, [&] {
      const auto findItem = [](auto&& self, QQuickItem* parent, const QString& name) -> QQuickItem* {
        if (!parent) return nullptr;
        if (parent->objectName() == name) return parent;
        for (auto* child : parent->childItems())
          if (auto* found = self(self, child, name)) return found;
        return nullptr;
      };
      auto* window = engine.rootObjects().isEmpty() ? nullptr : qobject_cast<QQuickWindow*>(engine.rootObjects().front());
      auto* view = findItem(findItem, window ? window->contentItem() : nullptr, QStringLiteral("vocalProduction"));
      auto* modes = findItem(findItem, view, QStringLiteral("processingModes"));
      bool ok = modes && view->property("mode").toInt() == 2;
      for (int index : {1, 2, 0}) {
        QObject* button = findItem(findItem, modes, QStringLiteral("segment-%1").arg(index));
        if (!button) { ok = false; break; }
        button->setProperty("checked", true);
        QCoreApplication::processEvents();
        ok = ok && view->property("mode").toInt() == index;
        for (int other = 0; other < 3; ++other) {
          QObject* peer = findItem(findItem, modes, QStringLiteral("segment-%1").arg(other));
          ok = ok && peer && peer->property("checked").toBool() == (other == index);
        }
      }
      product.setCurrentPage(QStringLiteral("realtime"));
      QCoreApplication::processEvents();
      auto* play = findItem(findItem, window ? window->contentItem() : nullptr, QStringLiteral("transportPlay"));
      auto* feedback = findItem(findItem, play, QStringLiteral("buttonFeedback"));
      auto* theme = engine.singletonInstance<QObject*>(QStringLiteral("Stellaria.StyleKit"), QStringLiteral("StellariaTheme"));
      bool feedbackOk = feedback && theme;
      if (feedbackOk) {
        theme->setProperty("reducedMotion", false);
        theme->setProperty("lowPower", false);
        theme->setProperty("audioBusy", false);
        theme->setProperty("windowActive", true);
        QCoreApplication::processEvents();
        const bool subtle = theme->property("subtleFeedback").toBool();
        feedbackOk = theme->property("cardTilt").toDouble() == (subtle ? 0 : 9) &&
            theme->property("cardLift").toDouble() == (subtle ? 0 : 12) &&
            feedback->property("feedbackActive").toBool() == !subtle;
        for (const auto& gate : {QStringLiteral("lowPower"), QStringLiteral("reducedMotion"), QStringLiteral("audioBusy")}) {
          QMetaObject::invokeMethod(feedback, "pulse");
          feedbackOk = feedbackOk && feedback->property("rippleRunning").toBool() == !subtle;
          theme->setProperty(gate.toUtf8().constData(), true);
          QCoreApplication::processEvents();
          feedbackOk = feedbackOk && !feedback->property("feedbackActive").toBool() &&
              !feedback->property("rippleRunning").toBool();
          theme->setProperty(gate.toUtf8().constData(), false);
        }
        QMetaObject::invokeMethod(feedback, "pulse");
        theme->setProperty("windowActive", false);
        QCoreApplication::processEvents();
        feedbackOk = feedbackOk && !feedback->property("feedbackActive").toBool() &&
            !feedback->property("rippleRunning").toBool();
      }
      bool themeOk = theme != nullptr;
      const auto luminance = [](const QColor& color) {
        const auto linear = [](double v) { return v <= .04045 ? v / 12.92 : std::pow((v + .055) / 1.055, 2.4); };
        return .2126 * linear(color.redF()) + .7152 * linear(color.greenF()) + .0722 * linear(color.blueF());
      };
      double minimumContrast = 100;
      if (theme) {
        product.setCurrentPage(QStringLiteral("production"));
        QCoreApplication::processEvents();
        auto* contrastView = findItem(findItem, window ? window->contentItem() : nullptr, QStringLiteral("vocalProduction"));
        if (contrastView) contrastView->setProperty("mode",0);
        QCoreApplication::processEvents();
        auto* group = findItem(findItem, window ? window->contentItem() : nullptr, QStringLiteral("processingModes"));
        auto* selected = findItem(findItem, group, QStringLiteral("segment-0"));
        auto* selectedText = selected ? selected->property("contentItem").value<QQuickItem*>() : nullptr;
        // Approved light baseline from bcdcb6e; prevent dark palette work leaking into light mode.
        const QMap<QString, QColor> approvedLight = {
            {"window", QColor("#edf0f8")},
            {"backgroundStart", QColor("#e6e4fa")},
            {"backgroundMiddle", QColor("#eef1f9")},
            {"backgroundEnd", QColor("#eeeaf6")},
            {"backgroundBloom", QColor("#72f4dbe8")},
            {"ink", QColor("#292d38")},
            {"secondary", QColor("#4e586a")},
            {"muted", QColor("#596274")},
            {"disabled", QColor("#9b9ead")},
            {"accent", QColor("#6946c6")},
            {"accentFill", QColor("#7050cb")},
            {"tintText", QColor("#ffffff")},
            {"accentSoft", QColor("#e4def6")},
            {"accentSelected", QColor("#d5c9f4")},
            {"surface", QColor("#b0eef0f8")},
            {"solidSurface", QColor("#eeeef7")},
            {"surfaceHover", QColor("#edf0fa")},
            {"raisedSurface", QColor("#f8f7fc")},
            {"line", QColor("#dcffffff")},
            {"separator", QColor("#d1d5e2")},
            {"input", QColor("#e5e7f2")},
            {"inputHover", QColor("#f6f4ff")},
            {"inputBorder", QColor("#c8c6d9")},
            {"popup", QColor("#fbfaff")},
            {"selection", QColor("#dcd1f7")},
            {"selectedText", QColor("#39265c")},
            {"sidebar", QColor("#9ce0e5f0")},
            {"navSelected", QColor("#d9ffffff")},
            {"navHover", QColor("#66ffffff")},
            {"scrollThumb", QColor("#858993")},
            {"scrollPressed", QColor("#626b7e")},
            {"scrollTrack", QColor("#2bffffff")},
            {"success", QColor("#277555")},
            {"successSurface", QColor("#e6f5ed")},
            {"warning", QColor("#8c5717")},
            {"warningSurface", QColor("#fff2de")},
            {"danger", QColor("#b92d52")},
            {"dangerSurface", QColor("#f7e2e8")},
            {"info", QColor("#287b9d")},
            {"infoSurface", QColor("#e0eff6")},
            {"rose", QColor("#a63486")},
            {"roseSurface", QColor("#f4def0")},
            {"voiceTop", QColor("#b5afd3")},
            {"voiceMiddle", QColor("#a19abc")},
            {"voiceBottom", QColor("#716e88")},
            {"pointerLight", QColor("#ffffff")},
            {"artMuted", QColor("#e3dfed")},
            {"artLine", QColor("#faffffff")},
            {"playStart", QColor("#744ee5")},
            {"playEnd", QColor("#9e40d8")}
        };
        for (bool dark : {false, true, false, true}) {
          theme->setProperty("darkMode", dark);
          QCoreApplication::processEvents();
          themeOk = themeOk && theme->property("graphitePalette").toBool() == dark;
          if (!dark) {
            for (auto it = approvedLight.cbegin(); it != approvedLight.cend(); ++it) {
              const bool matches = theme->property(it.key().toUtf8().constData()).value<QColor>() == it.value();
              if (!matches) qWarning() << "Approved light color changed:" << it.key();
              themeOk = themeOk && matches;
            }
          }
          const QColor selectedColor = selectedText ? selectedText->property("color").value<QColor>() : QColor();
          themeOk = themeOk && selectedColor == QColor(Qt::white);
          if (selectedColor != QColor(Qt::white)) qWarning() << "Selected label color" << dark << selectedColor;
          for (const char* background : {"solidSurface", "raisedSurface", "input", "accentSoft"}) {
            for (const char* foreground : {"ink", "secondary", "muted", "accent"}) {
              const double a = luminance(theme->property(background).value<QColor>());
              const double b = luminance(theme->property(foreground).value<QColor>());
              const double contrast = (std::max(a, b) + .05) / (std::min(a, b) + .05);
              minimumContrast = std::min(minimumContrast, contrast);
              themeOk = themeOk && contrast >= 4.5;
            }
          }
          const double infoBackground = luminance(theme->property("infoSurface").value<QColor>());
          const double infoText = luminance(theme->property("info").value<QColor>());
          const double auditionContrast = (std::max(infoBackground, infoText) + .05) / (std::min(infoBackground, infoText) + .05);
          if (dark) themeOk = themeOk && auditionContrast >= 4.5;
          if (dark) {
            const auto underlay = theme->property("solidSurface").value<QColor>();
            const auto foreground = theme->property("muted").value<QColor>();
            const auto pointer = theme->property("pointerLight").value<QColor>();
            for (const char* role : {"surface", "surfaceHover", "raisedSurface", "input", "accentSoft"}) {
              const auto tint = theme->property(role).value<QColor>();
              const auto base = QColor::fromRgbF(tint.redF() * tint.alphaF() + underlay.redF() * (1 - tint.alphaF()),
                                                 tint.greenF() * tint.alphaF() + underlay.greenF() * (1 - tint.alphaF()),
                                                 tint.blueF() * tint.alphaF() + underlay.blueF() * (1 - tint.alphaF()));
              QVariant alpha;
              const bool invoked = QMetaObject::invokeMethod(theme, "readableGlowOpacity", Q_RETURN_ARG(QVariant, alpha),
                  Q_ARG(QVariant, QVariant(tint)), Q_ARG(QVariant, QVariant(.20)), Q_ARG(QVariant, QVariant(foreground)));
              const double amount = alpha.toDouble();
              const auto lit = QColor::fromRgbF(base.redF() * (1 - amount) + pointer.redF() * amount,
                                                base.greenF() * (1 - amount) + pointer.greenF() * amount,
                                                base.blueF() * (1 - amount) + pointer.blueF() * amount);
              const double contrast = (luminance(foreground) + .05) / (luminance(lit) + .05);
              themeOk = themeOk && invoked && amount >= 0 && amount <= .20 && contrast >= 4.5;
            }
          }
        }
        theme->setProperty("darkMode", product.appearance()->darkMode());
      }
      // Product feedback is intentionally independent of the experimental sky palette.
      if (theme) {
        theme->setProperty("windowActive", true);
        theme->setProperty("reducedMotion", false);
        theme->setProperty("lowPower", false);
        theme->setProperty("audioBusy", false);
        QCoreApplication::processEvents();
        auto* panelField = findItem(findItem, window ? window->contentItem() : nullptr, QStringLiteral("panelPointerField"));
        bool combinedOk = theme->property("combinedFeedback").toBool() && panelField &&
            panelField->property("trackingEnabled").toBool() && panelField->property("cardGlow").toBool() &&
            panelField->property("strength").toDouble() <= .0321 &&
            !theme->property("pointerFeedbackEnabled").toBool() && theme->property("pressScale").toDouble() == 1;
        for (const char* gate : {"reducedMotion", "lowPower", "audioBusy"}) {
          theme->setProperty(gate, true);
          QCoreApplication::processEvents();
          combinedOk = combinedOk && panelField && !panelField->property("trackingEnabled").toBool() && !panelField->property("samplePending").toBool();
          theme->setProperty(gate, false);
        }
        theme->setProperty("windowActive", false);
        QCoreApplication::processEvents();
        combinedOk = combinedOk && panelField && !panelField->property("trackingEnabled").toBool();
        qInfo() << "Combined subtle edges / card-only bounded glow / reduced-motion, power, audio and focus gates:" << (combinedOk ? "PASS" : "FAIL");
        ok = ok && combinedOk;
      }
      qInfo() << "Approved original light / graphite dark pairing, repeated switching, audition and pointer contrast:" << (themeOk ? "PASS" : "FAIL") << "base minimum" << minimumContrast;
      ok = ok && themeOk;
      qInfo() << "Vivid feedback / power, reduced motion, audio and focus gates:" << (feedbackOk ? "PASS" : "FAIL");
      ok = ok && feedbackOk;
      qInfo() << "Actual production mode / exclusive selection interaction:" << (ok ? "PASS" : "FAIL");
      if (ok && arguments.contains(QStringLiteral("--preview-sky"))) {
        const auto skyLookup = [theme, findItem]() -> QQuickItem* {
          return findItem(findItem, theme->property("applicationBackdrop").value<QQuickItem*>(), QStringLiteral("starfieldCanvas"));
        };
        theme->setProperty("darkMode", true);
        theme->setProperty("windowActive", true);
        QCoreApplication::processEvents();
        QTimer::singleShot(180, &application, [&, theme, skyLookup, findItem, window] {
          auto* sky = skyLookup();
          const int paints = sky ? sky->property("paintCount").toInt() : 0;
          auto* pointer = findItem(findItem, window ? window->contentItem() : nullptr, QStringLiteral("workspacePointerField"));
          const bool quiet = sky && sky->isVisible() && paints > 0 &&
              theme->property("subtleFeedback").toBool() && !theme->property("pointerFeedbackEnabled").toBool() &&
              theme->property("pressScale").toDouble() == 1 && theme->property("hoverScale").toDouble() == 1 &&
              theme->property("sliderScale").toDouble() == 1 && pointer && !pointer->property("trackingEnabled").toBool();
          QTimer::singleShot(350, &application, [&, theme, skyLookup, quiet, paints] {
            auto* sky = skyLookup();
            bool skyOk = quiet && sky && sky->property("paintCount").toInt() == paints;
            for (const char* gate : {"reducedMotion", "audioBusy"}) {
              theme->setProperty(gate, true);
              QCoreApplication::processEvents();
              skyOk = skyOk && !theme->property("pointerFeedbackEnabled").toBool();
              theme->setProperty(gate, false);
            }
            theme->setProperty("lowPower", true);
            QCoreApplication::processEvents();
            skyOk = skyOk && sky && !sky->isVisible();
            theme->setProperty("lowPower", false);
            QCoreApplication::processEvents();
            skyOk = skyOk && sky && sky->isVisible();
            theme->setProperty("darkMode", false);
            QCoreApplication::processEvents();
            skyOk = skyOk && sky && !sky->isVisible() && !theme->property("subtleFeedback").toBool();
            qInfo() << "Quiet sky cached while idle / no pointer tracking or geometry feedback / light and low-power gates:" << (skyOk ? "PASS" : "FAIL") << "initial paints" << paints;
            application.exit(skyOk ? 0 : 3);
          });
        });
        return;
      }
      application.exit(ok ? 0 : 3);
    });
  }
  const int screenshotIndex = arguments.indexOf(QStringLiteral("--screenshot"));
  if (coverSmoke) {
    QTimer::singleShot(350, &application, [&] {
      const auto find = [](auto&& self, QQuickItem* item, const QString& name) -> QQuickItem* {
        if (!item) return nullptr;
        if (item->objectName() == name) return item;
        for (auto* child : item->childItems()) if (auto* match = self(self, child, name)) return match;
        return nullptr;
      };
      auto* window = engine.rootObjects().isEmpty() ? nullptr : qobject_cast<QQuickWindow*>(engine.rootObjects().front());
      auto lookup = [&](const char* name) { return find(find, window ? window->contentItem() : nullptr, QString::fromUtf8(name)); };
      auto* workspace = lookup("coverWorkspace");
      auto* input = lookup("coverInput");
      auto* output = lookup("coverOutput");
      auto* pitch = lookup("coverPitch");
      auto* number = lookup("coverPitchNumber");
      bool ok = workspace && input && output && pitch && number && lookup("coverStart");
      if (ok) {
        // A remote or missing source cannot enable a local creation task.
        input->setProperty("text", "https://example.com/input.wav");
        ok = !workspace->property("inputReady").toBool() && !workspace->property("canStart").toBool();
        // Exercise the real page handler, including rejected submission,
        // instead of bypassing stale QML references through the C++ service.
        ok = QMetaObject::invokeMethod(lookup("coverStart"), "clicked") && ok;
        auto* originalPreview = lookup("coverPreviewOriginal");
        ok = ok && originalPreview && workspace->property("originalActive").isValid() &&
            !workspace->findChild<QObject*>(QStringLiteral("coverOriginalPlayer"));
        if (originalPreview) {
          ok = QMetaObject::invokeMethod(originalPreview, "clicked") && ok;
          ok = ok && !product.audioServices()->previewPlaying() &&
              product.audioServices()->previewStatus().contains(QStringLiteral("原音频"));
        }
        QCoreApplication::processEvents();
        ok = ok && !workspace->property("submissionMessage").toString().isEmpty() &&
            lookup("coverTaskStatus")->property("text").toString().startsWith(QStringLiteral("未开始新任务：")) &&
            product.audioServices()->taskState()=="idle";
        number->setProperty("text", "7");
        ok = QMetaObject::invokeMethod(workspace, "commitPitch") && ok;
        ok = ok && pitch->property("value").toInt() == 7;
        number->setProperty("text", "-");
        ok = ok && !number->property("acceptableInput").toBool() && !workspace->property("canStart").toBool();
        QMetaObject::invokeMethod(workspace, "commitPitch");
        ok = ok && pitch->property("value").toInt() == 7;
        pitch->setProperty("value", -12);
        ok = ok && number->property("text").toString() == "-12";
        output->setProperty("text", uiPreferences->path());
        // Navigating away and back must retain the exact draft without a job.
        product.setCurrentPage(QStringLiteral("production"));
        QCoreApplication::processEvents();
        auto* production = lookup("vocalProduction");
        ok = ok && production && production->property("serviceId").toString() == "separate" && lookup("separationModel");
        ok = ok && production && production->property("submissionMessage").toString().isEmpty();
        if (production) production->setProperty("separationService", "separate-roformer");
        ok = ok && production && production->property("serviceId").toString() == "separate-roformer";
        product.setCurrentPage(QStringLiteral("cover"));
        QCoreApplication::processEvents();
        workspace = lookup("coverWorkspace");
        ok = ok && workspace && lookup("coverInput") && lookup("coverPitch");
        if (workspace && lookup("coverInput") && lookup("coverPitch")) {
          ok = ok && lookup("coverInput")->property("text").toString() == "https://example.com/input.wav" &&
              lookup("coverPitch")->property("value").toInt() == -12 && !workspace->property("canStart").toBool();
          window->setWidth(1020);
          QCoreApplication::processEvents();
          ok = ok && !workspace->property("wide").toBool();
          window->setWidth(1200);
          QCoreApplication::processEvents();
          ok = ok && workspace->property("wide").toBool();
        }
        product.setCurrentPage(QStringLiteral("production"));
        QCoreApplication::processEvents();
        production = lookup("vocalProduction");
        ok = ok && production && production->property("serviceId").toString() == "separate-roformer";
        // The two entry points share the existing RVC draft, while separation
        // retains its own material. Mode switches and Loader destruction must
        // not overwrite one service's draft with the other's values.
        bool lifecycleOk = production && lookup("vocalProductionPitch");
        if (lifecycleOk) {
          production->setProperty("sourcePath", "separation-material.wav");
          production->setProperty("outputPath", uiPreferences->path() + "/separation");
          production->setProperty("mode", 1);
          QCoreApplication::processEvents();
          lifecycleOk = production->property("sourcePath").toString() == "https://example.com/input.wav" &&
              lookup("vocalProductionPitch")->property("value").toInt() == -12;
          production->setProperty("sourcePath", "rvc-material.wav");
          production->setProperty("outputPath", uiPreferences->path() + "/rvc");
          lookup("vocalProductionPitch")->setProperty("value", 9);
          product.setCurrentPage(QStringLiteral("cover"));
          QCoreApplication::processEvents();
          lifecycleOk = lifecycleOk && lookup("coverInput") && lookup("coverPitch") &&
              lookup("coverInput")->property("text").toString() == "rvc-material.wav" &&
              lookup("coverPitch")->property("value").toInt() == 9;
          product.setCurrentPage(QStringLiteral("production"));
          QCoreApplication::processEvents();
          production = lookup("vocalProduction");
          lifecycleOk = lifecycleOk && production && lookup("vocalProductionPitch") &&
              production->property("mode").toInt() == 1 &&
              production->property("sourcePath").toString() == "rvc-material.wav" &&
              lookup("vocalProductionPitch")->property("value").toInt() == 9;
          if (production) {
            production->setProperty("mode", 2);
            QCoreApplication::processEvents();
            lifecycleOk = lifecycleOk && production->property("sourcePath").toString() == "separation-material.wav" &&
                production->property("outputPath").toString() == uiPreferences->path() + "/separation" &&
                production->property("serviceId").toString() == "separate-roformer";
          }
          lifecycleOk = lifecycleOk && product.audioServices()->taskState() == "idle" &&
              !product.audioServices()->running() && product.audioServices()->outputs().isEmpty();
        }
        qInfo() << "Production mode / pitch / independent service drafts across page rebuild:" << (lifecycleOk ? "PASS" : "FAIL");
        ok = ok && lifecycleOk;
        product.setCurrentPage(QStringLiteral("works"));
        QCoreApplication::processEvents();
        const bool historyUiOk=lookup("worksWorkspace") && lookup("restoreWork_ea834917-1450-4ac4-b08b-14d48c0af137") &&
            product.audioServices()->resultHistory().size()==1 && !product.audioServices()->running() &&
            product.audioServices()->outputs().isEmpty();
        qInfo() << "Works history entry / explicit recheck action / no unverified outputs:" << (historyUiOk ? "PASS" : "FAIL");
        ok = ok && historyUiOk;
      }
      qInfo() << "Cover workflow / local input guard, numeric pitch, draft reload and responsive layout:" << (ok ? "PASS" : "FAIL");
      application.exit(ok ? 0 : 3);
    });
  }
  const bool smokeTest = arguments.contains(QStringLiteral("--smoke-test"));
  const bool audioSmoke = arguments.contains(QStringLiteral("--audio-smoke"));
  if (audioSmoke) {
    product.toggleEngine();
    if (!product.engineRunning()) return 2;
    QTimer::singleShot(600, &application, [&] {
      product.toggleEngine();
      application.quit();
    });
  }
  if (!audioSmoke && (smokeTest || screenshotIndex >= 0)) {
    QTimer::singleShot(1200, &application, [&] {
      if (screenshotIndex >= 0 && screenshotIndex + 1 < arguments.size() &&
          !engine.rootObjects().isEmpty()) {
        if (auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().front()))
          window->grabWindow().save(arguments[screenshotIndex + 1]);
      }
      application.quit();
    });
  }
  return application.exec();
}
