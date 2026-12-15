# jtlab

A lightweight, highly configurable Wayland status bar for wlroots-based compositors. Built with Wayland client libraries, it provides a bottom bar packed with functionality from app launching to system monitoring.

## Preview

<p align="center">
  <img src="Previews/screenshot-1792874606.png" width="32%" />
  <img src="Previews/screenshot-1792874639.png" width="32%" />
  <img src="Previews/screenshot-1792874650.png" width="32%" />
</p>

<p align="center">
  <img src="Previews/screenshot-1792874669.png" width="32%" />
  <img src="Previews/screenshot-1792874686.png" width="32%" />
  <img src="Previews/screenshot-1792874701.png" width="32%" />
</p>

<p align="center">
  <img src="Previews/screenshot-1792874719.png" width="32%" />
  <img src="Previews/screenshot-1792874797.png" width="32%" />
</p>

## Features

### Bar Layout
- **Bottom-docked Wayland bar** using wlr-layer-shell protocol
- **Modular layout**: Left section (app launcher, pinned apps, taskbar), right section (tray, audio, network, clock, notifications, weather)
- **HiDPI aware** with automatic scaling support
- **Configurable height, fonts, colors and padding** via `config.h`

### App Launcher & Menu
- **App launcher popup** with fuzzy-searchable application list (reads `.desktop` files)
- **Pinned apps** displayed on the bar for quick access
- **Power menu** with configurable power actions (shutdown, reboot, logout, etc.)
- **User profile photo** with custom avatar support
- **Quick search** - type in the menu to filter apps instantly
- **Context menu** for taskbar/app entries

### Window Management
- **Taskbar** showing running Wayland windows via `wlr-foreign-toplevel-management`
- **Window grouping** - click grouped apps to see all windows in that group
- **Active window highlighting**
- **Workspace indicator** with workspace popup and switching support via `ext-workspace-v1`
- **Workspace quick actions**: native screenshot (drag out a region, or click for the whole output), screen recording, lock, calculator, terminal shortcuts, etc. Screenshots are captured with `wlr-screencopy` and saved to `~/Screenshots` without external tools.

### System Controls & Info
- **Audio control** via PipeWire with device selection, volume slider and mute toggle
- **System tray** (StatusNotifierItem) support for apps like NetworkManager, Discord, etc.
- **Network status** display
- **Clock with calendar popup** - interactive calendar showing current month with day navigation
- **Notification center** with scrollable notification list, clear all, and per-notification actions
- **Radio toggles** in the notification panel's quick-actions card: Wi-Fi and Bluetooth buttons (accent-lit while the radio is on, driven by the same NetworkManager/BlueZ D-Bus properties `jtnetworks` uses, and kept current as the radios change elsewhere). Left-click toggles the radio; right-click opens `jtnetworks` on that radio's tab. The airplane button beside them is a placeholder with no backend wired up yet
- **Weather** - current conditions and 5-day forecast using Open-Meteo API (no API key required). Location auto-resolves via geocoding with cached results.
- **System stats** in the menu/system panel: CPU usage, RAM usage, GPU usage
- **Mini music player** showing album art, track info, and playback controls (via PipeWire metadata)

### Desktop Customization
- **Wallpaper management** - rendered natively as a background layer surface per output. Browse and select wallpapers from a configurable directory in the workspace popup.
- **Wallpaper-derived accent** - toggles, the volume and night-light sliders, the Wi-Fi/Bluetooth radio buttons, the CPU/RAM/GPU meters, the workspace indicator, and the active audio/microphone device markers take their color from the current wallpaper. `jtspeedtest` and `jtnetworks` are launched with the same accent, and running companion windows update it live when the wallpaper changes. `jtwpi` also follows the accent live for icon selection.
- **Night light** (blue light filter) with adjustable color temperature (6500K down to 2500K), applied natively to every output via the `wlr-gamma-control` protocol
- **Customizable icons** with icon theme support (Adwaita by default)

### Utilities
- **External control** via `jtlabctl` unix socket - toggle menu, start the screenshot selector, quit bar
- **Live companion accents** via `jtspeedtestctl`, `jtnetworksctl`, `jtupdatectl`, `jtpolkitctl`, and `jtwpictl` - change colors on the fly or quit any companion window; JTLab uses the same sockets when the wallpaper accent changes
- **Configurable terminal** for launched commands
- **Minimal resource usage** with compile-time optimizations

## Required Dependencies

