import QtQuick
import Stellaria.StyleKit
Rectangle {
    id: backdrop
    readonly property bool skyVisible: StellariaTheme.starfieldEnabled && !StellariaTheme.lowPower
    color: StellariaTheme.window
    Rectangle { anchors.fill: parent; gradient: Gradient {
        orientation: Gradient.Horizontal
        GradientStop { position: 0; color: StellariaTheme.backgroundStart }
        GradientStop { position: StellariaTheme.backgroundMidpoint; color: StellariaTheme.backgroundMiddle }
        GradientStop { position: 1; color: StellariaTheme.backgroundEnd }
    }}
    Rectangle { anchors.fill: parent; gradient: Gradient {
        GradientStop { position: 0; color: "transparent" }
        GradientStop { position: .45; color: "transparent" }
        GradientStop { position: 1; color: StellariaTheme.backgroundBloom }
    }}
    // Fixed, faint stars. No ambient clock, animation, blur or pointer handler.
    Canvas {
        id: sky
        objectName: "starfieldCanvas"
        property int paintCount: 0
        anchors.fill: parent
        visible: backdrop.skyVisible
        onVisibleChanged: if (visible) requestPaint()
        onWidthChanged: if (visible) requestPaint()
        onHeightChanged: if (visible) requestPaint()
        onPaint: {
            if (!visible || width <= 0 || height <= 0) return;
            const ctx = getContext("2d");
            ctx.clearRect(0, 0, width, height);
            // A barely visible distant haze, with no bright nebula or galaxy graphic.
            const haze = ctx.createRadialGradient(width * .73, height * .25, 0,
                                                  width * .73, height * .25, width * .55);
            haze.addColorStop(0, "rgba(108, 123, 170, 0.035)");
            haze.addColorStop(1, "transparent");
            ctx.fillStyle = haze; ctx.fillRect(0, 0, width, height);
            let seed = 7183;
            function random() { seed = (seed * 16807) % 2147483647; return seed / 2147483647; }
            const count = Math.min(115, Math.max(60, Math.round(width * height / 10000)));
            for (let i = 0; i < count; ++i) {
                const x = random() * width, y = random() * height;
                const nearer = i % 29 === 0;
                const radius = nearer ? .63 : .20 + random() * .30;
                const alpha = nearer ? .36 : .09 + random() * .18;
                ctx.fillStyle = "rgba(190, 203, 224, " + alpha + ")";
                ctx.beginPath(); ctx.arc(x, y, radius, 0, Math.PI * 2); ctx.fill();
            }
            paintCount++;
        }
    }
}
