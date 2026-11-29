import Stellaria.StyleKit
import QtQuick

OfflineInferenceView {
    pageTitle: "MIDI 歌手"
    pageSubtitle: "从 MIDI 或 MusicXML 构建演唱；保留旧版乐谱、表情与多声部设置。"
    glyph: "♪"
    accent: StellariaTheme.rose
    componentAvailable: Auralis.midiSingingAvailable
    componentExecutionReady: Auralis.midiSingingExecutionReady
    inputKind: "midi"
    jobKinds: ["MIDI singing"]
    jobLabels: ["MIDI 歌唱"]
    overviewItems: [
        "乐谱：MIDI / MusicXML、BPM、拍号、调性、移调",
        "歌词：语言、音素、连音、换气与分句",
        "表情：张力、气声、力度、颤音与滑音",
        "生成：声部、和声、步数、随机种子与导出"
    ]
}
