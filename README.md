<h1 align="center">
  <img src="https://github.com/user-attachments/assets/5cdacef9-4db4-4399-a615-ab67257696db" width="36" height="36" align="absmiddle" alt="" />
  Tide Island
</h1>

<p align="center">
  <b>A smooth, lightweight Dynamic Island for Wayland.</b><br>
</p>

<!--
  gif in the future
-->

## What is Tide Island?

Tide Island is a Dynamic Island for Linux desktops running Wayland: a small, living bar that shows what's
playing and expands into richer controls when you hover or click.

This repository is the **rewrite** of the original [Tide Island](https://github.com/enhaoswen/Tide-island). The
first version was built on Quickshell; this one talks to the GPU directly, so it stays light even if you leave it
running all day.

> [!WARNING]
> Tide Island is still early in development. Things may break, change, or move around between commits.
> If something goes wrong, please open an issue. It really helps.

## Why a rewrite?

We wanted three things: **better performance, less memory, and more room to grow.**

The original version depended on Quickshell, which brings the QML component system, a JavaScript runtime, and the
full Qt stack along with it. That's a lot of machinery for one small island at the top of the screen.

The rewrite drops all of that. It renders directly through **Vulkan or OpenGL ES** (via
[sokol](https://github.com/floooh/sokol)), so it starts fast, stays small, and leaves your system's resources to the
things you actually care about.

If you keep an eye on every megabyte in htop, this version is for you.

## Getting started

### Requirements

- A **Wayland** session (any Wayland compositor or window manager)
- **CMake** and a C++ compiler
- A GPU with Vulkan or OpenGL ES support
- Qt 6.5+ with Qml (only for settings application)

### Build and run

#### For Arch:

```bash
yay -S tide-island-new
systemctl --user enable --now tide-island-new.service
```

#### Others:

```bash
git clone https://github.com/enhaoswen/Tide-Island-New.git
cd Tide-Island-New
cmake --preset release-gcc -DCMAKE_INSTALL_PREFIX=/usr
cmake --build --preset release-gcc
sudo cmake --install build/release-gcc
systemctl --user daemon-reload
systemctl --user enable --now tide-island-new.service
```

<details>
<summary>Building for development (debug, Clang)</summary>

```bash
git clone https://github.com/enhaoswen/Tide-Island-New.git
cd Tide-Island-New
cmake --preset debug-clang
cmake --build --preset debug-clang
systemctl --user stop tide-island-new   # don't run two islands at once
./build/debug-clang/tide-island-new
```

Icons are loaded from `/usr/share/tide-island-new`, so install Tide Island once (from the AUR or with
`cmake --install`) before running it from the build directory.

</details>

Coming from the original Quickshell version? Stop it first.

```bash
systemctl --user disable --now tide-island.service
```

#### Settings:

Open **Tide Island Settings** from your app launcher, or run `tide-island-new-settings`.

## Features

### Spotify: like songs from the island

When a Spotify track is playing, the expanded player shows a heart. Click it to add the song to (or remove it
from) your Liked Songs, without switching windows.

This works through a small [Spicetify](https://spicetify.app/docs/getting-started) extension that talks to the
Spotify desktop client. It's completely optional; the rest of Tide Island works fine without it.

```bash
tide-island-new-spotify-setup           # install the extension (Spotify may restart)
tide-island-new-spotify-setup --remove  # uninstall it
```

### Graphics backend

Tide Island supports two backends, **Vulkan** and **OpenGL ES**, and picks one automatically based on your GPU:

| GPU                        | Default backend |
|----------------------------|-----------------|
| AMD                        | Vulkan          |
| NVIDIA                     | OpenGL ES       |
| Intel                      | Vulkan          |
| Hybrid graphics            | Not tested yet  |
| Unknown / VM / no DRM card | OpenGL ES       |

If the automatic choice doesn't suit your setup, you can override it.

For a single run:

```bash
TIDE_GFX_BACKEND=vulkan tide-island-new
TIDE_GFX_BACKEND=gles   tide-island-new
TIDE_GFX_BACKEND=auto   tide-island-new
```

Or for every run in your shell session:

```bash
export TIDE_GFX_BACKEND=vulkan   # or: gles, auto
```

The systemd service doesn't see your shell's variables. To set the backend for it, run
`systemctl --user edit tide-island-new`, add the lines below, then `systemctl --user restart tide-island-new`:

```ini
[Service]
Environment = TIDE_GFX_BACKEND=vulkan
```

> On hybrid graphics? We'd love to hear which backend works best for you.
> A short note in an issue is enough.

### Workspaces on your compositor

The custom page can show your workspaces and how many windows each one holds.

| Compositor                           | Talks to it through           | Window counts     | Status                                              |
|--------------------------------------|-------------------------------|-------------------|-----------------------------------------------------|
| Hyprland                             | Hyprland IPC                  | yes               | ok                                                  |
| niri                                 | niri IPC                      | yes               | ok                                                  |
| Sway                                 | i3 IPC                        | yes               | AI-written, but ok                                  |
| KDE Plasma 6                         | D-Bus and a small KWin script | yes               | AI-written, Tested on a real device by @ElhamSadiqi |
| COSMIC, labwc, Jay, Mango and others | `ext-workspace-v1`            | no, shown as dots | AI-written, tested on niri                          |
| GNOME, river 0.5, Wayfire            | none available                | —                 | not supported                                       |

The workspace overview (`ALT + Tab`, on KDE `SUPER + O`) works on Hyprland, Sway and KDE Plasma 6. Live window
images on Sway need Sway 1.12 or SwayFX 0.6.1; older versions show plain boxes. If your Sway config or KDE already
uses the same keys, yours win; pick others in the settings. On KDE the overview shows your virtual desktops, up to
ten, and has only been tested in a virtual KWin 6.8 session. Before Plasma 6.8, window images need the `.desktop`
file that `cmake --install` puts in place.

> [!NOTE]
> **To users of Sway, KDE, COSMIC, labwc and other compositors:** everything above except Hyprland
> was written with AI assistance and has **not been reviewed** by me yet. It was only tested in a limited way,
> as the table says. I merged it now so that support for your compositor doesn't fall behind while I work on the
> rest of the island, and I will review it line by line in the coming releases.
>
> Until then, please treat it as experimental. On KDE, Tide Island loads a small script into KWin to list
> and count windows. If the workspace bar looks wrong or anything misbehaves,
> please let me know, it helps a lot.

### Live RAM monitor

Tide Island ships with a small tool for watching its own memory usage in real time. See the
[RAM monitor documentation](tools/README.md) for usage, controls, and how to read the results.

## FAQ

<details>
<summary><b>How much memory does it actually use?</b></summary>

Around 30Mb, might not be exactly the same, so we include a tool so you can see for yourself:
the [live RAM monitor](tools/README.md).
</details>

<details>
<summary><b>
Why does the toolbar flicker when closing media controls on Hyprland?
</b></summary>

This can be fixed by disabling Hyprland's layer animations for Tide-Island while keeping its internal animations working
normally.

```
hl.layer_rule({
    name    = "tide-island-noanim",
    match   = { namespace = "^tide-island$" },
    no_anim = true,
})
```

</details>

<details>
<summary><b>Something isn't working. What should I include in a bug report?</b></summary>

Whatever you can share helps, but these are the most useful:

- Your GPU and graphic backend that you are using
- Your compositor or window manager
- What you expected, and what happened instead
- Terminal output (run the debug version in terminal)

</details>

## Contributing

Tide Island is a small project, and every contribution is noticed: a bug report, a design idea, a typo fix,
or a pull request.

A few things that make collaboration easier:

- **One topic per issue or PR.**
- **Talk before you build.**

**About AI-assisted code:** AI tools are welcome for small coding tasks. Please don't use them to build large
parts of the project or to make major design decisions. Any AI-generated code must be reviewed, understood, and
tested by you before it's submitted.

## Community

- Discord: https://discord.gg/Rcj3uPtKwD
- Email: enhaoswen@gmail.com

## Acknowledgements

Tide Island stands on the work of these projects and people. Thank you to everyone who helped.

- [ElhamSadiqi](https://github.com/ElhamSadiqi): for finding bugs, sharing thoughtful suggestions, and contributing PRs
- [sokol](https://github.com/floooh/sokol): lightweight cross-platform graphics
- [Wayland](https://wayland.freedesktop.org/): the display protocol that makes this possible
- [Glaze](https://github.com/stephenberry/glaze): fast JSON serialization and deserialization
- [stb](https://github.com/nothings/stb): small, dependable image loading and decoding
- [nanosvg](https://github.com/memononen/nanosvg): compact SVG parsing and rasterizing

---

<p align="center">
  <sub>Made for Wayland users who like quiet, practical desktops.</sub>
</p>
