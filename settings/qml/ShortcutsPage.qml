import QtQuick
import QtQuick.Layouts
import TideSettings

SettingsPage {
    title: "Shortcuts"

    SettingsSection {
        visible: ConfigStore.overview_support
        title: "Workspaces"

        SettingRow {
            title: "Workspace overview"
            description: "Currently only supports Hyprland, Sway and KDE Plasma."

            RowLayout {
                spacing: 16

                Text {
                    visible: ConfigStore.overview_shortcut !== ConfigStore.overview_shortcut_default
                    text: "Reset"
                    color: Theme.mutedColor
                    font.family: Theme.sansFamily
                    font.pixelSize: Theme.fontSizeSmall

                    MouseArea {
                        anchors.fill: parent
                        anchors.margins: -8
                        cursorShape: Qt.PointingHandCursor
                        onClicked: ConfigStore.overview_shortcut = ConfigStore.overview_shortcut_default
                    }
                }

                ShortcutInput {
                    keys: ConfigStore.overview_shortcut
                    onCommitted: keys => ConfigStore.overview_shortcut = keys
                }
            }
        }
    }
}
