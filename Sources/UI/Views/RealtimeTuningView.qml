import Stellaria.StyleKit
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import "../Components"

Item {
    StellariaPageHeader {
        id: tuningHeader
        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top; height: implicitHeight
        title: "实时调音"; subtitle: "调整音高、音色、路由与实时处理参数。"
    }
    AuralisCard {
        visible: !Auralis.realtimeRvcAvailable
        anchors.left: parent.left; anchors.right: parent.right; anchors.top: tuningHeader.bottom; anchors.bottom: parent.bottom; anchors.topMargin: 20
        radius: 28
        ColumnLayout {
            anchors.centerIn: parent
            width: Math.min(580, parent.width - 64)
            spacing: 12
            Text {
                Layout.alignment: Qt.AlignHCenter
                text: "实时调音尚未启用"
                color: StellariaTheme.ink
                font.pixelSize: 21
                font.weight: Font.DemiBold
            }
            Text {
                Layout.fillWidth: true
                text: "请安装 RVC 的 For BasicXRuntime 组件并选择权重。组件通过检查前，旧版的实时参数设置不会显示。"
                color: StellariaTheme.muted
                font.pixelSize: 10
                wrapMode: Text.WordWrap
                horizontalAlignment: Text.AlignHCenter
            }
            AuralisButton {
                Layout.alignment: Qt.AlignHCenter
                text: "前往模型组件"
                variant: "primary"
                onClicked: Auralis.currentPage = "components"
            }
        }
    }

    RowLayout {
        visible: Auralis.realtimeRvcAvailable
        anchors.left: parent.left; anchors.right: parent.right; anchors.top: tuningHeader.bottom; anchors.bottom: parent.bottom; anchors.topMargin: 20
        spacing: 16
        AuralisCard {
            Layout.fillWidth: true
            Layout.fillHeight: true
            ColumnLayout {
                anchors.fill: parent
                anchors.margins: 22
                spacing: 12
                Text {
                    text: Auralis.realtimeExecutionReady
                        ? "参数将以无锁快照写入已预热的 BasicX TensorSession。"
                        : "设置已解锁；首次启动将核验 Runtime Set 并完成设备预热。"
                    color: Auralis.realtimeExecutionReady ? StellariaTheme.muted : StellariaTheme.warning
                    font.pixelSize: 10
                }
                Rectangle {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 84
                    radius: 18
                    color: StellariaTheme.accentSoft
                    border.color: StellariaTheme.line
                    Column {
                        anchors.fill: parent
                        anchors.margins: 15
                        spacing: 6
                        Text { text: "旧版完整参数已进入 C++ ViewModel"; color: StellariaTheme.secondary; font.pixelSize: 12; font.weight: Font.DemiBold }
                        Text { text: "音高、共振峰、检索、RMS、结构、F0、降噪、相位、监听、旁路及三路设备。"; color: StellariaTheme.muted; font.pixelSize: 9; wrapMode: Text.WordWrap; width: parent.width }
                    }
                }
                Item { Layout.fillHeight: true }
                AuralisButton {
                    text: "返回实时变声"
                    variant: "ghost"
                    onClicked: Auralis.currentPage = "realtime"
                }
            }
        }
        AuralisCard {
            Layout.preferredWidth: 430
            Layout.fillHeight: true
            RealtimeSettingsPanel {
                anchors.fill: parent
                anchors.margins: 20
            }
        }
    }
}
