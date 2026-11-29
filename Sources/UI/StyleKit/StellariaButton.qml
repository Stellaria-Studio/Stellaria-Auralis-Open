import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Button {
    id: control
    property bool primary: false
    property string variant: primary ? "primary" : "secondary"
    property color accent: StellariaTheme.accent
    readonly property bool primaryStyle: primary || variant === "primary"
    readonly property color labelColor: primaryStyle ? StellariaTheme.accentText : variant === "danger" ? StellariaTheme.danger : variant === "audition" ? StellariaTheme.info : StellariaTheme.graphitePalette && !checked ? StellariaTheme.secondary : accent
    property string symbol: ""
    property bool compact: false
    property bool magnetic: primaryStyle
    property bool hoverZoom: false
    property real feedbackRadius: StellariaTheme.smallRadius
    readonly property real visualOffsetX: feedback.offsetX
    readonly property real visualOffsetY: feedback.offsetY
    StellariaButtonFeedback { id: feedback; objectName: "buttonFeedback"; button: control; magnetic: control.magnetic; cornerRadius: control.feedbackRadius }
    hoverEnabled: true
    implicitHeight: compact ? 32 : 38
    implicitWidth: Math.max(72, label.implicitWidth + 30)
    padding: 12
    property real visualScale: !StellariaTheme.motionEnabled ? 1 : down ? StellariaTheme.pressScale : enabled && hoverZoom && hovered && StellariaTheme.pointerFeedbackEnabled ? StellariaTheme.hoverScale : 1
    property real visualLift: enabled && StellariaTheme.pointerFeedbackEnabled && hovered && !down ? -StellariaTheme.cardLift / 2 : 0
    Behavior on visualLift { NumberAnimation { duration: StellariaTheme.duration(160); easing.type: Easing.OutCubic } }
    Behavior on visualScale {
        NumberAnimation {
            duration: StellariaTheme.duration(control.down ? 90 : StellariaTheme.reboundDuration)
            easing.type: Easing.OutBack
            easing.overshoot: StellariaTheme.reboundOvershoot
        }
    }
    background: Rectangle {
        scale: control.visualScale
        transform: Translate { x: control.visualOffsetX; y: control.visualOffsetY + control.visualLift }
        radius: StellariaTheme.smallRadius
        color: control.primaryStyle ? Qt.lighter(StellariaTheme.accentFill, control.down ? .9 : control.hovered && !StellariaTheme.combinedFeedback ? 1.1 : 1) : control.variant === "danger" ? StellariaTheme.dangerSurface : control.variant === "audition" ? Qt.lighter(StellariaTheme.infoSurface, control.hovered && !StellariaTheme.combinedFeedback ? 1.12 : 1) : control.variant === "ghost" ? (control.hovered && !StellariaTheme.combinedFeedback ? StellariaTheme.navHover : "transparent") : control.checked ? StellariaTheme.accentSelected : control.hovered && !StellariaTheme.combinedFeedback ? StellariaTheme.inputHover : StellariaTheme.accentSoft
        border.width: control.activeFocus ? 2 : 1
        border.color: control.activeFocus ? StellariaTheme.accent : control.hovered ? (StellariaTheme.combinedFeedback ? StellariaTheme.hoverBorder : StellariaTheme.inputBorder) : "transparent"
        Behavior on border.color { ColorAnimation { duration: StellariaTheme.duration(190) } }
        opacity: control.enabled ? 1 : 0.5
        Behavior on color {
            ColorAnimation {
                duration: StellariaTheme.duration(130)
            }
        }
        Rectangle {
            anchors.fill: parent
            radius: parent.radius
            color: "transparent"
            border.color: StellariaTheme.line
            visible: control.primaryStyle
        }
    }
    contentItem: RowLayout {
        id: label
        scale: control.visualScale
        transform: Translate { x: control.visualOffsetX; y: control.visualOffsetY + control.visualLift }
        spacing: 7
        StellariaIcon {
            visible: control.symbol.length > 0
            name: control.symbol
            color: control.labelColor
            implicitWidth: 16
            implicitHeight: 16
        }
        Text {
            text: control.text
            color: control.labelColor
            font.pixelSize: 13
            font.weight: Font.DemiBold
            Layout.alignment: Qt.AlignCenter
            opacity: control.enabled ? 1 : .55
        }
    }
}
