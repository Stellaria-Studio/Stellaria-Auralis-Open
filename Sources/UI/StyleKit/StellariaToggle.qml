import QtQuick
import QtQuick.Controls

Switch {
    id: control
    implicitHeight: 34
    implicitWidth: indicator.width + contentItem.implicitWidth + 12
    spacing: 10
    padding: 0
    hoverEnabled: true
    indicator: Rectangle {
        implicitWidth: 36
        implicitHeight: 22
        x: 0
        y: (control.height - height) / 2
        radius: 11
        color: control.checked ? StellariaTheme.accentFill : StellariaTheme.inputBorder
        border.width: control.activeFocus ? 2 : 0
        border.color: StellariaTheme.accent
        scale: control.hovered && StellariaTheme.pointerFeedbackEnabled ? 1.08 : 1
        Behavior on scale { NumberAnimation { duration: StellariaTheme.duration(240); easing.type: Easing.OutCubic } }
        Behavior on color {
            ColorAnimation {
                duration: StellariaTheme.duration(140)
            }
        }
        Rectangle {
            x: control.checked ? parent.width - width - 3 : 3
            y: (parent.height - height) / 2
            width: 16
            height: 16
            radius: 8
            color: StellariaTheme.accentText
            scale: control.down && StellariaTheme.motionEnabled && !StellariaTheme.subtleFeedback ? .85 : 1
            Behavior on scale { NumberAnimation { duration: StellariaTheme.duration(220); easing.type: Easing.OutCubic } }
            Behavior on x {
                NumberAnimation {
                    duration: StellariaTheme.duration(320)
                    easing.type: StellariaTheme.subtleFeedback ? Easing.OutCubic : Easing.OutBack
                    easing.overshoot: StellariaTheme.subtleFeedback ? 0 : .7
                }
            }
        }
    }
    contentItem: Text {
        text: control.text
        leftPadding: control.indicator.width + control.spacing
        color: StellariaTheme.ink
        font.pixelSize: 12
        verticalAlignment: Text.AlignVCenter
    }
}
