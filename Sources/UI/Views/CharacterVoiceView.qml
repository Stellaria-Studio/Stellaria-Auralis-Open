import Stellaria.StyleKit
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import "../Components"

Item {
    property int selectedSource: 0
    ColumnLayout {
        anchors.fill: parent; spacing: 20
        StellariaPageHeader {
            title: "角色声线"
            subtitle: "选择一种声音来源，创建可继续编辑与导出的声线草稿。"
        }
        RowLayout {
            Layout.fillWidth: true
            Layout.preferredHeight: 176
            Layout.minimumHeight: 176
            Layout.maximumHeight: 176
            spacing: 14
            Repeater {
                model: [
                    {title: "Record", note: "Capture a clean reference", glyph: "●", color: StellariaTheme.accent},
                    {title: "Audio file", note: "Use an existing voice clip", glyph: "♫", color: StellariaTheme.info},
                    {title: "Model", note: "Derive from a library voice", glyph: "◇", color: StellariaTheme.rose},
                    {title: "Description", note: "Design from text attributes", glyph: "✦", color: StellariaTheme.success}
                ]
                delegate: AuralisCard {
                    required property var modelData
                    required property int index
                    Layout.fillWidth: true; Layout.fillHeight: true
                    border.width: selectedSource === index ? 2 : 1
                    borderColor: selectedSource === index ? modelData.color : StellariaTheme.line
                    ColumnLayout { anchors.fill: parent; anchors.margins: 17; spacing: 6
                        Rectangle { width: 43; height: 43; radius: 14; color: modelData.color; opacity: 0.84; Text { anchors.centerIn: parent; text: modelData.glyph; color: StellariaTheme.tintText; font.pixelSize: 19 } }
                        Item { Layout.fillHeight: true }
                        Text { text: modelData.title; color: StellariaTheme.secondary; font.pixelSize: 13; font.weight: Font.DemiBold }
                        Text { text: modelData.note; color: StellariaTheme.muted; font.pixelSize: 9; wrapMode: Text.WordWrap; Layout.fillWidth: true }
                    }
                    TapHandler { onTapped: selectedSource = index }
                }
            }
        }
        RowLayout {
            Layout.fillWidth: true; Layout.fillHeight: true; spacing: 14
            AuralisCard {
                Layout.fillWidth: true; Layout.fillHeight: true
                ColumnLayout { anchors.fill: parent; anchors.margins: 20; spacing: 11
                    Text { text: "VOICE IDENTITY"; color: StellariaTheme.muted; font.pixelSize: 9; font.weight: Font.Bold; font.letterSpacing: 1.1 }
                    AuralisTextField { id: voiceName; Layout.fillWidth: true; placeholderText: "Character voice name" }
                    AuralisTextArea { Layout.fillWidth: true; Layout.fillHeight: true; placeholderText: selectedSource === 3 ? "Describe timbre, age, energy, texture and articulation…" : "Optional notes for this voice…"; wrapMode: TextEdit.WordWrap }
                    RowLayout { Layout.fillWidth: true
                        AuralisCheckBox { text: "Preserve vocal identity"; checked: true }
                        AuralisCheckBox { text: "Singing capable"; checked: true }
                        Item { Layout.fillWidth: true }
                        AuralisButton { text: "Create draft"; variant: "primary"; onClicked: Auralis.createCharacterVoice(voiceName.text, ["Recording", "Audio file", "Model", "Text description"][selectedSource]) }
                    }
                }
            }
            AuralisCard {
                Layout.preferredWidth: 320; Layout.fillHeight: true
                ColumnLayout { anchors.fill: parent; anchors.margins: 20; spacing: 10
                    Text { text: "AVF AUTHORING"; color: StellariaTheme.muted; font.pixelSize: 9; font.weight: Font.Bold; font.letterSpacing: 1.1 }
                    Text { text: "Training stays separate"; color: StellariaTheme.secondary; font.pixelSize: 14; font.weight: Font.DemiBold }
                    Text { text: "Auralis creates a voice specification and dataset handoff. Stellaria Auralis Voice Foundation trains it in its own repository, then exports a portable BasicX package for product use."; color: StellariaTheme.muted; font.pixelSize: 10; lineHeight: 1.35; wrapMode: Text.WordWrap; Layout.fillWidth: true }
                    Item { Layout.fillHeight: true }
                    Repeater { model: ["No runtime Python dependency", "Same package on macOS and Windows", "Training precision planned per tensor"]
                        delegate: RowLayout { required property string modelData; Layout.fillWidth: true; spacing: 8
                            Text { text: "✓"; color: StellariaTheme.success; font.pixelSize: 11 }
                            Text { text: modelData; color: StellariaTheme.secondary; font.pixelSize: 9; Layout.fillWidth: true }
                        }
                    }
                }
            }
        }
    }
}
