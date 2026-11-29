import Stellaria.StyleKit
import QtQuick
import QtQuick.Layouts
ColumnLayout {
    id: root
    property string title: "音频输入"
    property string flow: "input"
    property bool showTitle: true
    readonly property var settings: Auralis.realtimeSettings
    readonly property var devices: flow === "input" ? Auralis.inputDevices : Auralis.outputDevices
    readonly property string selected: flow === "input" ? settings.inputDeviceId : flow === "monitor" ? settings.monitorOutputDeviceId : settings.outputDeviceId
    function indexOfDevice() {
        for (let i=0;i<devices.length;++i) if (devices[i].id === selected) return i
        return devices.length ? 0 : -1
    }
    spacing: 6
    Text { visible: root.showTitle; text: root.title + (root.flow === "monitor" ? "（待接入）" : ""); color: StellariaTheme.muted; font.pixelSize: 11 }
    AuralisComboBox {
        Layout.fillWidth: true
        enabled: root.flow !== "monitor" && !root.settings.structureLocked && root.devices.length > 0
        model: root.devices.length ? root.devices.map(function(d){return d.name}) : ["没有可用设备"]
        currentIndex: root.indexOfDevice()
        Accessible.name: root.title
        onActivated: {
            if (currentIndex < 0 || currentIndex >= root.devices.length) return
            let id = root.devices[currentIndex].id
            if (root.flow === "input") root.settings.inputDeviceId = id
            else if (root.flow === "monitor") root.settings.monitorOutputDeviceId = id
            else root.settings.outputDeviceId = id
        }
    }
}
