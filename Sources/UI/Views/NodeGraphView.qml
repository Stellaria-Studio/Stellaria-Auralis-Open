import Stellaria.StyleKit
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import "../Components"

Item {
    ColumnLayout {
        anchors.fill: parent; spacing: 20
        StellariaPageHeader {
            title: "模块工作流"; subtitle: "节点布局示意 · BasicX 图分析与执行尚未接入。"
            AuralisButton {
                text: "图分析尚未接入"; variant: "primary"; enabled: false
            }
        }
        AuralisCard {
            id: canvasCard
            property real nodeWidth: Math.max(142, Math.min(186, (width - 118) / 4))
            property real nodeGap: Math.max(20, (width - 64 - nodeWidth * 4) / 3)
            function nodeX(index) { return 32 + index * (nodeWidth + nodeGap) }
            Layout.fillWidth: true; Layout.fillHeight: true; clip: true
            Canvas {
                anchors.fill: parent
                onWidthChanged: requestPaint()
                onHeightChanged: requestPaint()
                onPaint: {
                    var c = getContext("2d"); c.clearRect(0, 0, width, height)
                    c.strokeStyle = StellariaTheme.separator; c.lineWidth = 1
                    for (var x = 0; x < width; x += 24) { c.beginPath(); c.moveTo(x,0); c.lineTo(x,height); c.stroke() }
                    for (var y = 0; y < height; y += 24) { c.beginPath(); c.moveTo(0,y); c.lineTo(width,y); c.stroke() }
                    c.strokeStyle = StellariaTheme.accent; c.lineWidth = 2
                    for (var i = 0; i < Auralis.graphNodes.length - 1; ++i) {
                        var a=Auralis.graphNodes[i], b=Auralis.graphNodes[i+1]
                        var ax=canvasCard.nodeX(i)+canvasCard.nodeWidth
                        var ay=a.y+40
                        var bx=canvasCard.nodeX(i+1)
                        var by=b.y+40
                        var curve=Math.max(24, canvasCard.nodeGap*0.52)
                        c.beginPath(); c.moveTo(ax,ay); c.bezierCurveTo(ax+curve,ay,bx-curve,by,bx,by); c.stroke()
                    }
                }
            }
            Repeater {
                model: Auralis.graphNodes
                delegate: Rectangle {
                    required property var modelData
                    required property int index
                    x: canvasCard.nodeX(index); y: modelData.y
                    width: canvasCard.nodeWidth; height: 80; radius: 16
                    color: StellariaTheme.raisedSurface; border.color: modelData.color; border.width: 1
                    Rectangle { x: 0; y: 0; width: 7; height: parent.height; radius: 4; color: modelData.color }
                    Column { anchors.left: parent.left; anchors.leftMargin: 20; anchors.verticalCenter: parent.verticalCenter; spacing: 5
                        Text { text: modelData.title; color: StellariaTheme.secondary; font.pixelSize: 12; font.weight: Font.DemiBold }
                        Text { text: modelData.type; color: StellariaTheme.muted; font.pixelSize: 9 }
                    }
                    Rectangle { x: -5; anchors.verticalCenter: parent.verticalCenter; width: 10; height: 10; radius: 5; color: StellariaTheme.raisedSurface; border.color: modelData.color }
                    Rectangle { anchors.right: parent.right; anchors.rightMargin: -5; anchors.verticalCenter: parent.verticalCenter; width: 10; height: 10; radius: 5; color: modelData.color }
                }
            }
            AuralisCard {
                anchors.left: parent.left; anchors.bottom: parent.bottom; anchors.margins: 16
                width: 380; height: 84; surfaceColor: StellariaTheme.surfaceHover
                RowLayout { anchors.fill: parent; anchors.margins: 13; spacing: 12
                    Rectangle { width: 42; height: 42; radius: 13; color: StellariaTheme.accentSoft; Text { anchors.centerIn: parent; text: "i"; color: StellariaTheme.accent; font.pixelSize: 18 } }
                    ColumnLayout { Layout.fillWidth: true; spacing: 3
                        Text { text: "节点布局示意"; color: StellariaTheme.secondary; font.pixelSize: 11; font.weight: Font.DemiBold }
                        Text { text: "仅展示节点与连接；没有生成图分析、融合区域或调度结果。"; color: StellariaTheme.muted; font.pixelSize: 9; wrapMode: Text.WordWrap; Layout.fillWidth: true }
                    }
                }
            }
        }
    }
}
