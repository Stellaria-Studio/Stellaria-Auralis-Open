import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Dialogs

Button {
    id: root
    property url selectedFile: ""
    property string dialogTitle: "选择音频素材"
    property string receivedText: "已选择 · 可继续设置并开始处理"
    readonly property bool dragReady: area.containsDrag
    property string fileName: ""
    signal fileAccepted(url file)
    implicitWidth: 300
    implicitHeight: 94
    hoverEnabled: true
    Accessible.name: "导入音频素材"
    property real visualScale: 1
    property real visualLift: enabled && hovered && StellariaTheme.pointerFeedbackEnabled ? -StellariaTheme.cardLift / 2 : 0
    Behavior on visualLift { NumberAnimation { duration: StellariaTheme.duration(StellariaTheme.reboundDuration); easing.type: Easing.OutBack; easing.overshoot: StellariaTheme.reboundOvershoot } }
    FileDialog {
        id: picker
        title: root.dialogTitle
        nameFilters: ["音频文件 (*.wav *.mp3 *.flac *.m4a *.ogg)"]
        onAccepted: root.acceptFile(selectedFile)
    }
    function acceptFile(file) {
        selectedFile = file;
        fileName = decodeURIComponent(file.toString().split('/').pop());
        fileAccepted(file);
        if (StellariaTheme.motionEnabled && !StellariaTheme.subtleFeedback)
            arrival.restart();
    }
    onClicked: picker.open()
    background: Rectangle {
        scale: root.visualScale
        transform: Translate { y: root.visualLift }
        radius: 18
        color: root.dragReady ? (StellariaTheme.graphitePalette ? StellariaTheme.infoSurface : StellariaTheme.accentSoft) : root.hovered && !StellariaTheme.combinedFeedback ? StellariaTheme.inputHover : StellariaTheme.surface
        border.width: root.dragReady || root.activeFocus ? 2 : 1
        border.color: root.hovered && !root.dragReady && !root.activeFocus && StellariaTheme.combinedFeedback ? StellariaTheme.hoverBorder : root.dragReady || root.hovered || root.activeFocus ? (StellariaTheme.graphitePalette ? StellariaTheme.info : StellariaTheme.accent) : StellariaTheme.line
        Behavior on border.color { ColorAnimation { duration: StellariaTheme.duration(190) } }
        Behavior on color {
            ColorAnimation {
                duration: StellariaTheme.duration(150)
            }
        }
    }
    contentItem: RowLayout {
        scale: root.visualScale
        transform: Translate { y: root.visualLift }
        spacing: 12
        StellariaIcon {
            name: root.fileName.length ? "check" : "export"
            color: StellariaTheme.graphitePalette ? StellariaTheme.info : StellariaTheme.accent
            Layout.preferredWidth: 24
            Layout.preferredHeight: 24
            Layout.leftMargin: 12
        }
        ColumnLayout {
            spacing: 4
            Layout.fillWidth: true
            Text {
                text: root.dragReady ? "松开以导入" : root.fileName.length ? root.fileName : "拖入音频素材"
                color: StellariaTheme.ink
                font.pixelSize: 13
                elide: Text.ElideMiddle
                Layout.fillWidth: true
            }
            Text {
                text: root.fileName.length ? root.receivedText : "或点击选择文件"
                color: StellariaTheme.muted
                font.pixelSize: 11
            }
        }
    }
    DropArea {
        id: area
        anchors.fill: parent
        onEntered: function (drag) {
            drag.accepted = root.enabled && drag.hasUrls && drag.urls.length === 1 && /\.(wav|mp3|flac|m4a|ogg)$/i.test(drag.urls[0].toString());
        }
        onDropped: function (drop) {
            if (root.enabled && drop.hasUrls && drop.urls.length === 1 && /\.(wav|mp3|flac|m4a|ogg)$/i.test(drop.urls[0].toString())) {
                root.acceptFile(drop.urls[0]);
                drop.acceptProposedAction();
            }
        }
    }
    SequentialAnimation {
        id: arrival
        NumberAnimation {
            target: root
            property: "visualScale"
            to: 1.065
            duration: 100
            easing.type: Easing.OutCubic
        }
        NumberAnimation {
            target: root
            property: "visualScale"
            to: 1
            duration: StellariaTheme.reboundDuration
            easing.type: Easing.OutBack
            easing.overshoot: StellariaTheme.reboundOvershoot
        }
    }
    Connections {
        target: StellariaTheme
        function onMotionEnabledChanged() {
            if (!StellariaTheme.motionEnabled) {
                arrival.stop();
                root.visualScale = 1;
            }
        }
    }
}
