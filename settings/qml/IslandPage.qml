import QtQuick
import QtQuick.Layouts
import TideSettings

SettingsPage {
    title: "Island"

    SettingsSection {
        title: "Shape"

        SettingRow {
            title: "Width"
            description: "The resting width, before anything expands it."

            NumberField {
                value: ConfigStore.island_width
                from: 1
                to: 4000
                suffix: "px"
                onCommitted: value => ConfigStore.island_width = value
            }
        }

        SettingRow {
            title: "Height"
            description: "The resting height."

            NumberField {
                value: ConfigStore.island_height
                from: 1
                to: 2000
                suffix: "px"
                onCommitted: value => ConfigStore.island_height = value
            }
        }

        SettingRow {
            title: "Corner radius"
            description: "Half the height makes a full pill."

            NumberField {
                value: Math.round(ConfigStore.radius)
                to: 500
                suffix: "px"
                onCommitted: value => ConfigStore.radius = value
            }
        }
    }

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
                    color: ConfigStore.color
                    border.width: 1
                    border.color: Theme.lineColor
                }

                FieldInput {
                    text: ConfigStore.color
                    validator: RegularExpressionValidator {
                        regularExpression: /#([0-9a-fA-F]{6}|[0-9a-fA-F]{8})/
                    }
                    onEditingFinished: {
                        if (acceptableInput)
                            ConfigStore.color = text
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
        title: "Position"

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
            title: "Reserved space"
            description: "Space kept free at the top so windows don't slide underneath."

            NumberField {
                value: ConfigStore.zone
                from: -1
                to: 1000
                suffix: "px"
                onCommitted: value => ConfigStore.zone = value
            }
        }
    }
}
