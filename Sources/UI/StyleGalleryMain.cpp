#include <QGuiApplication>
#include "WindowDiagnostics.h"
#include <QQmlApplicationEngine>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QTimer>
#include <QFont>
#include <QQuickItem>
#include <QMouseEvent>
#include <QKeyEvent>
#include <QDebug>
#include <functional>
#include <memory>
#include <vector>
#include <QDir>
#ifdef AURALIS_MOTION_TESTING
#include <QtTest/QTest>
#include <QQmlComponent>
#include "../../Tests/MotionCpuProbe.h"
#endif
#ifdef Q_OS_MACOS
void ConfigureAuralisMacWindow(QWindow* window, QObject* theme);
#endif
int main(int argc, char* argv[]) {
    QQuickStyle::setStyle(QStringLiteral("Basic"));
    QGuiApplication app(argc, argv);
    app.setOrganizationName(QStringLiteral("Stellaria Studio"));
    app.setApplicationName(QStringLiteral("Stellaria UI Gallery"));
    QFont font;
#ifdef Q_OS_MACOS
    font.setFamily(QStringLiteral("PingFang SC"));
#endif
    font.setPixelSize(13);
    app.setFont(font);
    QQmlApplicationEngine engine;
    QObject::connect(&engine, &QQmlApplicationEngine::objectCreationFailed,
                     &app, [] { QCoreApplication::exit(1); }, Qt::QueuedConnection);
    engine.loadFromModule(QStringLiteral("Stellaria.StyleGallery"), QStringLiteral("Gallery"));
    const auto arguments = app.arguments();
    auto* previewWindow = engine.rootObjects().isEmpty() ? nullptr : qobject_cast<QQuickWindow*>(engine.rootObjects().front());
    auto* previewTheme = engine.singletonInstance<QObject*>(QStringLiteral("Stellaria.StyleKit"), QStringLiteral("StellariaTheme"));
    startWindowDiagnostics(previewWindow, previewTheme, arguments);
    const int recipeIndex = arguments.indexOf(QStringLiteral("--recipe"));
    if (previewWindow && recipeIndex >= 0 && recipeIndex + 1 < arguments.size())
        previewWindow->setProperty("recipe", qBound(0, arguments[recipeIndex + 1].toInt(), 5));
    const int themeIndex = arguments.indexOf(QStringLiteral("--preview-theme"));
    if (previewTheme && themeIndex >= 0 && themeIndex + 1 < arguments.size())
        previewTheme->setProperty("darkMode", arguments[themeIndex + 1] == QStringLiteral("dark"));
    if (previewWindow && arguments.contains(QStringLiteral("--compact-preview")))
        previewWindow->resize(960, 760);
#ifdef Q_OS_MACOS
    if (!engine.rootObjects().isEmpty())
        if (auto* window = qobject_cast<QQuickWindow*>(engine.rootObjects().front())) {
            auto* theme = engine.singletonInstance<QObject*>(QStringLiteral("Stellaria.StyleKit"), QStringLiteral("StellariaTheme"));
            const auto applyAppearance = [window, theme] { ConfigureAuralisMacWindow(window, theme); };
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
#ifdef AURALIS_MOTION_TESTING
    const int cpuIndex = arguments.indexOf(QStringLiteral("--motion-cpu-probe"));
    if (cpuIndex >= 0 && cpuIndex + 1 < arguments.size())
        startMotionCpuProbe(app, previewWindow, previewTheme, arguments[cpuIndex + 1]);
    if (app.arguments().contains(QStringLiteral("--motion-smoke"))) {
        QTimer::singleShot(350, &app, [&] {
            auto* window = engine.rootObjects().isEmpty() ? nullptr : qobject_cast<QQuickWindow*>(engine.rootObjects().front());
            auto* theme = engine.singletonInstance<QObject*>(QStringLiteral("Stellaria.StyleKit"), QStringLiteral("StellariaTheme"));
            const auto find = [](auto&& self, QQuickItem* parent, const QString& name) -> QQuickItem* {
                if (!parent) return nullptr;
                if (parent->objectName() == name) return parent;
                for (auto* child : parent->childItems())
                    if (auto* found = self(self, child, name)) return found;
                return nullptr;
            };
            auto* study = find(find, window ? window->contentItem() : nullptr, QStringLiteral("motionStudy"));
            auto* card = find(find, study, QStringLiteral("studyCard"));
            auto* field = find(find, study, QStringLiteral("studyPointerField"));
            auto* confirm = find(find, study, QStringLiteral("studyConfirm"));
            auto* name = find(find, study, QStringLiteral("studyName"));
            auto* proposalTitle = find(find, window ? window->contentItem() : nullptr, QStringLiteral("proposalTitle"));
            if (!window || !theme || !study || !card || !field || !confirm || !name || !proposalTitle) {
                qWarning() << "Motion lab fixture missing";
                app.exit(3); return;
            }
            QQmlComponent standardCardComponent(&engine);
            standardCardComponent.setData("import QtQuick\nimport Stellaria.StyleKit\nStellariaVoiceCard { voiceName: \"Hit area check\" }", QUrl());
            auto* standardCard = qobject_cast<QQuickItem*>(standardCardComponent.create());
            if (!standardCard) { qWarning() << standardCardComponent.errors(); app.exit(3); return; }
            standardCard->setParent(window);
            standardCard->setParentItem(window->contentItem());
            standardCard->setSize(QSizeF(220, 260));
            standardCard->setPosition(QPointF(30, 220));
            standardCard->setVisible(false);
            QQmlComponent dropComponent(&engine);
            dropComponent.setData("import QtQuick\nimport Stellaria.StyleKit\nStellariaDropZone {}", QUrl());
            auto* standardDrop = qobject_cast<QQuickItem*>(dropComponent.create());
            if (!standardDrop) { qWarning() << dropComponent.errors(); app.exit(3); return; }
            standardDrop->setParent(window); standardDrop->setParentItem(window->contentItem());
            standardDrop->setSize(QSizeF(300, 94)); standardDrop->setPosition(QPointF(600, 250)); standardDrop->setVisible(false);
            struct Result { bool ok = true; int count = 0; int confirmations = 0; bool selected = false; size_t step = 0; QPointF buttonOrigin; QPointF cardOrigin; QPointF dropOrigin; };
            auto result = std::make_shared<Result>();
            auto steps = std::make_shared<std::vector<std::function<void()>>>();
            const auto check = [result](bool ok, const char* reason) {
                if (!ok) { result->ok = false; qWarning() << "Motion regression:" << reason; }
            };
            const auto move = [window](QQuickItem* item, QPointF at) {
                QTest::mouseMove(window, item->mapToScene(at).toPoint());
            };
            const auto click = [window, move](QQuickItem* item) {
                move(item, QPointF(item->width() / 2, item->height() / 2));
                const auto local = item->mapToScene(QPointF(item->width() / 2, item->height() / 2));
                QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, local.toPoint());
            };
            theme->setProperty("windowActive", true);
            theme->setProperty("audioBusy", false);
            theme->setProperty("reducedMotion", false);
            theme->setProperty("lowPower", false);
            const int snapshotIndex = arguments.indexOf(QStringLiteral("--snapshot-dir"));
            const QString snapshotDirectory = snapshotIndex >= 0 && snapshotIndex + 1 < arguments.size() ? arguments[snapshotIndex + 1] : QString();
            if (!snapshotDirectory.isEmpty()) QDir().mkpath(snapshotDirectory);
            check(window->property("proposalCount").toInt() == 60, "proposal browser must contain 60 entries");
            for (int recipe = 0; recipe < 6; ++recipe) {
                steps->push_back([=] {
                    window->setProperty("recipe", recipe);
                    move(card, QPointF(70 + recipe * 8, 70));
                });
                steps->push_back([=] {
                    check(study->property("recipe").toInt() == recipe, "recipe binding");
                    check(field->property("pointerActive").toBool() && field->property("sampleCount").toInt() > 0, "pointer field receives hover");
                    if (!snapshotDirectory.isEmpty())
                        check(window->grabWindow().save(snapshotDirectory + QStringLiteral("/recipe-%1.png").arg(recipe)), "recipe screenshot");
                });
            }
            steps->push_back([=] { window->setProperty("recipe", 0); move(card, QPointF(80, 100)); });
            for (int i = 0; i < 8; ++i) steps->push_back([] {});
            steps->push_back([=] { result->count = field->property("sampleCount").toInt(); });
            for (int i = 0; i < 3; ++i) steps->push_back([] {});
            steps->push_back([=] {
                check(field->property("sampleCount").toInt() == result->count && !field->property("samplePending").toBool(), "stationary pointer must not poll");
                result->selected = study->property("selected").toBool();
                click(card);
                check(study->property("selected").toBool() != result->selected, "decoration must not block card click");
                result->confirmations = study->property("confirmations").toInt();
                click(confirm);
                check(study->property("confirmations").toInt() == result->confirmations + 1, "decoration must not block button click");
                click(name);
                QTest::keyClick(window, Qt::Key_X);
                check(name->hasActiveFocus() && name->property("text").toString() == QStringLiteral("x"), "text editing and focus must remain available");
            });
            steps->push_back([=] { move(study, QPointF(8, 8)); });
            for (int i = 0; i < 6; ++i) steps->push_back([] {});
            steps->push_back([=] {
                result->buttonOrigin = confirm->mapToScene(QPointF());
                move(confirm, QPointF(confirm->width() / 2, confirm->height() - 1));
            });
            for (int i = 0; i < 5; ++i) steps->push_back([=] {
                check(confirm->property("hovered").toBool() && (confirm->mapToScene(QPointF()) - result->buttonOrigin).manhattanLength() < .01,
                      "hover feedback must not move button hit area at its lower edge");
            });
            for (const auto& gate : {QStringLiteral("lowPower"), QStringLiteral("reducedMotion"), QStringLiteral("audioBusy"), QStringLiteral("windowActive")}) {
                steps->push_back([=] { move(card, QPointF(85, 100)); theme->setProperty(gate.toUtf8().constData(), gate != QStringLiteral("windowActive")); });
                steps->push_back([=] {
                    check(!field->property("trackingEnabled").toBool() && !field->property("samplePending").toBool(), "gate must stop pending pointer work");
                    theme->setProperty(gate.toUtf8().constData(), gate == QStringLiteral("windowActive"));
                });
            }
            steps->push_back([=] { move(card, QPointF(90, 100)); study->setEnabled(false); });
            steps->push_back([=] {
                check(!field->property("trackingEnabled").toBool(), "disabled ancestor must disable hover decoration");
                study->setEnabled(true); window->setProperty("selectedPage", 1); window->setProperty("catalogIndex", 59);
            });
            steps->push_back([=] {
                check(proposalTitle->property("text").toString() == QStringLiteral("触控等价回应"), "last proposal is reachable");
                theme->setProperty("darkMode", false);
            });
            steps->push_back([=] { check(window->color() == theme->property("window").value<QColor>(), "light palette binding"); theme->setProperty("darkMode", true); });
            steps->push_back([=] { check(window->color() == theme->property("window").value<QColor>(), "dark palette binding"); });
            steps->push_back([=] {
                standardCard->setVisible(true);
                result->cardOrigin = standardCard->mapToScene(QPointF());
                move(standardCard, QPointF(standardCard->width() / 2, standardCard->height() - 1));
            });
            for (int i = 0; i < 6; ++i) steps->push_back([=] {
                check(standardCard->property("hovered").toBool() && (standardCard->mapToScene(QPointF()) - result->cardOrigin).manhattanLength() < .01,
                      "voice-card tilt and lift must not move hit area at its lower edge");
            });
            steps->push_back([=] {
                const bool before = standardCard->property("checked").toBool();
                click(standardCard);
                check(standardCard->property("checked").toBool() != before, "standard voice card remains clickable");
                standardCard->setVisible(false);
                standardDrop->setVisible(true);
                result->dropOrigin = standardDrop->mapToScene(QPointF());
                move(standardDrop, QPointF(standardDrop->width() / 2, standardDrop->height() - 1));
            });
            for (int i = 0; i < 5; ++i) steps->push_back([=] {
                check(standardDrop->property("hovered").toBool() && (standardDrop->mapToScene(QPointF()) - result->dropOrigin).manhattanLength() < .01,
                      "drop-zone feedback must not move its input area at its lower edge");
            });
            auto* timer = new QTimer(&app);
            timer->setInterval(100);
            QObject::connect(timer, &QTimer::timeout, &app, [=, &app] {
                if (result->step < steps->size()) { (*steps)[result->step++](); return; }
                timer->stop();
                qInfo() << "Motion lab / six recipes, passive clicks, keyboard, idle, gates, catalog, themes, stable hit areas:" << (result->ok ? "PASS" : "FAIL");
                app.exit(result->ok ? 0 : 3);
            });
            timer->start();
        });
    }
#endif
    const int screenshotIndex = arguments.indexOf(QStringLiteral("--screenshot"));
    if (arguments.contains(QStringLiteral("--smoke-test")) || screenshotIndex >= 0)
        QTimer::singleShot(1600, &app, [&] {
            if (previewWindow && screenshotIndex >= 0 && screenshotIndex + 1 < arguments.size()) {
                if (!previewWindow->grabWindow().save(arguments[screenshotIndex + 1])) {
                    qWarning() << "Gallery screenshot failed";
                    app.exit(4); return;
                }
            }
            app.quit();
        });
    return app.exec();
}
