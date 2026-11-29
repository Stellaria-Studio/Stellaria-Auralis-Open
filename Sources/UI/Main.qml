import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import "Components"
import "Views"
import Stellaria.StyleKit
ApplicationWindow {
    id: window
    readonly property real chromeSidebarWidth: 220
    width: 1200; height: 820; minimumWidth: 1020; minimumHeight: 680
    visible: true; title: "Stellaria Auralis"; color: StellariaTheme.window; font.pixelSize: 13
    palette.window: StellariaTheme.window
    palette.windowText: StellariaTheme.ink
    palette.base: StellariaTheme.input
    palette.text: StellariaTheme.ink
    palette.button: StellariaTheme.raisedSurface
    palette.buttonText: StellariaTheme.ink
    palette.highlight: StellariaTheme.accentFill
    palette.highlightedText: StellariaTheme.accentText
    palette.placeholderText: StellariaTheme.muted
    palette.disabled.text: StellariaTheme.disabled
    palette.disabled.buttonText: StellariaTheme.disabled
    Binding { target: StellariaTheme; property: "combinedFeedback"; value: true }
    Binding { target: StellariaTheme; property: "darkMode"; value: Auralis.appearance.darkMode }
    background: AuroraBackground { id: applicationBackdrop }
    Binding { target: StellariaTheme; property: "applicationBackdrop"; value: applicationBackdrop }
    Binding { target: StellariaTheme; property: "lowPower"; value: Auralis.appearance.lowPower }
    Binding { target: StellariaTheme; property: "reducedMotion"; value: Auralis.appearance.reducedMotion }
    Binding { target: StellariaTheme; property: "windowActive"; value: window.active && window.visibility !== Window.Minimized }
    Binding { target: StellariaTheme; property: "audioBusy"; value: Auralis.engineRunning || Auralis.offlineJobRunning || Auralis.audioServices.running }
    RowLayout {
        anchors.fill: parent
        spacing: 0
        Rectangle {
            Layout.preferredWidth: window.chromeSidebarWidth; Layout.fillHeight: true
            color: StellariaTheme.sidebar
            ColumnLayout {
                anchors.fill: parent; spacing: 0
                BrandLockup { Layout.fillWidth: true; Layout.preferredHeight: 65; Layout.leftMargin: 18; Layout.rightMargin: 18; Layout.topMargin: 10; Layout.bottomMargin: 12 }
                ScrollView {
                    id: navigationScroll
                    Layout.fillWidth: true; Layout.fillHeight: true; clip: true; contentWidth: availableWidth
                    ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
                    ScrollBar.vertical: AuralisScrollBar {}
                    Binding { target: navigationScroll.contentItem; property: "boundsBehavior"; value: Flickable.StopAtBounds }
                    Column {
                        width: navigationScroll.availableWidth; spacing: 1
                        Repeater {
                            model: Auralis.navigation
                            delegate: ColumnLayout {
                                required property var modelData
                                width: navigationScroll.availableWidth; spacing: 4
                                Text {
                                    visible: ["home","cover","timeline","realtime","models"].indexOf(modelData.id) >= 0
                                    text: modelData.id === "home" ? "开始" : modelData.id === "cover" ? "创作" : modelData.id === "timeline" ? "编辑" : modelData.id === "realtime" ? "工具" : "资源与系统"
                                    color: StellariaTheme.muted; font.pixelSize: 10; font.weight: Font.Bold
                                    Layout.leftMargin: 18; Layout.topMargin: 10; Layout.bottomMargin: 5
                                }
                                NavButton {
                                    Layout.fillWidth: true; Layout.leftMargin: 8; Layout.rightMargin: 8
                                    pageId: modelData.id; text: modelData.title
                                    selected: Auralis.currentPage === pageId; onClicked: Auralis.currentPage = pageId
                                }
                            }
                        }
                        Item { width: 1; height: 14 }
                    }
                }
            }
        }
        Rectangle { Layout.fillHeight: true; width: 1; color: StellariaTheme.separator }
        Item {
            Layout.fillWidth: true; Layout.fillHeight: true
                StellariaPointerField {
                    id: workspacePointerField
                    objectName: "workspacePointerField"
                    anchors.fill: parent
                    radius: 0
                    strength: StellariaTheme.starfieldEnabled ? 0 : StellariaTheme.darkMode ? .065 : .10
                    spread: 210
                }
                Loader {
                    anchors.fill: parent
                    anchors.margins: ["settings","realtime","production"].indexOf(Auralis.currentPage) >= 0 ? 0 : StellariaTheme.pageInset
                    sourceComponent: {
                        switch (Auralis.currentPage) {
                        case "works": return worksComponent
                        case "cover": return coverComponent
                        case "singer": return singerComponent
                        case "transcribe": return transcribeComponent
                        case "compose": return composeComponent
                        case "production": return productionComponent
                        case "tts": return ttsComponent
                        case "realtime": return realtimeComponent
                        case "studio": return studioComponent
                        case "timeline": return timelineComponent
                        case "graph": return graphComponent
                        case "models": return modelsComponent
                        case "tune": return tuneComponent
                        case "training": return trainingComponent
                        case "components": return modelComponentsComponent
                        case "character": return characterComponent
                        case "settings": return settingsComponent
                        default: return homeComponent
                        }
                    }
                }
                Component { id: homeComponent; HomeView {} }
                Component { id: worksComponent; WorksView {} }
                Component { id: coverComponent; CoverView {} }
                Component { id: singerComponent; MidiSingerView {} }
                Component { id: transcribeComponent; AudioToMidiView {} }
                Component { id: composeComponent; MusicGenerationView {} }
                Component { id: productionComponent; VocalProductionView {} }
                Component { id: ttsComponent; TextToSpeechView {} }
                Component { id: realtimeComponent; RealtimeView {} }
                Component { id: studioComponent; StudioView {} }
                Component { id: timelineComponent; TimelineView {} }
                Component { id: graphComponent; NodeGraphView {} }
                Component { id: modelsComponent; ModelLibraryView {} }
                Component { id: tuneComponent; RealtimeTuningView {} }
                Component { id: trainingComponent; VoiceTrainingView {} }
                Component { id: modelComponentsComponent; ModelComponentsView {} }
                Component { id: characterComponent; CharacterVoiceView {} }
                Component { id: settingsComponent; SettingsView {} }
        }
    }
}
