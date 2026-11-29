import QtQuick
import QtQuick.Controls

Rectangle {
    id: root
    property var options: []
    property int currentIndex: 0
    property bool controlled: false
    property var selectable: []
    property bool accentSelection: false
    signal selected(int index)
    implicitWidth: 340
    implicitHeight: 40
    clip: true
    radius: 13
    color: StellariaTheme.input
    Rectangle {
        x: 4 + root.currentIndex * ((root.width - 8) / Math.max(1, root.options.length))
        y: 4
        height: parent.height - 8
        width: (root.width - 8) / Math.max(1, root.options.length)
        radius: 10
        color: root.accentSelection ? StellariaTheme.accentFill : StellariaTheme.raisedSurface
        Behavior on x {
            NumberAnimation {
                duration: StellariaTheme.duration(StellariaTheme.reboundDuration)
                easing.type: Easing.OutBack
                easing.overshoot: StellariaTheme.reboundOvershoot
            }
        }
    }
    Row {
        x: 4
        y: 4
        width: parent.width - 8
        height: parent.height - 8
        Repeater {
            model: root.options
            Button {
                id: segment
                objectName: "segment-" + index
                required property string modelData
                required property int index
                width: parent.width / Math.max(1, root.options.length)
                height: parent.height
                hoverEnabled: true
                enabled: root.selectable.length === 0 || root.selectable.indexOf(index) >= 0
                checkable: true
                autoExclusive: true
                checked: root.currentIndex === index
                Accessible.name: modelData
                background: Rectangle {
                    color: segment.hovered && !segment.checked ? StellariaTheme.navHover : "transparent"
                    radius: 10
                    border.width: segment.activeFocus ? 2 : 0
                    border.color: StellariaTheme.accent
                    Behavior on color { ColorAnimation { duration: StellariaTheme.duration(120) } }
                    StellariaPointerField { anchors.fill: parent; radius: 10; strength: .12 }
                }
                contentItem: Text {
                    text: segment.modelData
                    color: segment.checked ? (root.accentSelection ? StellariaTheme.accentText : StellariaTheme.accent) : segment.hovered ? StellariaTheme.accent : StellariaTheme.muted
                    opacity: segment.enabled ? 1 : .65
                    font.pixelSize: 12
                    font.weight: segment.checked ? Font.DemiBold : Font.Normal
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                    scale: segment.down && StellariaTheme.motionEnabled && !StellariaTheme.subtleFeedback ? .96 : 1
                    Behavior on scale { NumberAnimation { duration: StellariaTheme.duration(160); easing.type: Easing.OutCubic } }
                }
                onCheckedChanged: {
                    if (checked && root.currentIndex !== index) {
                        if (!root.controlled) root.currentIndex = index;
                        root.selected(index);
                    }
                }
            }
        }
    }
}
