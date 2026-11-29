import QtQuick
import QtQuick.Shapes

Item {
    id: root
    property string name: "waveform"
    property color color: StellariaTheme.muted
    implicitWidth: 22; implicitHeight: 22
    readonly property var paths: ({
        home: "M4 4H10V10H4Z M14 4H20V10H14Z M4 14H10V20H4Z M14 14H20V20H14Z",
        works: "M3 11L12 3L21 11 M5 10V21H19V10 M10 21V14H14V21",
        cover: "M14 3L20 9L15 14L9 8Z M11 10L4 17L3 21L7 20L14 13",
        singer: "M3 5H21V20H3Z M7 5V14 M11 5V14 M15 5V14 M19 5V14 M9 14V20 M15 14V20",
        transcribe: "M3 9V15 M7 5V19 M11 2V22 M15 7V17 M19 10V14 M20 19H24 M22 17V21",
        compose: "M4 3L20 19 M3 9H6 M4.5 7.5V10.5 M15 2V8 M12 5H18 M19 10V14 M17 12H21",
        production: "M3 5H21V19H3Z M4 12H7L9 8L12 16L15 9L17 12H20",
        tts: "M4 4H20V16H10L5 21V16H4Z M8 8H16 M8 12H14",
        timeline: "M3 5H21V20H3Z M9 5V20 M15 5V20",
        graph: "M9 5H15 M6 9L10 16 M18 9L14 16 M8 5A2 2 0 1 1 4 5A2 2 0 1 1 8 5 M20 5A2 2 0 1 1 16 5A2 2 0 1 1 20 5 M14 19A2 2 0 1 1 10 19A2 2 0 1 1 14 19",
        realtime: "M3 9V15 M7 5V19 M11 2V22 M15 7V17 M20 9V14 M18 12V14C18 18 23 18 23 14 M20.5 18V21 M18 21H23",
        models: "M3 8L12 3L21 8L12 13Z M3 12L12 17L21 12 M3 16L12 21L21 16",
        tune: "M3 6H8 M12 6H21 M3 12H14 M18 12H21 M3 18H5 M9 18H21 M8 3H12V9H8Z M14 9H18V15H14Z M5 15H9V21H5Z",
        training: "M2 8L12 3L22 8L12 13Z M6 10V17C9 20 15 20 18 17V10 M22 8V16",
        settings: "M10 3H14L15 6L18 5L21 8L19 11L22 13L20 17L17 17L16 21H12L10 18L7 19L4 16L5 13L2 11L4 7L7 7Z M15 12A3 3 0 1 1 9 12A3 3 0 1 1 15 12",
        components: "M3 7L12 2L21 7V18L12 23L3 18Z M3 7L12 12L21 7 M12 12V23 M7 4L17 10",
        cpu: "M6 6H18V18H6Z M9 9H15V15H9Z M9 2V6 M15 2V6 M9 18V22 M15 18V22 M2 9H6 M2 15H6 M18 9H22 M18 15H22",
        volume: "M3 9H7L12 5V19L7 15H3Z M16 8C19 10 19 14 16 16 M19 5C24 9 24 15 19 19",
        mic: "M9 4C9 0 15 0 15 4V12C15 16 9 16 9 12Z M6 10V12C6 20 18 20 18 12V10 M12 19V23 M8 23H16",
        headphones: "M4 14V12C4 1 20 1 20 12V14 M4 12H7V21H4Z M17 12H20V21H17Z",
        waveform: "M3 10V14 M7 6V18 M11 3V21 M15 7V17 M19 10V14 M23 8V16",
        left: "M15 5L8 12L15 19", right: "M9 5L16 12L9 19",
        play: "M8 4L20 12L8 20Z", stop: "M5 5H19V19H5Z",
        plus: "M12 5V19 M5 12H19 M22 12A10 10 0 1 1 2 12A10 10 0 1 1 22 12",
        check: "M6 12L10 16L18 7", folder: "M3 5H10L12 8H21V20H3Z",
        export: "M5 10V21H19V10 M12 16V2 M7 7L12 2L17 7",
        badge: "M12 2L15 4L19 4L20 8L23 11L20 15L19 19L15 20L12 23L8 20L4 19L3 15L1 11L4 7L5 4L9 4Z M7 12L10 15L17 8"
    })
    Shape {
        preferredRendererType: Shape.CurveRenderer
        width: 24; height: 24; scale: root.width / 24; transformOrigin: Item.TopLeft
        antialiasing: true
        ShapePath {
            strokeColor: root.color; strokeWidth: 1.8; fillColor: "transparent"
            capStyle: ShapePath.RoundCap; joinStyle: ShapePath.RoundJoin
            PathSvg { path: root.paths[root.name] || root.paths.waveform }
        }
    }
}
