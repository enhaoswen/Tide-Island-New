import QtQuick

Rectangle {
    id: group

    property var model: []
    property var current
    property int itemWidth: 64
    signal picked(var value)

    implicitWidth: buttons.implicitWidth + 8
    implicitHeight: 48
    radius: 12
    color: "transparent"
    border.width: 1
    border.color: Theme.lineColor

    Row {
        id: buttons
        anchors.centerIn: parent

        Repeater {
            model: group.model

            delegate: Rectangle {
                id: pill

                readonly property bool isOn: modelData.value === group.current

                width: Math.max(group.itemWidth, label.implicitWidth + 28)
                height: 40
                radius: 9
                color: isOn ? Theme.inkColor : "transparent"

                Behavior on color {
                    ColorAnimation {
                        duration: 180
                    }
                }

                Text {
                    id: label
                    anchors.centerIn: parent
                    text: modelData.label
                    color: pill.isOn ? Theme.bgColor : Theme.mutedColor
                    font.family: Theme.sansFamily
                    font.pixelSize: Theme.fontSizeSmall
                }

                MouseArea {
                    anchors.fill: parent
                    cursorShape: Qt.PointingHandCursor
                    onClicked: group.picked(modelData.value)
                }
            }
        }
    }
}
