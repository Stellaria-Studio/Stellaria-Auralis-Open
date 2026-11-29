import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import "../Components"
import Stellaria.StyleKit
ScrollView {
    id: root
    clip: true; contentWidth: availableWidth; contentHeight: body.implicitHeight + 56
    ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
    ScrollBar.vertical: AuralisScrollBar {}
    Binding { target: root.contentItem; property: "boundsBehavior"; value: Flickable.StopAtBounds }
    component ValueRow: RowLayout {
        property string label: ""
        property string value: ""
        Layout.fillWidth: true
        Text { text: parent.label; font.pixelSize: 12; color: StellariaTheme.muted; Layout.fillWidth: true }
        Text { text: parent.value; font.pixelSize: 12; color: StellariaTheme.secondary; wrapMode: Text.WordWrap; horizontalAlignment: Text.AlignRight; Layout.maximumWidth: 280 }
    }
    ColumnLayout {
        id: body
        x: StellariaTheme.pageInset; y: StellariaTheme.pageInset; width: root.availableWidth - StellariaTheme.pageInset * 2; spacing: 20
        PageTitle { title: "设置"; subtitle: "音频设备、计算路径与诊断"; Layout.fillWidth: true }
        AuralisCard {
            Layout.fillWidth: true; implicitHeight: compute.implicitHeight + 40
            ColumnLayout {
                id: compute
                anchors.fill: parent; anchors.margins: 20; spacing: 17
                SectionHeading { title: "计算后端"; symbol: "cpu"; Layout.fillWidth: true }
                RowLayout {
                    Layout.fillWidth: true; spacing: 12
                    Repeater {
                        model: [
                            {name:"自动",detail:"按当前任务自动选择",symbol:"compose",ready:true},
                            {name:"SP12",detail:"Metal 高精度路线",symbol:"models",ready:false},
                            {name:"SP4",detail:"低比特高性能路线（准备中）",symbol:"waveform",ready:false},
                            {name:"MPSGraph",detail:"兼容与回退",symbol:"graph",ready:false}
                        ]
                        delegate: Button {
                            required property var modelData
                            Layout.fillWidth: true; Layout.preferredWidth: 1; implicitHeight: 70
                            enabled: modelData.ready && !Auralis.engineRunning; hoverEnabled: true
                            Accessible.name: modelData.name
                            background: Rectangle {
                                radius: 15; color: modelData.ready ? StellariaTheme.accentSoft : StellariaTheme.input
                                border.width: modelData.ready ? 1 : 0; border.color: StellariaTheme.accent
                            }
                            contentItem: RowLayout {
                                spacing: 10
                                AuralisIcon { name: modelData.symbol; Layout.preferredWidth: 22; Layout.preferredHeight: 22; opacity: modelData.ready ? 1 : .6 }
                                ColumnLayout {
                                    Layout.fillWidth: true; spacing: 3
                                    Text { text: modelData.name; color: modelData.ready ? StellariaTheme.secondary : StellariaTheme.muted; font.pixelSize: 14; font.weight: Font.Bold }
                                    Text { text: modelData.detail; font.pixelSize: 10; color: StellariaTheme.muted; wrapMode: Text.WordWrap; Layout.fillWidth: true }
                                }
                                Text { visible: modelData.ready; text: "●"; color: StellariaTheme.accent; font.pixelSize: 13 }
                            }
                            onClicked: Auralis.computeProfile = "Auto"
                            ToolTip.visible: hovered && !modelData.ready
                            ToolTip.text: "当前 BasicX 平台尚未启用此独立计算选项"
                        }
                    }
                }
                Rectangle { Layout.fillWidth: true; height: 1; color: StellariaTheme.separator; Layout.topMargin: 1 }
                ValueRow { label: "当前选择"; value: Auralis.computeProfile === "Auto" ? "自动" : Auralis.computeProfile }
                Text { text: Auralis.deviceName + " · 计算路径由 BasicX 自动选择"; color: StellariaTheme.muted; font.pixelSize: 11; Layout.fillWidth: true; wrapMode: Text.WordWrap }
                AuralisButton { text: details.visible ? "⌄ 计算详情" : "› 计算详情"; variant: "ghost"; onClicked: details.visible = !details.visible }
                Text { id: details; visible: false; text: Auralis.deviceSummary + "\n" + Auralis.capabilitySummary(); color: StellariaTheme.muted; font.pixelSize: 11; Layout.fillWidth: true; wrapMode: Text.WordWrap }
            }
        }
        RowLayout {
            Layout.fillWidth: true; spacing: 18
            AuralisCard {
                Layout.fillWidth: true; Layout.preferredWidth: 1; Layout.alignment: Qt.AlignTop
                implicitHeight: audio.implicitHeight + 40
                ColumnLayout {
                    id: audio
                    anchors.fill: parent; anchors.margins: 20; spacing: 17
                    SectionHeading { title: "音频路由"; symbol: "volume"; Layout.fillWidth: true; Layout.bottomMargin: 1 }
                    RowLayout { Layout.fillWidth: true; Text { text: "音频输入"; font.pixelSize: 12; color: StellariaTheme.muted; Layout.preferredWidth: 100 } AudioRoutePicker { title: "音频输入"; flow: "input"; showTitle: false; Layout.fillWidth: true } }
                    RowLayout { Layout.fillWidth: true; Text { text: "变声音频输出"; font.pixelSize: 12; color: StellariaTheme.muted; Layout.preferredWidth: 100 } AudioRoutePicker { title: "变声音频输出"; flow: "output"; showTitle: false; Layout.fillWidth: true } }
                    RowLayout { Layout.fillWidth: true; Text { text: "监听输出"; font.pixelSize: 12; color: StellariaTheme.muted; Layout.preferredWidth: 100 } AudioRoutePicker { title: "监听输出"; flow: "monitor"; showTitle: false; Layout.fillWidth: true } }
                    ValueRow { label: "内部格式"; value: "48 kHz · Float32 · Mono" }
                }
            }
            AuralisCard {
                Layout.fillWidth: true; Layout.preferredWidth: 1; Layout.alignment: Qt.AlignTop
                implicitHeight: microphone.implicitHeight + 40
                ColumnLayout {
                    id: microphone
                    anchors.fill: parent; anchors.margins: 20; spacing: 15
                    SectionHeading { title: "虚拟麦克风"; symbol: "mic"; Layout.fillWidth: true }
                    ValueRow { label: "设备"; value: "Stellaria Auralis Virtual Microphone" }
                    ValueRow { label: "连接"; value: "尚未接入当前音频服务" }
                    ValueRow { label: "App 内管理"; value: "暂未启用" }
                    Text { text: "可将变声音频输出选为已安装的虚拟音频设备，再在会议软件中选择同一设备作为麦克风。"; color: StellariaTheme.muted; font.pixelSize: 11; Layout.fillWidth: true; wrapMode: Text.WordWrap; lineHeight: 1.25 }
                    RowLayout { AuralisButton { text: "本机安装"; enabled: false } AuralisButton { text: "卸载"; enabled: false } Item { Layout.fillWidth: true } }
                }
            }
        }
        AuralisCard {
            Layout.fillWidth: true
            implicitHeight: appearanceControls.implicitHeight + 40
            ColumnLayout {
                id: appearanceControls
                anchors.fill: parent; anchors.margins: 20; spacing: 12
                SectionHeading { title: "外观与动态效果"; symbol: "settings"; Layout.fillWidth: true }
                RowLayout {
                    Layout.fillWidth: true
                    Text { text: "颜色模式"; color: StellariaTheme.secondary; font.pixelSize: 12; Layout.fillWidth: true }
                    StellariaSegmented {
                        objectName: "appearanceModes"
                        options: ["浅色", "深色"]
                        implicitWidth: 210; implicitHeight: 34
                        controlled: true
                        currentIndex: Auralis.appearance.darkMode ? 1 : 0
                        onSelected: function(index) { Auralis.appearance.darkMode = index === 1 }
                    }
                }
                ValueRow { label: "交互风格"; value: StellariaTheme.feedbackStyle }
                StellariaToggle {
                    text: "轻量模式"
                    checked: Auralis.appearance.lowPower
                    onCheckedChanged: if (Auralis.appearance.lowPower !== checked) Auralis.appearance.lowPower = checked
                }
                Text { text: "使用柔和实色面板，关闭磨砂与指针柔光。"; color: StellariaTheme.muted; font.pixelSize: 11 }
                StellariaToggle {
                    text: "减少动态效果"
                    checked: Auralis.appearance.reducedMotion
                    onCheckedChanged: if (Auralis.appearance.reducedMotion !== checked) Auralis.appearance.reducedMotion = checked
                }
                Text { text: "关闭悬浮位移、卡片倾斜与弹性动画；音频处理期间会自动暂停装饰动效。"; color: StellariaTheme.muted; font.pixelSize: 11; wrapMode: Text.WordWrap; Layout.fillWidth: true }
            }
        }
        AuralisCard {
            Layout.fillWidth: true; implicitHeight: 104
            ColumnLayout {
                anchors.fill: parent; anchors.margins: 20; spacing: 12
                SectionHeading { title: "全局快捷键与诊断"; symbol: "settings"; Layout.fillWidth: true }
                RowLayout {
                    Text { text: "设备信息与音频状态"; color: StellariaTheme.muted; font.pixelSize: 12; Layout.fillWidth: true }
                    AuralisButton { text: "刷新设备"; onClicked: Auralis.refreshDevices() }
                    AuralisButton { text: "实时调音"; onClicked: Auralis.currentPage = "tune" }
                }
            }
        }
    }
}
