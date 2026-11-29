import QtQuick
import Stellaria.StyleKit
StellariaButton {
    implicitHeight: compact ? 26 : 30
    implicitWidth: Math.max(compact ? 30 : 44, contentItem.implicitWidth + leftPadding + rightPadding)
    leftPadding: compact ? 8 : 11
    rightPadding: compact ? 8 : 11
    topPadding: 0
    bottomPadding: 0
}
