pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Layouts
import Stellaria.StyleKit
import "../Components"

ScrollView {
    id: root
    objectName: "coverWorkspace"
    readonly property var service: Auralis.audioServices
    readonly property bool wide: availableWidth >= 820
    readonly property bool ready: { let rows = service.services; return service.available("offline-rvc") }
    readonly property bool ownsTask: service.activeService === "offline-rvc"
    readonly property string submissionMessage: service.submissionError.service === "offline-rvc" ? service.submissionError.message : ""
    readonly property bool hasResults: ownsTask && service.outputs.length > 0
    readonly property bool busy: service.running || service.exporting || service.blockingReason.length > 0
    readonly property var voices: { let rows = service.voiceModels; return service.filteredVoices("", "compatible") }
    readonly property var selectedVoice: service.selectedVoiceIndex >= 0 ? service.voiceModels[service.selectedVoiceIndex] : null
    readonly property url inputUrl: service.inputPreviewUrl(input.text)
    readonly property bool inputReady: inputUrl.toString().length > 0
    readonly property bool canStart: ready && inputReady && selectedVoice !== null && selectedVoice.compatible === true && output.text.trim().length > 0 && pitchNumber.acceptableInput && !busy
    readonly property var request: service.activeRequest
    readonly property url auditionUrl: hasResults ? service.inputPreviewUrl(request.input || "") : inputUrl
    readonly property bool originalActive: service.previewingInput
    readonly property real originalPosition: originalActive ? service.previewPosition : 0
    readonly property real originalDuration: originalActive ? service.previewDuration : 0
    onAuditionUrlChanged: {
        if (originalActive) service.stopPreview()
        root.notice = ""
    }
    readonly property bool resultMatchesDraft: hasResults && auditionUrl.toString() === inputUrl.toString() && request.parameters.model === service.selectedVoicePath && request.parameters.pitch === Math.round(pitch.value)
    property string notice: ""
    property bool showInputPath: false
    readonly property string taskLabel: !ownsTask ? (service.running ? "其他音频任务正在处理" : "准备好，开始一次声音转换") : service.taskState === "completed" ? "转换完成，可以试听了" : service.taskState === "failed" ? "转换未完成" : service.taskState === "cancelled" ? "已取消，可调整后重试" : service.taskState === "verifying" ? "正在检查生成的音频" : service.taskState === "cancelling" ? "正在取消并释放任务" : service.running ? "正在制作你的新声音" : "准备好，开始一次声音转换"
    readonly property string startHint: service.running ? "当前任务结束后可继续制作。" : service.exporting ? "正在另存结果，请稍候。" : service.blockingReason.length > 0 ? service.blockingReason : !ready ? "转换服务尚未就绪，请检查服务。" : !inputReady ? "先添加一段清晰的干声。" : !selectedVoice ? "导入一个兼容的 RVC 音色。" : !output.text.trim().length ? "选择用于保存结果的文件夹。" : !pitchNumber.acceptableInput ? "移调请输入 −24 到 +24 的整数。" : "生成 WAV 人声；每次保存到独立的结果目录。"
    clip: true
    contentWidth: availableWidth
    ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
    ScrollBar.vertical: AuralisScrollBar {}

    function timeLabel(ms) {
        let seconds = Math.floor(ms / 1000)
        return Math.floor(seconds / 60) + ":" + (seconds % 60 < 10 ? "0" : "") + seconds % 60
    }
    function setPitch(value) {
        pitch.value = Math.max(-24, Math.min(24, Math.round(value)))
        pitchNumber.text = String(Math.round(pitch.value))
    }
    function commitPitch() {
        if (pitchNumber.acceptableInput) setPitch(Number(pitchNumber.text))
    }
    function rememberDraft() {
        commitPitch()
        service.saveDraft("offline-rvc", input.text, output.text, { model: service.selectedVoicePath, pitch: Math.round(pitch.value) })
    }
    function restoreDraft() {
        let saved = service.draft("offline-rvc")
        input.text = saved.input || ""
        output.text = saved.output || ""
        setPitch(saved.parameters ? saved.parameters.pitch || 0 : 0)
    }
    Component.onCompleted: restoreDraft()
    Component.onDestruction: {
        rememberDraft()
        if (ownsTask || originalActive) service.stopPreview()
    }
    Connections {
        target: root.service
        function onInputPrepared(target) { if (target === "offline-rvc") root.restoreDraft() }
    }
    Connections {
        target: Auralis
        function onEngineRunningChanged() { if (Auralis.engineRunning && (root.ownsTask || root.originalActive)) root.service.stopPreview() }
    }
    FileDialog {
        id: voiceDialog
        title: "导入 RVC 音色"
        nameFilters: ["RVC 音色 (*.pth)"]
        onAccepted: {
            root.notice = root.service.addVoiceModel(selectedFile.toString()) ? "" : root.service.status
        }
    }
    FolderDialog {
        id: outputDialog
        title: "选择结果保存位置"
        onAccepted: output.text = selectedFolder.toString()
    }

    ColumnLayout {
        width: root.availableWidth
        spacing: 16
        RowLayout {
            Layout.fillWidth: true
            spacing: 8
            Repeater {
                model: ["添加干声", "选择音色", "开始转换", "试听与导出"]
                delegate: Rectangle {
                    id: step
                    required property string modelData
                    required property int index
                    readonly property bool done: index === 0 ? root.inputReady : index === 1 ? root.selectedVoice !== null : index === 2 ? root.hasResults : root.hasResults && root.service.exportStatus === "另存完成"
                    Layout.fillWidth: true
                    implicitHeight: 36
                    radius: 12
                    color: done ? StellariaTheme.accentSoft : "transparent"
                    border.color: done ? StellariaTheme.inputBorder : StellariaTheme.line
                    Row {
                        anchors.centerIn: parent; spacing: 7
                        Text { text: step.done ? "✓" : String(step.index + 1).padStart(2, "0"); color: step.done ? StellariaTheme.accent : StellariaTheme.muted; font.pixelSize: 11 }
                        Text { text: step.modelData; color: step.done ? StellariaTheme.ink : StellariaTheme.muted; font.pixelSize: 12 }
                    }
                }
            }
        }
        GridLayout {
            Layout.fillWidth: true
            columns: root.wide ? 2 : 1
            columnSpacing: 16; rowSpacing: 16
            ColumnLayout {
                Layout.fillWidth: true; Layout.minimumWidth: 0
                Layout.preferredWidth: root.wide ? root.availableWidth * 0.56 : root.availableWidth
                Layout.alignment: Qt.AlignTop
                spacing: 16
                AuralisCard {
                    Layout.fillWidth: true
                    implicitHeight: sourceForm.implicitHeight + 36
                    ColumnLayout {
                        id: sourceForm
                        anchors.fill: parent; anchors.margins: 18; spacing: 10
                        RowLayout {
                            Layout.fillWidth: true
                            AuralisIcon { name: "mic"; color: StellariaTheme.accent; Layout.preferredWidth: 18; Layout.preferredHeight: 18 }
                            Text { text: "你的干声"; font.pixelSize: 15; font.weight: Font.DemiBold; color: StellariaTheme.ink }
                            Item { Layout.fillWidth: true }
                            AuralisButton { text: root.showInputPath ? "收起路径" : "输入路径"; variant: "ghost"; compact: true; enabled: !root.busy; onClicked: root.showInputPath = !root.showInputPath }
                        }
                        StellariaDropZone {
                            objectName: "coverDropZone"
                            Layout.fillWidth: true
                            implicitHeight: 88
                            enabled: !root.busy
                            fileName: input.text.length ? root.service.fileName(input.text) : ""
                            receivedText: "点击更换，或拖入另一段干声"
                            onFileAccepted: function(file) { input.text = file.toString() }
                        }
                        AuralisTextField {
                            id: input
                            objectName: "coverInput"
                            Layout.fillWidth: true
                            visible: root.showInputPath
                            enabled: !root.busy
                            placeholderText: "粘贴本地音频路径"
                            Accessible.name: "干声音频路径"
                        }
                        Text {
                            Layout.fillWidth: true
                            text: input.text.length && !root.inputReady ? "找不到可用音频，请重新选择本地文件。" : "使用不含伴奏的清晰人声 · WAV / FLAC / MP3 / M4A / OGG"
                            color: input.text.length && !root.inputReady ? StellariaTheme.warning : StellariaTheme.muted
                            font.pixelSize: 11; wrapMode: Text.WordWrap
                        }
                        AuralisButton { text: "需要先提取干声？前往人声处理"; variant: "ghost"; compact: true; enabled: !root.busy; onClicked: { root.rememberDraft(); Auralis.currentPage = "production" } }
                    }
                }
                AuralisCard {
                    Layout.fillWidth: true
                    implicitHeight: voiceForm.implicitHeight + 36
                    ColumnLayout {
                        id: voiceForm
                        anchors.fill: parent; anchors.margins: 18; spacing: 12
                        RowLayout {
                            Layout.fillWidth: true
                            AuralisIcon { name: "models"; color: StellariaTheme.accent; Layout.preferredWidth: 18; Layout.preferredHeight: 18 }
                            Text { text: "想要的音色"; font.pixelSize: 15; font.weight: Font.DemiBold; color: StellariaTheme.ink }
                            Item { Layout.fillWidth: true }
                            AuralisButton { text: "导入音色"; variant: "ghost"; compact: true; enabled: !root.busy; onClicked: voiceDialog.open() }
                        }
                        RowLayout {
                            Layout.fillWidth: true; spacing: 12
                            Rectangle {
                                Layout.preferredWidth: 52; Layout.preferredHeight: 52
                                radius: 16; color: StellariaTheme.accentSoft
                                AuralisIcon { anchors.centerIn: parent; width: 26; height: 26; name: "cover"; color: StellariaTheme.accent }
                            }
                            ColumnLayout {
                                Layout.fillWidth: true; Layout.minimumWidth: 0; spacing: 5
                                AuralisComboBox {
                                    objectName: "coverVoice"
                                    Layout.fillWidth: true; implicitHeight: 32
                                    model: root.voices.map(function(voice) { return voice.name })
                                    currentIndex: root.voices.findIndex(function(voice) { return voice.path === root.service.selectedVoicePath })
                                    displayText: root.selectedVoice ? root.selectedVoice.name : "尚无可用音色，请导入"
                                    enabled: !root.busy && root.voices.length > 0
                                    Accessible.name: "目标音色"
                                    onActivated: root.service.selectedVoiceIndex = root.voices[currentIndex].index
                                }
                                Text { Layout.fillWidth: true; text: root.selectedVoice ? root.selectedVoice.subtitle : "支持本地 RVC .pth 模型"; color: StellariaTheme.muted; font.pixelSize: 11; elide: Text.ElideRight }
                            }
                        }
                        Text {
                            Layout.fillWidth: true
                            text: root.selectedVoice ? "结构已验证；开始转换时执行模型载入。请遵循音色授权，Saisho Utane 导出会附带署名。" : "导入兼容音色后即可选择使用，示例图片不会作为模型。"
                            color: StellariaTheme.muted; font.pixelSize: 11; wrapMode: Text.WordWrap
                        }
                    }
                }
            }
            ColumnLayout {
                Layout.fillWidth: true; Layout.minimumWidth: 0
                Layout.preferredWidth: root.wide ? root.availableWidth * 0.44 - 16 : root.availableWidth
                Layout.alignment: Qt.AlignTop
                spacing: 16
                AuralisCard {
                    Layout.fillWidth: true
                    implicitHeight: pitchForm.implicitHeight + 36
                    ColumnLayout {
                        id: pitchForm
                        anchors.fill: parent; anchors.margins: 18; spacing: 12
                        RowLayout {
                            Layout.fillWidth: true
                            AuralisIcon { name: "tune"; color: StellariaTheme.accent; Layout.preferredWidth: 18; Layout.preferredHeight: 18 }
                            Text { text: "调整音高"; font.pixelSize: 15; font.weight: Font.DemiBold; color: StellariaTheme.ink }
                            Item { Layout.fillWidth: true }
                            AuralisTextField {
                                id: pitchNumber
                                objectName: "coverPitchNumber"
                                Layout.preferredWidth: 58
                                horizontalAlignment: TextInput.AlignHCenter
                                text: "0"; selectByMouse: true
                                validator: IntValidator { bottom: -24; top: 24 }
                                enabled: !root.busy
                                Accessible.name: "移调半音数值"
                                onTextEdited: { if (acceptableInput) pitch.value = Number(text) }
                                onEditingFinished: root.commitPitch()
                            }
                            Text { text: "半音"; color: StellariaTheme.muted; font.pixelSize: 11 }
                        }
                        AuralisSlider {
                            id: pitch
                            accent: StellariaTheme.graphitePalette ? StellariaTheme.secondary : StellariaTheme.accent
                            objectName: "coverPitch"
                            Layout.fillWidth: true
                            from: -24; to: 24; stepSize: 1
                            enabled: !root.busy
                            Accessible.name: "移调半音"
                            onValueChanged: pitchNumber.text = String(Math.round(value))
                        }
                        RowLayout {
                            Layout.fillWidth: true; spacing: 6
                            Repeater {
                                model: [{label: "低八度", value: -12}, {label: "原调", value: 0}, {label: "高八度", value: 12}]
                                delegate: AuralisButton {
                                    required property var modelData
                                    Layout.fillWidth: true
                                    text: modelData.label
                                    checked: Math.round(pitch.value) === modelData.value
                                    enabled: !root.busy
                                    onClicked: root.setPitch(modelData.value)
                                }
                            }
                        }
                        Text { Layout.fillWidth: true; text: "保留原曲节奏，按需要调整音区。范围 −24 至 +24 半音。"; color: StellariaTheme.muted; font.pixelSize: 11; wrapMode: Text.WordWrap }
                    }
                }
                AuralisCard {
                    Layout.fillWidth: true
                    implicitHeight: destinationForm.implicitHeight + 36
                    ColumnLayout {
                        id: destinationForm
                        anchors.fill: parent; anchors.margins: 18; spacing: 10
                        RowLayout {
                            Layout.fillWidth: true
                            AuralisIcon { name: "folder"; color: StellariaTheme.accent; Layout.preferredWidth: 18; Layout.preferredHeight: 18 }
                            Text { text: "保存到哪里"; font.pixelSize: 15; font.weight: Font.DemiBold; color: StellariaTheme.ink }
                            Item { Layout.fillWidth: true }
                            AuralisButton { text: "选择文件夹"; compact: true; enabled: !root.busy; onClicked: outputDialog.open() }
                        }
                        AuralisTextField {
                            id: output
                            objectName: "coverOutput"
                            Layout.fillWidth: true
                            enabled: !root.busy
                            placeholderText: "选择一个本地文件夹"
                            Accessible.name: "输出文件夹路径"
                        }
                        AuralisButton {
                            objectName: "coverStart"
                            Layout.fillWidth: true; implicitHeight: 40
                            text: root.ownsTask && root.service.running ? "正在转换…" : root.hasResults ? "再次转换" : "开始转换"
                            variant: "primary"; symbol: "play"
                            enabled: root.canStart
                            onClicked: {
                                root.commitPitch()
                                root.rememberDraft()
                                root.notice = ""
                                root.service.submit("offline-rvc", input.text, output.text, {model: root.service.selectedVoicePath, pitch: Math.round(pitch.value)})
                            }
                        }
                        Text { Layout.fillWidth: true; text: root.startHint; color: root.canStart ? StellariaTheme.muted : StellariaTheme.secondary; font.pixelSize: 11; wrapMode: Text.WordWrap }
                    }
                }
            }
        }
        AuralisCard {
            Layout.fillWidth: true
            implicitHeight: taskForm.implicitHeight + 32
            ColumnLayout {
                id: taskForm
                anchors.fill: parent; anchors.margins: 16; spacing: 8
                RowLayout {
                    Layout.fillWidth: true
                    ColumnLayout {
                        Layout.fillWidth: true; spacing: 4
                        Text { text: root.taskLabel; font.pixelSize: 14; font.weight: Font.DemiBold; color: root.ownsTask && root.service.taskState === "failed" ? StellariaTheme.danger : StellariaTheme.ink }
                        Text {
                            objectName: "coverTaskStatus"
                            Layout.fillWidth: true
                            text: root.submissionMessage.length > 0 ? "未开始新任务：" + root.submissionMessage : root.ownsTask ? root.service.status : "离线音色转换 · 支持最长 10 分钟，长素材需要更多时间。"
                            color: StellariaTheme.muted; font.pixelSize: 11; wrapMode: Text.WordWrap
                            Accessible.name: "任务状态：" + text
                        }
                    }
                    AuralisButton { text: "检查服务"; variant: "ghost"; visible: !root.service.running; enabled: !root.service.exporting; onClicked: root.service.refresh() }
                    AuralisButton { text: "取消任务"; variant: "danger"; visible: root.ownsTask && root.service.running; enabled: root.service.taskState !== "cancelling"; onClicked: root.service.cancel() }
                }
                AuralisProgressBar {
                    Layout.fillWidth: true
                    visible: root.ownsTask && (root.service.running || root.hasResults)
                    from: 0; to: 1; value: root.ownsTask ? root.service.progress : 0
                    indeterminate: root.ownsTask && root.service.running && root.service.progress < 0.9
                }
            }
        }
        AuralisCard {
            Layout.fillWidth: true
            implicitHeight: auditionForm.implicitHeight + 36
            ColumnLayout {
                id: auditionForm
                anchors.fill: parent; anchors.margins: 18; spacing: 12
                RowLayout {
                    Layout.fillWidth: true
                    Text { text: "听听声音的变化"; color: StellariaTheme.ink; font.pixelSize: 15; font.weight: Font.DemiBold }
                    Item { Layout.fillWidth: true }
                    Text { text: "系统默认输出"; color: StellariaTheme.muted; font.pixelSize: 11 }
                }
                Text {
                    Layout.fillWidth: true
                    visible: root.hasResults
                    text: root.hasResults ? root.service.fileName(root.request.parameters.model) + " · " + (root.request.parameters.pitch > 0 ? "+" : "") + root.request.parameters.pitch + " 半音 · WAV 人声" : ""
                    color: StellariaTheme.muted; font.pixelSize: 11; elide: Text.ElideMiddle
                }
                Text {
                    Layout.fillWidth: true
                    visible: root.hasResults && !root.resultMatchesDraft
                    text: "下方保留上次结果；原声试听对应那次转换的输入。更改素材、音色或移调后，请再次转换。"
                    color: StellariaTheme.warning; font.pixelSize: 11; wrapMode: Text.WordWrap
                }
                RowLayout {
                    Layout.fillWidth: true
                    AuralisIcon { name: "mic"; color: StellariaTheme.graphitePalette ? StellariaTheme.info : StellariaTheme.accent; Layout.preferredWidth: 18; Layout.preferredHeight: 18 }
                    Text { text: "原声"; color: StellariaTheme.ink; font.pixelSize: 13; font.weight: Font.DemiBold }
                    Text { Layout.fillWidth: true; Layout.minimumWidth: 0; text: root.service.fileName(root.hasResults ? root.request.input || "" : input.text); color: StellariaTheme.muted; font.pixelSize: 11; elide: Text.ElideMiddle }
                    AuralisButton {
                        objectName: "coverPreviewOriginal"
                        variant: StellariaTheme.graphitePalette ? "audition" : "secondary"
                        text: root.originalActive && root.service.previewPreparing ? "取消准备" : root.originalActive && root.service.previewPlaying ? "暂停原声" : "试听原声"
                        enabled: root.auditionUrl.toString().length > 0 && !root.busy
                        onClicked: {
                            root.service.toggleInputPreview(root.auditionUrl.toString())
                        }
                    }
                    AuralisButton { text: "停止原声"; variant: StellariaTheme.graphitePalette ? "audition" : "secondary"; visible: root.originalActive; onClicked: root.service.stopPreview() }
                }
                RowLayout {
                    visible: root.originalDuration > 0
                    Layout.fillWidth: true
                    AuralisSlider {
                        accent: StellariaTheme.graphitePalette ? StellariaTheme.info : StellariaTheme.accent
                        accentSurface: StellariaTheme.graphitePalette ? StellariaTheme.infoSurface : StellariaTheme.accentSoft
                        Layout.fillWidth: true
                        from: 0; to: Math.max(1, root.originalDuration); value: root.originalPosition
                        enabled: root.originalActive && !root.busy
                        Accessible.name: "原声试听进度"
                        onMoved: root.service.seekPreview(Math.round(value))
                    }
                    Text { text: root.timeLabel(root.originalPosition) + " / " + root.timeLabel(root.originalDuration); font.pixelSize: 11; color: StellariaTheme.muted }
                }
                Rectangle { Layout.fillWidth: true; implicitHeight: 1; color: StellariaTheme.line }
                AudioResultList { serviceId: "offline-rvc"; Layout.fillWidth: true }
                Text { Layout.fillWidth: true; visible: text.length > 0; text: root.notice || root.service.previewStatus; color: StellariaTheme.warning; font.pixelSize: 11; wrapMode: Text.WordWrap }
            }
        }
        Item { implicitHeight: 4 }
    }
}
