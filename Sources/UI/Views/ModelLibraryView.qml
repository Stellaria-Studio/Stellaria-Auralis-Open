import Stellaria.StyleKit
import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Layouts
import "../Components"

ColumnLayout {
    id: root
    readonly property var service: Auralis.audioServices
    readonly property var entries: {
        let inventory = service.voiceModels
        return service.filteredVoices(search.text, ["all", "compatible", "unavailable"][category.currentIndex])
    }
    spacing: 20
    FileDialog {
        id: importDialog; title: "导入本地 RVC 音色"
        nameFilters: ["RVC 模型 (*.pth)"]
        onAccepted: root.service.addVoiceModel(selectedFile.toString())
    }
    StellariaPageHeader {
        title: "音色库"; subtitle: "管理实际模型文件；结构检查通过后可用于离线音色转换。"
        AuralisButton { text: "重新检查"; enabled: !root.service.running; onClicked: root.service.refresh() }
        AuralisButton { text: "导入 RVC 模型"; variant: "primary"; enabled: !root.service.running; onClicked: importDialog.open() }
    }
    RowLayout {
        Layout.fillWidth: true
        AuralisTextField { id: search; Layout.fillWidth: true; placeholderText: "搜索音色名称或路径"; Accessible.name: "搜索音色" }
        AuralisComboBox { id: category; model: ["全部音色", "结构检查通过", "缺失或不兼容"]; Accessible.name: "音色分类" }
    }
    Text {
        text: "结构检查不等于模型已载入。实时原生 RVC 还需要独立的执行组件与权重配置。"
        color: StellariaTheme.muted; font.pixelSize: 12; wrapMode: Text.WordWrap; Layout.fillWidth: true
    }
    Text { visible: root.entries.length === 0; text: "没有符合条件的音色。可导入标准 RVC v1 / v2 .pth 文件。"; color: StellariaTheme.secondary; font.pixelSize: 13; wrapMode: Text.WordWrap; Layout.fillWidth: true }
    ListView {
        Layout.fillWidth: true; Layout.fillHeight: true
        clip: true; spacing: 12; model: root.entries
        delegate: AuralisCard {
            required property var modelData
            width: ListView.view.width
            implicitHeight: content.implicitHeight + 32
            borderColor: modelData.compatible ? StellariaTheme.line : StellariaTheme.warning
            ColumnLayout {
                id: content; anchors.fill: parent; anchors.margins: 16; spacing: 8
                RowLayout {
                    Layout.fillWidth: true
                    Text { text: modelData.name; color: StellariaTheme.ink; font.pixelSize: 15; font.bold: true; Layout.fillWidth: true; elide: Text.ElideMiddle }
                    Text { text: root.service.selectedVoiceIndex === modelData.index ? "已选择" : ""; color: StellariaTheme.accent; font.pixelSize: 12 }
                    AuralisButton {
                        text: "用于翻唱"; enabled: modelData.compatible && !root.service.running
                        Accessible.name: "使用音色 " + modelData.name
                        onClicked: { root.service.selectedVoiceIndex=modelData.index; Auralis.currentPage="cover" }
                    }
                }
                Text { text: modelData.subtitle; color: StellariaTheme.secondary; font.pixelSize: 12 }
                Text { text: modelData.status; color: modelData.compatible ? StellariaTheme.muted : StellariaTheme.warning; font.pixelSize: 12; wrapMode: Text.WordWrap; Layout.fillWidth: true }
                Text { text: modelData.path; color: StellariaTheme.muted; font.pixelSize: 11; elide: Text.ElideMiddle; Layout.fillWidth: true }
            }
        }
        ScrollBar.vertical: AuralisScrollBar {}
    }
    Text { text: root.service.status; color: StellariaTheme.secondary; font.pixelSize: 12; wrapMode: Text.WordWrap; Layout.fillWidth: true; Accessible.name: text }
    AuralisButton { text: "查看原生模型组件"; onClicked: Auralis.currentPage="components" }
}
