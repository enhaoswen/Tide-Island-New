import QtQuick

// Shows a shortcut in the config's form, "ALT + Tab"; click it and press other keys to change it.
Rectangle {
    id: field

    // Empty when the shortcut is disabled.
    property string keys
    signal committed(string keys)

    property bool isCapturing: false
    property var heldModifiers: []

    // In the order the island writes them.
    readonly property var modifiers: [
        {name: "SUPER", label: "Super", flag: Qt.MetaModifier, keys: [Qt.Key_Meta, Qt.Key_Super_L, Qt.Key_Super_R]},
        {name: "CTRL", label: "Ctrl", flag: Qt.ControlModifier, keys: [Qt.Key_Control]},
        {name: "ALT", label: "Alt", flag: Qt.AltModifier, keys: [Qt.Key_Alt]},
        {name: "SHIFT", label: "Shift", flag: Qt.ShiftModifier, keys: [Qt.Key_Shift]}
    ]

    // XKB names of keys that type no character.
    readonly property var namedKeys: ({
        [Qt.Key_Tab]: "Tab",
        [Qt.Key_Backtab]: "Tab",
        [Qt.Key_Left]: "Left",
        [Qt.Key_Right]: "Right",
        [Qt.Key_Up]: "Up",
        [Qt.Key_Down]: "Down",
        [Qt.Key_Space]: "space",
        [Qt.Key_Return]: "Return",
        [Qt.Key_Backspace]: "BackSpace",
        [Qt.Key_Escape]: "Escape",
        [Qt.Key_Delete]: "Delete",
        [Qt.Key_Insert]: "Insert",
        [Qt.Key_Home]: "Home",
        [Qt.Key_End]: "End",
        [Qt.Key_PageUp]: "Page_Up",
        [Qt.Key_PageDown]: "Page_Down"
    })

    // Compositors match the unshifted key, but Qt reports the shifted one; the pairs are those of a US layout.
    readonly property string plainCharacters: "1234567890-=[]\\;',./`"
    readonly property string shiftedCharacters: "!@#$%^&*()_+{}|:\"<>?~"
    readonly property var characterNames: ({
        "-": "minus",
        "=": "equal",
        "[": "bracketleft",
        "]": "bracketright",
        "\\": "backslash",
        ";": "semicolon",
        "'": "apostrophe",
        ",": "comma",
        ".": "period",
        "/": "slash",
        "`": "grave"
    })

    readonly property var labels: {
        if (!isCapturing)
            return keys.length > 0 ? keys.split("+").map(token => tokenLabel(token.trim())) : ["Disabled"]
        return heldModifiers.length > 0 ? heldModifiers.map(tokenLabel).concat("…") : ["Press keys, Enter to disable"]
    }

    function tokenLabel(token) {
        const modifier = modifiers.find(m => m.name === token.toUpperCase())
        if (modifier)
            return modifier.label
        const character = Object.keys(characterNames).find(c => characterNames[c] === token)
        if (character)
            return character
        const name = token.replace("_", " ")
        return name.charAt(0).toUpperCase() + name.slice(1)
    }

    // Returns the XKB name of the pressed key, or "" if it cannot be part of a shortcut.
    function keyName(event) {
        if (namedKeys[event.key] !== undefined)
            return namedKeys[event.key]
        if (event.key >= Qt.Key_F1 && event.key <= Qt.Key_F24)
            return "F" + (event.key - Qt.Key_F1 + 1)
        if (event.key > 0x7e || event.modifiers & Qt.KeypadModifier)
            return ""

        let character = String.fromCharCode(event.key)
        const shifted = shiftedCharacters.indexOf(character)
        if (shifted !== -1)
            character = plainCharacters[shifted]
        if (/[A-Z0-9]/.test(character))
            return character
        return characterNames[character] ?? ""
    }

    // Qt updates event.modifiers only after a modifier's own press or release.
    function updateHeld(event, isPressed) {
        heldModifiers = modifiers
            .filter(m => m.keys.includes(event.key) ? isPressed : event.modifiers & m.flag)
            .map(m => m.name)
    }

    function finish(value) {
        isCapturing = false
        if (value !== keys)
            committed(value)
    }

    function handleKey(event) {
        if (modifiers.some(m => m.keys.includes(event.key))) {
            updateHeld(event, true)
            return
        }

        const held = modifiers.filter(m => event.modifiers & m.flag).map(m => m.name)
        if (held.length === 0 && event.key === Qt.Key_Escape) {
            finish(keys)
            return
        }
        if (held.length === 0 && (event.key === Qt.Key_Return || event.key === Qt.Key_Enter)) {
            finish("")
            return
        }

        // Without a modifier the shortcut would take the key away from typing everywhere.
        const name = keyName(event)
        const isFunctionKey = event.key >= Qt.Key_F1 && event.key <= Qt.Key_F24
        if (name.length > 0 && (isFunctionKey || held.some(m => m !== "SHIFT")))
            finish(held.concat(name).join(" + "))
    }

    implicitWidth: Math.max(160, row.implicitWidth + 28)
    implicitHeight: 44
    radius: 10
    color: "transparent"
    border.width: isCapturing ? 1.5 : 1
    border.color: isCapturing ? Theme.inkColor : Theme.lineColor

    onIsCapturingChanged: heldModifiers = []
    onActiveFocusChanged: if (!activeFocus) isCapturing = false

    Keys.onPressed: event => {
        if (!isCapturing)
            return
        event.accepted = true
        if (!event.isAutoRepeat)
            handleKey(event)
    }
    Keys.onReleased: event => {
        if (isCapturing && !event.isAutoRepeat)
            updateHeld(event, false)
    }

    Row {
        id: row
        anchors.centerIn: parent

        Repeater {
            model: field.labels

            Row {
                required property int index
                required property string modelData

                Text {
                    visible: parent.index > 0
                    leftPadding: 6
                    rightPadding: 6
                    text: "+"
                    color: Theme.separatorColor
                    font.family: Theme.sansFamily
                    font.pixelSize: 15
                }

                Text {
                    text: parent.modelData
                    textFormat: Text.PlainText
                    color: field.isCapturing || field.keys.length === 0 ? Theme.mutedColor : Theme.inkColor
                    font.family: Theme.sansFamily
                    font.pixelSize: 15
                }
            }
        }
    }

    MouseArea {
        anchors.fill: parent
        cursorShape: Qt.PointingHandCursor
        onClicked: {
            field.forceActiveFocus()
            field.isCapturing = !field.isCapturing
        }
    }
}
