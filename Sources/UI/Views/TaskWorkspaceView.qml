import Stellaria.StyleKit
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import "../Components"

ScrollView {
    id: root
    clip: true
    contentWidth: availableWidth
    ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
    ScrollBar.vertical.policy: ScrollBar.AsNeeded

    property string pageTitle: "任务工作区"
    property string pageSubtitle: "旧版功能迁移概览"
    property string glyph: "◇"
    property color accent: StellariaTheme.accent
    property string componentLabel: "尚未注册组件"
    property bool componentRequired: true
    property bool componentAvailable: false
    property string readinessDetail: "真实 BasicX 执行会话尚未接入。"
    property var overviewItems: []
    property var workflowSteps: []
    property string primaryRoute: "components"
    property string primaryText: "查看模型组件"
    property string secondaryRoute: "models"
    property string secondaryText: "打开音色库"

    readonly property string componentState: componentRequired
        ? (componentAvailable ? "组件与权重已激活" : "组件或权重未就绪")
        : "执行组件尚未注册"

    ColumnLayout {
        width: root.availableWidth
        spacing: 20

        StellariaPageHeader {
            title: root.pageTitle; subtitle: root.pageSubtitle
            Rectangle {
                implicitWidth: executionLabel.implicitWidth + 24; implicitHeight: 32; radius: 16
                color: StellariaTheme.warningSurface
                Text { id: executionLabel; anchors.centerIn: parent; text: "真实执行未就绪"; color: StellariaTheme.warning; font.pixelSize: 11 }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            Layout.preferredHeight: 310
            spacing: 14

            AuralisCard {
                Layout.fillWidth: true
                Layout.fillHeight: true
                Layout.minimumWidth: 390
                radius: 26

                ColumnLayout {
                    anchors.fill: parent
                    anchors.margins: 21
                    spacing: 11

                    RowLayout {
                        Layout.fillWidth: true
                        Text {
                            text: "迁移与就绪状态"
                            color: StellariaTheme.ink
                            font.pixelSize: 14
                            font.weight: Font.DemiBold
                        }
                        Item { Layout.fillWidth: true }
                        Rectangle {
                            implicitWidth: componentStateText.implicitWidth + 20
                            implicitHeight: 26
                            radius: 13
                            color: root.componentAvailable ? StellariaTheme.successSurface : StellariaTheme.warningSurface
                            Text {
                                id: componentStateText
                                anchors.centerIn: parent
                                text: root.componentState
                                color: root.componentAvailable ? StellariaTheme.success : StellariaTheme.warning
                                font.pixelSize: 8
                                font.weight: Font.Bold
                            }
                        }
                    }

                    Rectangle {
                        Layout.fillWidth: true
                        Layout.preferredHeight: 66
                        radius: 17
                        color: Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.075)
                        border.color: Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.16)
                        Column {
                            anchors.fill: parent
                            anchors.margins: 13
                            spacing: 5
                            Text {
                                text: root.componentLabel
                                color: StellariaTheme.secondary
                                font.pixelSize: 10
                                font.weight: Font.DemiBold
                            }
                            Text {
                                width: parent.width
                                text: root.readinessDetail
                                color: StellariaTheme.muted
                                font.pixelSize: 9
                                wrapMode: Text.WordWrap
                            }
                        }
                    }

                    Text {
                        Layout.fillWidth: true
                        text: "本页恢复旧 Mac 版的信息结构与参数入口；当前不会创建伪任务、播放直通音频或把占位结果标为完成。"
                        color: StellariaTheme.secondary
                        font.pixelSize: 10
                        wrapMode: Text.WordWrap
                    }
                    Item { Layout.fillHeight: true }
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 9
                        AuralisButton {
                            visible: root.primaryRoute.length > 0
                            text: root.primaryText
                            variant: "primary"
                            accent: root.accent
                            compact: true
                            onClicked: Auralis.currentPage = root.primaryRoute
                        }
                        AuralisButton {
                            visible: root.secondaryRoute.length > 0
                            text: root.secondaryText
                            variant: "ghost"
                            compact: true
                            onClicked: Auralis.currentPage = root.secondaryRoute
                        }
                        Item { Layout.fillWidth: true }
                    }
                }
            }

            AuralisCard {
                Layout.preferredWidth: 330
                Layout.fillHeight: true
                radius: 26

                ColumnLayout {
                    anchors.fill: parent
                    anchors.margins: 19
                    spacing: 8
                    Text {
                        text: "旧版参数概览"
                        color: StellariaTheme.ink
                        font.pixelSize: 14
                        font.weight: Font.DemiBold
                    }
                    Text {
                        text: "参数仅展示迁移边界，未接入真实执行前保持只读。"
                        color: StellariaTheme.muted
                        font.pixelSize: 9
                        wrapMode: Text.WordWrap
                        Layout.fillWidth: true
                    }
                    Rectangle { Layout.fillWidth: true; Layout.preferredHeight: 1; color: StellariaTheme.separator }
                    Repeater {
                        model: root.overviewItems
                        delegate: RowLayout {
                            required property string modelData
                            Layout.fillWidth: true
                            spacing: 8
                            Rectangle {
                                width: 6
                                height: 6
                                radius: 3
                                color: root.accent
                            }
                            Text {
                                text: modelData
                                color: StellariaTheme.secondary
                                font.pixelSize: 9
                                wrapMode: Text.WordWrap
                                Layout.fillWidth: true
                            }
                        }
                    }
                    Item { Layout.fillHeight: true }
                }
            }
        }

        AuralisCard {
            Layout.fillWidth: true
            Layout.preferredHeight: Math.max(116, workflowColumn.implicitHeight + 38)
            radius: 24
            elevated: false

            ColumnLayout {
                id: workflowColumn
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.margins: 18
                spacing: 8
                Text {
                    text: "迁移后的工作流"
                    color: StellariaTheme.secondary
                    font.pixelSize: 12
                    font.weight: Font.DemiBold
                }
                Flow {
                    Layout.fillWidth: true
                    spacing: 8
                    Repeater {
                        model: root.workflowSteps
                        delegate: Rectangle {
                            required property string modelData
                            implicitWidth: stepText.implicitWidth + 24
                            implicitHeight: 30
                            radius: 15
                            color: Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.075)
                            border.color: Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.13)
                            Text {
                                id: stepText
                                anchors.centerIn: parent
                                text: modelData
                                color: StellariaTheme.secondary
                                font.pixelSize: 9
                            }
                        }
                    }
                }
            }
        }
    }
}
