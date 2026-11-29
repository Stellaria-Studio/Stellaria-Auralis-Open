#pragma once
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QQuickWindow>
#include <QSaveFile>
#include <QTimer>
#include <memory>

// Opt-in QA trace: geometry/focus/native state only; no business or input data.
inline void startWindowDiagnostics(QQuickWindow* window, QObject* theme, const QStringList& arguments) {
    const int index = arguments.indexOf(QStringLiteral("--window-state-log"));
    if (!window || index < 0 || index + 1 >= arguments.size()) return;
    const auto output = arguments[index + 1];
    auto states = std::make_shared<QJsonArray>();
    auto* timer = new QTimer(window);
    timer->setSingleShot(true); timer->setInterval(33);
    QObject::connect(timer, &QTimer::timeout, window, [=] {
        QJsonObject row{{"at_utc", QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)},
            {"x", window->x()}, {"y", window->y()}, {"width", window->width()}, {"height", window->height()},
            {"active", window->isActive()}, {"visibility", int(window->visibility())},
            {"window_state", int(window->windowState())}, {"opacity", window->opacity()},
            {"title", window->title()}};
        if (theme) {
            row["dark"] = theme->property("darkMode").toBool();
            row["pointer_feedback"] = theme->property("pointerFeedbackEnabled").toBool();
        }
        states->append(row); if (states->size() > 128) states->removeFirst();
        QSaveFile file(output);
        if (file.open(QIODevice::WriteOnly)) {
            file.write(QJsonDocument(QJsonObject{{"states", *states}, {"qt_version", qVersion()}}).toJson());
            file.commit();
        }
    });
    const auto schedule = [timer] { timer->start(); };
    QObject::connect(window, &QQuickWindow::xChanged, timer, schedule);
    QObject::connect(window, &QQuickWindow::yChanged, timer, schedule);
    QObject::connect(window, &QQuickWindow::widthChanged, timer, schedule);
    QObject::connect(window, &QQuickWindow::heightChanged, timer, schedule);
    QObject::connect(window, &QQuickWindow::activeChanged, timer, schedule);
    QObject::connect(window, &QQuickWindow::visibilityChanged, timer, schedule);
    QObject::connect(window, &QQuickWindow::colorChanged, timer, schedule);
    schedule();
}
