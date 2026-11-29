import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Stellaria.StyleKit
import "MotionCatalog.js" as Catalog

ApplicationWindow {
    id: window
    readonly property real chromeSidebarWidth: 0
    objectName: "motionLab"
    width: 1180; height: 850; minimumWidth: 960; minimumHeight: 760
    visible: true; title: "Stellaria Auralis · 交互实验室"
    color: StellariaTheme.window; font.pixelSize: 13
    property int selectedPage: 0
    property int recipe: 0
    property int catalogIndex: 0
    property real intensity: 1
    readonly property int proposalCount: Catalog.items.length
    readonly property var currentRecipe: Catalog.recipes[recipe]
    readonly property var currentProposal: Catalog.items[catalogIndex]
    onActiveChanged: StellariaTheme.windowActive = active && visibility !== Window.Minimized
    onVisibilityChanged: StellariaTheme.windowActive = active && visibility !== Window.Minimized
    Component.onCompleted: { StellariaTheme.darkMode = true; StellariaTheme.windowActive = active }
    Binding { target: StellariaTheme; property: "applicationBackdrop"; value: galleryBackdrop }
    background: Rectangle {
        id: galleryBackdrop
        gradient: Gradient {
            orientation: Gradient.Horizontal
            GradientStop { position: 0; color: StellariaTheme.backgroundStart }
            GradientStop { position: StellariaTheme.backgroundMidpoint; color: StellariaTheme.backgroundMiddle }
            GradientStop { position: 1; color: StellariaTheme.backgroundEnd }
        }
    }
    ColumnLayout {
        anchors.fill: parent; anchors.margins: 26; spacing: 20
        RowLayout {
            Layout.fillWidth: true; spacing: 16
            ColumnLayout {
                spacing: 1
                Text { text: "Stellaria Auralis"; color: StellariaTheme.ink; font.family: Qt.platform.os === "osx" ? "Savoye LET" : "Segoe Script"; font.pixelSize: 34 }
                Text { text: "灵动交互实验室 · 六组体验 / 六十种方案"; color: StellariaTheme.muted; font.pixelSize: 12 }
            }
            Item { Layout.fillWidth: true }
            StellariaToggle { objectName: "labDark"; text: "深色"; checked: StellariaTheme.darkMode; onCheckedChanged: StellariaTheme.darkMode = checked }
            StellariaToggle { objectName: "labReduced"; text: "减少动态"; onCheckedChanged: StellariaTheme.reducedMotion = checked }
            StellariaToggle { objectName: "labLowPower"; text: "轻量"; onCheckedChanged: StellariaTheme.lowPower = checked }
        }
        RowLayout {
            Layout.fillWidth: true
            StellariaSegmented {
                objectName: "labPages"
                options: ["组合体验", "60 种方案", "使用与验证"]
                onSelected: function(index) { window.selectedPage = index }
            }
            Item { Layout.fillWidth: true }
            Text { text: "独立预览 · 不控制音频设备"; color: StellariaTheme.muted; font.pixelSize: 11 }
        }
        StackLayout {
            Layout.fillWidth: true; Layout.fillHeight: true
            currentIndex: window.selectedPage
            RowLayout {
                spacing: 22
                ColumnLayout {
                    Layout.preferredWidth: 165; Layout.minimumWidth: 165; Layout.maximumWidth: 165
                    Layout.fillHeight: true; spacing: 9
                    Repeater {
                        model: Catalog.recipes
                        StellariaButton {
                            required property int index
                            required property var modelData
                            objectName: "recipe-" + index
                            Layout.fillWidth: true; implicitHeight: 48
                            text: modelData.name; checked: window.recipe === index
                            variant: "ghost"; magnetic: false
                            onClicked: window.recipe = index
                        }
                    }
                    Item { Layout.fillHeight: true }
                    Text { text: "反馈强度"; color: StellariaTheme.secondary; font.pixelSize: 12 }
                    StellariaSlider {
                        objectName: "labIntensity"
                        from: .35; to: 1.4; stepSize: .05; value: 1
                        Layout.fillWidth: true; Accessible.name: "演示反馈强度"
                        onValueChanged: window.intensity = value
                    }
                    Text { text: window.intensity.toFixed(2) + " 倍"; color: StellariaTheme.muted; font.pixelSize: 11 }
                }
                ColumnLayout {
                    Layout.fillWidth: true; Layout.fillHeight: true; spacing: 14
                    StellariaPageHeader {
                        title: window.currentRecipe.name
                        subtitle: window.currentRecipe.description
                        Text { text: window.currentRecipe.subtitle; color: StellariaTheme.muted; font.pixelSize: 12 }
                    }
                    MotionStudy {
                        id: study; Layout.fillWidth: true; Layout.fillHeight: true
                        Layout.minimumHeight: 422; recipe: window.recipe; intensity: window.intensity
                    }
                    Text { text: "关联方案 " + window.currentRecipe.ids + " · 只展示其中已实现的交互，完整状态见方案页"; color: StellariaTheme.muted; font.pixelSize: 11; Layout.fillWidth: true; wrapMode: Text.WordWrap }
                }
            }
            RowLayout {
                spacing: 24
                ListView {
                    id: proposalList
                    objectName: "proposalList"
                    Layout.preferredWidth: 360; Layout.fillHeight: true
                    model: Catalog.items; clip: true; spacing: 5
                    ScrollBar.vertical: StellariaScrollBar {}
                    delegate: Button {
                        required property int index
                        required property var modelData
                        width: proposalList.width - 18; height: 57; padding: 11
                        hoverEnabled: true
                        text: modelData.id + " " + modelData.title
                        Accessible.name: text + "，" + modelData.status
                        onClicked: window.catalogIndex = index
                        background: Rectangle {
                            radius: 12
                            color: window.catalogIndex === index ? StellariaTheme.navSelected : parent.hovered ? StellariaTheme.navHover : "transparent"
                            border.width: parent.activeFocus ? 2 : 0; border.color: StellariaTheme.accent
                        }
                        contentItem: Column {
                            spacing: 3
                            Text { text: modelData.id + "  " + modelData.title; color: StellariaTheme.ink; font.pixelSize: 13 }
                            Text { text: modelData.group + " · " + modelData.status; color: StellariaTheme.muted; font.pixelSize: 11 }
                        }
                    }
                }
                StellariaGlassPanel {
                    Layout.fillWidth: true; Layout.fillHeight: true
                    ColumnLayout {
                        anchors.fill: parent; anchors.margins: 28; spacing: 18
                        Text { text: window.currentProposal.group + " / " + window.currentProposal.id; color: StellariaTheme.muted; font.pixelSize: 12 }
                        Text { objectName: "proposalTitle"; text: window.currentProposal.title; color: StellariaTheme.ink; font.pixelSize: 28; font.weight: Font.DemiBold }
                        Text { text: window.currentProposal.status; color: StellariaTheme.accent; font.pixelSize: 13 }
                        Repeater {
                            model: [
                                ["触发", window.currentProposal.trigger],
                                ["回应", window.currentProposal.response],
                                ["参数", window.currentProposal.spec],
                                ["实现代价", window.currentProposal.cost]
                            ]
                            ColumnLayout {
                                required property var modelData
                                Layout.fillWidth: true; spacing: 7
                                Text { text: modelData[0]; color: StellariaTheme.muted; font.pixelSize: 12 }
                                Text { text: modelData[1]; color: StellariaTheme.ink; font.pixelSize: 15; wrapMode: Text.WordWrap; Layout.fillWidth: true }
                            }
                        }
                        Item { Layout.fillHeight: true }
                        Text { text: "“待挑选”是方案，“实验室原型”仅供体验。“已有 / 本轮接入”才对应正式界面的实现。参数是设计值，不是性能实测。"; color: StellariaTheme.muted; font.pixelSize: 12; wrapMode: Text.WordWrap; Layout.fillWidth: true }
                    }
                }
            }
            StellariaGlassPanel {
                ColumnLayout {
                    anchors.fill: parent; anchors.margins: 32; spacing: 18
                    Text { text: "让反馈跟着意图走"; color: StellariaTheme.ink; font.pixelSize: 26; font.weight: Font.DemiBold }
                    Text { text: "面板用光感回应，操作控件用按压和回弹回应。重要功能始终支持键盘、点击和真实状态反馈。"; color: StellariaTheme.secondary; font.pixelSize: 15; wrapMode: Text.WordWrap; Layout.fillWidth: true }
                    Repeater {
                        model: [
                            "正式界面：保留鲜明按钮、音色卡片、滑块；补上玻璃面板局部光感、导航迎接、输入聚焦、开关和下拉过渡。",
                            "独立原型：六组配方用于挑选风格。这里的数值、选中和确认状态不修改作品、设备或音频服务。",
                            "减少动态：装饰过渡即时完成；轻量：关闭指针光场、磁吸与磨砂；失焦、最小化、音频忙：停止装饰更新。",
                            "事件驱动：指针更新以 33 ms 合并，静止后没有轮询。大面板不做倾斜、不跟随指针搬动。",
                            "能耗：CPU 采样与实际指针动作要有时间重合。未测 GPU 瓦数或续航，不由效果参数推断节能比例。",
                            "平台：本轮以 macOS / Qt 6.8.3 验证。Windows 需要实际构建、缩放、输入和音频并发验收。"
                        ]
                        Text { required property string modelData; text: modelData; color: StellariaTheme.secondary; font.pixelSize: 13; wrapMode: Text.WordWrap; Layout.fillWidth: true }
                    }
                    Item { Layout.fillHeight: true }
                }
            }
        }
    }
}
