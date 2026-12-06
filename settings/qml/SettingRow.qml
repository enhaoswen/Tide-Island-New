import QtQuick
import QtQuick.Layouts

Item {
    id: row

    property string title
    property string description
    default property alias control: slot.data

    width: parent ? parent.width : 0
    implicitHeight: layout.implicitHeight + 40

    Rectangle {
        width: parent.width
        height: 1
        color: Theme.lineColor
    }

    RowLayout {
        id: layout
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.verticalCenter: parent.verticalCenter
        spacing: 32

        Column {
            Layout.fillWidth: true
            spacing: 4

            Text {
                width: parent.width
                text: row.title
                color: Theme.inkColor
                font.family: Theme.sansFamily
                font.pixelSize: Theme.fontSizeNormal
                wrapMode: Text.WordWrap
            }

            Text {
                width: parent.width
                text: row.description
                visible: text.length > 0
                color: Theme.mutedColor
                font.family: Theme.sansFamily
                font.pixelSize: Theme.fontSizeSmall
                lineHeight: 1.1
                wrapMode: Text.WordWrap
            }
        }

        Item {
            id: slot
            Layout.alignment: Qt.AlignVCenter
            implicitWidth: childrenRect.width
            implicitHeight: childrenRect.height
        }
    }
}
