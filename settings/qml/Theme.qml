pragma Singleton
import QtCore
import QtQuick

QtObject {
    readonly property var palettes: ({
        light: {
            bg: "#faf9f5",
            ink: "#1f1e1c",
            muted: "#64615b",
            separator: "#a39480",
            line: "#241f1e1c"
        },
        dark: {
            bg: "#1d1c1a",
            ink: "#ede8df",
            muted: "#a9a398",
            separator: "#8f8271",
            line: "#29ede8df"
        }
    })

    readonly property Settings prefs: Settings {
        category: "theme"
        property string mode: "system"
    }

    readonly property string mode: prefs.mode
    readonly property bool isDark: mode === "dark" || (mode === "system" && Qt.styleHints.colorScheme === Qt.ColorScheme.Dark)
    readonly property var palette: palettes[isDark ? "dark" : "light"]

    readonly property color bgColor: palette.bg
    readonly property color inkColor: palette.ink
    readonly property color mutedColor: palette.muted
    readonly property color separatorColor: palette.separator
    readonly property color lineColor: palette.line

    readonly property FontLoader loraLoader: FontLoader {
        source: "qrc:/qt/qml/TideSettings/fonts/Lora-Regular.ttf"
    }
    readonly property string serifFamily: loraLoader.status === FontLoader.Ready ? loraLoader.name : "serif"
    readonly property string sansFamily: Qt.application.font.family

    readonly property int fontSizeSmall: 14
    readonly property int fontSizeNormal: 16
    readonly property int fontSizeSection: 19
    readonly property int fontSizeTitle: 38

    readonly property int colorDuration: 300

    function setMode(name) {
        if (name !== "system" && palettes[name] === undefined) {
            console.warn("Theme: unknown mode", name)
            return
        }
        prefs.mode = name
    }
}
