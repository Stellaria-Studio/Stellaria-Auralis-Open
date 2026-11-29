import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Layouts
import Stellaria.StyleKit

ColumnLayout {
    id: root
    required property string serviceId
    readonly property var service: Auralis.audioServices
    readonly property bool ownsResults: service.activeService === serviceId
    property int exportIndex: -1
    Layout.fillWidth: true
    spacing: 12
    function timeLabel(value) {
        let seconds = Math.floor(value / 1000)
        return Math.floor(seconds / 60) + ":" + (seconds % 60 < 10 ? "0" : "") + seconds % 60
    }
    FileDialog {
        id: saveDialog
        title: "另存处理结果"
        fileMode: FileDialog.SaveFile
        onAccepted: root.service.exportOutput(root.exportIndex, selectedFile.toString())
    }
    RowLayout {
        Layout.fillWidth: true
        Text { text: "处理结果"; color: StellariaTheme.ink; font.pixelSize: 14; font.bold: true }
        Item { Layout.fillWidth: true }
        AuralisButton { text: "取消另存"; visible: root.ownsResults && root.service.exporting; onClicked: root.service.cancel() }
        AuralisButton { text: "打开结果文件夹"; visible: root.ownsResults && root.service.outputs.length > 0; onClicked: root.service.openOutputFolder() }
    }
    Text {
        visible: !root.ownsResults || root.service.outputs.length === 0
        text: "处理完成并检查文件后，结果会显示在这里。"
        color: StellariaTheme.muted; font.pixelSize: 12
        wrapMode: Text.WordWrap; Layout.fillWidth: true
    }
    Repeater {
        model: root.ownsResults ? root.service.outputs : []
        delegate: RowLayout {
            required property var modelData
            required property int index
            readonly property bool audio: /\.(wav|flac)$/i.test(modelData.name)
            Layout.fillWidth: true
            Text { text: modelData.name; color: StellariaTheme.ink; font.pixelSize: 12; Layout.fillWidth: true; elide: Text.ElideMiddle }
            AuralisButton {
                text: "用于翻唱"; Accessible.name: "用于翻唱 " + modelData.name
                visible: (root.serviceId === "separate" || root.serviceId === "separate-roformer") && modelData.name === "vocals.wav"
                enabled: !root.service.running && !root.service.exporting && root.service.blockingReason.length === 0 && root.service.available("offline-rvc")
                onClicked: Auralis.continueWithOutput(index, "offline-rvc")
            }
            AuralisButton {
                text: "转为 MIDI"; Accessible.name: "转为 MIDI " + modelData.name
                visible: parent.audio && root.serviceId !== "audio-to-midi"
                enabled: !root.service.running && !root.service.exporting && root.service.blockingReason.length === 0 && root.service.available("audio-to-midi")
                onClicked: Auralis.continueWithOutput(index, "audio-to-midi")
            }
            AuralisButton {
                variant: StellariaTheme.graphitePalette && parent.audio ? "audition" : "secondary"
                text: parent.audio ? (root.service.previewIndex === index && root.service.previewPlaying ? "暂停" : "试听") : "打开"
                Accessible.name: (parent.audio ? "试听 " : "打开 ") + modelData.name
                enabled: !root.service.running && root.service.blockingReason.length === 0
                onClicked: parent.audio ? root.service.togglePreview(index) : root.service.openOutput(index)
            }
            AuralisButton {
                text: "另存"; Accessible.name: "另存 " + modelData.name
                enabled: !root.service.exporting && !root.service.restoring
                onClicked: {
                    root.exportIndex = index
                    let extension = modelData.name.split('.').pop().toLowerCase()
                    saveDialog.nameFilters = [extension.toUpperCase() + " 文件 (*." + extension + ")"]
                    saveDialog.selectedFile = root.service.exportSuggestion(index)
                    saveDialog.open()
                }
            }
        }
    }
    RowLayout {
        visible: root.ownsResults && root.service.outputs.length > 0 && root.service.previewIndex >= 0
        Layout.fillWidth: true
        AuralisButton { text: "停止试听"; variant: StellariaTheme.graphitePalette ? "audition" : "secondary"; onClicked: root.service.stopPreview() }
        AuralisSlider {
            accent: StellariaTheme.graphitePalette ? StellariaTheme.info : StellariaTheme.accent
            accentSurface: StellariaTheme.graphitePalette ? StellariaTheme.infoSurface : StellariaTheme.accentSoft
            Layout.fillWidth: true; from: 0; to: Math.max(1, root.service.previewDuration)
            value: root.service.previewPosition; Accessible.name: "试听进度"
            enabled: root.service.previewDuration > 0
            onMoved: root.service.seekPreview(value)
        }
        Text { text: root.timeLabel(root.service.previewPosition) + " / " + root.timeLabel(root.service.previewDuration); color: StellariaTheme.secondary; font.pixelSize: 11 }
    }
    Text {
        visible: root.ownsResults && root.service.previewIndex >= 0
        text: root.service.previewStatus; color: StellariaTheme.muted; font.pixelSize: 11
        Layout.fillWidth: true; wrapMode: Text.WordWrap; Accessible.name: text
    }
    Text {
        visible: root.ownsResults && root.service.exportStatus.length > 0
        text: root.service.exportStatus; color: StellariaTheme.secondary; font.pixelSize: 12
        Layout.fillWidth: true; wrapMode: Text.WordWrap; Accessible.name: text
    }
}
