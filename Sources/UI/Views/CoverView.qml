import Stellaria.StyleKit
import QtQuick
import QtQuick.Layouts
import "../Components"

ColumnLayout {
    id: root
    spacing: 20
    StellariaPageHeader {
        title: "翻唱制作"
        subtitle: executionMode.currentIndex === 0 ? "让熟悉的旋律，拥有另一种声音。" : "使用已安装并通过执行验证的 BasicX 原生模型组件。"
        AuralisComboBox {
            id: executionMode
            model: ["本机音色转换", "BasicX 原生组件"]
            currentIndex: Auralis.offlineRvcExecutionReady ? 1 : 0
            Layout.preferredWidth: 210
            Accessible.name: "翻唱执行方式"
        }
        Rectangle {
            readonly property bool routeReady: {
                let rows = Auralis.audioServices.services;
                return executionMode.currentIndex === 0 ? Auralis.audioServices.available("offline-rvc") : (executionView.item && executionView.item.componentExecutionReady === true);
            }
            implicitWidth: routeStatus.implicitWidth + 24; implicitHeight: 32; radius: 16
            color: routeReady ? StellariaTheme.successSurface : StellariaTheme.warningSurface
            Text { id: routeStatus; anchors.centerIn: parent; text: parent.routeReady ? "执行已就绪" : "执行未就绪"; color: parent.routeReady ? StellariaTheme.success : StellariaTheme.warning; font.pixelSize: 11 }
        }
    }
    Loader {
        id: executionView
        Layout.fillWidth: true; Layout.fillHeight: true
        sourceComponent: executionMode.currentIndex === 0 ? localView : nativeView
    }
    Component {
        id: localView
        CoverWorkspace {}
    }
    Component {
        id: nativeView
        OfflineInferenceView {
            showPageHeader: false
    pageTitle: "翻唱制作"
    pageSubtitle: "使用已经安装并通过执行验证的 BasicX 原生模型组件。"
    glyph: "◆"
    accent: StellariaTheme.accent
    componentAvailable: Auralis.offlineRvcAvailable || Auralis.svcAvailable
    componentExecutionReady: selectedKind === "SVC"
        ? Auralis.svcExecutionReady : Auralis.offlineRvcExecutionReady
    inputKind: "audio"
    jobKinds: Auralis.offlineRvcAvailable && Auralis.svcAvailable
        ? ["Offline RVC", "SVC"]
        : (Auralis.offlineRvcAvailable ? ["Offline RVC"] : ["SVC"])
    jobLabels: Auralis.offlineRvcAvailable && Auralis.svcAvailable
        ? ["离线 RVC", "SVC 翻唱"]
        : (Auralis.offlineRvcAvailable ? ["离线 RVC"] : ["SVC 翻唱"])
    overviewItems: [
        "输入：源音频和已安装的原生音色组件",
        "移调：-24 至 +24 半音",
        "输出：WAV 或 FLAC 音频",
        "原生执行能力以组件状态为准"
    ]
        }
    }
}
