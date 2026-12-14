import QtQuick
import TideSettings

// Drag items from the shelf into the island to add them, along the island to reorder,
// and back onto the shelf to remove them. Every drop saves ConfigStore.custom_items.
Item {
    id: editor

    // itemId matches Config::CustomItem.
    readonly property var allDefinitions: [
        {itemId: 0, name: "CPU", icon: "custom-icons/cpu.png", sample: "50%"},
        {itemId: 1, name: "Memory", icon: "custom-icons/ram.png", sample: "50%"},
        {itemId: 2, name: "Battery", icon: "charging-icons/static/battery.png", sample: "50%"},
        {
            itemId: 3,
            name: "Workspaces",
            icon: "",
            sample: "",
            // Sample window counts of workspaces 1..5, and the active workspace, for the preview.
            bars: [2, 1, 3, 0, 1],
            active: 3
        },
        {itemId: 4, name: "Window", icon: "custom-icons/window.png", sample: "Ghostty"}
    ]
    readonly property int workspacesId: 3
    readonly property int windowId: 4
    // What the island can show on this compositor; without any workspace support the item is not offered.
    readonly property bool hasWorkspaces: ConfigStore.workspace_support !== 0
    readonly property bool hasWindowCounts: ConfigStore.workspace_support === 2
    readonly property bool hasFocusedWindow: ConfigStore.focused_window_support
    readonly property var definitions: allDefinitions.filter(d => (d.itemId !== workspacesId || hasWorkspaces)
        && (d.itemId !== windowId || hasFocusedWindow))

    // Same gap as the island leaves between items.
    readonly property real gap: ConfigStore.custom_gap
    // Mirrors `selected` as a plain array so bindings that read it update.
    property var ids: []
    // Configured items this compositor cannot show; kept on save so the config still works elsewhere.
    property var hiddenIds: []

    property bool dragActive: false
    property int dragItemId: -1
    property bool dragFromIsland: false
    property int dragIndex: -1
    property real dragX: 0
    property real dragY: 0
    property real grabX: 0
    property real grabY: 0
    property bool overIsland: false
    property int dropIndex: -1

    width: parent ? parent.width : 0
    // Same 20px gap above the next row's divider as SettingRow leaves around its content.
    implicitHeight: column.y + column.implicitHeight + 20

    ListModel {
        id: selected
    }

    Component.onCompleted: load()

    function definition(itemId) {
        for (let i = 0; i < definitions.length; i++) {
            if (definitions[i].itemId === itemId)
                return definitions[i]
        }
        return null
    }

    function isSelected(itemId) {
        return ids.indexOf(itemId) !== -1
    }

    function sync() {
        const next = []
        for (let i = 0; i < selected.count; i++)
            next.push(selected.get(i).itemId)
        ids = next
    }

    function load() {
        selected.clear()
        const items = ConfigStore.custom_items
        hiddenIds = items.filter(id => !definition(id) && allDefinitions.some(d => d.itemId === id))
        for (let i = 0; i < items.length; i++) {
            if (definition(items[i]) && !isSelected(items[i])) {
                selected.append({itemId: items[i]})
                sync()
            }
        }
    }

    function save() {
        sync()
        ConfigStore.custom_items = ids.concat(hiddenIds)
    }

    function contains(target, x, y) {
        const p = editor.mapToItem(target, x, y)
        return p.x >= 0 && p.x <= target.width && p.y >= 0 && p.y <= target.height
    }

    // Index the dragged item would take, judged against the centers of the other chips.
    function indexAt(x) {
        const local = editor.mapToItem(chipRow, x, 0).x
        let index = 0
        for (let i = 0; i < chips.count; i++) {
            if (dragFromIsland && i === dragIndex)
                continue
            const slot = chips.itemAt(i)
            if (local < slot.x + slot.width / 2)
                return index
            index++
        }
        return index
    }

    // x of the insertion marker inside the island; slots carry half a gap on each side.
    function markerX(index) {
        let seen = 0
        for (let i = 0; i < chips.count; i++) {
            if (dragFromIsland && i === dragIndex)
                continue
            if (seen === index)
                return chipRow.x + chips.itemAt(i).x
            seen++
        }
        return seen === 0 ? island.width / 2 : chipRow.x + chipRow.width
    }

    function begin(chip, mouseX, mouseY) {
        dragItemId = chip.itemId
        dragFromIsland = chip.inIsland
        dragIndex = chip.index
        grabX = mouseX
        grabY = mouseY
        dragActive = true
        move(chip, mouseX, mouseY)
    }

    function move(chip, mouseX, mouseY) {
        const p = chip.mapToItem(editor, mouseX, mouseY)
        dragX = p.x - grabX
        dragY = p.y - grabY
        overIsland = contains(island, p.x, p.y)
        dropIndex = overIsland ? indexAt(p.x) : -1
    }

    function finish(chip, mouseX, mouseY) {
        const p = chip.mapToItem(editor, mouseX, mouseY)
        if (contains(island, p.x, p.y)) {
            const to = indexAt(p.x)
            if (dragFromIsland) {
                if (to !== dragIndex) {
                    selected.move(dragIndex, to, 1)
                    save()
                }
            } else if (!isSelected(dragItemId)) {
                selected.insert(to, {itemId: dragItemId})
                save()
            }
        } else if (dragFromIsland && contains(shelf, p.x, p.y)) {
            selected.remove(dragIndex, 1)
            save()
        }
        cancel()
    }

    function cancel() {
        dragActive = false
        dragItemId = -1
        dragFromIsland = false
        dragIndex = -1
        overIsland = false
        dropIndex = -1
    }

    // Same divider as SettingRow, under the section title.
    Rectangle {
        width: parent.width
        height: 1
        color: Theme.lineColor
    }

    Column {
        id: column
        y: 12
        width: parent.width
        spacing: 20

        Item {
            width: parent.width
            height: 96

            Rectangle {
                id: island

                readonly property real wanted: chipRow.width + 48 - editor.gap

                anchors.centerIn: parent
                width: Math.min(parent.width, Math.max(200, wanted))
                height: 48
                radius: height / 2
                color: "#000000"
                border.width: editor.overIsland ? 1.5 : 0
                border.color: Theme.mutedColor

                Behavior on width {
                    NumberAnimation {
                        duration: 220
                        easing.type: Easing.OutCubic
                    }
                }

                Text {
                    anchors.centerIn: parent
                    visible: selected.count === 0 && !editor.overIsland
                    text: "Drop items here"
                    color: "#80ffffff"
                    font.family: Theme.sansFamily
                    font.pixelSize: Theme.fontSizeSmall
                }

                Row {
                    id: chipRow
                    anchors.centerIn: parent

                    Repeater {
                        id: chips
                        model: selected

                        Item {
                            // Collapses while its chip is being dragged, so the others close the gap.
                            width: editor.dragActive && editor.dragFromIsland && editor.dragIndex === index
                                ? 0 : chip.width + editor.gap
                            height: chip.height
                            clip: true

                            Behavior on width {
                                NumberAnimation {
                                    duration: 180
                                    easing.type: Easing.OutCubic
                                }
                            }

                            Chip {
                                id: chip
                                x: editor.gap / 2
                                itemId: model.itemId
                                index: model.index
                                inIsland: true
                            }
                        }
                    }
                }

                Rectangle {
                    visible: editor.overIsland && editor.dropIndex >= 0
                    x: editor.markerX(editor.dropIndex) - width / 2
                    anchors.verticalCenter: parent.verticalCenter
                    width: 2
                    height: 22
                    radius: 1
                    color: "#ffffff"
                }
            }
        }

        Item {
            id: shelf
            width: parent.width
            height: shelfFlow.implicitHeight

            Flow {
                id: shelfFlow
                width: parent.width
                spacing: 10

                Repeater {
                    model: editor.definitions

                    Chip {
                        itemId: modelData.itemId
                        inIsland: false
                        showName: true
                        isUsed: editor.isSelected(modelData.itemId)
                    }
                }
            }
        }
    }

    Chip {
        visible: editor.dragActive
        itemId: editor.dragItemId
        inIsland: editor.dragFromIsland
        showName: !editor.dragFromIsland
        isInteractive: false
        x: editor.dragX
        y: editor.dragY
        z: 100
        opacity: 0.92
    }

    component Chip: Rectangle {
        id: chip

        property int itemId: -1
        property int index: -1
        property bool inIsland
        property bool showName: false
        property bool isUsed: false
        property bool isInteractive: true
        readonly property var def: editor.definition(itemId)
        readonly property bool hasBars: chip.def !== null && chip.def.bars !== undefined
        readonly property bool showBars: hasBars && !showName
        // The sample workspaces the island would show under the current limit, centered on the active one.
        readonly property var shownBars: {
            if (!hasBars)
                return []
            const all = def.bars
            const count = Math.min(all.length, ConfigStore.custom_workspaces)
            const first = Math.max(0, Math.min(def.active - 1 - Math.floor(count / 2), all.length - count))
            const out = []
            for (let i = first; i < first + count; i++)
                out.push({workspaceId: i + 1, windows: all[i]})
            return out
        }
        readonly property bool isHeld: editor.dragActive && editor.dragItemId === itemId
            && editor.dragFromIsland === inIsland && isInteractive

        width: content.width + (inIsland ? 0 : 24)
        height: inIsland ? 32 : 38
        radius: inIsland ? 0 : height / 2
        color: inIsland ? "transparent" : "#000000"
        opacity: isHeld ? 0 : (isUsed ? 0.35 : 1)

        // Same font as the value text, so the workspace columns can stand on its baseline.
        FontMetrics {
            id: valueMetrics
            font.family: Theme.sansFamily
            font.pixelSize: 17
            font.bold: true
        }

        Row {
            id: content
            anchors.centerIn: parent
            spacing: 6

            Image {
                anchors.verticalCenter: parent.verticalCenter
                visible: chip.def && chip.def.icon.length > 0
                source: visible ? "file://" + ConfigStore.resource_dir + "/" + chip.def.icon : ""
                width: 22
                height: 22
                sourceSize.width: 64
                sourceSize.height: 64
                smooth: true
                mipmap: true
            }

            // Workspaces preview without window counts, drawn like the island: a dot per workspace, the
            // active one stretched into a pill.
            Row {
                anchors.verticalCenter: parent.verticalCenter
                visible: chip.showBars && !editor.hasWindowCounts
                spacing: 5

                Repeater {
                    model: chip.shownBars

                    Rectangle {
                        required property var modelData
                        readonly property bool isActive: modelData.workspaceId === chip.def.active

                        width: isActive ? 20 : 6
                        height: 6
                        radius: 3
                        color: isActive ? "#ffffff" : "#66ffffff"
                    }
                }
            }

            // Workspaces preview, drawn like the island: one column per workspace standing on the baseline of
            // the value text; white = active, dim = has windows, faint single square = empty.
            Item {
                anchors.verticalCenter: parent.verticalCenter
                visible: chip.showBars && editor.hasWindowCounts
                width: bars.width
                height: valueMetrics.height

                Row {
                    id: bars

                    y: valueMetrics.ascent - height
                    spacing: 7

                    Repeater {
                        model: chip.shownBars

                        // Height of a full column: 3 squares of 4px with 2px gaps.
                        Item {
                            id: bar

                            required property var modelData
                            readonly property color squareColor: modelData.workspaceId === chip.def.active
                                ? "#ffffff" : (modelData.windows > 0 ? "#8cffffff" : "#26ffffff")

                            width: 5
                            height: 16

                            Column {
                                anchors.bottom: parent.bottom
                                spacing: 2

                                Repeater {
                                    model: Math.max(1, Math.min(bar.modelData.windows, 3))

                                    Rectangle {
                                        width: 5
                                        height: 4
                                        radius: 2
                                        color: bar.squareColor
                                    }
                                }
                            }
                        }
                    }
                }
            }

            Text {
                anchors.verticalCenter: parent.verticalCenter
                visible: !chip.showBars
                text: chip.def ? (chip.showName ? chip.def.name : chip.def.sample) : ""
                color: "#ffffff"
                font.family: Theme.sansFamily
                font.pixelSize: chip.showName ? Theme.fontSizeSmall : 17
                font.bold: !chip.showName
            }
        }

        MouseArea {
            property real pressX: 0
            property real pressY: 0
            property bool isDragging: false

            anchors.fill: parent
            enabled: chip.isInteractive && (chip.inIsland || !chip.isUsed)
            preventStealing: true
            cursorShape: pressed ? Qt.ClosedHandCursor : Qt.OpenHandCursor

            onPressed: mouse => {
                pressX = mouse.x
                pressY = mouse.y
                isDragging = false
            }
            onPositionChanged: mouse => {
                if (!pressed)
                    return
                if (!isDragging && Math.hypot(mouse.x - pressX, mouse.y - pressY) >= 4) {
                    isDragging = true
                    editor.begin(chip, pressX, pressY)
                }
                if (isDragging)
                    editor.move(chip, mouse.x, mouse.y)
            }
            onReleased: mouse => {
                if (isDragging)
                    editor.finish(chip, mouse.x, mouse.y)
                isDragging = false
            }
            onCanceled: {
                isDragging = false
                editor.cancel()
            }
        }
    }
}
