import Stellaria.StyleKit
import QtQuick
import QtQuick.Layouts

Rectangle {
    id: root
    property string label: "Metric"
    property string value: "—"
    property color accent: StellariaTheme.accent
    implicitWidth: content.implicitWidth + 26
    implicitHeight: 36
    radius: 18
    color: StellariaTheme.surface
    border.color: Qt.rgba(accent.r, accent.g, accent.b, 0.18)

    RowLayout {
        id: content
        anchors.centerIn: parent
        spacing: 7
        Rectangle {
            width: 8; height: 8; radius: 4; color: root.accent
            Rectangle { anchors.centerIn: parent; width: 3; height: 3; radius: 2; color: "white"; opacity: 0.8 }
        }
        Text { text: root.label; color: StellariaTheme.muted; font.pixelSize: 11; font.weight: Font.Medium }
        Text { text: root.value; color: StellariaTheme.ink; font.pixelSize: 11; font.weight: Font.DemiBold }
    }
}
