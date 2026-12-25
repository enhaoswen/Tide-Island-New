import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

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
            anchors.verticalCenterOffset: -70
            spacing: 30
            Repeater {
                model: [
                    {title: "General", captical: "G", num: 1},
                    {title: "Island", captical: "I", num: 2},
                    {title: "Shortcuts", captical: "S", num: 3}
                ]

                delegate: Text {
                    id: titleText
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
    }
}
