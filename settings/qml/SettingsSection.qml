import QtQuick

Column {
    id: section

    property string title
    default property alias rows: rowColumn.data

    width: parent ? parent.width : 0
    spacing: 8

    Text {
        text: section.title
        color: Theme.inkColor
        font.family: Theme.serifFamily
        font.pixelSize: Theme.fontSizeSection
    }

    Column {
        id: rowColumn
        width: parent.width
    }
}
