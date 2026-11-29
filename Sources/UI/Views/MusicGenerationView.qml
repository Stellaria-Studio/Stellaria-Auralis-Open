import Stellaria.StyleKit
import QtQuick

TaskWorkspaceView {
    pageTitle: "音乐生成"
    pageSubtitle: "恢复旧版描述、参考音频、候选方案与后续编辑入口。"
    glyph: "✧"
    accent: StellariaTheme.accent
    componentLabel: "Music Generation · BasicXRuntime 组件尚未登记"
    componentRequired: false
    readinessDetail: "音乐生成模型组件和真实采样会话尚未纳入组件目录；不会创建虚构候选音频。"
    overviewItems: [
        "提示：风格、情绪、编制、结构与排除词",
        "参考：音频、旋律、和弦与强度权重",
        "生成：时长、候选数、种子与质量策略",
        "交付：直接音频 / 可编辑分轨 / 歌曲工程"
    ]
    workflowSteps: ["描述创意", "加入参考", "选择模型组件", "BasicX 生成候选", "发送到歌曲工程"]
}
