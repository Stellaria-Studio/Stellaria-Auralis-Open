import Stellaria.StyleKit
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import "../Components"

Item {
    id: root
    readonly property bool hasProductionModel: Auralis.offlineRvcAvailable
        || Auralis.ttsAvailable || Auralis.svcAvailable
        || Auralis.midiSingingAvailable

    StellariaPageHeader {
        id: studioHeader
        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top; height: implicitHeight
        title: "离线制作"; subtitle: "查看制作任务与已安装模型的可用入口。"
        AuralisButton { visible: root.hasProductionModel && Auralis.offlineRvcAvailable; text: "离线 RVC"; variant: "primary"; compact: true; onClicked: Auralis.currentPage = "cover" }
        AuralisButton { visible: root.hasProductionModel && Auralis.svcAvailable; text: "SVC"; variant: "ghost"; compact: true; onClicked: Auralis.currentPage = "cover" }
        AuralisButton { visible: root.hasProductionModel && Auralis.ttsAvailable; text: "TTS"; variant: "ghost"; compact: true; onClicked: Auralis.currentPage = "tts" }
        AuralisButton { visible: root.hasProductionModel && Auralis.midiSingingAvailable; text: "MIDI 歌唱"; variant: "ghost"; compact: true; onClicked: Auralis.currentPage = "singer" }
        AuralisButton { text: "组件"; variant: "ghost"; compact: true; onClicked: Auralis.currentPage = "components" }
    }
    AuralisCard {
        visible: !root.hasProductionModel
        anchors.left: parent.left; anchors.right: parent.right; anchors.top: studioHeader.bottom; anchors.bottom: parent.bottom; anchors.topMargin: 20
        radius: 28

        ColumnLayout {
            anchors.centerIn: parent
            width: Math.min(580, parent.width - 64)
            spacing: 13
            Rectangle {
                Layout.alignment: Qt.AlignHCenter
                width: 58; height: 58; radius: 19
                color: Qt.rgba(0.42, 0.33, 0.86, 0.10)
                Text { anchors.centerIn: parent; text: "◆"; color: StellariaTheme.accent; font.pixelSize: 24 }
            }
            Text {
                Layout.alignment: Qt.AlignHCenter
                text: "先安装一个离线模型组件"
                color: StellariaTheme.ink
                font.pixelSize: 20
                font.weight: Font.DemiBold
            }
            Text {
                Layout.fillWidth: true
                text: "离线 RVC、TTS、SVC 与 MIDI 歌唱分别按需安装。Auralis 只在 BasicXRuntime 组件和用户权重均通过检查后显示相应制作设置。"
                color: StellariaTheme.muted
                font.pixelSize: 10
                lineHeight: 1.35
                wrapMode: Text.WordWrap
                horizontalAlignment: Text.AlignHCenter
            }
            AuralisButton {
                Layout.alignment: Qt.AlignHCenter
                text: "前往模型组件"
                variant: "primary"
                onClicked: Auralis.currentPage = "components"
            }
        }
    }

    ColumnLayout {
        visible: root.hasProductionModel
        anchors.left: parent.left; anchors.right: parent.right; anchors.top: studioHeader.bottom; anchors.bottom: parent.bottom; anchors.topMargin: 20; spacing: 16

        RowLayout {
            Layout.fillWidth: true; Layout.fillHeight: true; spacing: 16
            AuralisCard {
                Layout.fillWidth: true; Layout.fillHeight: true
                ColumnLayout {
                    anchors.fill: parent; anchors.margins: 20; spacing: 12
                    Text { text: "RENDER QUEUE"; color: StellariaTheme.muted; font.pixelSize: 9; font.weight: Font.Bold; font.letterSpacing: 1.2 }
                    ListView {
                        Layout.fillWidth: true; Layout.fillHeight: true; spacing: 9; clip: true
                        model: Auralis.jobs
                        delegate: Rectangle {
                            required property var modelData
                            width: ListView.view.width; height: 76; radius: 13
                            color: StellariaTheme.raisedSurface; border.color: StellariaTheme.separator
                            RowLayout {
                                anchors.fill: parent; anchors.margins: 13; spacing: 13
                                Rectangle {
                                    width: 40; height: 40; radius: 12
                                    color: modelData.status === "Running" ? StellariaTheme.accentSoft : StellariaTheme.successSurface
                                    Text { anchors.centerIn: parent; text: modelData.status === "Running" ? "◆" : "✓"; color: modelData.status === "Running" ? StellariaTheme.accent : StellariaTheme.success; font.pixelSize: 16 }
                                }
                                ColumnLayout {
                                    Layout.fillWidth: true; spacing: 6
                                    RowLayout { Layout.fillWidth: true
                                        Text { text: modelData.name; color: StellariaTheme.secondary; font.pixelSize: 12; font.weight: Font.DemiBold; Layout.fillWidth: true }
                                        Text { text: modelData.status; color: StellariaTheme.muted; font.pixelSize: 10 }
                                    }
                                    AuralisProgressBar { Layout.fillWidth: true; from: 0; to: 1; value: modelData.progress }
                                }
                            }
                        }
                    }
                }
            }
            AuralisCard {
                Layout.preferredWidth: 340; Layout.fillHeight: true
                ColumnLayout {
                    anchors.fill: parent; anchors.margins: 20; spacing: 12
                    Text { text: "BASICX PRODUCTION ROUTE"; color: StellariaTheme.muted; font.pixelSize: 9; font.weight: Font.Bold; font.letterSpacing: 1.2 }
                    Repeater {
                        model: [
                            ["01", "Import + validation", "Safe archive boundary"],
                            ["02", "Model IR", "Portable model semantics"],
                            ["03", "SPX analysis", "Fusion, batching, scheduling"],
                            ["04", "StSL kernels", "Device-keyed cache"],
                            ["05", "Export", "WAV / FLAC / project asset"]
                        ]
                        delegate: RowLayout {
                            required property var modelData
                            Layout.fillWidth: true; spacing: 11
                            Rectangle { width: 28; height: 28; radius: 9; color: StellariaTheme.input; Text { anchors.centerIn: parent; text: modelData[0]; color: StellariaTheme.accent; font.pixelSize: 9; font.weight: Font.Bold } }
                            ColumnLayout { Layout.fillWidth: true; spacing: 1
                                Text { text: modelData[1]; color: StellariaTheme.secondary; font.pixelSize: 11; font.weight: Font.DemiBold }
                                Text { text: modelData[2]; color: StellariaTheme.muted; font.pixelSize: 9 }
                            }
                        }
                    }
                    Item { Layout.fillHeight: true }
                    Rectangle { Layout.fillWidth: true; height: 1; color: StellariaTheme.separator }
                    Text { text: "已启用的模型组件统一以 For BasicXRuntime 契约进入任务图；第三方运行环境和权重不会捆绑到软件中。"; color: StellariaTheme.muted; font.pixelSize: 9; wrapMode: Text.WordWrap; Layout.fillWidth: true }
                }
            }
        }
    }
}
