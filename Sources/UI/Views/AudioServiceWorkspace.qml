import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Layouts
import "../Components"
import Stellaria.StyleKit

ScrollView {
    id: root
    property string serviceId: "separate"
    property bool showPageHeader: true
    property string pageTitle: "人声与乐器分离"
    property string pageDescription: "将音频分离为人声与独立乐器。"
    readonly property var service: Auralis.audioServices
    readonly property bool ready: { let rows = service.services; return service.available(serviceId) }
    readonly property bool ownsResults: service.activeService === serviceId
    readonly property string submissionMessage: service.submissionError.service === serviceId ? service.submissionError.message : ""
    readonly property var resultFiles: ownsResults ? service.outputs : []
    readonly property var parameters: serviceId === "offline-rvc" ? ({ model: voiceModel.text, pitch: Math.round(pitch.value) }) : serviceId === "tts" ? ({ text: ttsText.text, prompt: promptText.text, language: language.currentIndex === 0 ? "all_zh" : "en", promptLanguage: promptLanguage.currentIndex === 0 ? "all_zh" : "en", speed: speed.value }) : ({})
    function restoreDraft() {
        let saved = service.draft(serviceId)
        input.text = saved.input || ""
        output.text = saved.output || ""
        voiceModel.text = service.selectedVoicePath || (saved.parameters ? saved.parameters.model || "" : "")
        pitch.value = saved.parameters ? saved.parameters.pitch || 0 : 0
        if (serviceId === "tts" && saved.parameters) {
            ttsText.text = saved.parameters.text || ""
            promptText.text = saved.parameters.prompt || ""
            language.currentIndex = saved.parameters.language === "en" ? 1 : 0
            promptLanguage.currentIndex = saved.parameters.promptLanguage === "en" ? 1 : 0
            speed.value = saved.parameters.speed || 1
        }
    }
    Component.onCompleted: restoreDraft()
    Connections {
        target: root.service
        function onInputPrepared(targetService) { if (targetService === root.serviceId) root.restoreDraft() }
    }
    Component.onDestruction: service.saveDraft(serviceId, input.text, output.text, parameters)
    clip: true
    contentWidth: availableWidth
    ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
    ScrollBar.vertical: AuralisScrollBar {}
    FileDialog {
        id: inputDialog
        title: root.serviceId === "tts" ? "选择 3–10 秒参考语音" : "选择音频素材"
        nameFilters: ["音频 (*.wav *.flac *.mp3 *.m4a *.ogg)"]
        onAccepted: input.text = selectedFile.toString()
    }
    FolderDialog {
        id: outputDialog
        title: "选择结果保存位置"
        onAccepted: output.text = selectedFolder.toString()
    }
    FileDialog {
        id: voiceDialog
        title: "选择 RVC 音色模型"
        nameFilters: ["RVC 音色 (*.pth)"]
        onAccepted: { if (root.service.addVoiceModel(selectedFile.toString())) voiceModel.text = root.service.selectedVoicePath }
    }
    ColumnLayout {
        width: root.availableWidth
        spacing: 20
        StellariaPageHeader {
            visible: root.showPageHeader
            title: root.pageTitle; subtitle: root.pageDescription
            Rectangle {
                implicitWidth: serviceState.implicitWidth + 24; implicitHeight: 32; radius: 16
                color: root.ready ? StellariaTheme.successSurface : StellariaTheme.warningSurface
                Text { id: serviceState; anchors.centerIn: parent; text: root.ready ? "本地服务已就绪" : "服务尚未就绪"; color: root.ready ? StellariaTheme.success : StellariaTheme.warning; font.pixelSize: 11 }
            }
        }
        AuralisCard {
            Layout.fillWidth: true
            implicitHeight: form.implicitHeight + 44
            ColumnLayout {
                id: form
                anchors.fill: parent; anchors.margins: 22; spacing: 14
                Text { text: root.serviceId === "tts" ? "1  参考语音与合成文本" : "1  选择素材"; color: StellariaTheme.ink; font.pixelSize: 14; font.bold: true }
                RowLayout {
                    Layout.fillWidth: true
                    AuralisTextField { id: input; Layout.fillWidth: true; placeholderText: root.serviceId === "tts" ? "3–10 秒清晰参考语音" : "选择音频，或粘贴文件路径"; enabled: !root.service.running; Accessible.name: "输入音频路径" }
                    AuralisButton { text: "浏览音频"; enabled: !root.service.running; onClicked: inputDialog.open() }
                }
                StellariaDropZone {
                    Layout.fillWidth: true
                    implicitHeight: 72
                    enabled: !root.service.running
                    fileName: input.text.length ? decodeURIComponent(input.text.split('/').pop()) : ""
                    onFileAccepted: function(file) { input.text = file.toString() }
                }
                Text { text: root.serviceId === "tts" ? "参考语音需为 3–10 秒，转写应与其内容一致；文本支持 1–1000 字，语速为 0.5–2 倍。" : root.serviceId === "audio-to-midi" ? "清晰的人声或独奏通常更容易识别；输出 MIDI 保留音符时值和力度。支持最长 10 分钟的素材。" : (root.serviceId === "offline-rvc" ? "建议先在人声处理中提取干声，再转换音色。最长 10 分钟；当前本机 CPU 推理，较长素材需要更多时间。" : "最多 10 分钟，单声道或双声道。导出六条 FLOAT WAV 分轨和单独伴奏。钢琴分轨为实验能力。"); color: StellariaTheme.muted; font.pixelSize: 11; wrapMode: Text.WordWrap; Layout.fillWidth: true }
                ColumnLayout {
                    visible: root.serviceId === "tts"
                    Layout.fillWidth: true; spacing: 10
                    Text { text: "参考转写（与参考音频内容一致）"; color: StellariaTheme.secondary; font.pixelSize: 12 }
                    AuralisTextArea { id: promptText; Layout.fillWidth: true; Layout.preferredHeight: 80; enabled: !root.service.running; placeholderText: "填写参考语音的原文"; Accessible.name: "参考语音转写" }
                    RowLayout {
                        Text { text: "参考语言"; color: StellariaTheme.secondary; font.pixelSize: 12 }
                        AuralisComboBox { id: promptLanguage; model: ["中文", "English"]; enabled: !root.service.running; Accessible.name: "参考语言" }
                    }
                    Text { text: "合成文本"; color: StellariaTheme.secondary; font.pixelSize: 12 }
                    AuralisTextArea { id: ttsText; Layout.fillWidth: true; Layout.preferredHeight: 100; enabled: !root.service.running; placeholderText: "输入 1–1000 字文本"; Accessible.name: "合成文本" }
                    RowLayout {
                        Layout.fillWidth: true
                        Text { text: "文本语言"; color: StellariaTheme.secondary; font.pixelSize: 12 }
                        AuralisComboBox { id: language; model: ["中文", "English"]; enabled: !root.service.running; Accessible.name: "文本语言" }
                        Text { text: "语速 " + speed.value.toFixed(2) + " 倍"; color: StellariaTheme.secondary; font.pixelSize: 12 }
                        AuralisSlider { id: speed; from: 0.5; to: 2; stepSize: 0.05; value: 1; enabled: !root.service.running; Layout.fillWidth: true; Accessible.name: "语速" }
                    }
                }
                ColumnLayout {
                    visible: root.serviceId === "offline-rvc"
                    Layout.fillWidth: true; spacing: 10
                    Text { text: "目标音色"; color: StellariaTheme.ink; font.pixelSize: 14; font.bold: true }
                    RowLayout {
                        Layout.fillWidth: true
                        AuralisTextField { id: voiceModel; Layout.fillWidth: true; enabled: !root.service.running; placeholderText: "默认 Saisho Utane，或选择自己的 RVC .pth 模型"; Accessible.name: "RVC 音色模型路径" }
                        AuralisButton { text: "选择音色"; enabled: !root.service.running; onClicked: voiceDialog.open() }
                    }
                    Text { text: "默认音色：Saisho Utane · CC BY 4.0，导出包含署名文件。自有模型请遵循其授权。"; font.pixelSize: 11; color: StellariaTheme.muted; wrapMode: Text.WordWrap; Layout.fillWidth: true }
                    RowLayout {
                        Layout.fillWidth: true
                        Text { text: "移调  " + (pitch.value > 0 ? "+" : "") + Math.round(pitch.value) + " 半音"; font.pixelSize: 12; color: StellariaTheme.secondary; Layout.preferredWidth: 140 }
                        AuralisSlider { id: pitch; from: -24; to: 24; stepSize: 1; value: 0; Layout.fillWidth: true; enabled: !root.service.running; Accessible.name: "移调半音" }
                        AuralisButton { text: "重置"; variant: "ghost"; enabled: !root.service.running; onClicked: pitch.value = 0 }
                    }
                }
                Text { text: "2  保存位置"; color: StellariaTheme.ink; font.pixelSize: 14; font.bold: true }
                RowLayout {
                    Layout.fillWidth: true
                    AuralisTextField { id: output; Layout.fillWidth: true; placeholderText: "选择已有文件夹，每次任务生成独立结果目录"; enabled: !root.service.running; Accessible.name: "输出文件夹路径" }
                    AuralisButton { text: "选择文件夹"; enabled: !root.service.running; onClicked: outputDialog.open() }
                }
                RowLayout {
                    Layout.fillWidth: true
                    AuralisButton {
                        text: root.service.running ? "正在处理…" : "开始处理"; variant: "primary"
                        enabled: root.ready && !root.service.running && !root.service.exporting && root.service.blockingReason.length === 0 && input.text.trim().length > 0 && output.text.trim().length > 0
                        onClicked: root.service.submit(root.serviceId, input.text, output.text, root.parameters)
                    }
                    AuralisButton { text: "取消任务"; visible: root.ownsResults && root.service.running; onClicked: root.service.cancel() }
                    Item { Layout.fillWidth: true }
                    AuralisButton { text: "检查服务"; variant: "ghost"; enabled: !root.service.running; onClicked: root.service.refresh() }
                }
                AuralisProgressBar { Layout.fillWidth: true; from: 0; to: 1; value: root.ownsResults ? root.service.progress : 0; indeterminate: root.ownsResults && root.service.running && root.service.progress < 0.9 }
                Text { text: root.submissionMessage.length > 0 ? "未开始新任务：" + root.submissionMessage : root.service.blockingReason.length > 0 ? root.service.blockingReason : root.ownsResults ? root.service.status : (root.service.running ? "其他音频任务正在运行，完成后可提交新任务" : "选择素材开始音频任务"); color: StellariaTheme.secondary; font.pixelSize: 12; wrapMode: Text.WordWrap; Layout.fillWidth: true; Accessible.name: "任务状态：" + text }
            }
        }
        AuralisCard {
            Layout.fillWidth: true
            implicitHeight: results.implicitHeight + 44
            AudioResultList {
                id: results
                anchors.fill: parent; anchors.margins: 22
                serviceId: root.serviceId
            }
        }
    }
}
