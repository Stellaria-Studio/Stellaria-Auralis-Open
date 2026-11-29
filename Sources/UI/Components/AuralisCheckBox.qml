import Stellaria.StyleKit
import QtQuick
import QtQuick.Controls

CheckBox {
    id: root
    spacing: 9
    padding: 0
    implicitHeight: 20
    hoverEnabled: true
    indicator: Rectangle {
        opacity: root.enabled ? 1 : .6
        implicitWidth: 17; implicitHeight: 17
        x: root.leftPadding
        y: parent.height / 2 - height / 2
        radius: 5
        color: root.checked ? StellariaTheme.accentFill : (root.hovered ? StellariaTheme.inputHover : StellariaTheme.input)
        border.color: root.checked ? StellariaTheme.accentFill : StellariaTheme.inputBorder
        border.width: root.activeFocus ? 2 : 1
        scale: root.down && StellariaTheme.motionEnabled && !StellariaTheme.subtleFeedback ? .90 : root.hovered && StellariaTheme.pointerFeedbackEnabled ? 1.10 : 1
        Behavior on scale { NumberAnimation { duration: StellariaTheme.duration(250); easing.type: Easing.OutBack; easing.overshoot: .7 } }
        Behavior on color { ColorAnimation { duration: StellariaTheme.duration(130) } }
        Rectangle {
            anchors.fill: parent; anchors.margins: -4; radius: 8
            color: "transparent"; border.width: 1; border.color: StellariaTheme.accent
            visible: root.activeFocus
        }
        Text {
            anchors.centerIn: parent; text: "✓"; color: StellariaTheme.accentText; visible: root.checked
            font.pixelSize: 12; font.weight: Font.Bold
            scale: root.checked ? 1 : .6
            Behavior on scale { NumberAnimation { duration: StellariaTheme.duration(190); easing.type: Easing.OutCubic } }
        }
    }
    contentItem: Text {
        leftPadding: root.indicator.width + root.spacing
        text: root.text
        color: StellariaTheme.secondary
        font.pixelSize: 13
        verticalAlignment: Text.AlignVCenter
    }
}
