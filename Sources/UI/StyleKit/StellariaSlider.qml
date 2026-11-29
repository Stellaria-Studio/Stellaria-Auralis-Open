import QtQuick
import QtQuick.Controls

Slider {
    id: control
    property color accent: StellariaTheme.accent
    property color accentSurface: StellariaTheme.accentSoft
    implicitHeight: 32
    implicitWidth: 240
    hoverEnabled: true
    opacity: enabled ? 1 : .5
    padding: 0
    background: Rectangle {
        x: control.leftPadding
        y: control.topPadding + control.availableHeight / 2 - height / 2
        width: control.availableWidth
        height: 5
        radius: 3
        color: StellariaTheme.inputBorder
        Rectangle {
            width: control.visualPosition * parent.width
            height: parent.height
            radius: 3
            color: control.accent
        }
    }
    handle: Rectangle {
        x: control.leftPadding + control.visualPosition * (control.availableWidth - width)
        y: control.topPadding + control.availableHeight / 2 - height / 2
        width: 19
        height: 19
        radius: 10
        color: StellariaTheme.raisedSurface
        Rectangle {
            anchors.centerIn: parent
            width: parent.width + 14; height: width; radius: width / 2
            z: -1; color: control.accentSurface
            visible: (control.hovered || control.pressed) && StellariaTheme.pointerFeedbackEnabled
        }
        border.width: control.hovered || control.pressed || control.activeFocus ? 2 : 1
        border.color: control.hovered || control.pressed || control.activeFocus ? control.accent : StellariaTheme.inputBorder
        scale: StellariaTheme.motionEnabled && (control.hovered || control.pressed) ? StellariaTheme.sliderScale : 1
        Behavior on scale {
            NumberAnimation {
                duration: StellariaTheme.duration(StellariaTheme.reboundDuration)
                easing.type: Easing.OutBack
                easing.overshoot: StellariaTheme.reboundOvershoot
            }
        }
    }
}
