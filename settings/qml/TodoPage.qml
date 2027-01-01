import QtQuick
import TideSettings

SettingsPage {
    title: "Todo"

    SettingsSection {
        visible: TodoStore.niri_launcher
        title: "niri"

        TodoRow {
            title: "Open the launcher with a key"
            description: "niri only takes shortcuts from its own config. Add this line inside binds { } in config.kdl, with any key you like."
            snippet: 'Alt+Slash { spawn "tide-island-new" "--launcher"; }'
        }
    }

    SettingsSection {
        visible: TodoStore.spotify_favorites
        title: "Spotify"

        TodoRow {
            title: "Like songs from the island"
            description: "Adds a heart to the expanded player. Needs Spicetify; run this in a terminal. Spotify may restart."
            snippet: "tide-island-new-spotify-setup"
        }
    }
}
