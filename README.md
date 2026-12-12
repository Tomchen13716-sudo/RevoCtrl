# RevoCtrl

A lightweight, native Linux laptop control panel built in **Rust + C++20 (Wayland/X11 + Cairo)**, replacing WebKitGTK/Tauri (`revo-panel`) with a dual-process native architecture.

## Quick Install on Ubuntu & Linux (x86_64)

1. Download `revo-ctrl-<version>-ubuntu-x86_64-setup.tar.gz` from GitHub (or download the repository source).
2. Extract and run the guided setup script:

```bash
tar -xzf revo-ctrl-*-ubuntu-x86_64-setup.tar.gz
cd revo-ctrl-*-ubuntu-x86_64-setup
./setup.sh
```

`setup.sh` adapts automatically to the target machine:
- Installs any missing runtime dependencies (`apt`, `pacman`, or `dnf`), automatically switches to a source build if the host's `glibc` or shared libraries are older than the prebuilt Ubuntu 24.04+ binaries
- Installs `revo-ctrl` system-wide (`/usr/local/libexec/revo-ctrl` + `/usr/local/bin/revo-ctrl`) and desktop menu launcher
- Automatically configures **Polkit** (`/usr/share/polkit-1/actions/app.revo.ctrl.policy` + `/etc/polkit-1/rules.d/99-revo-ctrl.rules`, plus `.pkla` on polkit `< 0.106`) and **udev** (`/etc/udev/rules.d/99-revo-ctrl.rules`) for active local `sudo`/`admin`/`wheel` users
- Optional tray autostart on login

To pass defaults non-interactively: `./setup.sh --yes`  
To install without passwordless rules: `./setup.sh --no-auth`  
To uninstall completely: `sudo ./uninstall.sh`

## Key Improvements over `revo-panel`

1. **Dramatically Lower RAM Usage**
   - **`revo-ctrl-daemon`**: Headless Rust background service + pure D-Bus `StatusNotifierItem` (`com.canonical.dbusmenu`) tray icon — **no GTK/WebKit**. Runs fan curves, BlueZ cooler curves, turbo battery monitor, and RGB sessions while idle at single-digit MB RSS.
   - **`revo-ctrl-ui`**: On-demand native Wayland/X11 C++20 window rendered directly with Cairo + FreeType/HarfBuzz (zero GTK/WebKit/Chromium/Node/GL runtime). Closing the window exits the UI process (**0 MB GUI RAM** while tray + curves stay alive).
2. **macOS-Inspired Single-Page UI with Dual Switchable Views (`Ctrl+M`)**
   - **Compact Mode (~490×760)**: Quick bento live cards (CPU temp/load/clock, dGPU, RAM, Battery), one-click presets, Power Profile, CPU Boost & Max Freq + EPP, Display Brightness, Refresh Rate, Touchpad toggle, Fan Mode/Duty, Cooler Quick Controls, and Keyboard/Lightbar RGB — **all visible on one compact scrollable page**.
   - **Full Workspace Mode (~1220×840)**: Sticky top quick-jump section bar (`Overview`, `Tuning`, `Cooling`, `Lighting`, `System`) + sticky **Pending Diff Bar** (`Review & Apply Tuning (Root)` / `Discard`), 60s Cairo live sparklines (`CPU Temp`, `CPU Load %`, `GPU Util %`, `Power W`), searchable hwmon sensors, full Per-Policy/All CPU + AMD SMU + NVIDIA GPU controls, Fan & Liquid Cooler curve editors, Keyboard & Chassis Zone color controls, and System preferences.
3. **Bug Fixes & Interaction Upgrades**
   - **Multi-Desktop System Control**: Supports GNOME (`Mutter.DisplayConfig` + `logind` + `GSettings`), KDE Plasma (`kscreen-doctor` + `KWin`), Cinnamon / MATE `GSettings`, X11 fallbacks (`xrandr` / `xinput`), and both `org.freedesktop.UPower.PowerProfiles` and legacy `net.hadess.PowerProfiles`.
   - **Accurate CPU Load Telemetry**: Uses `/proc/stat` `cpu_times` deltas instead of plotting temperature as load.
   - **Hardware-Agnostic ITE RGB**: Detects `048d:600b` & `048d:7001` directly via USB/HID descriptors without restrictive board-name blocks.
   - **Unprivileged `/dev/tuxedo_io` Fan Fast-Path**: Uses user-writable `/dev/tuxedo_io` directly when permitted before falling back to `pkexec`.
   - **Live Hardware Diff vs Draft**: Tracks `*_live` vs `*_draft` separately and shows pending changes clearly instead of blindly overwriting live settings on startup.
   - **Standalone Config & Safe Auto-Import**: Uses `~/.config/revo-ctrl/` with automatic one-time import from `~/.config/revo-panel/` if present, with zero runtime dependency on `revo-panel`.

## Build from Source

`./setup.sh` works directly inside a source checkout too — it automatically installs build tools (`build-essential`, `cmake`, `pkg-config`, `libwayland-dev`, `wayland-protocols`, `libwayland-bin`, `libxkbcommon-dev`, `libcairo2-dev`, `libfreetype-dev`, `libharfbuzz-dev`, `libfontconfig1-dev`, `libx11-dev`, `libdbus-1-dev`, `cargo`, `rustc`), builds release binaries, and installs with automatic authorization.

To build the distributable Ubuntu Setup Pack tarball yourself:

```bash
chmod +x setup.sh uninstall.sh packaging/revo-ctrl packaging/build-ubuntu-pack.sh packaging/polkit/install.sh
./packaging/build-ubuntu-pack.sh
```

For a user-local install (`~/.local/opt/revo-ctrl`) without modifying `/usr/local`:

```bash
./packaging/install-local.sh
sudo sh packaging/polkit/install.sh --local
```

## Shortcuts & CLI

- `Ctrl+M` — Switch smoothly between **Compact** and **Full** views
- `F5` — Refresh CPU/GPU tuning state
- `Ctrl+Q` / Close — Close UI to tray (0 MB GUI RAM) or quit
- `revo-ctrl` / `revo-ctrl --compact` / `revo-ctrl --full` / `revo-ctrl --daemon-only` / `revo-ctrl --hw ...`

## License and Credits

Licensed under [GPL-3.0-only](LICENSE). Hardware protocol references include [RevoPanel](https://github.com/leychan/revo-panel), [OpenRevo](https://github.com/faintonce/open-revo), [iteglow](https://github.com/JeanElsner/iteglow), and [TUXEDO Control Center](https://github.com/tuxedocomputers/tuxedo-control-center).
