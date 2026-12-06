import QtQuick

Item {
    id: toggle

    property bool checked
    signal toggled(bool checked)

    implicitWidth: 52
    implicitHeight: 44

    Rectangle {
        id: track
        anchors.verticalCenter: parent.verticalCenter
        width: 48
        height: 28
        radius: 14
        color: toggle.checked ? Theme.inkColor : "transparent"
        border.width: 1.5
        border.color: Theme.inkColor

        Behavior on color {
            ColorAnimation {
                duration: 200
            }
        }

        Rectangle {
            width: 19
            height: 19
            radius: width / 2
            anchors.verticalCenter: parent.verticalCenter
            x: toggle.checked ? track.width - width - 4.5 : 4.5
            color: toggle.checked ? Theme.bgColor : Theme.inkColor

            Behavior on x {
                NumberAnimation {
                    duration: 200
                    easing.type: Easing.OutCubic
                }
            }
        }
    }

    MouseArea {
        anchors.fill: parent
        cursorShape: Qt.PointingHandCursor
        onClicked: toggle.toggled(!toggle.checked)
    }
}
