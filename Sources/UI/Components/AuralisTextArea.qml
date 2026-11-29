import Stellaria.StyleKit
import QtQuick
import QtQuick.Controls

TextArea {
    id: root
    leftPadding: 15; rightPadding: 15; topPadding: 13; bottomPadding: 13
    color: StellariaTheme.secondary
    placeholderTextColor: StellariaTheme.secondary
    selectionColor: StellariaTheme.selection
    selectedTextColor: StellariaTheme.selectedText
    font.pixelSize: 10
    hoverEnabled: true
    background: Rectangle {
        radius: 16
        color: (root.hovered && !StellariaTheme.combinedFeedback) || root.activeFocus ? StellariaTheme.surfaceHover : StellariaTheme.surface
        border.color: root.activeFocus ? StellariaTheme.accent : root.hovered && StellariaTheme.combinedFeedback ? StellariaTheme.hoverBorder : StellariaTheme.inputBorder
        Behavior on border.color { ColorAnimation { duration: StellariaTheme.duration(190) } }
        border.width: root.activeFocus ? 2 : 1
        Behavior on color { ColorAnimation { duration: StellariaTheme.duration(160) } }
        StellariaPointerField { anchors.fill: parent; radius: parent.radius; strength: .14; feedbackEnabled: !root.activeFocus }
    }
}
