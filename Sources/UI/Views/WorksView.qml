import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Stellaria.StyleKit
import "../Components"

ScrollView {
    id: root
    objectName: "worksWorkspace"
    readonly property var service: Auralis.audioServices
    clip: true
    contentWidth: availableWidth
    ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
    ScrollBar.vertical: AuralisScrollBar {}
    ColumnLayout {
        width: root.availableWidth
        spacing: 18
        PageTitle { title: "作品库"; subtitle: "最近 32 份已完成作品；检查原文件后可试听、另存或继续制作。" }
        Text {
            Layout.fillWidth: true; wrapMode: Text.WordWrap
            text: root.service.historyStatus
            visible: text.length > 0
            color: StellariaTheme.secondary; font.pixelSize: 12
            Accessible.name: text
        }
        AuralisButton { text: "取消找回"; visible: root.service.restoring; onClicked: root.service.cancel() }
        Text {
            visible: root.service.resultHistory.length === 0
            text: "还没有作品记录。新的音频任务完成并通过文件检查后会自动记录。"
            Layout.fillWidth: true; wrapMode: Text.WordWrap
            color: StellariaTheme.muted; font.pixelSize: 12
        }
        Repeater {
            model: root.service.resultHistory
            delegate: AuralisCard {
                required property var modelData
                Layout.fillWidth: true
                implicitHeight: row.implicitHeight + 32
                RowLayout {
                    id: row
                    anchors.fill: parent; anchors.margins: 16; spacing: 12
                    ColumnLayout {
                        Layout.fillWidth: true; spacing: 4
                        Text { text: root.service.fileName(modelData.request.input); Layout.fillWidth: true; elide: Text.ElideMiddle; color: StellariaTheme.ink; font.pixelSize: 14; font.bold: true }
                        Text {
                            text: ({"separate":"HTDemucs 分离","separate-roformer":"RoFormer 分离","offline-rvc":"离线翻唱","tts":"语音合成","audio-to-midi":"歌曲转 MIDI"})[modelData.service] + " · " + new Date(modelData.completedAt).toLocaleString(Qt.locale(), Locale.ShortFormat) + " · " + modelData.outputs.length + " 个文件"
                            Layout.fillWidth: true; elide: Text.ElideRight
                            color: StellariaTheme.muted; font.pixelSize: 11
                        }
                    }
                    AuralisButton {
                        objectName: "restoreWork_" + modelData.id
                        text: "检查并打开"
                        Accessible.name: "检查并打开作品 " + root.service.fileName(modelData.request.input)
                        enabled: !root.service.running && !root.service.exporting && !root.service.restoring && root.service.blockingReason.length === 0
                        onClicked: root.service.restoreResult(modelData.id)
                    }
                }
            }
        }
        AuralisCard {
            visible: root.service.outputs.length > 0
            Layout.fillWidth: true; implicitHeight: current.implicitHeight + 36
            ColumnLayout {
                id: current
                anchors.fill: parent; anchors.margins: 18; spacing: 12
                Text { text: "当前结果 · " + root.service.fileName(root.service.activeRequest.input || ""); color: StellariaTheme.secondary; font.pixelSize: 12 }
                AudioResultList { serviceId: root.service.activeService }
            }
        }
    }
}
