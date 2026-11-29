import QtQuick
import QtQuick.Shapes

// Passive decoration: the control underneath owns clicks, drags and focus.
Item {
    id: root
    property real radius: StellariaTheme.smallRadius
    property real strength: .18
    property real spread: Math.min(220, Math.max(100, width * .55))
    property color lightColor: StellariaTheme.pointerLight
    property bool feedbackEnabled: true
    property bool cardGlow: false
    readonly property bool trackingEnabled: feedbackEnabled && enabled && visible && (cardGlow ? StellariaTheme.cardGlowEnabled : StellariaTheme.pointerFeedbackEnabled)
    readonly property bool pointerActive: trackingEnabled && tracker.hovered
    readonly property bool samplePending: sampleTimer.running
    readonly property int sampleCount: state.samples
    readonly property real pointerX: state.x
    readonly property real pointerY: state.y
    readonly property real pathRadius: Math.max(0, Math.min(radius, width / 2, height / 2))

    QtObject {
        id: state
        property real x: root.width / 2
        Behavior on x { enabled: root.cardGlow && root.trackingEnabled; NumberAnimation { duration: StellariaTheme.duration(160); easing.type: Easing.OutCubic } }
        property real y: root.height / 2
        Behavior on y { enabled: root.cardGlow && root.trackingEnabled; NumberAnimation { duration: StellariaTheme.duration(160); easing.type: Easing.OutCubic } }
        property int samples: 0
    }
    function queueSample() {
        if (pointerActive && !sampleTimer.running)
            sampleTimer.start();
    }
    function resetFeedback() { sampleTimer.stop() }
    onTrackingEnabledChanged: {
        if (!trackingEnabled) resetFeedback();
        else queueSample();
    }
    HoverHandler {
        id: tracker
        target: null
        blocking: false
        enabled: root.trackingEnabled
        acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
        onPointChanged: root.queueSample()
        onHoveredChanged: {
            if (hovered) root.queueSample();
            else root.resetFeedback();
        }
    }
    Timer {
        id: sampleTimer
        interval: 33
        repeat: false
        onTriggered: {
            if (!root.pointerActive) return;
            state.x = Math.max(0, Math.min(root.width, tracker.point.position.x));
            state.y = Math.max(0, Math.min(root.height, tracker.point.position.y));
            state.samples++;
        }
    }
    Item {
        id: lightBounds
        x: Math.max(0, root.pointerX - root.spread)
        y: Math.max(0, root.pointerY - root.spread)
        width: Math.max(0, Math.min(root.width - x, root.spread * 2))
        height: Math.max(0, Math.min(root.height - y, root.spread * 2))
        clip: true
        visible: root.trackingEnabled && root.strength > 0 && opacity > 0
        opacity: root.pointerActive ? 1 : 0
        Behavior on opacity { NumberAnimation { duration: StellariaTheme.duration(180); easing.type: Easing.OutCubic } }
        Shape {
            x: -lightBounds.x; y: -lightBounds.y
            width: root.width; height: root.height
            ShapePath {
                strokeWidth: 0
                fillGradient: RadialGradient {
                    centerX: root.pointerX
                    centerY: root.pointerY
                    centerRadius: root.spread
                    focalX: centerX
                    focalY: centerY
                    GradientStop { position: 0; color: Qt.rgba(root.lightColor.r, root.lightColor.g, root.lightColor.b, root.cardGlow ? Math.min(.032, root.strength) : root.strength) }
                    GradientStop { position: 1; color: Qt.rgba(root.lightColor.r, root.lightColor.g, root.lightColor.b, 0) }
                }
                PathSvg {
                    path: "M" + root.pathRadius + " 0 H" + (root.width - root.pathRadius)
                          + " Q" + root.width + " 0 " + root.width + " " + root.pathRadius
                          + " V" + (root.height - root.pathRadius) + " Q" + root.width + " " + root.height + " " + (root.width - root.pathRadius) + " " + root.height
                          + " H" + root.pathRadius + " Q0 " + root.height + " 0 " + (root.height - root.pathRadius)
                          + " V" + root.pathRadius + " Q0 0 " + root.pathRadius + " 0 Z"
                }
            }
        }
    }
}
