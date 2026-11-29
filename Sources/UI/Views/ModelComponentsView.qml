import Stellaria.StyleKit
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import "../Components"

Item {
    id: root
    readonly property var builtInComponent: Auralis.modelComponents.find(function(component) {
        return component.builtIn
    }) || ({enabled: false, status: "正在检测"})

    function stateColor(component) {
        if (component.executionReady)
            return StellariaTheme.success
        if (component.enabled)
            return StellariaTheme.warning
        if (component.componentInstalled && component.runtimeCompatible)
            return StellariaTheme.warning
        return StellariaTheme.accent
    }

    function stateGlyph(component) {
        if (component.executionReady)
            return "✓"
        if (component.settingsVisible)
            return "⚙"
        if (component.componentInstalled)
            return "⇣"
        return "＋"
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 20

        StellariaPageHeader {
            title: "模型组件"; subtitle: "按需安装模型引擎与权重，查看真实就绪状态。"
            AuralisButton { text: "重新检测"; variant: "primary"; onClicked: Auralis.refreshModelComponents() }
        }

        AuralisCard {
            Layout.fillWidth: true
            Layout.preferredHeight: 82
            radius: 22
            surfaceColor: StellariaTheme.surface
            borderColor: StellariaTheme.line

            RowLayout {
                anchors.fill: parent
                anchors.margins: 16
                spacing: 13

                Rectangle {
                    width: 44
                    height: 44
                    radius: 14
                    color: StellariaTheme.accent
                    Text {
                        anchors.centerIn: parent
                        text: "AVF"
                        color: StellariaTheme.tintText
                        font.pixelSize: 11
                        font.weight: Font.Bold
                    }
                }
                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 2
                    Text {
                        text: "Auralis Voice Foundation 随软件提供"
                        color: StellariaTheme.secondary
                        font.pixelSize: 12
                        font.weight: Font.DemiBold
                    }
                    Text {
                        text: "共享 Foundation 负责说话与歌唱表征；角色音色和用户权重仍由你自行选择。"
                        color: StellariaTheme.muted
                        font.pixelSize: 9
                    }
                }
                Rectangle {
                    implicitWidth: builtInLabel.implicitWidth + 20
                    implicitHeight: 26
                    radius: 13
                    color: StellariaTheme.successSurface
                    border.color: StellariaTheme.success
                    Text {
                        id: builtInLabel
                        anchors.centerIn: parent
                        text: root.builtInComponent.executionReady
                            ? "软件内置 · 执行就绪"
                            : (root.builtInComponent.enabled ? "软件内置 · 契约就绪" : root.builtInComponent.status)
                        color: root.builtInComponent.executionReady ? StellariaTheme.success : StellariaTheme.warning
                        font.pixelSize: 9
                        font.weight: Font.Bold
                    }
                }
            }
        }

        GridView {
            id: componentGrid
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            cellWidth: Math.max(330, width / 2)
            cellHeight: 244
            model: Auralis.modelComponents.filter(function(component) {
                return !component.builtIn
            })

            delegate: AuralisCard {
                id: componentCard
                required property var modelData
                required property int index
                width: componentGrid.cellWidth - 13
                height: componentGrid.cellHeight - 13
                radius: 24
                borderColor: modelData.settingsVisible
                    ? Qt.rgba(0.27, 0.66, 0.47, 0.36)
                    : Qt.rgba(0.43, 0.34, 0.84, 0.18)

                ColumnLayout {
                    anchors.fill: parent
                    anchors.margins: 17
                    spacing: 9

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 11
                        Rectangle {
                            width: 39
                            height: 39
                            radius: 12
                            color: root.stateColor(modelData)
                            opacity: 0.90
                            Text {
                                anchors.centerIn: parent
                                text: root.stateGlyph(modelData)
                                color: StellariaTheme.tintText
                                font.pixelSize: 17
                                font.weight: Font.DemiBold
                            }
                        }
                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 1
                            Text {
                                text: modelData.name
                                color: StellariaTheme.secondary
                                font.pixelSize: 13
                                font.weight: Font.DemiBold
                                elide: Text.ElideRight
                                Layout.fillWidth: true
                            }
                            Text {
                                text: modelData.runtimeLabel
                                color: StellariaTheme.accent
                                font.pixelSize: 8
                                font.weight: Font.Bold
                                font.letterSpacing: 0.6
                            }
                        }
                        Text {
                            text: modelData.status
                            color: root.stateColor(modelData)
                            font.pixelSize: 9
                            font.weight: Font.DemiBold
                        }
                    }

                    Text {
                        text: modelData.description
                        color: StellariaTheme.muted
                        font.pixelSize: 9
                        lineHeight: 1.25
                        wrapMode: Text.WordWrap
                        Layout.fillWidth: true
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 6
                        Repeater {
                            model: [
                                [componentCard.modelData.migrationReference ? "迁移包" : "Native 契约",
                                 componentCard.modelData.migrationReference
                                     ? componentCard.modelData.runtimeCompatible
                                     : componentCard.modelData.nativeContractReady],
                                ["权重", componentCard.modelData.weightsReady],
                                ["设置", componentCard.modelData.settingsVisible],
                                ["执行", componentCard.modelData.executionReady]
                            ]
                            delegate: Rectangle {
                                required property var modelData
                                Layout.fillWidth: true
                                implicitHeight: 28
                                radius: 9
                                color: modelData[1]
                                    ? Qt.rgba(0.27, 0.66, 0.47, 0.09)
                                    : Qt.rgba(0.52, 0.49, 0.58, 0.07)
                                border.color: modelData[1]
                                    ? Qt.rgba(0.27, 0.66, 0.47, 0.20)
                                    : Qt.rgba(0.52, 0.49, 0.58, 0.13)
                                Text {
                                    anchors.centerIn: parent
                                    text: (modelData[1] ? "✓ " : "○ ") + modelData[0]
                                    color: modelData[1] ? StellariaTheme.success : StellariaTheme.muted
                                    font.pixelSize: 8
                                    font.weight: Font.DemiBold
                                }
                            }
                        }
                    }

                    Item { Layout.fillHeight: true }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 8
                        Text {
                            Layout.fillWidth: true
                            text: modelData.settingsVisible
                                ? (modelData.nativeBasicX
                                    ? "设置已解锁 · Native TensorSession 执行另行门禁"
                                    : "迁移验证设置已解锁 · 不属于 Release 路径")
                                : (modelData.builtIn
                                    ? "等待可用的用户权重"
                                    : "手动放入 Native Capability Pack 与权重清单")
                            color: modelData.settingsVisible ? StellariaTheme.success : StellariaTheme.muted
                            font.pixelSize: 8
                            elide: Text.ElideRight
                        }
                        AuralisButton {
                            visible: !modelData.builtIn
                            text: modelData.componentInstalled ? "管理文件" : "打开安装目录"
                            variant: modelData.componentInstalled ? "ghost" : "primary"
                            compact: true
                            onClicked: Auralis.openModelComponentFolder(modelData.id)
                        }
                    }
                }
            }
            ScrollBar.vertical: ScrollBar {}
        }

        AuralisCard {
            Layout.fillWidth: true
            Layout.preferredHeight: 62
            radius: 18
            elevated: false
            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: 15
                anchors.rightMargin: 15
                spacing: 10
                Text { text: "ⓘ"; color: StellariaTheme.accent; font.pixelSize: 14 }
                Text {
                    Layout.fillWidth: true
                    text: "Auralis 不代替你选择第三方权重。旧 basicx-process/Python 组件仅供 Research Reference 与 Migration Validation，不得进入 Release。"
                    color: StellariaTheme.muted
                    font.pixelSize: 9
                    elide: Text.ElideRight
                }
            }
        }
    }
}
