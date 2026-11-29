import Stellaria.StyleKit
import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Layouts
import "../Components"

Item {
    property real zoom: 1.0
    FileDialog {
        id: importAudioDialog
        title: "Import audio"
        nameFilters: ["Audio files (*.wav *.flac *.aif *.aiff *.mp3)"]
        onAccepted: Auralis.importTimelineAudio(selectedFile)
    }
    FileDialog {
        id: exportTimelineDialog
        title: "Export Auralis timeline"
        fileMode: FileDialog.SaveFile
        nameFilters: ["Auralis timeline (*.json)"]
        defaultSuffix: "json"
        onAccepted: Auralis.exportTimeline(selectedFile)
    }
    ColumnLayout {
        anchors.fill: parent; spacing: 20
        StellariaPageHeader {
            title: "歌曲工程"; subtitle: "轨道布局草稿 · 音频片段编辑与混音渲染尚未接入。"
            AuralisButton { text: "添加轨道"; variant: "ghost"; compact: true; onClicked: Auralis.addTimelineTrack() }
            AuralisButton { text: "音频导入待接入"; enabled: false; variant: "ghost"; compact: true; onClicked: importAudioDialog.open() }
            Text { text: "缩放"; color: StellariaTheme.muted; font.pixelSize: 12 }
            AuralisSlider { from: .6; to: 2; value: zoom; onValueChanged: zoom = value; Layout.preferredWidth: 110; Accessible.name: "时间线缩放" }
            AuralisButton { text: "保存布局 JSON"; variant: "primary"; compact: true; onClicked: exportTimelineDialog.open() }
        }
        AuralisCard {
            Layout.fillWidth: true; Layout.fillHeight: true; clip: true
            Item {
                id: trackHeaders
                anchors.left: parent.left
                anchors.top: parent.top
                anchors.bottom: parent.bottom
                anchors.margins: 1
                width: 150
                clip: true
                Column {
                    y: -timelineFlick.contentY
                    width: parent.width
                    Rectangle { width: parent.width; height: 42; color: StellariaTheme.raisedSurface; radius: 17 }
                    Repeater {
                        model: Auralis.timelineTracks
                        delegate: Rectangle {
                            required property var modelData
                            required property int index
                            width: trackHeaders.width
                            height: 100
                            color: index % 2 ? StellariaTheme.scrollTrack : StellariaTheme.surface
                            border.color: StellariaTheme.separator
                            Column {
                                anchors.centerIn: parent; spacing: 5
                                Text { text: modelData.name; color: StellariaTheme.secondary; font.pixelSize: 11; font.weight: Font.DemiBold }
                                Row { spacing: 6
                                    Rectangle { width: 18; height: 18; radius: 6; color: StellariaTheme.input; Text { anchors.centerIn: parent; text: "M"; color: StellariaTheme.muted; font.pixelSize: 8 } }
                                    Rectangle { width: 18; height: 18; radius: 6; color: StellariaTheme.input; Text { anchors.centerIn: parent; text: "S"; color: StellariaTheme.muted; font.pixelSize: 8 } }
                                }
                            }
                        }
                    }
                }
            }

            Flickable {
                id: timelineFlick
                anchors.left: trackHeaders.right
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.bottom: parent.bottom
                anchors.margins: 1
                contentWidth: Math.max(width, 13 * 78 * zoom)
                contentHeight: Math.max(height, 42 + Auralis.timelineTracks.length * 100)
                boundsBehavior: Flickable.StopAtBounds
                clip: true
                ScrollBar.horizontal: ScrollBar {}
                ScrollBar.vertical: ScrollBar {}

                Column {
                    width: timelineFlick.contentWidth
                    Rectangle {
                        width: parent.width; height: 42; color: StellariaTheme.raisedSurface
                        Row {
                            anchors.left: parent.left; height: parent.height
                            Repeater {
                                model: 13
                                delegate: Item { width: 78 * zoom; height: 42
                                    Rectangle { x: 0; y: 28; width: 1; height: 14; color: StellariaTheme.separator }
                                    Text { x: 5; y: 8; text: index * 5 + "s"; color: StellariaTheme.muted; font.pixelSize: 9 }
                                }
                            }
                        }
                    }
                    Repeater {
                    model: Auralis.timelineTracks
                    delegate: Rectangle {
                        id: track
                        required property var modelData
                        required property int index
                        width: timelineFlick.contentWidth; height: 100; color: index % 2 ? StellariaTheme.scrollTrack : StellariaTheme.surface
                        Repeater {
                            model: modelData.clips
                            delegate: Rectangle {
                                id: clip
                                required property var modelData
                                property color clipColor: track.modelData.color
                                x: modelData[0] * zoom; y: 14
                                width: modelData[1] * zoom; height: 70; radius: 11
                                color: Qt.rgba(clipColor.r, clipColor.g, clipColor.b, 0.14)
                                border.color: Qt.rgba(clipColor.r, clipColor.g, clipColor.b, 0.48)
                                Canvas { anchors.fill: parent; opacity: 0.55
                                    onPaint: { var c=getContext("2d"); c.strokeStyle=clip.clipColor; c.lineWidth=1; c.beginPath(); for(var i=0;i<width;i+=5){var h=8+Math.abs(Math.sin(i*0.17))*32;c.moveTo(i,height/2-h/2);c.lineTo(i,height/2+h/2)} c.stroke() }
                                }
                            }
                        }
                    }
                }
                }
                Rectangle {
                    x: 318 * zoom; y: 0; width: 1
                    height: timelineFlick.contentHeight
                    color: StellariaTheme.danger
                    Rectangle { x: -4; y: 0; width: 9; height: 9; radius: 5; color: StellariaTheme.danger }
                }
            }
        }
    }
}
