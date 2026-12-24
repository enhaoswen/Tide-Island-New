import QtQuick

// Path field: at rest the slashes are set apart from the names; while editing it is plain text.
FieldInput {
    id: field

    color: activeFocus ? Theme.inkColor : "transparent"

    Item {
        anchors.fill: parent
        anchors.leftMargin: field.leftPadding
        anchors.rightMargin: field.rightPadding
        visible: !field.activeFocus
        clip: true

        Row {
            // A path too long for the field shows its end, where the file name is.
            x: Math.min(0, parent.width - width)
            anchors.verticalCenter: parent.verticalCenter

            Repeater {
                model: field.text.split("/")

                Row {
                    required property int index
                    required property string modelData

                    Text {
                        visible: parent.index > 0
                        leftPadding: 5
                        rightPadding: 5
                        text: "/"
                        color: Theme.separatorColor
                        font.family: field.font.family
                        font.pixelSize: field.font.pixelSize
                        font.bold: true
                    }

                    Text {
                        text: parent.modelData
                        textFormat: Text.PlainText
                        color: Theme.inkColor
                        font.family: field.font.family
                        font.pixelSize: field.font.pixelSize
                    }
                }
            }
        }
    }
}
