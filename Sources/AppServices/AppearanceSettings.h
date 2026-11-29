#pragma once
#include <QObject>
#include <QSettings>
namespace auralis {
class AppearanceSettings final : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool darkMode READ darkMode WRITE setDarkMode NOTIFY darkModeChanged)
    Q_PROPERTY(bool lowPower READ lowPower WRITE setLowPower NOTIFY lowPowerChanged)
    Q_PROPERTY(bool reducedMotion READ reducedMotion WRITE setReducedMotion NOTIFY reducedMotionChanged)
public:
    explicit AppearanceSettings(QObject* parent = nullptr);
    explicit AppearanceSettings(const QString& settingsFile, QObject* parent = nullptr);
    bool darkMode() const { return darkMode_; }
    void setDarkMode(bool value);
    bool lowPower() const { return lowPower_; }
    bool reducedMotion() const { return reducedMotion_; }
    void setLowPower(bool value);
    void setReducedMotion(bool value);
signals:
    void darkModeChanged();
    void lowPowerChanged();
    void reducedMotionChanged();
private:
    void load();
    QSettings settings_;
    bool darkMode_ = false;
    bool lowPower_ = false;
    bool reducedMotion_ = false;
};
}
