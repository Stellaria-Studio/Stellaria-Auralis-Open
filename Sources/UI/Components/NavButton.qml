import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Stellaria.StyleKit
Button {
    id: root
    property string pageId: ""
    property string glyph: ""
    property string subtitle: ""
    property bool selected: false
    implicitHeight: 36; leftPadding: 12; rightPadding: 12; hoverEnabled: true
    scale: down && StellariaTheme.motionEnabled && !StellariaTheme.subtleFeedback ? .98 : 1
    Behavior on scale { NumberAnimation { duration: StellariaTheme.duration(170); easing.type: Easing.OutCubic } }
    background: Rectangle {
        radius: 12
        color: root.selected ? StellariaTheme.navSelected : (root.hovered && !StellariaTheme.combinedFeedback ? StellariaTheme.navHover : "transparent")
        border.width: root.activeFocus || (root.hovered && StellariaTheme.combinedFeedback) ? 1 : 0
        border.color: root.activeFocus ? StellariaTheme.accent : StellariaTheme.hoverBorder
        Behavior on border.color { ColorAnimation { duration: StellariaTheme.duration(190) } }
        Behavior on color { ColorAnimation { duration: StellariaTheme.duration(150) } }
        StellariaPointerField { anchors.fill: parent; radius: 12; strength: .22 }
        Rectangle {
            x: 3; anchors.verticalCenter: parent.verticalCenter
            width: 3; height: root.selected ? 17 : 0; radius: 2
            color: StellariaTheme.accent
            Behavior on height { NumberAnimation { duration: StellariaTheme.duration(260); easing.type: Easing.OutCubic } }
        }
    }
    contentItem: RowLayout {
        spacing: 11
        transform: Translate {
            x: root.hovered && StellariaTheme.pointerFeedbackEnabled ? 3 : 0
            Behavior on x { NumberAnimation { duration: StellariaTheme.duration(230); easing.type: Easing.OutCubic } }
        }
        AuralisIcon {
            name: root.pageId; color: root.selected || root.hovered ? StellariaTheme.accent : StellariaTheme.muted
            Layout.preferredWidth: 19; Layout.preferredHeight: 19
            rotation: root.hovered && StellariaTheme.pointerFeedbackEnabled ? -7 : 0
            Behavior on rotation { NumberAnimation { duration: StellariaTheme.duration(330); easing.type: Easing.OutBack; easing.overshoot: 1.1 } }
        }
        Text {
            text: root.text; color: root.selected || root.hovered ? StellariaTheme.ink : StellariaTheme.muted
            font.pixelSize: 13; font.weight: Font.DemiBold; Layout.fillWidth: true
            Behavior on color { ColorAnimation { duration: StellariaTheme.duration(180) } }
        }
    }
}
