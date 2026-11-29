import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Stellaria.StyleKit

Item {
    id: study
    property int recipe: 0
    property real intensity: 1
    property bool selected: true
    property int confirmations: 0
    property string message: "移动指针、切换选项或拖动参数。这里只演示交互，不控制音频。"
    readonly property bool moving: StellariaTheme.pointerFeedbackEnabled
    readonly property real unitX: cardLight.pointerX / Math.max(1, card.width) - .5
    readonly property real unitY: cardLight.pointerY / Math.max(1, card.height) - .5
    readonly property bool cardActive: cardLight.pointerActive
    objectName: "motionStudy"
    implicitHeight: 468
    onRecipeChanged: { ring.stop(); message = "已切换体验；所有声音与载入状态均为演示。" }
    onMovingChanged: { if (!moving) ring.stop() }

    StellariaGlassPanel {
        anchors.fill: parent
        radius: 26
        pointerFeedback: study.recipe === 0 || study.recipe === 5
        pointerStrength: StellariaTheme.readableGlowOpacity(StellariaTheme.surface, .16 * study.intensity)
        ColumnLayout {
            anchors.fill: parent; anchors.margins: 26; spacing: 18
            RowLayout {
                Layout.fillWidth: true
                ColumnLayout {
                    spacing: 3
                    Text { text: "本地音色"; font.pixelSize: 25; font.weight: Font.DemiBold; color: StellariaTheme.ink }
                    Text { text: "Saisho Utane · 交互体验"; font.pixelSize: 12; color: StellariaTheme.muted }
                }
                Item { Layout.fillWidth: true }
                Text { text: study.moving ? "指针反馈开启" : "静态反馈"; color: StellariaTheme.muted; font.pixelSize: 11 }
            }
            RowLayout {
                Layout.fillWidth: true; Layout.fillHeight: true; spacing: 28
                Button {
                    id: card
                    objectName: "studyCard"
                    Layout.preferredWidth: 220; Layout.fillHeight: true
                    hoverEnabled: true; padding: 20; text: "选择演示音色"
                    Accessible.name: "Saisho Utane 演示卡片"
                    onClicked: {
                        study.selected = !study.selected;
                        study.message = study.selected ? "已选中演示卡片。" : "已取消选中演示卡片。";
                        if (study.recipe === 4 && study.moving) ring.restart();
                    }
                    background: Rectangle {
                        transform: [
                            Rotation {
                                origin.x: card.width / 2; origin.y: card.height / 2
                                axis.x: 1; axis.y: 0; axis.z: 0
                                angle: study.recipe === 1 && study.cardActive ? -study.unitY * 12 * study.intensity : 0
                                Behavior on angle { NumberAnimation { duration: StellariaTheme.duration(160); easing.type: Easing.OutCubic } }
                            },
                            Rotation {
                                origin.x: card.width / 2; origin.y: card.height / 2
                                axis.x: 0; axis.y: 1; axis.z: 0
                                angle: study.recipe === 1 && study.cardActive ? study.unitX * 12 * study.intensity : 0
                                Behavior on angle { NumberAnimation { duration: StellariaTheme.duration(160); easing.type: Easing.OutCubic } }
                            },
                            Translate {
                                y: study.recipe === 2 && study.cardActive ? -9 * study.intensity : 0
                                Behavior on y { NumberAnimation { duration: StellariaTheme.duration(400); easing.type: Easing.OutBack; easing.overshoot: 1.1 } }
                            }
                        ]
                        scale: study.recipe === 2 && card.down && StellariaTheme.motionEnabled ? .94 : 1
                        Behavior on scale { NumberAnimation { duration: StellariaTheme.duration(400); easing.type: Easing.OutBack; easing.overshoot: 1.1 } }
                        radius: 24
                        gradient: Gradient {
                            GradientStop { position: 0; color: StellariaTheme.voiceTop }
                            GradientStop { position: 1; color: StellariaTheme.voiceBottom }
                        }
                        border.width: card.activeFocus || (study.selected && study.recipe !== 5) ? 2 : 1
                        border.color: card.activeFocus || (study.selected && study.recipe !== 5) ? StellariaTheme.artLine : StellariaTheme.line
                        Rectangle {
                            id: sheen
                            anchors.fill: parent; radius: 24
                            visible: study.recipe === 5 && study.cardActive
                            readonly property real center: Math.max(.2, Math.min(.8, cardLight.pointerX / Math.max(1, width)))
                            gradient: Gradient {
                                orientation: Gradient.Horizontal
                                GradientStop { position: 0; color: "transparent" }
                                GradientStop { position: sheen.center - .18; color: "transparent" }
                                GradientStop { position: sheen.center; color: Qt.rgba(StellariaTheme.pointerLight.r, StellariaTheme.pointerLight.g, StellariaTheme.pointerLight.b, .14 * study.intensity) }
                                GradientStop { position: sheen.center + .18; color: "transparent" }
                                GradientStop { position: 1; color: "transparent" }
                            }
                        }
                        Rectangle {
                            id: selectionRing
                            anchors.fill: parent; anchors.margins: -4
                            radius: 27; color: "transparent"; border.color: StellariaTheme.accent; border.width: 2
                            opacity: 0
                        }
                        // Four short segments reveal the nearest edge without moving the target.
                        Rectangle {
                            x: Math.max(24, Math.min(card.width - 84, cardLight.pointerX - 30)); y: 1
                            width: 60; height: 2; radius: 1; color: StellariaTheme.artText
                            opacity: study.recipe === 5 && study.cardActive ? Math.max(0, 1 - cardLight.pointerY / 70) * study.intensity : 0
                        }
                        Rectangle {
                            x: Math.max(24, Math.min(card.width - 84, cardLight.pointerX - 30)); y: parent.height - 3
                            width: 60; height: 2; radius: 1; color: StellariaTheme.artText
                            opacity: study.recipe === 5 && study.cardActive ? Math.max(0, 1 - (card.height - cardLight.pointerY) / 70) * study.intensity : 0
                        }
                        Rectangle {
                            x: 1; y: Math.max(24, Math.min(card.height - 84, cardLight.pointerY - 30))
                            width: 2; height: 60; radius: 1; color: StellariaTheme.artText
                            opacity: study.recipe === 5 && study.cardActive ? Math.max(0, 1 - cardLight.pointerX / 70) * study.intensity : 0
                        }
                        Rectangle {
                            x: parent.width - 3; y: Math.max(24, Math.min(card.height - 84, cardLight.pointerY - 30))
                            width: 2; height: 60; radius: 1; color: StellariaTheme.artText
                            opacity: study.recipe === 5 && study.cardActive ? Math.max(0, 1 - (card.width - cardLight.pointerX) / 70) * study.intensity : 0
                        }
                    }
                    StellariaPointerField {
                        id: cardLight
                        objectName: "studyPointerField"
                        anchors.fill: parent; radius: 24; z: -.5
                        strength: (study.recipe === 0 ? .36 : study.recipe === 5 ? .24 : 0) * study.intensity
                    }
                    Rectangle {
                        anchors.fill: parent; radius: 24; z: -.25
                        gradient: Gradient {
                            GradientStop { position: 0; color: "transparent" }
                            GradientStop { position: .55; color: "transparent" }
                            GradientStop { position: .90; color: "#b31b2030" }
                            GradientStop { position: 1; color: "#d91b2030" }
                        }
                        transform: [
                            Rotation {
                                origin.x: card.width / 2; origin.y: card.height / 2; axis.x: 1; axis.y: 0; axis.z: 0
                                angle: study.recipe === 1 && study.cardActive ? -study.unitY * 12 * study.intensity : 0
                                Behavior on angle { NumberAnimation { duration: StellariaTheme.duration(160); easing.type: Easing.OutCubic } }
                            },
                            Rotation {
                                origin.x: card.width / 2; origin.y: card.height / 2; axis.x: 0; axis.y: 1; axis.z: 0
                                angle: study.recipe === 1 && study.cardActive ? study.unitX * 12 * study.intensity : 0
                                Behavior on angle { NumberAnimation { duration: StellariaTheme.duration(160); easing.type: Easing.OutCubic } }
                            },
                            Translate {
                                y: study.recipe === 2 && study.cardActive ? -9 * study.intensity : 0
                                Behavior on y { NumberAnimation { duration: StellariaTheme.duration(400); easing.type: Easing.OutBack; easing.overshoot: 1.1 } }
                            }
                        ]
                    }
                    contentItem: Item {
                        transform: Translate {
                            x: study.recipe === 1 && study.cardActive ? study.unitX * 6 * study.intensity : 0
                            y: study.recipe === 2 && study.cardActive ? -9 * study.intensity : study.recipe === 1 && study.cardActive ? study.unitY * 3 * study.intensity : 0
                            Behavior on x { NumberAnimation { duration: StellariaTheme.duration(110) } }
                            Behavior on y { NumberAnimation { duration: StellariaTheme.duration(110) } }
                        }
                        Rectangle {
                            anchors.top: parent.top; anchors.right: parent.right
                            width: selectionText.implicitWidth + 16; height: 26; radius: 13; color: StellariaTheme.artBadge
                            Text { id: selectionText; anchors.centerIn: parent; text: study.selected ? "✓ 已选择" : "未选择"; color: StellariaTheme.artText; font.pixelSize: 11 }
                        }
                        Row {
                            id: waveform
                            anchors.centerIn: parent; spacing: 5
                            Repeater {
                                model: 19
                                Rectangle {
                                    required property int index
                                    readonly property real resting: 14 + (Math.sin(index * 1.7) + 1) * 17
                                    readonly property real distance: Math.abs(cardLight.pointerX - (card.leftPadding + waveform.x + index * 8.5 + 1.75))
                                    width: 3.5
                                    height: resting + (study.recipe === 3 && study.cardActive ? Math.max(0, 1 - distance / 75) * 27 * study.intensity : 0)
                                    y: (70 - height) / 2
                                    radius: 2; color: study.recipe === 3 && study.cardActive && distance < 65 ? StellariaTheme.artText : StellariaTheme.artMuted
                                    Behavior on height { NumberAnimation { duration: StellariaTheme.duration(120); easing.type: Easing.OutCubic } }
                                }
                            }
                        }
                        Column {
                            anchors.left: parent.left; anchors.bottom: parent.bottom; spacing: 4
                            Text { text: "Saisho Utane"; color: StellariaTheme.artText; font.pixelSize: 20; font.weight: Font.DemiBold }
                            Text { text: "RVC v2 · 48 kHz"; color: StellariaTheme.artMuted; font.pixelSize: 12 }
                        }
                    }
                    SequentialAnimation {
                        id: ring
                        ParallelAnimation {
                            NumberAnimation { target: selectionRing; property: "scale"; from: 1; to: 1.18; duration: 600; easing.type: Easing.OutCubic }
                            NumberAnimation { target: selectionRing; property: "opacity"; from: .8; to: 0; duration: 600 }
                        }
                        PropertyAction { target: selectionRing; property: "opacity"; value: 0 }
                        onStopped: { selectionRing.opacity = 0; selectionRing.scale = 1 }
                    }
                }
                ColumnLayout {
                    Layout.fillWidth: true; Layout.fillHeight: true; spacing: 16
                    StellariaSegmented {
                        objectName: "studyModes"
                        Layout.fillWidth: true
                        options: ["变音", "本音", "对比"]
                        onSelected: function(index) { study.message = "演示选项：" + options[index] + "。没有改变正式音频设置。" }
                    }
                    ColumnLayout {
                        Layout.fillWidth: true; spacing: 6
                        RowLayout {
                            Text { text: "升降调"; color: StellariaTheme.secondary; font.pixelSize: 13; Layout.fillWidth: true }
                            Text { text: (pitch.value > 0 ? "+" : "") + pitch.value.toFixed(0) + " st"; color: StellariaTheme.accent; font.pixelSize: 13 }
                        }
                        StellariaSlider {
                            id: pitch; objectName: "studyPitch"
                            from: -12; to: 12; stepSize: 1; value: 0; Layout.fillWidth: true
                            Accessible.name: "演示升降调"
                            onMoved: study.message = "演示升降调 " + value.toFixed(0) + " st。正式音频参数不受影响。"
                        }
                        Rectangle {
                            Layout.alignment: Qt.AlignHCenter
                            width: Math.abs(pitch.value) <= .5 && study.recipe === 3 ? 14 : 5
                            height: 3; radius: 2
                            color: Math.abs(pitch.value) <= .5 ? StellariaTheme.accent : StellariaTheme.inputBorder
                            Behavior on width { NumberAnimation { duration: StellariaTheme.duration(150) } }
                        }
                    }
                    StellariaTextField {
                        objectName: "studyName"; Layout.fillWidth: true
                        placeholderText: "给作品取个名字"; Accessible.name: "演示作品名称"
                    }
                    RowLayout {
                        Layout.fillWidth: true; spacing: 12
                        StellariaButton {
                            objectName: "studyConfirm"
                            text: "确认演示"; symbol: "check"; primary: true
                            magnetic: study.recipe === 1
                            onClicked: {
                                study.confirmations++;
                                study.message = "已确认第 " + study.confirmations + " 次演示操作。未执行音频任务。";
                                if (study.recipe === 4 && study.moving) ring.restart();
                            }
                        }
                        StellariaButton {
                            text: "监听"; symbol: "headphones"; checkable: true
                            onClicked: study.message = checked ? "监听按钮已选中，仅展示样式。" : "监听按钮已取消，仅展示样式。"
                        }
                        Item { Layout.fillWidth: true }
                    }
                    Item { Layout.fillHeight: true; Layout.minimumHeight: 0 }
                }
            }
            Text {
                Layout.fillWidth: true; Layout.minimumHeight: 38
                text: study.message; color: StellariaTheme.muted; font.pixelSize: 12; wrapMode: Text.WordWrap
                Accessible.role: Accessible.StaticText
            }
        }
    }
}
