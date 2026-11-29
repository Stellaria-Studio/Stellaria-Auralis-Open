import Stellaria.StyleKit
import QtQuick
import QtQuick.Layouts
RowLayout {
    property string title: ""
    property string symbol: "waveform"
    spacing: 10
    AuralisIcon { name: parent.symbol; color: StellariaTheme.secondary; Layout.preferredWidth: 18; Layout.preferredHeight: 18 }
    Text { text: parent.title; color: StellariaTheme.secondary; font.pixelSize: 14; font.weight: Font.Bold; Layout.fillWidth: true }
}
