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

        SettingRow {
            title: "CPU"
            description: "Processor usage across all cores."

            ToggleSwitch {
                checked: ConfigStore.custom_cpu
                onToggled: checked => ConfigStore.custom_cpu = checked
            }
        }

        SettingRow {
            title: "Memory"
            description: "Memory in use, not counting what can be freed."

            ToggleSwitch {
                checked: ConfigStore.custom_ram
                onToggled: checked => ConfigStore.custom_ram = checked
            }
        }

        SettingRow {
            title: "Battery"
            description: "Charge level. Hidden on machines without a battery."

            ToggleSwitch {
                checked: ConfigStore.custom_battery
                onToggled: checked => ConfigStore.custom_battery = checked
            }
        }
    }
}