### Core Wayland Libraries
- [wayland-client](https://wayland.freedesktop.org/)
- [wayland-cursor](https://wayland.freedesktop.org/)
- [wayland-protocols](https://gitlab.freedesktop.org/wayland/wayland-protocols)
- [wlroots protocols](https://gitlab.freedesktop.org/wlroots/wlroots) - includes wlr-layer-shell, wlr-foreign-toplevel-management and wlr-gamma-control (protocol XML files provided in `protocols/`)

### Graphics & UI
- [Cairo](https://www.cairographics.org/) - 2D rendering
- [Pango](https://pango.gnome.org/) with [Pangocairo](https://docs.gtk.org/PangoCairo/) - text rendering
- [librsvg](https://wiki.gnome.org/Projects/LibRsvg) - SVG rendering
- [GDK-Pixbuf](https://docs.gtk.org/gdk-pixbuf/) - image loading

### System Integration
- [GLib](https://docs.gtk.org/glib/) & [GIO](https://docs.gtk.org/gio/) - main loop, desktop file parsing, etc.
- [PipeWire](https://pipewire.org/) (libpipewire-0.3) - audio control and media metadata
- [libsoup 3.0](https://libsoup.gnome.org/) - HTTP requests for weather API
- [xkbcommon](https://xkbcommon.org/) - keyboard handling

### Build Tools
- [gcc](https://gcc.gnu.org/) (or compatible C11 compiler)
- [pkg-config](https://www.freedesktop.org/wiki/Software/pkg-config/)
- [wayland-scanner](https://wayland.freedesktop.org/building.html)

### Runtime Dependencies (Optional but Recommended)
- [foot](https://codeberg.org/dnkl/foot) or any terminal - default is `footclient` (configurable in `config.h`)
- A wlroots-based Wayland compositor (sway, hyprland, dwl, wayfire, river, niri, etc.)

## Building

Clone the repository:
```bash
git clone https://github.com/yourusername/jtlab.git
cd jtlab
```

Build:
```bash
make
```

This will generate:
- `jtlab` - the status bar daemon
- `jtlabctl` - control utility

For debug build with sanitizers:
```bash
make debug
```

Clean build artifacts:
```bash
make clean
```

## Installation

System-wide (default `/usr/local/bin`):
```bash
sudo make install
```

Or install to custom prefix:
```bash
make install PREFIX=/usr
```

Uninstall:
```bash
sudo make uninstall
```

## Configuration

All configuration is done at compile time via `config.h`. Edit it to match your preferences before building.

Key configuration options include:
- **Appearance**: `BAR_HEIGHT`, `FONT_FAMILY`, `FONT_SIZE`, colors, corner radius, padding
- **Accent**: derived automatically from the current wallpaper and shared by every accent surface; `ACCENT_HEX` is the fallback used when no wallpaper color is available
- **Wallpaper**: `WALLPAPER_DIR` (default: `~/Wallpapers/`) - PNG is decoded natively, other formats (JPEG, WebP, ...) via GdkPixbuf. The live wallpaper accent is passed to `SPEEDTEST_CMD` and `NETWORKS_CMD` as a quoted `#RRGGBB` argument.
- **Weather**: `WEATHER_ENABLED`, `WEATHER_CITY`, refresh intervals
- **Terminal**: `TERMINAL_CMD` (default: `footclient`)
- **Night light**: Temperature range controlled via `BLUE_TEMP_OFF`/`BLUE_TEMP_MIN`, applied natively through the `wlr-gamma-control` protocol
- **Profile photo**: `PROFILE_PHOTO` path to custom avatar image

After modifying `config.h`, rebuild:
```bash
make clean && make
```

## Usage

Start the bar:
```bash
jtlab
```

Add it to your compositor's autostart (e.g., sway config: `exec jtlab`, Hyprland: `exec-once = jtlab`).

Control the bar using `jtlabctl`:
```bash
jtlabctl menu  # Toggle app launcher menu
jtlabctl quit  # Exit jtlab
```

### Tips
- Bind `jtlabctl menu` to a key in your compositor (e.g., Super+D) for quick app launching
- If you have another wallpaper tool running, stop/disable it as jtlab renders wallpapers itself
- For night light to work, the compositor must expose `wlr-gamma-control`; all wlroots-based compositors (sway, Hyprland, dwl, river, niri, ...) do

## Memory Usage

jtlab's resident memory is dominated by the wallpaper, and a large footprint here is expected rather than a leak. The wallpaper is decoded to raw, uncompressed pixels for painting, then the decoded source image is released -- it is *not* kept resident between rare reconfigures.

- **Per-output wallpaper buffers.** Each output's background layer surface owns an shm buffer sized to that output in device pixels, 4 bytes per pixel (ARGB32), living in `/dev/shm`. That is roughly 8 MB at 1080p and 33 MB at 4K (or at 2x scale on a 1080p output), per monitor. These buffers hold the painted wallpaper and are the main steady-state cost.
- **Transient decode.** When setting a wallpaper, jtlab decodes the source image, cover-fits it into each output buffer, derives the accent, and frees the decoded image. A rare output reconfigure reloads it from disk. The compressed size of the source file is irrelevant during decode; only source resolution matters for that temporary peak.
- **Browser thumbnails.** One small 130x80 thumbnail per wallpaper entry, preloaded in the background at startup and kept resident for the session, so opening the picker never scans or decodes on the spot (a rescan on open only decodes files that are new or changed since). At the 512-entry cap that is roughly 21 MB; thumbnails for removed files are freed on the rescan that notices them.
- **Window preview thumbnails.** One downscaled copy in the preview-card area (168x84 at output scale) per window, captured in the background when a window appears or its group is hovered and kept resident, so the grouped/all-windows preview panels draw thumbnails on their first animated frame. The full-size capture buffer used to make each copy is released immediately; at the 128-window cap that is roughly 7 MB at 1x scale (29 MB at 2x), and far less with a handful of windows.

Album-art images are released when replaced; browser thumbnails stay resident until their file is removed/changed or the bar exits. Steady-state wallpaper memory scales with output device resolution and monitor count, not with the source file size.

## Known Issues

- **Does not play well with blur** effects on some compositors - blur may interfere with the bar's rendering

## Contributing

Contributions are welcome! Feel free to open issues or submit pull requests.

## License

See the source files for license information (if not specified, check the repository for LICENSE file).

## Acknowledgements

- wlroots community for Wayland protocols and compositor ecosystem
- The Wayland, Cairo, Pango, PipeWire and other open source projects that make this possible