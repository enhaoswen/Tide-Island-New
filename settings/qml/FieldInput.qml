import QtQuick
import QtQuick.Controls.Basic

TextField {
    implicitWidth: 160
    implicitHeight: 44
    leftPadding: 14
    rightPadding: 14
    color: Theme.inkColor
    selectionColor: Theme.inkColor
    selectedTextColor: Theme.bgColor
    placeholderTextColor: Theme.mutedColor
    font.family: Theme.sansFamily
    font.pixelSize: 15
    selectByMouse: true

    background: Rectangle {
        radius: 10
        color: "transparent"
        border.width: parent.activeFocus ? 1.5 : 1
        border.color: parent.activeFocus ? Theme.inkColor : Theme.lineColor
    }
}
