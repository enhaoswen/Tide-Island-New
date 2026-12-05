pragma Singleton
import QtQuick

QtObject {
    readonly property var palettes: ({
        dark: {
            bg: "#191919",
            txt: "#ffffff",
            sd: "#2a2a2a"
        },
        light: {
            bg: "#ffffff",
            txt: "#000000",
            sd: "#2a2a2a"
        }
    })

    property string mode: "dark"

    readonly property color bgColor: palettes[mode].bg
    readonly property color txtColor: palettes[mode].txt
    readonly property color sdColor: palettes[mode].sd

    readonly property FontLoader loraLoader: FontLoader {
        source: "qrc:/qt/qml/TideSettings/fonts/Lora-Regular.ttf"
    }
    readonly property string fontFamily: loraLoader.status === FontLoader.Ready ? loraLoader.name : "Sans Serif"
    readonly property int fontSizeSmall: 12
    readonly property int fontSizeNormal: 14
    readonly property int fontSizeTitle: 20

    function setMode(name) {
        if (palettes[name] === undefined) {
            console.warn("Theme: unknown mode", name)
            return
        }
        mode = name
    }
}