import Stellaria.StyleKit
import QtQuick
import QtQuick.Layouts
import "../Components"

Item {
    ColumnLayout {
        anchors.fill: parent
        spacing: 20

        StellariaPageHeader {
            title: "现代音频工作台"
            subtitle: "管理实时变声、离线制作、角色声线与歌曲工程。"
        }

        RowLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.minimumHeight: 300
            spacing: 16

            Repeater {
                model: [
                    {
                        title: "实时变声", subtitle: "麦克风与系统音频",
                        glyph: "◉", accent: StellariaTheme.accent, tint: StellariaTheme.roseSurface, page: "realtime",
                        available: Auralis.realtimeRvcAvailable,
                        points: ["选择输入与输出设备", "音高、共振峰与混合", "执行状态以组件检查为准"]
                    },
                    {
                        title: "人声处理", subtitle: "歌曲、人声与工程渲染",
                        glyph: "◆", accent: StellariaTheme.accent, tint: StellariaTheme.accentSoft, page: "production",
                        available: Auralis.offlineRvcAvailable || Auralis.ttsAvailable || Auralis.svcAvailable || Auralis.midiSingingAvailable,
                        points: ["导入歌曲或干声", "选择可用的处理服务", "试听并另存已生成结果"]
                    },
                    {
                        title: "角色声线", subtitle: "四种来源创建声音",
                        glyph: "✦", accent: StellariaTheme.danger, tint: StellariaTheme.dangerSurface, page: "character",
                        available: true,
                        points: ["查看声线来源与模型", "能力以组件就绪状态为准", "完整 AVF 生成尚未接入"]
                    }
                ]
                delegate: AuralisCard {
                    required property var modelData
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    Layout.minimumWidth: 250
                    interactive: true
                    radius: 30
                    surfaceColor: hovered ? StellariaTheme.surfaceHover : StellariaTheme.surface

                    ColumnLayout {
                        anchors.fill: parent
                        anchors.margins: 25
                        spacing: 10

                        Rectangle {
                            width: 56; height: 56; radius: 18
                            color: modelData.tint
                            border.color: StellariaTheme.surface
                            Text {
                                anchors.centerIn: parent
                                text: modelData.glyph
                                color: modelData.accent
                                font.pixelSize: 26
                            }
                        }
                        Item { Layout.preferredHeight: 5 }
                        Text { text: modelData.title; color: StellariaTheme.ink; font.pixelSize: 18; font.weight: Font.Bold }
                        Text { text: modelData.subtitle; color: StellariaTheme.muted; font.pixelSize: 10 }
                        Item { Layout.preferredHeight: 2 }

                        Repeater {
                            model: modelData.points
                            delegate: RowLayout {
                                required property string modelData
                                Layout.fillWidth: true
                                spacing: 9
                                Text { text: "✓"; color: StellariaTheme.muted; font.pixelSize: 11 }
                                Text { text: modelData; color: StellariaTheme.secondary; font.pixelSize: 10; Layout.fillWidth: true }
                            }
                        }

                        Item { Layout.fillHeight: true }
                        RowLayout {
                            Layout.fillWidth: true
                        Text {
                            text: modelData.available ? "打开工作区" : "需要模型组件"
                            color: modelData.accent
                            font.pixelSize: 10
                            font.weight: Font.DemiBold
                        }
                            Item { Layout.fillWidth: true }
                            Text { text: "→"; color: modelData.accent; font.pixelSize: 22; font.weight: Font.Light }
                        }
                    }
                    TapHandler {
                        onTapped: Auralis.currentPage = modelData.available
                            ? modelData.page : "components"
                    }
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            Layout.preferredHeight: 148
            Layout.minimumHeight: 148
            Layout.maximumHeight: 148
            spacing: 16

            AuralisCard {
                Layout.fillWidth: true
                Layout.fillHeight: true
                radius: 26
                ColumnLayout {
                    anchors.fill: parent; anchors.margins: 20; spacing: 10
                    RowLayout {
                        Layout.fillWidth: true
                        Text { text: "当前轨道布局"; color: StellariaTheme.ink; font.pixelSize: 13; font.weight: Font.DemiBold }
                        Item { Layout.fillWidth: true }
                        AuralisButton { text: "打开歌曲工程"; variant: "primary"; compact: true; onClicked: Auralis.currentPage = "timeline" }
                    }
                    RowLayout {
                        Layout.fillWidth: true; spacing: 26
                        Repeater {
                            model: [
                                ["⌁", "—", "音频编辑未接入"], ["▥", String(Auralis.timelineTracks.length), "轨道布局"],
                                ["⌘", "—", "图分析未接入"],
                                ["◆", String(Auralis.modelComponents.filter(function(component) { return component.enabled }).length), "已启用组件"]
                            ]
                            delegate: RowLayout {
                                required property var modelData
                                spacing: 8
                                Text { text: modelData[0]; color: StellariaTheme.secondary; font.pixelSize: 17 }
                                ColumnLayout { spacing: 0
                                    Text { text: modelData[1]; color: StellariaTheme.ink; font.pixelSize: 15; font.weight: Font.Bold }
                                    Text { text: modelData[2]; color: StellariaTheme.muted; font.pixelSize: 8 }
                                }
                            }
                        }
                        Item { Layout.fillWidth: true }
                    }
                }
            }

            AuralisCard {
                Layout.preferredWidth: 382
                Layout.fillHeight: true
                radius: 26
                ColumnLayout {
                    anchors.fill: parent; anchors.margins: 20; spacing: 7
                    Text { text: "执行策略"; color: StellariaTheme.ink; font.pixelSize: 13; font.weight: Font.DemiBold }
                    Repeater {
                        model: [
                            ["▦", "BasicX 管理全局 DAG、并发、内存与任务上下文"],
                            ["◇", "SPX 分析连续原生区域、精度与 Kernel"],
                            ["⌁", "StSL 编译并缓存设备专属着色器"]
                        ]
                        delegate: RowLayout {
                            required property var modelData
                            Layout.fillWidth: true; spacing: 9
                            Text { text: modelData[0]; color: StellariaTheme.accent; font.pixelSize: 11 }
                            Text { text: modelData[1]; color: StellariaTheme.secondary; font.pixelSize: 9; Layout.fillWidth: true; elide: Text.ElideRight }
                        }
                    }
                }
            }
        }
    }
}
