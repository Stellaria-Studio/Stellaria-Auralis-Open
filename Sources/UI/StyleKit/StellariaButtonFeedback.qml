import QtQuick

Item {
    id: feedback
    property Item button: parent
    property bool magnetic: false
    property real cornerRadius: Math.min(height / 2, 12)
    readonly property bool feedbackActive: StellariaTheme.pointerFeedbackEnabled && button !== null && button.enabled && visible
    property real offsetX: 0
    property real offsetY: 0
    readonly property bool rippleRunning: ripple.running
    anchors.fill: parent
    z: 20

    function reset() {
        pointerTimer.stop();
        offsetX = 0;
        offsetY = 0;
        ripple.stop();
        ring.opacity = 0;
        ring.scale = 1;
    }
    function pulse() {
        if (feedbackActive) ripple.restart();
    }
    function applyPointer() {
        if (!feedbackActive || !magnetic || !hover.hovered) return;
        offsetX = Math.max(-1, Math.min(1, (hover.point.position.x / Math.max(1, width) - .5) * 2)) * StellariaTheme.magneticDistance;
        offsetY = Math.max(-1, Math.min(1, (hover.point.position.y / Math.max(1, height) - .5) * 2)) * StellariaTheme.magneticDistance;
    }
    onFeedbackActiveChanged: if (!feedbackActive) reset()
    onMagneticChanged: if (!magnetic) reset()
    Behavior on offsetX { NumberAnimation { duration: StellariaTheme.duration(110); easing.type: Easing.OutCubic } }
    Behavior on offsetY { NumberAnimation { duration: StellariaTheme.duration(110); easing.type: Easing.OutCubic } }
    HoverHandler {
        id: hover
        enabled: feedback.feedbackActive && feedback.magnetic
        acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
        onPointChanged: if (!pointerTimer.running) pointerTimer.start()
        onHoveredChanged: if (!hovered) { pointerTimer.stop(); feedback.offsetX = 0; feedback.offsetY = 0; }
    }
    Timer { id: pointerTimer; interval: 33; repeat: false; onTriggered: feedback.applyPointer() }
    Connections {
        target: feedback.button
        function onPressedChanged() { if (feedback.button.pressed) feedback.pulse(); }
    }
    Rectangle {
        id: ring
        anchors.fill: parent
        radius: feedback.cornerRadius
        color: "transparent"
        border.width: 2
        border.color: StellariaTheme.accent
        opacity: 0
        visible: feedback.feedbackActive && opacity > 0
        transform: Translate { x: feedback.offsetX; y: feedback.offsetY }
    }
    ParallelAnimation {
        id: ripple
        NumberAnimation { target: ring; property: "scale"; from: 1; to: 1.8; duration: 800; easing.type: Easing.OutCubic }
        NumberAnimation { target: ring; property: "opacity"; from: .7; to: 0; duration: 800; easing.type: Easing.OutCubic }
    }
}
