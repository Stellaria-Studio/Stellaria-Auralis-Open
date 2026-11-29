import QtQuick
import QtQuick.Layouts

Item {
    id: root
    objectName: "pageHeader"
    property string title: ""
    property string subtitle: ""
    default property alias actions: tools.data
    readonly property real titleBaseline: titles.y + heading.y + heading.baselineOffset
    implicitWidth: 320
    implicitHeight: Math.max(StellariaTheme.pageHeaderHeight, titles.implicitHeight, tools.implicitHeight)
    Layout.fillWidth: true
    RowLayout {
        anchors.fill: parent
        spacing: 18
        ColumnLayout {
            id: titles
            Layout.fillWidth: true; Layout.minimumWidth: 0; Layout.fillHeight: false; Layout.alignment: Qt.AlignTop
            spacing: 5
            Text {
                id: heading
                objectName: "pageHeading"
                text: root.title; color: StellariaTheme.ink
                font.pixelSize: StellariaTheme.pageTitleSize; font.weight: Font.Bold
                Layout.fillWidth: true; wrapMode: Text.WordWrap
            }
            Text {
                objectName: "pageDescription"
                text: root.subtitle; visible: text.length > 0
                color: StellariaTheme.muted; font.pixelSize: StellariaTheme.pageSubtitleSize
                Layout.fillWidth: true; wrapMode: Text.WordWrap
            }
        }
        RowLayout {
            id: tools
            objectName: "pageTools"
            spacing: 10
            visible: children.length > 0
            Layout.fillHeight: false; Layout.alignment: Qt.AlignTop
            Layout.topMargin: Math.max(0, (heading.implicitHeight - implicitHeight) / 2)
        }
    }
}
