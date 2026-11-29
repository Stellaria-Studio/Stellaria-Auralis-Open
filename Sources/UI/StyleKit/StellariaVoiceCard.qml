import QtQuick
import QtQuick.Controls
import QtQuick.Shapes
import QtQuick.Effects
import QtQuick.Layouts

Button {
    id: root
    property string voiceName: "Saisho Utane"
    property string subtitle: "RVC v2 · 48 kHz"
    property url cover: ""
    property bool empty: false
    property bool prominent: true
    property real pointerX: width / 2
    property real pointerY: height / 2
    property real tiltX: 0
    property real tiltY: 0
    implicitWidth: 290
    implicitHeight: 294
    hoverEnabled: true
    checkable: true
    checked: true
    padding: 0
    Accessible.name: voiceName + " 音色卡片"
    function applyPointer() {
        if (!hover.hovered || !StellariaTheme.motionEnabled || StellariaTheme.lowPower)
            return;
        pointerX = hover.point.position.x;
        pointerY = hover.point.position.y;
        tiltX = Math.max(-1, Math.min(1, (.5 - pointerY / Math.max(1, height)) * 2)) * StellariaTheme.cardTilt;
        tiltY = Math.max(-1, Math.min(1, (pointerX / Math.max(1, width) - .5) * 2)) * StellariaTheme.cardTilt;
    }
    function resetPointer() {
        pointerTimer.stop();
        tiltX = 0;
        tiltY = 0;
    }
    HoverHandler {
        id: hover
        target: null
        blocking: false
        enabled: root.enabled && root.visible && StellariaTheme.pointerFeedbackEnabled
        acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
        onPointChanged: {
            if (StellariaTheme.motionEnabled && !StellariaTheme.lowPower && !pointerTimer.running)
                pointerTimer.start();
        }
        onHoveredChanged: {
            if (!hovered)
                root.resetPointer();
        }
    }
    Timer {
        id: pointerTimer
        interval: 33
        repeat: false
        onTriggered: root.applyPointer()
    }
    Connections {
        target: StellariaTheme
        function onMotionEnabledChanged() {
            if (!StellariaTheme.motionEnabled)
                root.resetPointer();
        }
        function onLowPowerChanged() {
            if (StellariaTheme.lowPower)
                root.resetPointer();
        }
    }
    onVisibleChanged: {
        if (!visible)
            resetPointer();
    }
    property real visualScale: StellariaTheme.motionEnabled && down ? StellariaTheme.pressScale : 1
    Behavior on visualScale {
        NumberAnimation {
            duration: StellariaTheme.duration(root.down ? 90 : StellariaTheme.reboundDuration)
            easing.type: Easing.OutBack
            easing.overshoot: StellariaTheme.reboundOvershoot
        }
    }
    background: Item {}
    contentItem: Item {
        scale: root.visualScale
        transform: [
            Rotation {
                origin.x: root.width / 2
                origin.y: root.height / 2
                axis.x: 1
                axis.y: 0
                axis.z: 0
                angle: root.tiltX
                Behavior on angle {
                    NumberAnimation {
                        duration: StellariaTheme.duration(root.hovered ? 110 : StellariaTheme.reboundDuration)
                        easing.type: root.hovered ? Easing.OutCubic : Easing.OutBack
                        easing.overshoot: StellariaTheme.reboundOvershoot
                    }
                }
            },
            Rotation {
                origin.x: root.width / 2
                origin.y: root.height / 2
                axis.x: 0
                axis.y: 1
                axis.z: 0
                angle: root.tiltY
                Behavior on angle {
                    NumberAnimation {
                        duration: StellariaTheme.duration(root.hovered ? 110 : StellariaTheme.reboundDuration)
                        easing.type: root.hovered ? Easing.OutCubic : Easing.OutBack
                        easing.overshoot: StellariaTheme.reboundOvershoot
                    }
                }
            },
            Translate {
                y: root.enabled && root.hovered && StellariaTheme.pointerFeedbackEnabled && !root.down ? -StellariaTheme.cardLift : 0
                Behavior on y {
                    NumberAnimation {
                        duration: StellariaTheme.duration(StellariaTheme.reboundDuration)
                        easing.type: Easing.OutBack
                        easing.overshoot: StellariaTheme.reboundOvershoot
                    }
                }
            }
        ]
        Rectangle {
            anchors.fill: parent
            radius: 26
            gradient: Gradient {
                GradientStop {
                    position: 0
                    color: StellariaTheme.voiceTop
                }
                GradientStop {
                    position: .55
                    color: StellariaTheme.voiceMiddle
                }
                GradientStop {
                    position: 1
                    color: StellariaTheme.voiceBottom
                }
            }
            border.width: root.checked || root.activeFocus ? 2 : 1
            border.color: root.checked || root.activeFocus ? StellariaTheme.artLine : StellariaTheme.line
            Image {
                anchors.fill: parent
                source: root.cover
                visible: status === Image.Ready
                fillMode: Image.PreserveAspectCrop
                layer.enabled: visible
                layer.effect: MultiEffect { maskEnabled: true; maskSource: coverMask }
            }
            Rectangle { id: coverMask; anchors.fill: parent; radius: 26; color: "white"; visible: false; layer.enabled: root.cover.toString().length > 0 }
            Rectangle {
                anchors.fill: parent
                radius: 26
                visible: root.cover.toString().length > 0
                gradient: Gradient { GradientStop { position: 0; color: "#00333a50" } GradientStop { position: 1; color: "#b3222739" } }
            }
            StellariaPointerField { anchors.fill: parent; radius: 26; cardGlow: true; strength: .032; feedbackEnabled: StellariaTheme.combinedFeedback }
            Shape {
                anchors.fill: parent
                visible: root.enabled && StellariaTheme.pointerFeedbackEnabled
                opacity: root.hovered ? 1 : 0
                Behavior on opacity {
                    NumberAnimation {
                        duration: StellariaTheme.duration(180)
                    }
                }
                ShapePath {
                    strokeWidth: 0
                    fillGradient: RadialGradient {
                        centerX: root.pointerX
                        centerY: root.pointerY
                        centerRadius: root.width * .75
                        focalX: centerX
                        focalY: centerY
                        GradientStop {
                            position: 0
                            color: Qt.rgba(StellariaTheme.pointerLight.r, StellariaTheme.pointerLight.g, StellariaTheme.pointerLight.b, StellariaTheme.pointerGlow)
                        }
                        GradientStop {
                            position: 1
                            color: "#00ffffff"
                        }
                    }
                    PathSvg {
                        path: "M26 0 H" + (root.width - 26) + " Q" + root.width + " 0 " + root.width + " 26 V" + (root.height - 26) + " Q" + root.width + " " + root.height + " " + (root.width - 26) + " " + root.height + " H26 Q0 " + root.height + " 0 " + (root.height - 26) + " V26 Q0 0 26 0 Z"
                    }
                }
            }
            Rectangle {
                anchors.fill: parent
                radius: 26
                gradient: Gradient {
                    GradientStop { position: 0; color: "transparent" }
                    GradientStop { position: .55; color: "transparent" }
                    GradientStop { position: .90; color: "#b31b2030" }
                    GradientStop { position: 1; color: "#d91b2030" }
                }
            }
        }
        Item {
            anchors.fill: parent; anchors.margins: 22
            Rectangle {
                anchors.top: parent.top
                anchors.right: parent.right
                width: 70
                height: 25
                radius: 14
                color: StellariaTheme.artBadge
                opacity: root.checked ? 1 : 0
                Behavior on opacity {
                    NumberAnimation {
                        duration: StellariaTheme.duration(150)
                    }
                }
                Row {
                    anchors.centerIn: parent
                    spacing: 4
                    StellariaIcon {
                        name: "check"
                        width: 13
                        height: 13
                        color: StellariaTheme.artText
                    }
                    Text {
                        text: "已选择"
                        color: StellariaTheme.artText
                        font.pixelSize: 11
                    }
                }
            }
            StellariaIcon {
                anchors.centerIn: parent
                anchors.verticalCenterOffset: -16
                width: 84
                height: 84
                color: StellariaTheme.artMuted
                name: root.empty ? "plus" : "waveform"
                visible: root.cover.toString().length === 0
                scale: root.enabled && root.hovered && StellariaTheme.pointerFeedbackEnabled ? StellariaTheme.hoverScale : 1
                Behavior on scale { NumberAnimation { duration: StellariaTheme.duration(StellariaTheme.reboundDuration); easing.type: Easing.OutBack; easing.overshoot: StellariaTheme.reboundOvershoot } }
            }
            Column {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                spacing: 3
                Text {
                    width: parent.width
                    text: root.voiceName
                    color: StellariaTheme.artText
                    font.pixelSize: root.prominent ? 20 : 16
                    font.weight: Font.DemiBold
                    elide: Text.ElideRight
                }
                Text {
                    text: root.subtitle
                    color: StellariaTheme.artMuted
                    font.pixelSize: 12
                }
            }
        }
    }
}
