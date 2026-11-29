pragma Singleton
import QtQuick

QtObject {
    id: theme
    property int frostRevision: 0
    readonly property Timer frostTimer: Timer {
        interval: 80
        onTriggered: { theme.paletteReady = true; theme.frostRevision++ }
    }
    function scheduleFrostRefresh() { if (!lowPower) frostTimer.restart() }
    property bool reducedMotion: false
    property bool lowPower: false
    property bool windowActive: true
    property Item applicationBackdrop: null
    property bool audioBusy: false
    readonly property bool motionEnabled: !reducedMotion && windowActive && !audioBusy
    readonly property bool frostEnabled: !lowPower && paletteReady
    property bool combinedFeedback: false
    readonly property bool subtleFeedback: combinedFeedback || starfieldEnabled
    readonly property bool cardGlowEnabled: combinedFeedback && motionEnabled && !lowPower
    readonly property color hoverBorder: darkMode ? "#536174" : "#aeb7c8"
    readonly property string feedbackStyle: combinedFeedback ? "细边与柔光" : subtleFeedback ? "轻柔" : "鲜明"
    readonly property real cardTilt: subtleFeedback ? 0 : 9
    readonly property real cardLift: subtleFeedback ? 0 : 12
    readonly property real pressScale: subtleFeedback ? 1 : .90
    readonly property real hoverScale: subtleFeedback ? 1 : 1.19
    readonly property real pointerGlow: subtleFeedback ? 0 : .48
    readonly property real magneticDistance: subtleFeedback ? 0 : 6
    readonly property real sliderScale: subtleFeedback ? 1 : 1.32
    readonly property int reboundDuration: subtleFeedback ? 160 : 500
    readonly property real reboundOvershoot: subtleFeedback ? 0 : 1.55
    readonly property bool pointerFeedbackEnabled: motionEnabled && !lowPower && !subtleFeedback
    property bool darkMode: false
    // Design study only; ordinary launches retain the approved graphite theme.
    property bool starfieldPreview: false
    readonly property bool starfieldEnabled: darkMode && starfieldPreview
    onStarfieldEnabledChanged: { paletteReady = false; frostTimer.restart() }
    // Approved product pairing: original light palette and graphite dark palette.
    readonly property bool graphitePalette: darkMode
    onGraphitePaletteChanged: { paletteReady = false; frostTimer.restart() }
    property bool paletteReady: true
    onDarkModeChanged: { paletteReady = false; frostTimer.restart() }
    readonly property color window: starfieldEnabled ? "#080c15" : darkMode ? "#171c24" : "#edf0f8"
    readonly property real backgroundMidpoint: .58
    readonly property color backgroundStart: starfieldEnabled ? "#090e18" : darkMode ? "#1b222c" : "#e6e4fa"
    readonly property color backgroundMiddle: starfieldEnabled ? "#0c111d" : darkMode ? "#202832" : "#eef1f9"
    readonly property color backgroundEnd: starfieldEnabled ? "#0c0e19" : darkMode ? "#1c232d" : "#eeeaf6"
    readonly property color backgroundBloom: starfieldEnabled ? "#052c3654" : darkMode ? "#143e7184" : "#72f4dbe8"
    readonly property color ink: darkMode ? "#eef2f6" : "#292d38"
    readonly property color secondary: darkMode ? "#c1cbd4" : "#4e586a"
    readonly property color muted: darkMode ? "#a2afbc" : "#596274"
    readonly property color disabled: darkMode ? "#768493" : "#9b9ead"
    readonly property color accent: darkMode ? "#bda9ff" : "#6946c6"
    readonly property color accentFill: starfieldEnabled ? "#6955ae" : darkMode ? "#7755cf" : "#7050cb"
    readonly property color tintText: darkMode ? "#1b2030" : "#ffffff"
    readonly property color accentText: "#ffffff"
    readonly property color accentSoft: darkMode ? "#2d3541" : "#e4def6"
    readonly property color accentSelected: darkMode ? "#39354d" : "#d5c9f4"
    readonly property color surface: starfieldEnabled ? "#ce141c2a" : darkMode ? "#d1262e39" : "#b0eef0f8"
    readonly property color solidSurface: starfieldEnabled ? "#151d2b" : darkMode ? "#252d38" : "#eeeef7"
    readonly property color surfaceHover: starfieldEnabled ? "#1c2533" : darkMode ? "#303b47" : "#edf0fa"
    readonly property color raisedSurface: starfieldEnabled ? "#20293a" : darkMode ? "#303b47" : "#f8f7fc"
    readonly property color line: starfieldEnabled ? "#2c6d849f" : darkMode ? "#405f7080" : "#dcffffff"
    readonly property color separator: darkMode ? "#394652" : "#d1d5e2"
    readonly property color input: starfieldEnabled ? "#101824" : darkMode ? "#202833" : "#e5e7f2"
    readonly property color inputHover: starfieldEnabled ? "#1a2433" : darkMode ? "#2d3946" : "#f6f4ff"
    readonly property color inputBorder: starfieldEnabled ? "#364457" : darkMode ? "#465666" : "#c8c6d9"
    readonly property color popup: starfieldEnabled ? "#192231" : darkMode ? "#29343f" : "#fbfaff"
    readonly property color selection: darkMode ? "#45415b" : "#dcd1f7"
    readonly property color selectedText: darkMode ? "#ffffff" : "#39265c"
    readonly property color sidebar: starfieldEnabled ? "#e0090e17" : darkMode ? "#e01a212b" : "#9ce0e5f0"
    readonly property color navSelected: starfieldEnabled ? "#242b3b" : darkMode ? "#303844" : "#d9ffffff"
    readonly property color navHover: starfieldEnabled ? "#141d2b" : darkMode ? "#293340" : "#66ffffff"
    readonly property color scrollThumb: darkMode ? "#737d96" : "#858993"
    readonly property color scrollPressed: darkMode ? "#b5b9ce" : "#626b7e"
    readonly property color scrollTrack: darkMode ? "#30202b36" : "#2bffffff"
    readonly property color success: darkMode ? "#80d9ad" : "#277555"
    readonly property color successSurface: darkMode ? "#203d37" : "#e6f5ed"
    readonly property color warning: darkMode ? "#f0bd78" : "#8c5717"
    readonly property color warningSurface: darkMode ? "#413428" : "#fff2de"
    readonly property color danger: darkMode ? "#ffa6bc" : "#b92d52"
    readonly property color dangerSurface: darkMode ? "#462b3e" : "#f7e2e8"
    readonly property color info: darkMode ? "#8bcee9" : "#287b9d"
    readonly property color infoSurface: darkMode ? "#263c49" : "#e0eff6"
    readonly property color rose: darkMode ? "#e6a3d5" : "#a63486"
    readonly property color roseSurface: darkMode ? "#44304c" : "#f4def0"
    readonly property color voiceTop: darkMode ? "#605776" : "#b5afd3"
    readonly property color voiceMiddle: darkMode ? "#4b4865" : "#a19abc"
    readonly property color voiceBottom: darkMode ? "#30384d" : "#716e88"
    readonly property color pointerLight: darkMode ? "#b7d9e8" : "#ffffff"
    readonly property color artText: "#ffffff"
    readonly property color artMuted: darkMode ? "#d2cce4" : "#e3dfed"
    readonly property color artLine: darkMode ? "#d9ddd3ff" : "#faffffff"
    readonly property color artBadge: "#b31b2030"
    readonly property color playStart: darkMode ? "#7754cf" : "#744ee5"
    readonly property color playEnd: darkMode ? "#9c54b7" : "#9e40d8"
    readonly property int smallRadius: 12
    readonly property int panelRadius: 24
    readonly property int pageInset: 28
    readonly property int pageHeaderHeight: 64
    readonly property int pageTitleSize: 28
    readonly property int pageSubtitleSize: 13
    // Bound decorative light by the text contrast on its actual semantic tint.
    // This models the solid underlay; image artwork uses its own stable scrim.
    function readableGlowOpacity(background, desired, foreground) {
        if (!darkMode) return desired;
        const text = foreground === undefined ? muted : foreground;
        function linear(v) { return v <= .04045 ? v / 12.92 : Math.pow((v + .055) / 1.055, 2.4); }
        function luminance(r, g, b) { return .2126 * linear(r) + .7152 * linear(g) + .0722 * linear(b); }
        const baseR = background.r * background.a + solidSurface.r * (1 - background.a);
        const baseG = background.g * background.a + solidSurface.g * (1 - background.a);
        const baseB = background.b * background.a + solidSurface.b * (1 - background.a);
        const textLuminance = luminance(text.r, text.g, text.b);
        function contrast(alpha) {
            const light = luminance(baseR * (1 - alpha) + pointerLight.r * alpha,
                                    baseG * (1 - alpha) + pointerLight.g * alpha,
                                    baseB * (1 - alpha) + pointerLight.b * alpha);
            return (Math.max(light, textLuminance) + .05) / (Math.min(light, textLuminance) + .05);
        }
        if (contrast(0) < 4.5) return 0;
        if (contrast(desired) >= 4.5) return desired;
        let low = 0, high = desired;
        for (let i = 0; i < 12; ++i) {
            const middle = (low + high) / 2;
            if (contrast(middle) >= 4.5) low = middle;
            else high = middle;
        }
        return low * .95;
    }
    function duration(ms) {
        return motionEnabled ? (subtleFeedback ? Math.min(ms, 160) : ms) : 0;
    }
}
