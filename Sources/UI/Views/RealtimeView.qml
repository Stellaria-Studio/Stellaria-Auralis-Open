import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Layouts
import QtQuick.Effects
import "../Components"
import Stellaria.StyleKit
Item {
    id: root
    readonly property var library: Auralis.audioServices
    readonly property var voices: library.voiceModels
    readonly property var selectedVoice: library.selectedVoiceIndex >= 0 && library.selectedVoiceIndex < voices.length ? voices[library.selectedVoiceIndex] : null
    function move(direction) {
        for (let step=1; step<=voices.length; ++step) {
            let candidate=(Math.max(0,library.selectedVoiceIndex)+direction*step+voices.length*2)%voices.length
            if (voices[candidate].compatible) { library.selectedVoiceIndex=candidate; return }
        }
    }
    function level(value) { return Auralis.engineRunning && value > 0.00001 ? (20*Math.log(value)/Math.LN10).toFixed(0) + " dB" : "— dB" }
    FileDialog { id: importDialog; title: "导入本地 RVC 音色"; nameFilters: ["RVC 模型 (*.pth)"]; onAccepted: root.library.addVoiceModel(selectedFile.toString()) }
    component Metric: Rectangle {
        property string label: ""
        property string value: ""
        property string symbol: "waveform"
        implicitWidth: 94; implicitHeight: 42; radius: 23; color: StellariaTheme.surface
        RowLayout {
            anchors.fill: parent; anchors.margins: 10; spacing: 8
            AuralisIcon { name: parent.parent.symbol; color: StellariaTheme.accent; Layout.preferredWidth: 16; Layout.preferredHeight: 16 }
            ColumnLayout { spacing: 2
                Text { text: parent.parent.parent.label; color: StellariaTheme.muted; font.pixelSize: 9; font.weight: Font.DemiBold }
                Text { text: parent.parent.parent.value; color: StellariaTheme.ink; font.pixelSize: 11; font.weight: Font.DemiBold; font.family: Qt.platform.os === "osx" ? "Menlo" : "Consolas" }
            }
        }
    }
    ColumnLayout {
        anchors.fill: parent; anchors.margins: StellariaTheme.pageInset; spacing: 20
        PageTitle {
            title: "本地音色"; subtitle: root.voices.length + " 个音色记录 · 实时原生权重需在模型组件中配置"
            Metric { label: "输入电平"; value: root.level(Auralis.inputLevel); symbol: "mic" }
            Metric { label: "输出电平"; value: root.level(Auralis.outputLevel); symbol: "waveform" }
            Metric { label: "处理延迟"; value: Auralis.engineRunning ? Auralis.realtimeLatencyMilliseconds.toFixed(0) + " ms" : "— ms"; symbol: "cpu" }
        }
        Item {
            id: carousel
            Layout.fillWidth: true; Layout.fillHeight: true; Layout.minimumHeight: 230; Layout.maximumHeight: 355
            readonly property real factor: Math.min(1, width / 860)
            Repeater {
                model: 3
                delegate: Item {
                    id: album
                    required property int index
                    readonly property bool center: index === 1
                    readonly property int voiceIndex: root.voices.length ? (root.library.selectedVoiceIndex + index - 1 + root.voices.length) % root.voices.length : -1
                    readonly property var voice: root.voices.length && (center || root.voices.length > 1) ? root.voices[voiceIndex] : null
                    width: (center ? 274 : 208) * carousel.factor; height: width
                    x: (carousel.width-width)/2 + (index-1)*Math.min(270*carousel.factor,carousel.width*.30)
                    y: (carousel.height-height)/2
                    z: center ? 2 : 1; opacity: center ? 1 : .5
                    StellariaVoiceCard {
                        anchors.fill: parent
                        voiceName: album.voice ? album.voice.name : "导入音色"
                        subtitle: album.voice ? album.voice.subtitle : "选择本地 RVC 模型"
                        cover: album.voice ? album.voice.cover : ""
                        empty: !album.voice
                        prominent: album.center
                        checkable: false
                        enabled: !album.voice || album.voice.compatible
                        checked: album.center && album.voice !== null && album.voice.compatible && root.library.selectedVoiceIndex === album.voiceIndex
                        onClicked: { if (album.voice) root.library.selectedVoiceIndex = album.voiceIndex; else importDialog.open() }
                    }
                    Behavior on x { NumberAnimation { duration: StellariaTheme.duration(230); easing.type: Easing.OutCubic } }
                }
            }
            Button {
                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; width: 36; height: 36; enabled: root.voices.length > 1
                Accessible.name: "上一个音色"
                background: Rectangle { radius: 18; color: StellariaTheme.surface; border.color: StellariaTheme.line }
                contentItem: AuralisIcon { name: "left"; color: StellariaTheme.secondary }
                onClicked: root.move(-1)
            }
            Button {
                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; width: 36; height: 36; enabled: root.voices.length > 1
                Accessible.name: "下一个音色"
                background: Rectangle { radius: 18; color: StellariaTheme.surface; border.color: StellariaTheme.line }
                contentItem: AuralisIcon { name: "right"; color: StellariaTheme.secondary }
                onClicked: root.move(1)
            }
            DragHandler {
                target: null
                onActiveChanged: if (!active && Math.abs(translation.x)>48) root.move(translation.x<0?1:-1)
            }
        }
        RowLayout {
            Layout.fillWidth: true
            ColumnLayout {
                Layout.fillWidth: true; spacing: 2
                Text { text: root.selectedVoice ? root.selectedVoice.name : "未选择音色"; font.pixelSize: 22; font.weight: Font.Bold; color: StellariaTheme.ink }
                Text { text: root.selectedVoice ? root.selectedVoice.subtitle : "导入标准 RVC v1 / v2 模型"; font.pixelSize: 12; color: StellariaTheme.muted }
            }
            Item { Layout.fillWidth: true }
            Text { text: Auralis.engineRunning ? "● 运行中 · 自动" : "● 实时组件待就绪 · 自动"; font.pixelSize: 11; color: StellariaTheme.muted }
        }
        RowLayout {
            Layout.fillWidth: true; spacing: 10
            Repeater {
                model: [{label:"音频输入",flow:"input",icon:"mic"},{label:"变声音频输出",flow:"output",icon:"realtime"},{label:"监听输出",flow:"monitor",icon:"headphones"}]
                delegate: AuralisCard {
                    required property var modelData
                    Layout.fillWidth: true; Layout.preferredWidth: 1; implicitHeight: 66; radius: 16
                    ColumnLayout {
                        anchors.fill: parent; anchors.margins: 11; spacing: 5
                        RowLayout { AuralisIcon { name: modelData.icon; color: StellariaTheme.accent; width: 16; height: 16 } Text { text: modelData.label; color: StellariaTheme.muted; font.pixelSize: 10 } }
                        AudioRoutePicker { Layout.fillWidth: true; showTitle: false; flow: modelData.flow; title: modelData.label }
                    }
                }
            }
        }
        Item { Layout.fillHeight: true; Layout.minimumHeight: 18; Layout.maximumHeight: 48 }
        AuralisCard {
            Layout.fillWidth: true; implicitHeight: 84; radius: 28
            surfaceColor: StellariaTheme.surface
            RowLayout {
                anchors.fill: parent; anchors.margins: 16; spacing: 12
                Rectangle { width: 52; height: 52; radius: 14; color: StellariaTheme.voiceMiddle; AuralisIcon { anchors.centerIn: parent; width: 30; height: 30; color: StellariaTheme.artText } }
                ColumnLayout {
                    Layout.fillWidth: true; spacing: 3
                    Text { text: root.selectedVoice ? root.selectedVoice.name : "本地音色"; font.pixelSize: 15; font.weight: Font.Bold; color: StellariaTheme.secondary }
                    Text { text: Auralis.engineRunning ? "已载入" : "已选择"; font.pixelSize: 10; color: StellariaTheme.muted }
                }
                RowLayout {
                    spacing: 0
                    AuralisButton { text: "变音"; enabled: !Auralis.realtimeSettings.structureLocked; onClicked: Auralis.realtimeSettings.bypass = false; variant: !Auralis.realtimeSettings.bypass ? "secondary" : "ghost" }
                    AuralisButton { text: "本音"; enabled: !Auralis.realtimeSettings.structureLocked; onClicked: Auralis.realtimeSettings.bypass = true; variant: Auralis.realtimeSettings.bypass ? "secondary" : "ghost" }
                }
                StellariaButton {
                    id: transportPlay
                    objectName: "transportPlay"
                    primary: true; magnetic: true; hoverZoom: true; feedbackRadius: 24; padding: 6
                    width: 48; height: 48; implicitWidth: 48; implicitHeight: 48
                    Accessible.name: Auralis.engineRunning ? "停止实时变声" : Auralis.realtimePrepareAvailable ? "开始实时变声" : "准备实时组件"
                    background: Rectangle { transform: Translate { x: transportPlay.visualOffsetX; y: transportPlay.visualOffsetY }
                        radius: 25; border.width: 4; border.color: StellariaTheme.line; gradient: Gradient { GradientStop {position:0;color:StellariaTheme.playStart} GradientStop {position:1;color:StellariaTheme.playEnd} } }
                    contentItem: AuralisIcon { transform: Translate { x: transportPlay.visualOffsetX; y: transportPlay.visualOffsetY }
                        name: Auralis.engineRunning ? "stop" : "play"; color: "white" }
                    onClicked: { if (Auralis.realtimePrepareAvailable || Auralis.engineRunning) Auralis.toggleEngine(); else Auralis.currentPage = "components" }
                }
                AuralisButton { text: "监听待接入"; enabled: false }
                Item { Layout.fillWidth: true }
                AuralisButton { text: "计算后端"; variant: "ghost"; compact: true; onClicked: Auralis.currentPage = "settings" }
                ColumnLayout {
                    spacing: 2
                    Text { text: Auralis.engineRunning ? Auralis.realtimeLatencyMilliseconds.toFixed(0) + " ms" : "— ms"; font.pixelSize: 15; color: StellariaTheme.secondary; font.weight: Font.Bold }
                    Text { text: Auralis.engineRunning ? "运行中" : "已停止"; font.pixelSize: 10; color: StellariaTheme.muted; Layout.alignment: Qt.AlignRight }
                }
            }
        }
    }
}
