import Stellaria.StyleKit
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import "../Components"

ScrollView {
    id: root
    clip: true
    contentWidth: availableWidth
    ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
    ScrollBar.vertical.policy: ScrollBar.AsNeeded

    readonly property var settings: Auralis.realtimeSettings

    function deviceIndex(devices, identifier) {
        for (var index = 0; index < devices.length; ++index) {
            if (devices[index].id === identifier)
                return index
        }
        return devices.length ? 0 : -1
    }

    component ParameterSlider: ColumnLayout {
        property string label: ""
        property string suffix: ""
        property real minimum: 0
        property real maximum: 1
        property real stepSize: 0.01
        property real settingValue: 0
        signal edited(real value)

        Layout.fillWidth: true
        spacing: 4
        RowLayout {
            Layout.fillWidth: true
            Text { text: label; color: StellariaTheme.secondary; font.pixelSize: 10; Layout.fillWidth: true }
            Text {
                text: slider.value.toFixed(stepSize < 0.1 ? 2 : (stepSize < 1 ? 1 : 0)) + suffix
                color: StellariaTheme.accent
                font.pixelSize: 9
                font.weight: Font.DemiBold
            }
        }
        AuralisSlider {
            id: slider
            Layout.fillWidth: true
            from: minimum
            to: maximum
            stepSize: parent.stepSize
            value: settingValue
            onMoved: parent.edited(value)
        }
    }

    ColumnLayout {
        width: root.availableWidth
        spacing: 10

        RowLayout {
            Layout.fillWidth: true
            Text {
                text: "实时调音"
                color: StellariaTheme.ink
                font.pixelSize: 13
                font.weight: Font.DemiBold
                Layout.fillWidth: true
            }
            Rectangle {
                implicitWidth: lockText.implicitWidth + 18
                implicitHeight: 24
                radius: 12
                color: root.settings.structureLocked ? StellariaTheme.warningSurface : StellariaTheme.successSurface
                Text {
                    id: lockText
                    anchors.centerIn: parent
                    text: root.settings.structureLocked ? "结构已锁定" : "可编辑"
                    color: root.settings.structureLocked ? StellariaTheme.warning : StellariaTheme.success
                    font.pixelSize: 8
                    font.weight: Font.Bold
                }
            }
        }

        Text { text: "声音"; color: StellariaTheme.muted; font.pixelSize: 8; font.weight: Font.Bold }
        ParameterSlider {
            label: "音高"; suffix: " st"; minimum: -24; maximum: 24; stepSize: 1
            settingValue: root.settings.pitchSemitones
            onEdited: root.settings.pitchSemitones = value
        }
        ParameterSlider {
            label: "共振峰"; suffix: " st"; minimum: -12; maximum: 12; stepSize: 0.1
            settingValue: root.settings.formantSemitones
            onEdited: root.settings.formantSemitones = value
        }
        ParameterSlider {
            label: "检索混合"; minimum: 0; maximum: 1; stepSize: 0.01
            settingValue: root.settings.indexRate
            onEdited: root.settings.indexRate = value
        }
        ParameterSlider {
            label: "RMS 混合"; minimum: 0; maximum: 1; stepSize: 0.01
            settingValue: root.settings.rmsMix
            onEdited: root.settings.rmsMix = value
        }

        Rectangle { Layout.fillWidth: true; Layout.preferredHeight: 1; color: StellariaTheme.separator }
        Text { text: "实时结构"; color: StellariaTheme.muted; font.pixelSize: 8; font.weight: Font.Bold }
        ParameterSlider {
            enabled: !root.settings.structureLocked
            label: "块长"; suffix: " ms"; minimum: 20; maximum: 1500; stepSize: 10
            settingValue: root.settings.blockMilliseconds
            onEdited: root.settings.blockMilliseconds = value
        }
        ParameterSlider {
            enabled: !root.settings.structureLocked
            label: "额外上下文"; suffix: " ms"; minimum: 50; maximum: 5000; stepSize: 10
            settingValue: root.settings.extraContextMilliseconds
            onEdited: root.settings.extraContextMilliseconds = value
        }
        ParameterSlider {
            enabled: !root.settings.structureLocked
            label: "交叉淡化"; suffix: " ms"; minimum: 10; maximum: 150; stepSize: 10
            settingValue: root.settings.crossfadeMilliseconds
            onEdited: root.settings.crossfadeMilliseconds = value
        }
        ParameterSlider {
            enabled: false
            label: "响应阈值（待接入）"; suffix: " dB"; minimum: -60; maximum: 0; stepSize: 1
            settingValue: root.settings.noiseGateDb
            onEdited: root.settings.noiseGateDb = value
        }

        Text { text: "F0 提取"; color: StellariaTheme.muted; font.pixelSize: 9 }
        AuralisComboBox {
            Layout.fillWidth: true
            enabled: !root.settings.structureLocked
            model: ["FCPE", "RMVPE"]
            currentIndex: root.settings.pitchAlgorithm
            onActivated: root.settings.pitchAlgorithm = currentIndex
        }
        AuralisCheckBox {
            text: "输入频谱降噪（待接入）"; enabled: false
            checked: root.settings.inputDenoise
            onToggled: root.settings.inputDenoise = checked
        }
        AuralisCheckBox {
            text: "输出频谱降噪（待接入）"; enabled: false
            checked: root.settings.outputDenoise
            onToggled: root.settings.outputDenoise = checked
        }
        AuralisCheckBox {
            text: "相位声码器交叉淡化"
            checked: root.settings.phaseVocoder
            onToggled: root.settings.phaseVocoder = checked
        }
        AuralisCheckBox {
            text: "监听转换后输出（待接入）"; enabled: false
            checked: root.settings.monitoring
            onToggled: root.settings.monitoring = checked
        }
        AuralisCheckBox {
            text: "安全旁路（本音）"
            checked: root.settings.bypass
            onToggled: root.settings.bypass = checked
        }

        Rectangle { Layout.fillWidth: true; Layout.preferredHeight: 1; color: StellariaTheme.separator }
        Text { text: "音频路由"; color: StellariaTheme.muted; font.pixelSize: 8; font.weight: Font.Bold }
        AuralisComboBox {
            Layout.fillWidth: true
            enabled: !root.settings.structureLocked && Auralis.inputDevices.length > 0
            model: Auralis.inputDevices.length
                ? Auralis.inputDevices.map(function(device) { return device.name })
                : ["没有可用输入"]
            currentIndex: root.deviceIndex(Auralis.inputDevices, root.settings.inputDeviceId)
            onActivated: root.settings.inputDeviceId = Auralis.inputDevices[currentIndex].id
        }
        AuralisComboBox {
            Layout.fillWidth: true
            enabled: !root.settings.structureLocked && Auralis.outputDevices.length > 0
            model: Auralis.outputDevices.length
                ? Auralis.outputDevices.map(function(device) { return device.name })
                : ["没有可用输出"]
            currentIndex: root.deviceIndex(Auralis.outputDevices, root.settings.outputDeviceId)
            onActivated: root.settings.outputDeviceId = Auralis.outputDevices[currentIndex].id
        }
        AuralisComboBox {
            Layout.fillWidth: true
            enabled: false
            model: Auralis.outputDevices.length
                ? Auralis.outputDevices.map(function(device) { return device.name })
                : ["监听尚未接入"]
            currentIndex: root.deviceIndex(Auralis.outputDevices, root.settings.monitorOutputDeviceId)
            onActivated: root.settings.monitorOutputDeviceId = Auralis.outputDevices[currentIndex].id
        }
    }
}
