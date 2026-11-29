import QtQuick
import QtQuick.Controls

TextField {
    id: control
    implicitHeight: 38
    leftPadding: 12
    rightPadding: 12
    color: StellariaTheme.ink
    placeholderTextColor: StellariaTheme.secondary
    selectionColor: StellariaTheme.selection
    selectedTextColor: StellariaTheme.selectedText
    font.pixelSize: 13
    hoverEnabled: true
    background: Rectangle {
        radius: StellariaTheme.smallRadius
        color: control.activeFocus || (control.hovered && !StellariaTheme.combinedFeedback) ? StellariaTheme.inputHover : StellariaTheme.input
        border.width: control.activeFocus ? 2 : 1
        border.color: control.activeFocus ? StellariaTheme.accent : control.hovered && StellariaTheme.combinedFeedback ? StellariaTheme.hoverBorder : StellariaTheme.line
        StellariaPointerField { anchors.fill: parent; radius: parent.radius; strength: .20; feedbackEnabled: !control.activeFocus }
        Rectangle {
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.bottom: parent.bottom; anchors.bottomMargin: 2
            width: control.activeFocus && !StellariaTheme.subtleFeedback ? Math.max(0, parent.width - 24) : 0
            height: 2; radius: 1; color: StellariaTheme.accent
            Behavior on width { NumberAnimation { duration: StellariaTheme.duration(220); easing.type: Easing.OutCubic } }
        }
        Behavior on color {
            ColorAnimation {
                duration: StellariaTheme.duration(160)
            }
        }
        Behavior on border.color {
            ColorAnimation {
                duration: StellariaTheme.duration(160)
            }
        }
    }
}
