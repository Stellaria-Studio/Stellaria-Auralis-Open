import Stellaria.StyleKit
import QtQuick
Text {
    property color primaryColor: StellariaTheme.ink
    property color secondaryColor: StellariaTheme.muted
    text: "Stellaria Auralis"; color: primaryColor
    font.family: Qt.platform.os === "osx" ? "Savoye LET" : "Segoe Script"
    font.pixelSize: 42; font.letterSpacing: -0.8
    fontSizeMode: Text.HorizontalFit; minimumPixelSize: 26; maximumLineCount: 1
    verticalAlignment: Text.AlignVCenter; renderType: Text.NativeRendering
}
