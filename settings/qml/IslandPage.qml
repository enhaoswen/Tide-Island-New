import QtQuick
import QtQuick.Layouts
import TideSettings

SettingsPage {
    title: "Island"

    SettingsSection {
        title: "Surface"

        SettingRow {
            title: "Color"
            description: "Hex as #RRGGBB or #RRGGBBAA. A little transparency lets the blur show through."

            RowLayout {
                spacing: 12

                Rectangle {
                    implicitWidth: 28
                    implicitHeight: 28
                    radius: 14
                    color: {
                        const hex = ConfigStore.color
                        return hex.length === 9
                            ? "#" + hex.slice(7, 9) + hex.slice(1, 7)
                            : hex
                    }
                    border.width: 1
                    border.color: Theme.lineColor
                }

                FieldInput {
                    text: ConfigStore.color
                    placeholderText: "#000000ff"
                    validator: RegularExpressionValidator {
                        regularExpression: /#?[0-9a-fA-F]{6}([0-9a-fA-F]{2})?/
                    }
                    onEditingFinished: {
                        if (acceptableInput)
                            ConfigStore.color = text.startsWith("#") ? text : "#" + text
                        text = Qt.binding(() => ConfigStore.color)
                    }
                }
            }
        }

        SettingRow {
            title: "Background blur"
            description: "Softens whatever sits behind the island, if your compositor supports it."

            ToggleSwitch {
                checked: ConfigStore.blur
                onToggled: checked => ConfigStore.blur = checked
            }
        }
    }

    SettingsSection {
        title: "Size and position"

        SettingRow {
            title: "Scale"
            description: "Size of the whole island, text and expanded pages included."

            NumberField {
                value: ConfigStore.scale_percent
                from: ConfigStore.scale_percent_min
                to: ConfigStore.scale_percent_max
                suffix: "%"
                onCommitted: value => ConfigStore.scale_percent = value
            }
        }

        SettingRow {
            title: "Distance from the top"
            description: "A small gap keeps it from touching the edge."

            NumberField {
                value: ConfigStore.anchor_top
                from: -1000
                to: 1000
                suffix: "px"
                onCommitted: value => ConfigStore.anchor_top = value
            }
        }

        SettingRow {
            title: "Auto-hide"
            description: "Keeps the island out of sight until the pointer reaches the top edge, where it would be. Volume, brightness and power changes don't bring it up."

            ToggleSwitch {
                checked: ConfigStore.auto_hide
                onToggled: checked => ConfigStore.auto_hide = checked
            }
        }

        SettingRow {
            visible: !ConfigStore.auto_hide
            title: "Reserved space"
            description: "Space kept free at the top so windows don't slide underneath. It grows and shrinks with the scale."

            NumberField {
                value: ConfigStore.zone
                from: -1
                to: 1000
                suffix: "px"
                onCommitted: value => ConfigStore.zone = value
            }
        }
    }

    SettingsSection {
        title: "Clock"

        SettingRow {
            title: "24-hour time"
            description: "Show 21:30 instead of 9:30."

            ToggleSwitch {
                checked: ConfigStore.twenty_four_h
                onToggled: checked => ConfigStore.twenty_four_h = checked
            }
        }
    }

    SettingsSection {
        title: "Custom page"

        CustomItemsEditor {}

        SettingRow {
            title: "Refresh interval"
            description: "How often every reading on the page updates. All of them refresh together."

            NumberField {
                value: ConfigStore.custom_interval
                from: ConfigStore.custom_interval_min
                to: ConfigStore.custom_interval_max
                suffix: "s"
                onCommitted: value => ConfigStore.custom_interval = value
            }
        }

        SettingRow {
            title: "Item spacing"
            description: "Space between the items on the page."

            NumberField {
                value: ConfigStore.custom_gap
                from: ConfigStore.custom_gap_min
                to: ConfigStore.custom_gap_max
                suffix: "px"
                onCommitted: value => ConfigStore.custom_gap = value
            }
        }

        SettingRow {
            visible: ConfigStore.workspace_support !== 0
            title: "Workspaces shown"
            description: "Most workspaces the page shows at once. With more, it shows the ones around the active workspace."

            NumberField {
                value: ConfigStore.custom_workspaces
                from: ConfigStore.custom_workspaces_min
                to: ConfigStore.custom_workspaces_max
                onCommitted: value => ConfigStore.custom_workspaces = value
            }
        }
    }

    SettingsSection {
        visible: ConfigStore.overview_support
        title: "Workspace overview"

        SettingRow {
            title: "Wallpaper"
            description: "Path of the image behind each workspace. Leave it empty for a plain background."

            PathInput {
                implicitWidth: 340
                text: ConfigStore.wallpaper_path
                placeholderText: "~/Pictures/wallpaper.jpg"
                onEditingFinished: {
                    ConfigStore.wallpaper_path = text
                    text = Qt.binding(() => ConfigStore.wallpaper_path)
                }
            }
        }
    }
}
