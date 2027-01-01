import QtQuick

// A step the user does outside this window, with the text to paste there.
Column {
    id: todo

    property string title
    property string description
    property string snippet

    width: parent ? parent.width : 0
    bottomPadding: 20

    SettingRow {
        title: todo.title
        description: todo.description

        Text {
            text: copiedTimer.running ? "Copied" : "Copy"
            color: copyMouse.containsMouse ? Theme.inkColor : Theme.mutedColor
            font.family: Theme.sansFamily
            font.pixelSize: Theme.fontSizeSmall

            Timer {
                id: copiedTimer
                interval: 1500
            }

            MouseArea {
                id: copyMouse
                anchors.fill: parent
                anchors.margins: -8
                hoverEnabled: true
                cursorShape: Qt.PointingHandCursor
                onClicked: {
                    snippetText.selectAll()
                    snippetText.copy()
                    snippetText.deselect()
                    copiedTimer.restart()
                }
            }
        }
    }

    TextEdit {
        id: snippetText
        width: parent.width
        text: todo.snippet
        textFormat: TextEdit.PlainText
        readOnly: true
        selectByMouse: true
        wrapMode: TextEdit.WrapAnywhere
        color: Theme.inkColor
        selectionColor: Theme.lineColor
        selectedTextColor: Theme.inkColor
        font.family: "monospace"
        font.pixelSize: Theme.fontSizeSmall
    }
}
