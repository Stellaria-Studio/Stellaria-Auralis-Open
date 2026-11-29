import Stellaria.StyleKit
import QtQuick
import QtQuick.Controls

ComboBox {
    id: root
    implicitHeight: 26
    leftPadding: 12
    rightPadding: 28
    hoverEnabled: true

    contentItem: Text {
        leftPadding: 0
        rightPadding: 0
        text: root.displayText
        color: root.enabled ? (StellariaTheme.graphitePalette ? StellariaTheme.ink : StellariaTheme.accent) : StellariaTheme.disabled
        font.pixelSize: 13
        verticalAlignment: Text.AlignVCenter
        elide: Text.ElideRight
    }

    indicator: Text {
        x: root.width - width - 14
        anchors.verticalCenter: parent.verticalCenter
        text: "⌃\n⌄"
        lineHeight: 0.55
        color: StellariaTheme.graphitePalette ? StellariaTheme.muted : StellariaTheme.accent
        font.pixelSize: 15
        scale: root.hovered && StellariaTheme.pointerFeedbackEnabled ? 1.16 : 1
        Behavior on scale { NumberAnimation { duration: StellariaTheme.duration(240); easing.type: Easing.OutCubic } }
    }

    background: Rectangle {
        radius: 7
        color: StellariaTheme.graphitePalette ? (root.hovered && !StellariaTheme.combinedFeedback ? StellariaTheme.inputHover : StellariaTheme.input) : (root.hovered && !StellariaTheme.combinedFeedback ? StellariaTheme.accentSelected : StellariaTheme.accentSoft)
        border.color: root.activeFocus ? StellariaTheme.accent : root.hovered && StellariaTheme.combinedFeedback ? StellariaTheme.hoverBorder : StellariaTheme.inputBorder
        border.width: root.activeFocus || StellariaTheme.graphitePalette || (root.hovered && StellariaTheme.combinedFeedback) ? 1 : 0
        Behavior on border.color { ColorAnimation { duration: StellariaTheme.duration(190) } }
        Behavior on color { ColorAnimation { duration: StellariaTheme.duration(140) } }
        StellariaPointerField { anchors.fill: parent; radius: parent.radius; strength: .20 }
    }

    popup: Popup {
        y: root.height + 5
        width: root.width
        implicitHeight: contentItem.implicitHeight + 10
        padding: 5
        transformOrigin: Item.Top
        enter: Transition {
            NumberAnimation { property: "opacity"; from: 0; to: 1; duration: StellariaTheme.duration(140) }
            NumberAnimation { property: "scale"; from: StellariaTheme.subtleFeedback ? 1 : .97; to: 1; duration: StellariaTheme.duration(210); easing.type: Easing.OutCubic }
        }
        exit: Transition { NumberAnimation { property: "opacity"; from: 1; to: 0; duration: StellariaTheme.duration(100) } }
        contentItem: ListView {
            clip: true
            implicitHeight: contentHeight
            model: root.popup.visible ? root.delegateModel : null
            currentIndex: root.highlightedIndex
        }
        background: Rectangle {
            radius: 16
            color: StellariaTheme.popup
            border.color: StellariaTheme.line
        }
    }

    delegate: ItemDelegate {
        id: option
        hoverEnabled: true
        highlighted: root.highlightedIndex === index
        width: root.width - 10
        height: 34
        contentItem: Text { text: modelData; color: StellariaTheme.secondary; font.pixelSize: 13; verticalAlignment: Text.AlignVCenter }
        background: Rectangle {
            radius: 10; color: option.highlighted || option.hovered ? StellariaTheme.accentSoft : "transparent"
            Behavior on color { ColorAnimation { duration: StellariaTheme.duration(90) } }
        }
    }
}
