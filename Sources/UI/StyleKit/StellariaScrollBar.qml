import QtQuick
import QtQuick.Controls
ScrollBar {
    id: control
    hoverEnabled: true
    onPositionChanged: StellariaTheme.scheduleFrostRefresh()
    implicitWidth: 11; minimumSize: 0.08; padding: 0; policy: ScrollBar.AsNeeded
    contentItem: Rectangle {
        implicitWidth: 10; radius: 5
        color: control.pressed || control.hovered ? StellariaTheme.scrollPressed : StellariaTheme.scrollThumb
        Behavior on color { ColorAnimation { duration: StellariaTheme.duration(140) } }
    }
    background: Rectangle { radius: 5; color: StellariaTheme.scrollTrack }
}
