import QtQuick
import QtQuick.Controls.Basic

Flickable {
    id: page

    property string title
    property string footer: "Changes save on their own. Restart the island to see them."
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
        width: Math.min(page.width - 128, 640)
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

        Text {
            text: page.footer
            color: Theme.mutedColor
            font.family: Theme.serifFamily
            font.pixelSize: Theme.fontSizeSmall
        }
    }
}
