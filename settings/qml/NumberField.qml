import QtQuick

FieldInput {
    id: field

    property int value
    property int from: 0
    property int to: 9999
    property string suffix
    signal committed(int value)

    text: value
    validator: IntValidator {
        bottom: field.from
        top: field.to
    }

    onEditingFinished: {
        if (acceptableInput && Number(text) !== value)
            committed(Number(text))
        text = Qt.binding(() => value)
    }

    Text {
        anchors.right: parent.right
        anchors.rightMargin: 14
        anchors.verticalCenter: parent.verticalCenter
        text: field.suffix
        color: Theme.mutedColor
        font: field.font
    }
}
