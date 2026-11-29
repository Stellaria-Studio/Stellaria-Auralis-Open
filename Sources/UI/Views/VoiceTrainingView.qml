import Stellaria.StyleKit
import QtQuick

TaskWorkspaceView {
    pageTitle: "训练音色"
    pageSubtitle: "恢复七步训练向导；Auralis VoiceFoundation 自带，训练后端必须完全由 BasicX 承载。"
    glyph: "◇"
    accent: StellariaTheme.success
    componentLabel: "Auralis VoiceFoundation · 内置基础组件"
    componentAvailable: Auralis.featureAvailable("voice-foundation")
    readinessDetail: "AVF 基础组件可用；数据管线、BasicX 训练执行、混合精度、检查点与试听验收尚未接入本产品页。"
    primaryRoute: "models"
    primaryText: "查看 AVF 音色"
    secondaryRoute: "components"
    secondaryText: "查看模型组件"
    overviewItems: [
        "向导：数据、清洗、切分、配置、训练、评估、发布",
        "精度：BF16 / FP16 激活，敏感状态保持 FP32",
        "恢复：检查点、随机状态、优化器与可重复续训",
        "验收：固定句、TTS、在线 RVC、翻唱、MIDI 试听"
    ]
    workflowSteps: ["确认数据权利", "清洗与切分", "BasicX 混合精度训练", "恢复与评估", "试听验收后发布"]
}
