import QtQuick
import Stellaria.StyleKit
StellariaGlassPanel {
    id: root
    property color surfaceColor: StellariaTheme.surface
    property color borderColor: StellariaTheme.line
    property bool elevated: false
    property bool gloss: false
    property bool interactive: false
    readonly property bool hovered: hover.hovered
    radius: 22
    tint: surfaceColor
    lineColor: borderColor
    backdrop: StellariaTheme.applicationBackdrop
    HoverHandler { id: hover; enabled: root.interactive }
}
