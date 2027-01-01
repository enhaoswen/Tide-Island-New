import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import TideSettings

ApplicationWindow {
    id: root
    width: 1000
    height: 600
    minimumWidth: 860
    minimumHeight: 600
    visible: true
    title: "Settings"
    color: Theme.bgColor
    font.family: Theme.sansFamily
    font.pixelSize: Theme.fontSizeNormal

    property int pageNum: 1
    readonly property int todoPageNum: 4
    readonly property bool hasTodo: TodoStore.has_any

    onHasTodoChanged: {
        if (!hasTodo && pageNum === todoPageNum)
            pageNum = 1
    }

    // The user may be back from doing one of the steps.
    onActiveChanged: {
        if (active)
            TodoStore.refresh()
    }

    Behavior on color {
        ColorAnimation {
            duration: Theme.colorDuration
        }
    }

    Rectangle {
        id: mainSplitLine
        height: parent.height - 60
        width: 1
        color: Theme.lineColor
        x: 180
        y: 30

        DragHandler {
            target: parent
            xAxis.enabled: true
            yAxis.enabled: false
            xAxis.minimum: 50
            xAxis.maximum: 250
        }

        MouseArea {
            anchors.fill: parent
            anchors.margins: -4
            cursorShape: Qt.SizeHorCursor
        }
    }

    Item {
        id: outlineRoot
        anchors.left: parent.left
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        width: mainSplitLine.x

        Text {
            id: brandText
            anchors.horizontalCenter: parent.horizontalCenter
            y: 64
            text: brandMetrics.width > outlineRoot.width - 16 ? "TI" : "Tide Island"
            color: Theme.inkColor
            opacity: brandMouse.containsMouse ? 0.6 : 1
            font.family: Theme.serifFamily
            font.pixelSize: 22

            TextMetrics {
                id: brandMetrics
                font: brandText.font
                text: "Tide Island"
            }

            Behavior on opacity {
                NumberAnimation {
                    duration: 180
                }
            }

            MouseArea {
                id: brandMouse
                anchors.fill: parent
                hoverEnabled: true
                cursorShape: Qt.PointingHandCursor
                onClicked: Qt.openUrlExternally("https://github.com/enhaoswen/Tide-Island-New")
            }
        }

        Column {
            anchors.centerIn: parent
            // Half of one of the four entries, so that the other three stay in place.
            anchors.verticalCenterOffset: root.hasTodo ? -70 + (height + spacing) / 8 : -70
            spacing: 30
            Repeater {
                model: [
                    {title: "General", captical: "G", num: 1},
                    {title: "Island", captical: "I", num: 2},
                    {title: "Shortcuts", captical: "S", num: 3},
                    {title: "Todo", captical: "T", num: root.todoPageNum}
                ]

                delegate: Text {
                    id: titleText
                    visible: modelData.num !== root.todoPageNum || root.hasTodo
                    anchors.horizontalCenter: parent.horizontalCenter
                    color: modelData.num === root.pageNum ? Theme.inkColor : Theme.mutedColor
                    opacity: modelData.num === root.pageNum ? 1 : 0.6
                    text: titleMetrics.width > outlineRoot.width ? modelData.captical : modelData.title
                    font.family: Theme.serifFamily
                    font.pixelSize: 25

                    TextMetrics {
                        id: titleMetrics
                        font: titleText.font
                        text: modelData.title
                    }

                    Behavior on color {
                        ColorAnimation {
                            duration: 180
                        }
                    }

                    Behavior on opacity {
                        NumberAnimation {
                            duration: 180
                        }
                    }

                    MouseArea {
                        anchors.fill: parent
                        cursorShape: Qt.PointingHandCursor

                        onClicked: {
                            root.pageNum = modelData.num
                        }
                    }
                }
            }
        }
    }

    StackLayout {
        anchors.left: mainSplitLine.right
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        currentIndex: root.pageNum - 1

        GeneralPage {}
        IslandPage {}
        ShortcutsPage {}
        TodoPage {}
    }
}
