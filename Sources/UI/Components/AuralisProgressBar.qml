import Stellaria.StyleKit
import QtQuick
import QtQuick.Controls

ProgressBar {
    id: root
    implicitHeight: 7
    background: Rectangle { radius: height / 2; color: StellariaTheme.inputBorder }
    contentItem: Item {
        Rectangle {
            width: root.visualPosition * parent.width
            height: parent.height
            radius: height / 2
            color: StellariaTheme.accent
            Behavior on width { NumberAnimation { duration: 180; easing.type: Easing.OutCubic } }
        }
    }
}
