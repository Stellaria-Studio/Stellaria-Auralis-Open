import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Layouts
import "../Components"
import Stellaria.StyleKit
ScrollView {
    id: root
    objectName: "vocalProduction"
    clip: true; contentWidth: availableWidth; contentHeight: body.implicitHeight + 54
    ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
    ScrollBar.vertical: AuralisScrollBar {}
    Binding { target: root.contentItem; property: "boundsBehavior"; value: Flickable.StopAtBounds }
    readonly property var service: Auralis.audioServices
    readonly property var voices: service.voiceModels
    property int mode: 2
    property string sourcePath: ""
    property string outputPath: ""
    property string voicePath: ""
    property string separationService: "separate"
    property bool draftReady: false
    property int loadedMode: 2
    readonly property bool roformer: separationService === "separate-roformer"
    readonly property string serviceId: mode === 1 ? "offline-rvc" : mode === 2 ? separationService : "svc"
    readonly property bool ready: { let rows=service.services; return service.available(serviceId) }
    readonly property bool ownsTask: service.activeService === serviceId
    readonly property string submissionMessage: service.submissionError.service === serviceId ? service.submissionError.message : ""
    function restoreDraft() {
        let saved=service.draft(mode===1 ? "offline-rvc" : "separate")
        sourcePath=saved.input || ""; outputPath=saved.output || ""
        let settings=saved.parameters || ({})
        if (mode===2) separationService=settings.separator === "separate-roformer" ? "separate-roformer" : "separate"
        let semitones=Number(settings.pitch || 0)
        pitch.value=isFinite(semitones) ? Math.max(-24, Math.min(24, Math.round(semitones))) : 0
        voicePath=service.selectedVoicePath
        loadedMode=mode
    }
    function rememberDraft() {
        if (!draftReady) return
        // RVC is the same business draft as the cover workspace. Separation
        // keeps its own material; the unavailable SVC prototype owns no job.
        if (loadedMode===1)
            service.saveDraft("offline-rvc",sourcePath,outputPath,({model:voicePath,pitch:Math.round(pitch.value)}))
        let saved=service.draft("separate")
        let settings=saved.parameters || ({})
        settings.productionMode=mode
        settings.separator=separationService
        service.saveDraft("separate",loadedMode===2 ? sourcePath : saved.input || "",
                          loadedMode===2 ? outputPath : saved.output || "",settings)
    }
    onModeChanged: {
        if (!draftReady) return
        rememberDraft()
        restoreDraft()
    }
    Component.onCompleted: {
        let saved=service.draft("separate")
        let selected=saved.parameters ? saved.parameters.productionMode : undefined
        separationService=saved.parameters && saved.parameters.separator === "separate-roformer" ? "separate-roformer" : "separate"
        if (selected===0 || selected===1 || selected===2) mode=selected
        restoreDraft()
        draftReady=true
    }
    Component.onDestruction: rememberDraft()
    Connections {
        target: root.service
        function onInputPrepared(target) {
            if (target==="offline-rvc" && root.mode===1) root.restoreDraft()
        }
    }
    FileDialog { id: sourceDialog; title: "选择歌曲或干人声"; nameFilters: ["音频 (*.wav *.mp3 *.m4a *.flac *.ogg)"]; onAccepted: root.sourcePath=selectedFile.toString() }
    FileDialog { id: voiceDialog; title: "选择 RVC 音色"; nameFilters: ["RVC 模型 (*.pth)"]; onAccepted: { if (root.service.addVoiceModel(selectedFile.toString())) root.voicePath=root.service.selectedVoicePath } }
    FolderDialog { id: outputDialog; title: "选择导出目录"; onAccepted: root.outputPath=selectedFolder.toString() }
    component FileRow: RowLayout {
        property string title: ""
        property string path: ""
        property bool canOpen: false
        signal choose()
        Layout.fillWidth: true
        ColumnLayout {
            spacing: 3; Layout.fillWidth: true
            Text { text: parent.parent.title; color: StellariaTheme.secondary; font.pixelSize: 12; font.weight: Font.DemiBold }
            Text { text: root.service.fileName(parent.parent.path); color: StellariaTheme.muted; font.pixelSize: 11; elide: Text.ElideMiddle; Layout.fillWidth: true }
        }
        AuralisButton { visible: parent.canOpen && parent.path.length>0; text: "打开"; variant: "ghost"; onClicked: root.service.openDirectory(parent.path) }
        AuralisButton { text: "选择"; enabled: parent.enabled && !root.service.running; onClicked: parent.choose() }
    }
    component Segment: StellariaSegmented {
        property int selection: 0
        signal chosen(int index)
        Layout.fillWidth: true
        implicitHeight: 31
        implicitWidth: 260
        controlled: true
        accentSelection: true
        currentIndex: selection
        enabled: !root.service.running
        onSelected: function(index) { chosen(index) }
    }
    ColumnLayout {
        id: body
        x: StellariaTheme.pageInset; y: StellariaTheme.pageInset; width: root.availableWidth - StellariaTheme.pageInset * 2; spacing: 20
        PageTitle {
            title: "人声处理"; subtitle: "歌曲分离、SVC、离线 RVC、分段重生成与导出"
            Rectangle { implicitWidth: 116; implicitHeight: 31; radius: 18; color: StellariaTheme.surface; border.color: StellariaTheme.line
                Text { anchors.centerIn: parent; text: "本机音频处理"; color: StellariaTheme.secondary; font.pixelSize: 10; font.weight: Font.DemiBold }
            }
        }
        RowLayout {
            Layout.fillWidth: true; spacing: 18
            AuralisCard {
                Layout.fillWidth: true; Layout.preferredWidth: 1; Layout.alignment: Qt.AlignTop
                implicitHeight: materials.implicitHeight + 40
                ColumnLayout {
                    id: materials
                    anchors.fill: parent; anchors.margins: 20; spacing: 14
                    SectionHeading { title: "制作素材"; symbol: "singer"; Layout.fillWidth: true }
                    RowLayout {
                        Layout.fillWidth: true
                        Text { text: "模型库音色"; color: StellariaTheme.secondary; font.pixelSize: 13 }
                        AuralisComboBox {
                            Layout.fillWidth: true; Accessible.name: "模型库音色"
                            model: ["尚未选择"].concat(root.voices.map(function(v){return v.name}))
                            currentIndex: root.voicePath.length && root.voices.length ? root.service.selectedVoiceIndex+1 : 0
                            enabled: !root.service.running
                            onActivated: { root.voicePath=currentIndex>0?root.voices[currentIndex-1].path:""; if(currentIndex>0)root.service.selectedVoiceIndex=currentIndex-1 }
                        }
                    }
                    AuralisButton { text: "⊕ 增加音色或模型"; variant: "ghost"; onClicked: voiceDialog.open() }
                    StellariaDropZone {
                        Layout.fillWidth: true; implicitHeight: 72
                        enabled: !root.service.running
                        dialogTitle: "选择歌曲或干人声"
                        fileName: root.sourcePath.length ? root.service.fileName(root.sourcePath) : ""
                        onFileAccepted: function(file) { root.sourcePath = file.toString() }
                    }
                    RowLayout {
                        visible: root.mode===0; Layout.fillWidth: true
                        Text { text: "Seed-VC 基础模型"; color: StellariaTheme.secondary; font.pixelSize: 12 }
                        AuralisComboBox { Layout.fillWidth: true; model: ["官方 Seed-VC SVC 44 kHz"]; enabled: false }
                    }
                    Text { visible: root.mode===0; text: "开放基础模型，音色由参考语音决定 · 当前组件尚未接入"; font.pixelSize: 10; color: StellariaTheme.muted; wrapMode: Text.WordWrap; Layout.fillWidth: true }
                    FileRow { visible: root.mode===0; title: "音色参考"; enabled: false }
                    FileRow { visible: root.mode===0; title: "可选训练检查点"; enabled: false }
                    FileRow { visible: root.mode===0; title: "可选训练配置"; enabled: false }
                    FileRow { visible: root.mode===1; title: "RVC .pth 模型"; path: root.voicePath; onChoose: voiceDialog.open() }
                    Text { visible: root.mode===1; text: "使用清晰干声转换音色；默认 Saisho Utane 音色的导出包含 CC BY 4.0 署名。"; color: StellariaTheme.muted; font.pixelSize: 11; Layout.fillWidth: true; wrapMode: Text.WordWrap }
                    ColumnLayout {
                        Layout.fillWidth: true; spacing: 5
                        RowLayout {
                            Layout.fillWidth: true
                            Text { text: root.mode===2 ? (root.roformer ? "人声与伴奏模型" : "通用六轨模型") : "LeadFocus 三轨模型"; color: StellariaTheme.secondary; font.pixelSize: 12; font.weight: Font.DemiBold; Layout.fillWidth: true }
                            Text { text: root.mode===2 && root.ready ? "已就绪" : "组件待准备"; font.pixelSize: 11; color: StellariaTheme.muted }
                            AuralisButton { text: "重新检测"; variant: "ghost"; compact: true; enabled: !root.service.running; onClicked: root.service.refresh() }
                        }
                        Text { text: root.mode===2 ? (root.roformer ? "导出总人声与伴奏；不区分主唱和和声。" : "导出人声、鼓、贝斯、吉他、钢琴、其他及独立伴奏。") : "模型执行能力以本机组件的验证状态为准。"; font.pixelSize: 10; color: StellariaTheme.muted; Layout.fillWidth: true; wrapMode: Text.WordWrap }
                    }
                    FileRow { title: "导出目录"; path: root.outputPath; canOpen: true; onChoose: outputDialog.open() }
                    Text { text: "Voice Pack 统一保存参考音频、RVC/SVC/TTS 绑定、来源和许可；默认 F0 为 RMVPE。"; font.pixelSize: 11; color: StellariaTheme.muted; Layout.fillWidth: true; wrapMode: Text.WordWrap }
                }
            }
            AuralisCard {
                Layout.fillWidth: true; Layout.preferredWidth: 1; Layout.alignment: Qt.AlignTop
                implicitHeight: process.implicitHeight + 40
                ColumnLayout {
                    id: process
                    anchors.fill: parent; anchors.margins: 20; spacing: 14
                    SectionHeading { title: "处理流程"; symbol: "waveform"; Layout.fillWidth: true }
                    RowLayout {
                        Layout.fillWidth: true
                        Text { text: "主模型"; color: StellariaTheme.secondary; font.pixelSize: 12 }
                        Segment { objectName: "processingModes"; options: ["Seed-VC 44k SVC","RVC 离线","仅拆分音乐"]; selection: root.mode; onChosen: function(index){root.mode=index} }
                    }
                    RowLayout {
                        visible: root.mode===2; Layout.fillWidth: true
                        Text { text: "分离模型"; color: StellariaTheme.secondary; font.pixelSize: 12 }
                        AuralisComboBox {
                            objectName: "separationModel"
                            Layout.fillWidth: true; Accessible.name: "分离模型"
                            model: ["HTDemucs · 六轨", "RoFormer · 人声与伴奏"]
                            currentIndex: root.roformer ? 1 : 0
                            enabled: !root.service.running && !root.service.exporting
                            onActivated: root.separationService = currentIndex===1 ? "separate-roformer" : "separate"
                        }
                    }
                    AuralisCheckBox { text: root.mode===2 ? (root.roformer ? "RoFormer 人声与伴奏分离" : "HTDemucs 六轨分离") : "拆分人声 / 伴奏（待接入）"; checked: root.mode!==1; enabled: false }
                    Item { Layout.preferredHeight: 5 }
                    Segment {
                        options: ["Auralis 主唱优先","双模型融合","精调单模型","快速单模型"]
                        selection: root.mode===2?3:0; selectable: root.mode===2?[3]:[-1]
                    }
                    Text { text: root.mode===0 ? "先分离总人声，再依据歌手音色区分主唱、接唱与和声。该流程等待组件接入。" : root.mode===1 ? "保留输入的语言与节奏，使用 RMVPE 提取音高并转换音色。" : (root.roformer ? "本机人声与伴奏分离，原始素材保持不变；每次任务生成独立结果目录。" : "本机六轨分离，原始素材保持不变；每次任务生成独立结果目录。"); color: StellariaTheme.muted; font.pixelSize: 11; Layout.fillWidth: true; wrapMode: Text.WordWrap; Layout.topMargin: 8 }
                    AuralisCheckBox { text: "F0、颤音与气口控制（待接入）"; checked: false; enabled: false }
                    AuralisCheckBox { text: "固定分段长度（待接入）"; checked: false; enabled: false }
                    RowLayout {
                        Layout.fillWidth: true
                        Text { text: "升降调"; color: StellariaTheme.secondary; font.pixelSize: 12; Layout.fillWidth: true }
                        Text { text: pitch.value.toFixed(2)+" st"; color: StellariaTheme.muted; font.pixelSize: 12; font.family: Qt.platform.os === "osx" ? "Menlo" : "Consolas" }
                    }
                    AuralisSlider { id: pitch; objectName: "vocalProductionPitch"; Layout.fillWidth: true; from: -24; to: 24; stepSize: 1; value: 0; enabled: root.mode===1 && !root.service.running; Accessible.name: "人声处理移调" }
                    RowLayout {
                        Layout.fillWidth: true
                        Text { text: "分段重生成"; color: StellariaTheme.secondary; font.pixelSize: 12; Layout.fillWidth: true }
                        AuralisTextField { text: "0"; Layout.preferredWidth: 75; enabled: false }
                        Text { text: "–"; color: StellariaTheme.secondary }
                        AuralisTextField { text: "0"; Layout.preferredWidth: 75; enabled: false }
                    }
                }
            }
        }
        RowLayout {
            Layout.fillWidth: true; spacing: 18
            AuralisCard {
                Layout.fillWidth: true; Layout.preferredWidth: 1; Layout.alignment: Qt.AlignTop
                implicitHeight: exports.implicitHeight + 40
                ColumnLayout {
                    id: exports; anchors.fill: parent; anchors.margins: 20; spacing: 12
                    SectionHeading { title: "声音与混音"; symbol: "export"; Layout.fillWidth: true }
                    AuralisCheckBox { text: "导出原始分离人声和纯伴奏"; checked: root.mode!==1; enabled: false }
                    AuralisCheckBox { text: "导出变声干人声"; checked: root.mode===1; enabled: false }
                    Text { text: "音频在本机处理，已有导出不会被覆盖。"; color: StellariaTheme.muted; font.pixelSize: 11 }
                }
            }
            AuralisCard {
                Layout.fillWidth: true; Layout.preferredWidth: 1; Layout.alignment: Qt.AlignTop
                implicitHeight: functions.implicitHeight + 40
                ColumnLayout {
                    id: functions; anchors.fill: parent; anchors.margins: 20; spacing: 15
                    SectionHeading { title: "可用功能"; symbol: "badge"; Layout.fillWidth: true }
                    Text { text: "任务按本机实际安装和验证状态启用。"; color: StellariaTheme.muted; font.pixelSize: 11; Layout.fillWidth: true; wrapMode: Text.WordWrap }
                    Flow {
                        Layout.fillWidth: true; spacing: 14
                        Repeater {
                            model: [{name:"FFmpeg",ready:root.service.available("separate")},{name:"Demucs",ready:root.service.available("separate")},{name:"RoFormer",ready:root.service.available("separate-roformer")},{name:"Seed-VC",ready:false},{name:"模型缓存",ready:root.voices.length>0},{name:"TTS",ready:root.service.available("tts")},{name:"RVC",ready:root.service.available("offline-rvc")}]
                            delegate: Text { required property var modelData; text:(modelData.ready?"● ":"○ ")+modelData.name; color:modelData.ready?StellariaTheme.success:StellariaTheme.muted; font.pixelSize: 11; font.weight: Font.DemiBold }
                        }
                    }
                }
            }
        }
        AuralisCard {
            Layout.fillWidth: true; implicitHeight: task.implicitHeight + 40
            ColumnLayout {
                id: task; anchors.fill: parent; anchors.margins: 20; spacing: 13
                RowLayout {
                    Layout.fillWidth: true
                    AuralisButton {
                        text: root.service.running ? "正在处理…" : root.mode===0 ? "等待 Seed-VC 组件" : "开始制作"
                        variant: "primary"
                        enabled: root.ready && !root.service.running && !root.service.exporting && root.service.blockingReason.length===0 && root.sourcePath.length>0 && root.outputPath.length>0 && (root.mode!==1 || root.voicePath.length>0)
                        onClicked: root.service.submit(root.serviceId,root.sourcePath,root.outputPath,({model:root.voicePath,pitch:Math.round(pitch.value)}))
                    }
                    AuralisButton { text: "取消"; visible: root.ownsTask && root.service.running; onClicked: root.service.cancel() }
                    Item { Layout.fillWidth: true }
                    AuralisButton { text: "打开结果"; visible: root.ownsTask && root.service.outputs.length>0; onClicked: root.service.openOutputFolder() }
                }
                AuralisProgressBar { Layout.fillWidth: true; value: root.ownsTask?root.service.progress:0; indeterminate: root.ownsTask && root.service.running }
                Text { text: root.submissionMessage.length>0?"未开始新任务："+root.submissionMessage:root.service.blockingReason.length>0?root.service.blockingReason:root.ownsTask?root.service.status:root.mode===0?"选择已就绪的 RVC 离线或仅拆分音乐可开始本机任务。":"请选择素材和导出目录"; color:StellariaTheme.muted; font.pixelSize:11; Layout.fillWidth:true; wrapMode:Text.WordWrap; Accessible.name: "任务状态：" + text }
                AudioResultList { serviceId: root.serviceId }
            }
        }
    }
}
