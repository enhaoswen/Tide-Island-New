import QtQuick
import QtQuick.Controls

ApplicationWindow {
    id: root
    width: 1000
    height: 600
    minimumWidth: 860
    minimumHeight: 600
    visible: true
    title: "Settings"
    color: Theme.bgColor
    font.family: Theme.fontFamily
    font.pixelSize: Theme.fontSizeNormal

    property int pageNum: 1

    Rectangle {
        id: mainSplitLine
        height: parent.height - 60
        width: 2
        color: Theme.sdColor
        x: 180
        y: 30

        DragHandler {
            target: parent
            xAxis.enabled: true
            yAxis.enabled: false
            xAxis.minimum: 50
            xAxis.maximum: 250
        }

        MouseArea {
            anchors.fill: parent
            cursorShape: Qt.SizeHorCursor
        }
    }

    Item {
        id: outlineRoot
        anchors.left: parent.left
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        width: mainSplitLine.x

        Column {
            anchors.centerIn: parent
            anchors.verticalCenterOffset: -70
            spacing: 30
            Repeater {
                model: [
                    {title: "Appearance", captical: "A", num: 1}
                ]

                delegate: Text {
                    id: titleText
                    anchors.horizontalCenter: parent.horizontalCenter
                    color: modelData.num === root.pageNum ? Theme.txtColor : Theme.sdColor
                    text: titleMetrics.width > outlineRoot.width ? modelData.captical : modelData.title
                    font.family: Theme.fontFamily
                    font.pixelSize: 25

                    TextMetrics {
                        id: titleMetrics
                        font: titleText.font
                        text: modelData.title
                    }

                    Behavior on color {
                        ColorAnimation {
                            duration: 180
                        }
                    }

                    MouseArea {
                        anchors.fill: parent

                        onClicked: {
                            root.pageNum = modelData.num
                        }
                    }
                }
            }
        }
    }
}
