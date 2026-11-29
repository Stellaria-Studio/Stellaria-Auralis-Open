import QtQuick
import QtQuick.Effects
import QtQuick.Window

Item {
    id: root
    default property alias content: contentRoot.data
    property Item backdrop: StellariaTheme.applicationBackdrop
    property real radius: StellariaTheme.panelRadius
    property color tint: StellariaTheme.surface
    property color lineColor: StellariaTheme.line
    property alias border: frame.border
    property bool pointerFeedback: true
    property real pointerStrength: StellariaTheme.readableGlowOpacity(tint, StellariaTheme.combinedFeedback ? .032 : .20)
    readonly property bool frosted: backdrop !== null && StellariaTheme.frostEnabled
    HoverHandler { id: cardHover; target: null; blocking: false; enabled: root.enabled && StellariaTheme.windowActive }
    function refreshFrost() {
        if (!frosted || width < 1 || height < 1)
            return;
        const origin = mapToItem(backdrop, 0, 0);
        capture.sourceRect = Qt.rect(origin.x, origin.y, width, height);
        capture.scheduleUpdate();
    }
    onWidthChanged: Qt.callLater(refreshFrost)
    onHeightChanged: Qt.callLater(refreshFrost)
    onXChanged: Qt.callLater(refreshFrost)
    onYChanged: Qt.callLater(refreshFrost)
    onFrostedChanged: Qt.callLater(refreshFrost)
    onBackdropChanged: Qt.callLater(refreshFrost)
    Component.onCompleted: Qt.callLater(refreshFrost)
    Connections {
        target: root.Window.window
        function onWidthChanged() {
            Qt.callLater(root.refreshFrost);
        }
        function onHeightChanged() {
            Qt.callLater(root.refreshFrost);
        }
    }
    Rectangle {
        anchors.fill: parent
        radius: root.radius
        color: StellariaTheme.solidSurface
    }
    ShaderEffectSource {
        id: capture
        sourceItem: root.frosted ? root.backdrop : null
        textureSize: Qt.size(Math.max(1, Math.ceil(root.width / 2)), Math.max(1, Math.ceil(root.height / 2)))
        live: false
        visible: false
        hideSource: false
    }
    Rectangle {
        id: mask
        anchors.fill: parent
        radius: root.radius
        color: "white"
        layer.enabled: root.frosted
        visible: false
    }
    MultiEffect {
        anchors.fill: parent
        visible: root.frosted
        source: capture
        blurEnabled: true
        blur: 0.65
        blurMax: 32
        autoPaddingEnabled: false
        maskEnabled: true
        maskSource: mask
    }
    Connections {
        target: StellariaTheme
        function onFrostRevisionChanged() { if (root.visible) root.refreshFrost() }
    }
    Rectangle {
        anchors.fill: parent
        radius: root.radius
        id: frame
        color: root.frosted ? root.tint : StellariaTheme.solidSurface
        border.width: 1
        border.color: StellariaTheme.combinedFeedback && cardHover.hovered ? StellariaTheme.hoverBorder : root.lineColor
        Behavior on border.color { ColorAnimation { duration: StellariaTheme.duration(190) } }
    }
    Item {
        StellariaPointerField {
            objectName: "panelPointerField"
            anchors.fill: parent
            radius: root.radius
            strength: root.pointerStrength
            cardGlow: true
            feedbackEnabled: root.pointerFeedback
        }
        anchors.fill: parent
    }
    Item {
        id: contentRoot
        anchors.fill: parent
    }
}
