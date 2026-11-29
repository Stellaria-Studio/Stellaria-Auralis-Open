#include "AppearanceSettings.h"
namespace auralis {
AppearanceSettings::AppearanceSettings(QObject* parent) : QObject(parent) { load(); }
AppearanceSettings::AppearanceSettings(const QString& file, QObject* parent)
    : QObject(parent), settings_(file, QSettings::IniFormat) { load(); }
void AppearanceSettings::load() {
    darkMode_ = settings_.value(QStringLiteral("appearance/darkMode"), false).toBool();
    lowPower_ = settings_.value(QStringLiteral("appearance/lowPower"), false).toBool();
    reducedMotion_ = settings_.value(QStringLiteral("appearance/reducedMotion"), false).toBool();
}
void AppearanceSettings::setDarkMode(bool value) {
    if (darkMode_ == value) return;
    darkMode_ = value;
    settings_.setValue(QStringLiteral("appearance/darkMode"), value);
    settings_.sync();
    emit darkModeChanged();
}
void AppearanceSettings::setLowPower(bool value) {
    if (lowPower_ == value) return;
    lowPower_ = value;
    settings_.setValue(QStringLiteral("appearance/lowPower"), value);
    settings_.sync();
    emit lowPowerChanged();
}
void AppearanceSettings::setReducedMotion(bool value) {
    if (reducedMotion_ == value) return;
    reducedMotion_ = value;
    settings_.setValue(QStringLiteral("appearance/reducedMotion"), value);
    settings_.sync();
    emit reducedMotionChanged();
}
}
