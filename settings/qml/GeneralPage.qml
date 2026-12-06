import QtQuick
import TideSettings

SettingsPage {
    title: "General"

    SettingsSection {
        title: "This window"

        SettingRow {
            title: "Light and dark"
            description: "Paper by day, lamplight by night."

            Segmented {
                model: [
                    {label: "Light", value: "light"},
                    {label: "Dark", value: "dark"},
                    {label: "System", value: "system"}
                ]
                current: Theme.mode
                onPicked: value => Theme.setMode(value)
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
        title: "Performance"

        SettingRow {
            title: "Frame rate"
            description: "0 follows your display's refresh rate. A lower cap saves a little power."

            NumberField {
                value: ConfigStore.fps
                to: 1000
                suffix: "fps"
                onCommitted: value => ConfigStore.fps = value
            }
        }
    }
}
