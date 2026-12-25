import QtQuick
import QtQuick.Controls.Basic

Flickable {
    id: page

    property string title
    default property alias sections: body.data

    contentWidth: width
    contentHeight: column.implicitHeight + 128
    clip: true
    boundsBehavior: Flickable.StopAtBounds

    ScrollBar.vertical: ScrollBar {
        policy: ScrollBar.AsNeeded
    }

    Column {
        id: column
        x: 64
        y: 64
        width: page.width - 128
        spacing: 52

        Text {
            text: page.title
            color: Theme.inkColor
            font.family: Theme.serifFamily
            font.pixelSize: Theme.fontSizeTitle
        }

        Column {
            id: body
            width: parent.width
            spacing: 52
        }
    }
}
