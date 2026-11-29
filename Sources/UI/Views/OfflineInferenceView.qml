import Stellaria.StyleKit
import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Layouts
import "../Components"

ScrollView {
    id: root
    clip: true
    contentWidth: availableWidth
    ScrollBar.horizontal.policy: ScrollBar.AlwaysOff

    property bool showPageHeader: true
    property string pageTitle: "离线推理"
    property string pageSubtitle: "For BasicXRuntime"
    property string glyph: "◆"
    property color accent: StellariaTheme.accent
    property bool componentAvailable: false
    property bool componentExecutionReady: false
    property string inputKind: "audio" // audio, text, midi
    property var jobKinds: ["Offline RVC"]
    property var jobLabels: ["离线 RVC"]
    property var overviewItems: []

    readonly property string selectedKind: jobKinds[Math.max(0, modeBox.currentIndex)]

    function submit() {
        var request = { output: outputPath.text, language: languageBox.currentText }
        if (root.inputKind === "text")
            request.text = contentText.text
        else if (root.inputKind === "midi") {
            request.midi = inputPath.text
            request.lyrics = contentText.text
        } else {
            request.input = inputPath.text
            request.transcript = contentText.text
            request.pitchSemitones = Math.round(pitchSlider.value)
        }
        Auralis.queueStudioJobRequest(root.selectedKind, request)
    }

    FileDialog {
        id: inputDialog
        title: root.inputKind === "midi" ? "选择 MIDI 乐谱" : "选择源音频"
        nameFilters: root.inputKind === "midi"
            ? ["MIDI (*.mid *.midi)"]
            : ["音频 (*.wav *.flac *.mp3 *.m4a *.aac *.ogg)"]
        onAccepted: inputPath.text = selectedFile.toString()
    }
    FileDialog {
        id: outputDialog
        title: "选择渲染输出"
        fileMode: FileDialog.SaveFile
        defaultSuffix: "wav"
        nameFilters: ["WAV 音频 (*.wav)", "FLAC 音频 (*.flac)"]
        onAccepted: outputPath.text = selectedFile.toString()
    }

    ColumnLayout {
        width: root.availableWidth
        spacing: 20

        StellariaPageHeader {
            visible: root.showPageHeader
            title: root.pageTitle; subtitle: root.pageSubtitle
            Rectangle {
                implicitWidth: stateText.implicitWidth + 24; implicitHeight: 32; radius: 16
                color: root.componentExecutionReady ? StellariaTheme.successSurface : StellariaTheme.warningSurface
                Text {
                    id: stateText; anchors.centerIn: parent
                    text: root.componentExecutionReady ? "BasicX 执行就绪" : (root.componentAvailable ? "等待 Native 执行链" : "需要安装模型组件")
                    color: root.componentExecutionReady ? StellariaTheme.success : StellariaTheme.warning
                    font.pixelSize: 11
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            Layout.preferredHeight: Math.max(420, editor.implicitHeight + 42)
            spacing: 14

            AuralisCard {
                Layout.fillWidth: true; Layout.fillHeight: true; Layout.minimumWidth: 480; radius: 26
                ColumnLayout {
                    id: editor
                    anchors.fill: parent; anchors.margins: 21; spacing: 10
                    RowLayout {
                        Layout.fillWidth: true
                        Text { text: "真实推理任务"; color: StellariaTheme.ink; font.pixelSize: 14; font.weight: Font.DemiBold; Layout.fillWidth: true }
                        AuralisComboBox { id: modeBox; visible: root.jobKinds.length > 1; model: root.jobLabels; Layout.preferredWidth: 150 }
                    }

                    Text { visible: root.inputKind !== "text"; text: root.inputKind === "midi" ? "MIDI 乐谱" : "输入音频"; color: StellariaTheme.muted; font.pixelSize: 9 }
                    RowLayout {
                        visible: root.inputKind !== "text"; Layout.fillWidth: true; spacing: 8
                        AuralisTextField { id: inputPath; Layout.fillWidth: true; placeholderText: root.inputKind === "midi" ? "选择 .mid / .midi" : "选择 WAV、FLAC、MP3 等源音频" }
                        AuralisButton { text: "浏览"; compact: true; variant: "ghost"; onClicked: inputDialog.open() }
                    }

                    Text { text: root.inputKind === "text" ? "合成文本" : (root.inputKind === "midi" ? "歌词" : "歌词 / 转写（SVC 可选）"); color: StellariaTheme.muted; font.pixelSize: 9 }
                    AuralisTextArea {
                        id: contentText
                        Layout.fillWidth: true
                        Layout.preferredHeight: root.inputKind === "text" ? 116 : 78
                        placeholderText: root.inputKind === "text" ? "输入要合成的文字…" : (root.inputKind === "midi" ? "输入与音符对齐的歌词…" : "可选：提供歌词或语音转写…")
                        wrapMode: TextEdit.Wrap
                    }

                    RowLayout {
                        Layout.fillWidth: true; spacing: 12
                        ColumnLayout {
                            Layout.fillWidth: true; spacing: 4
                            Text { text: "语言"; color: StellariaTheme.muted; font.pixelSize: 9 }
                            AuralisComboBox { id: languageBox; Layout.fillWidth: true; model: ["ja", "zh", "en", "yue", "ko"] }
                        }
                        ColumnLayout {
                            visible: root.inputKind === "audio"; Layout.fillWidth: true; spacing: 4
                            Text { text: "移调  " + Math.round(pitchSlider.value) + " st"; color: StellariaTheme.muted; font.pixelSize: 9 }
                            AuralisSlider { id: pitchSlider; Layout.fillWidth: true; from: -24; to: 24; value: 0; stepSize: 1 }
                        }
                    }

                    Text { text: "输出"; color: StellariaTheme.muted; font.pixelSize: 9 }
                    RowLayout {
                        Layout.fillWidth: true; spacing: 8
                        AuralisTextField { id: outputPath; Layout.fillWidth: true; placeholderText: "选择 WAV / FLAC 输出路径" }
                        AuralisButton { text: "另存为"; compact: true; variant: "ghost"; onClicked: outputDialog.open() }
                    }
                    Item { Layout.fillHeight: true }
                    RowLayout {
                        Layout.fillWidth: true; spacing: 9
                        AuralisButton { text: Auralis.offlineJobRunning ? "BasicX 推理中" : "开始渲染"; variant: "primary"; accent: root.accent; enabled: root.componentExecutionReady && !Auralis.offlineJobRunning; onClicked: root.submit() }
                        AuralisButton { visible: Auralis.offlineJobRunning; text: "取消"; compact: true; variant: "ghost"; onClicked: Auralis.cancelStudioJob() }
                        Item { Layout.fillWidth: true }
                        Text { text: Math.round(Auralis.jobProgress * 100) + "%"; color: StellariaTheme.muted; font.pixelSize: 10 }
                    }
                    AuralisProgressBar { Layout.fillWidth: true; from: 0; to: 1; value: Auralis.jobProgress }
                }
            }

            AuralisCard {
                Layout.preferredWidth: 310; Layout.fillHeight: true; radius: 26
                ColumnLayout {
                    anchors.fill: parent; anchors.margins: 19; spacing: 9
                    Text { text: "旧版参数与任务记录"; color: StellariaTheme.ink; font.pixelSize: 14; font.weight: Font.DemiBold }
                    Repeater {
                        model: root.overviewItems
                        delegate: RowLayout {
                            required property string modelData
                            Layout.fillWidth: true; spacing: 8
                            Rectangle { width: 6; height: 6; radius: 3; color: root.accent }
                            Text { text: modelData; color: StellariaTheme.secondary; font.pixelSize: 9; wrapMode: Text.WordWrap; Layout.fillWidth: true }
                        }
                    }
                    Rectangle { Layout.fillWidth: true; height: 1; color: StellariaTheme.separator }
                    Text { text: Auralis.jobs.length ? "最近任务：" + Auralis.jobs[0].name + " · " + Auralis.jobs[0].status : "尚无真实任务"; color: StellariaTheme.muted; font.pixelSize: 9; wrapMode: Text.WordWrap; Layout.fillWidth: true }
                    Text { visible: Auralis.jobs.length > 0; text: Auralis.jobs.length ? Auralis.jobs[0].detail : ""; color: StellariaTheme.muted; font.pixelSize: 8; wrapMode: Text.WordWrap; Layout.fillWidth: true }
                    Item { Layout.fillHeight: true }
                    AuralisButton { visible: !root.componentExecutionReady; text: root.componentAvailable ? "查看执行状态" : "打开模型组件"; variant: "ghost"; compact: true; onClicked: Auralis.currentPage = "components" }
                }
            }
        }
    }
}
