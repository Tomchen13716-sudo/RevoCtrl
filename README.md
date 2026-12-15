# RevoCtrl

**English** | [简体中文](README.zh-CN.md) | [繁體中文](README.zh-TW.md)

A lightweight, native Linux laptop performance, cooling, RGB, and hardware monitoring control panel built in **Rust + C++20 (Wayland/X11 + Cairo)**.

> **Upstream Attribution & Lineage (GPL-3.0-only)**  
> RevoCtrl is derived from and substantially re-engineered based on **[RevoPanel](https://github.com/leychan/revo-panel)** by **[leychan](https://github.com/leychan)** (licensed under `GPL-3.0-only`), and its **UI design references [OpenRevo](https://github.com/faintonce/open-revo)** by **[faintonce](https://github.com/faintonce)**.  
> In accordance with `GPL-3.0-only` and open-source community conventions, this project retains the `GPL-3.0-only` license and explicitly notes its modifications: replacing the WebKitGTK/Tauri frontend with a native dual-process architecture (headless Rust D-Bus tray daemon + on-demand C++20 Wayland/X11 Cairo UI), and adding AMD PBO/Curve Optimizer & SMU tuning, NVIDIA RTX power/clock controls, built-in fan curve & EC calibration, a Tasks/Hardware Monitor view, presets, and multi-desktop support. See [License & Credits](#license--credits) for full upstream acknowledgments.

> **AI-Assisted Development & Human Verification Notice**  
> This software was heavily developed with AI assistance and welcomes human verification, code review, and community auditing. Because RevoCtrl interacts directly with low-level hardware interfaces (`sysfs`, AMD SMU, laptop EC, and GPU controls), please review critical code paths and validate behavior carefully on your own hardware before prolonged daily use.

---

## Interface Previews

### Full Workspace View (`Ctrl+M`)
![RevoCtrl Full Workspace View](docs/screenshots/full.png)

### Tasks & Hardware Monitor View (`revo-ctrl --monitor`)
![RevoCtrl Tasks & Performance Monitor View](docs/screenshots/tasks.png)

### Compact View (`revo-ctrl --compact`)
<p align="center">
  <img src="docs/screenshots/compact.png" alt="RevoCtrl Compact View" width="420" />
</p>

---

## Hardware Compatibility, Verified Device & Untested Notice

### First Verified Device
- **Model**: **MECHREVO Canglong 16 Ultra** (`CANGLONG Series`)
- **CPU**: AMD Ryzen 9 9955HX3D (16 Cores / 32 Threads, Granite Ridge Zen 5)
- **GPU**: NVIDIA GeForce RTX 5090 Laptop GPU
- **Verified Environment**: Ubuntu 24.04 / 26.04 LTS (`x86_64`), KDE Plasma, `tuxedo_io` (`0.3.9`), `ryzen_smu` (`0.1.7`), NVIDIA proprietary driver

### Cross-Brand & Non-AMD Platform Compatibility

#### 1. Non-MECHREVO Chassis (Other Brands / OEMs)
- **RGB Lighting (Incompatible)**: `src/lighting.rs` hardcodes matching for ITE 8291/8233 USB HID devices (`048d:600b` / `048d:7001`) and specific `report_descriptor` structures. Only MECHREVO / Tongfang / Uniwill chassis equipped with the same ITE controller are supported; other chassis will not be recognized.
- **Fan Control (Partially Compatible)**: `src/fan.rs` automatically falls back in the following priority order:
  1. `/dev/tuxedo_io` (Uniwill / MECHREVO-specific, see `src/tuxedo.rs`);
  2. **Standard kernel `hwmon` PWM nodes (`/sys/class/hwmon`)**: works generically as long as the target laptop's kernel driver exposes standard `hwmon` PWM interfaces;
  3. **`ec_sys` debugfs (`/sys/kernel/debug/ec/ec0/io`, see `src/fan_ec.rs`)**: requires manually providing an EC register profile for the target model in `/etc/revo-ctrl/fan-ec`.

#### 2. Non-AMD CPUs (e.g. Intel Platforms)
- **General Tuning (Compatible)**: CPU frequency / governor / EPP / Boost, standard kernel `powercap` RAPL power limits (`/sys/class/powercap`), and NVIDIA GPU tuning in `src/tuning.rs` all rely on generic Linux interfaces and work normally on Intel CPUs.
- **AMD-Exclusive Tuning (Incompatible)**: Advanced SMU / power tuning in `src/tuning.rs` (as well as AMD PBO / Curve Optimizer in `src/pbo.rs`) depends on the `ryzen_smu` kernel driver (`/sys/kernel/ryzen_smu_drv`) or `ryzenadj` / `ryzenadj-ng`, and will be detected as unavailable on non-AMD platforms.

### Untested Environments & Versions Notice
- Packaging and installers for **Fedora / RHEL / Rocky (`dnf`)**, **Arch / Manjaro (`pacman`)**, **openSUSE (`zypper`)**, and older **`glibc < 2.39` distributions** (such as Ubuntu 22.04, Debian 12, Rocky 9) are provided based on standard package conventions, **but have not yet been verified on bare metal**.
- **Stock GNOME, XFCE, Cinnamon, X11-only sessions, Intel-based laptops, and other OEM / non-Uniwill EC models** have not been comprehensively tested; some controls may appear read-only or unavailable depending on kernel interfaces exposed by your hardware.
- Community testing reports, bug fixes, and hardware compatibility PRs are very welcome.

---

## Quick Install on Mainstream Linux (`x86_64`)

Ready-to-use release packages are available in [`releases/`](releases/) (verify integrity with `cd releases && sha256sum -c SHA256SUMS.txt`):

### Option 1: Debian / Ubuntu / Linux Mint / Pop!_OS (`.deb`, `glibc >= 2.39`)

Double-click `revo-ctrl_<version>_amd64.deb` in your software center, or run:

```bash
sudo apt install ./releases/revo-ctrl_*_amd64.deb
```

> Use `sudo apt install ./file.deb` (not bare `dpkg -i`) so required runtime libraries are installed automatically. Uninstall anytime with `sudo apt remove revo-ctrl`.

### Option 2: Universal Linux One-Click Installer (`.run`)

Supports **Ubuntu/Debian (`apt`)**, **Fedora/RHEL/Rocky (`dnf`)**, **Arch/Manjaro (`pacman`)**, and **openSUSE (`zypper`)**, with automatic fallback to source build on older distros (`glibc < 2.39`):

```bash
chmod +x releases/revo-ctrl-*-linux-x86_64.run
./releases/revo-ctrl-*-linux-x86_64.run
```

- Non-interactive defaults: `./releases/revo-ctrl-*-linux-x86_64.run --yes`
- Extract without installing: `./releases/revo-ctrl-*-linux-x86_64.run --extract-only ./revo-ctrl-src`

### Option 3: Universal Linux Setup Archive (`.tar.gz`)

```bash
tar -xzf releases/revo-ctrl-*-linux-x86_64-setup.tar.gz
cd revo-ctrl-*-linux-x86_64-setup
./setup.sh
```

- Non-interactive defaults: `./setup.sh --yes`
- Without passwordless rules: `./setup.sh --no-auth`
- Uninstall completely: `sudo /usr/local/libexec/revo-ctrl/uninstall.sh`

### Requirements & Limitations
- **Architecture & prebuilt ABI**: `x86_64` Linux only (ARM64 is not supported). Prebuilt binaries require `glibc >= 2.39` and `libstdc++ >= 13`.
- **Network required during install**: The release packages are not offline bundles. Installing missing runtime dependencies requires internet access; older `glibc < 2.39` distros that fall back to source builds additionally require dev packages, `sh.rustup.rs` (if Rust `< 1.82`), and `crates.io` (crates are not vendored).
- **Desktop tray visibility**: KDE Plasma, XFCE, and Cinnamon show the tray icon natively; stock GNOME requires an AppIndicator extension (the main window still launches normally from the app menu or `revo-ctrl`).

---

## Avoiding Repeated Password Prompts (Passwordless Polkit & udev)

Hardware controls (CPU/GPU tuning, AMD PBO/SMU, built-in fan daemon, process priority) require root privileges via `pkexec`. To avoid entering your password on every change:

1. **Standard system install (`.deb` or default `./setup.sh`)**: Passwordless Polkit rules and udev rules are installed automatically for active local desktop users in the `sudo`, `admin`, or `wheel` group.
2. **If you installed with `--no-auth`, or upgraded from an older version**:
   ```bash
   sudo sh packaging/polkit/install.sh
   ```
3. **If you use a user-local install (`./packaging/install-local.sh` under `~/.local/opt/revo-ctrl`)**:
   ```bash
   sudo sh packaging/polkit/install.sh --local
   ```
4. **Verify permissions & reload services**:
   ```bash
   # Ensure your user belongs to sudo, admin, or wheel
   id -nG

   # Reload Polkit and udev rules
   sudo systemctl restart polkit
   sudo udevadm control --reload-rules
   sudo udevadm trigger --subsystem-match=tuxedo_io --subsystem-match=hidraw
   ```
   If you were just added to `sudo`/`admin`/`wheel`, log out and log back in for group membership to take effect.

> **Security Note**: The Polkit rule (`packaging/polkit/99-revo-ctrl.rules`) strictly whitelists only the installed `revo-ctrl-hw` binary path and fixed hardware subcommands (`--tuning-apply`, `--controls-session`, `--lighting-session`, `--turbo-session`, `--pbo-read`, `--pbo-apply`, `--fan-daemon`, `--renice`). Running development builds from `target/debug/` intentionally still prompts for authentication.

---

## Feature Dependencies & Installation Guide

RevoCtrl launches safely even if optional hardware drivers are missing; unavailable modules simply degrade gracefully to read-only or hidden states.

| Feature Module | Required Driver / Service | How to Install / Enable |
| :--- | :--- | :--- |
| **Built-in Fans (Uniwill / MECHREVO)** | `tuxedo-drivers` kernel module (`/dev/tuxedo_io`) or standard `hwmon` PWM | **Ubuntu/Debian**: install `tuxedo-drivers` via TUXEDO's official APT repo or DKMS from [tuxedocomputers/tuxedo-drivers](https://gitlab.com/tuxedocomputers/development/packages/tuxedo-drivers)<br>**Arch**: `yay -S tuxedo-drivers-dkms`<br>**Load**: `sudo modprobe tuxedo_io`<br>*(If Secure Boot is enabled, sign DKMS modules via MOK.)* |
| **AMD PBO, Curve Optimizer & RSMU Limits** | `ryzen_smu` kernel module (`/sys/kernel/ryzen_smu_drv/`) | Build & install via DKMS from [ryzen_smu](https://github.com/leogx9r/ryzen_smu) *(for Zen 5 / Granite Ridge such as 9955HX3D, use a Zen 5–enabled build such as `v0.1.7+` / community Zen 5 fork)*:<br>`sudo modprobe ryzen_smu`<br>`echo ryzen_smu \| sudo tee /etc/modules-load.d/ryzen_smu.conf` |
| **AMD STAPM / Fast / Slow Fallback** | `ryzenadj` *(optional fallback when `ryzen_smu` is absent)* | **Ubuntu/Debian**: build from [FlyGoat/RyzenAdj](https://github.com/FlyGoat/RyzenAdj)<br>**Arch**: `yay -S ryzenadj-git` |
| **NVIDIA RTX GPU Power & Clocks** | NVIDIA proprietary driver + `nvidia-smi` | **Ubuntu**: `sudo ubuntu-drivers install`<br>**Fedora**: `sudo dnf install akmod-nvidia`<br>**Arch**: `sudo pacman -S nvidia-dkms nvidia-utils` |
| **External Liquid Cooler (BLE)** | `bluez` Bluetooth stack | **Ubuntu/Debian**: `sudo apt install bluez`<br>**Fedora**: `sudo dnf install bluez`<br>**Arch**: `sudo pacman -S bluez`<br>**Enable**: `sudo systemctl enable --now bluetooth` |
| **Power Profiles** | `power-profiles-daemon` | **Ubuntu/Debian**: `sudo apt install power-profiles-daemon`<br>**Enable**: `sudo systemctl enable --now power-profiles-daemon` |
| **RGB Keyboard / Lightbar / Logo** | ITE USB HID (`048d:600b`, `048d:7001`) + udev rule | Bundled automatically in `.deb` and `./setup.sh` (`/etc/udev/rules.d/99-revo-ctrl.rules` or `/usr/lib/udev/rules.d/99-revo-ctrl.rules`). |
| **Display & Touchpad** | Desktop compositor tools | KDE Plasma (`kscreen-doctor` / KWin), GNOME (`Mutter.DisplayConfig` / GSettings), or X11 (`xrandr`, `xinput`). |
| **GNOME System Tray** | AppIndicator extension *(GNOME only)* | **Ubuntu**: `sudo apt install gnome-shell-extension-appindicator` (enabled by default on Ubuntu Desktop; enable in Extensions on stock GNOME). |

---

## Complete Feature & Component Guide

### 1. Header Bar, Live Overview KPIs & Presets
![Overview KPIs and Presets Bar](docs/screenshots/card-overview.png)
- **Header Bar**: Shows live CPU temp & clock badge, one-click view switcher (**Compact / Full / Tasks**), minimize, **Dark/Light** theme toggle, **EN / 中文** language switch, and close-to-tray button.
- **Live KPI Cards**: 60-second Cairo sparklines for **CPU Temp**, **CPU Load & RAM**, **RTX GPU** (with on-demand polling toggle & manual refresh so sleeping dGPUs stay asleep), and **Cooling / Battery / USB-C PD** status.
- **Presets Bar**: Save your current CPU, GPU, fan, and lighting configuration under a custom name (`+ Save`), apply any saved preset in one click, or delete presets with `×`.

### 2. Compact Mode (`revo-ctrl --compact`)
<p align="center">
  <img src="docs/screenshots/compact.png" alt="Compact Mode" width="400" />
</p>

A ~490px macOS-inspired single-column quick panel ideal for everyday switching: circular KPI rings (CPU, GPU, Memory, Battery), one-click presets, Power Profile, CPU Boost, Battery Turbo limit, Max Freq, PBO Quick CO, Display Brightness/Refresh Rate, Fan mode/duty, Cooler quick controls, and RGB lighting.

### 3. Power & CPU Tuning
<p align="center">
  <img src="docs/screenshots/card-power-cpu.png" alt="Power and CPU Tuning" width="540" />
</p>

- Switch system **Power Profiles** (`Saver`, `Balanced`, `Perf`).
- Toggle **CPU Boost** and **Limit Turbo on Battery** (automatically disables turbo when unplugged and restores it on AC).
- Adjust **Min / Max CPU Frequency**, **Governor** (`performance`, `powersave`, etc.), and **Energy Performance Preference (EPP)**.
- Expand **CPU Scope, `amd_pstate` & SMU Limits** for per-policy / all-core scope, `amd_pstate` mode, and fast/slow/STAPM/Tctl thermal limits.

### 4. AMD PBO & Curve Optimizer (CO)
<p align="center">
  <img src="docs/screenshots/card-pbo.png" alt="AMD PBO and Curve Optimizer" width="540" />
</p>

- Interfaces directly with `/sys/kernel/ryzen_smu_drv/rsmu_cmd` with **readback verification** (`verified` compares real SMU register readback rather than trusting driver exit codes alone).
- Supports **All-Core CO** quick buttons (`0`, `-10`, `-15`, `-20`, `-25`, `-30`, plus custom stepper), **Set Multiple**, and **Per-Core CO** grouped by **CCD0 (`C0–C7`)** and **CCD1 (`C8–C15`)**.
- Supports **FMax Override (MHz)**, **PBO Scalar**, and **RSMU Power Limits (PPT / TDC / EDC)** with `Read`, `Reset 0`, `Discard`, and `Apply PBO`.
- Automatically enforces platform-specific safe CO bounds (e.g. `-30..+30` on Zen 3/3+, `-50..+30` on Zen 4/5).

### 5. Built-in Fans & EC Calibration
<p align="center">
  <img src="docs/screenshots/card-fans.png" alt="Built-in Fans and EC Calibration" width="540" />
</p>

- On TUXEDO laptops, **Software Auto** follows the built-in Balanced curve for the selected fan. After the first takeover, switching between Software Auto, **Curve** and **Manual** keeps the driver’s fan table active. Returning from **BIOS Auto** may require several seconds to rebuild it.
- Independent **CPU Fan** and **GPU Fan** curve editing with selectable **Temp Source** (`CPU` or `GPU`), interactive draggable control points, live temperature crosshair, and one-click presets (**Quiet**, **Balanced**, **Performance**).
- When udev permissions allow, RevoCtrl uses `/dev/tuxedo_io` directly. TUXEDO switches both fans into custom control together. When you first select Manual or Curve, the other fan starts on the **Balanced** curve for its own temperature source. You can then adjust it independently. GPU curves use the discrete GPU temperature reported by the EC. If a required sensor disappears or a write fails, RevoCtrl tries to return both fans to firmware control.
- **BIOS Auto** applies to both fans. While the UI shows *Restoring...*, the handoff is still pending. The daemon attempts to restore control on normal exit. After a crash, recovery runs when the next fan session opens and reads the saved recovery record.
- Expand **EC Calibration (Advanced)** for advanced EC register inspection/configuration (requires root-owned `/etc/revo-ctrl/fan-ec`).

### 6. External Liquid Cooler (Bluetooth LE)
<p align="center">
  <img src="docs/screenshots/card-cooler.png" alt="External Liquid Cooler" width="540" />
</p>

- Automatic BLE discovery (`Scan` / `Connect`) and **Auto-Reconnect** for compatible liquid coolers (such as the LCT22002 / MECHREVO Oasis series).
- Control **Pump Voltage** (`7V`, `8V`, `11V`, `12V`, `Off`), **Pump PWM**, **Radiator Fan** (`Manual` or `Curve` driven by CPU/GPU temperature), and **Tank / Radiator RGB**, with coolant flow safety gating.

### 7. NVIDIA RTX GPU
<p align="center">
  <img src="docs/screenshots/card-gpu.png" alt="NVIDIA RTX GPU Controls" width="540" />
</p>

- Adjust dynamic **Power Limit (W)** (with continuous power governor support), toggle **Persist** (`nvidia-smi` persistence mode), and configure **Clock Lock**, **Core Clock Range**, and **Memory Clock Lock**.

### 8. Display & Input
<p align="center">
  <img src="docs/screenshots/card-display.png" alt="Display and Input Controls" width="540" />
</p>

- Multi-monitor selector, smooth **Brightness** slider, instant **Refresh Rate** switching (e.g. `60 Hz` / `240 Hz` / `300 Hz`), and **Touchpad** toggle across KDE Plasma, GNOME, Cinnamon/MATE, and X11.

### 9. RGB Lighting
<p align="center">
  <img src="docs/screenshots/card-lighting.png" alt="RGB Lighting Controls" width="540" />
</p>

- Direct ITE 8291/8233 USB HID (`048d:600b` & `048d:7001`) control for compatible MECHREVO / Tongfang / Uniwill chassis (**Keyboard**, **Lid Logo**, and **Front Light Bar**).
- Supports **Brightness**, **10+ lighting effects** (`Solid`, `Breathing`, `Wave`, `Reactive`, `Rainbow`, `Ripple`, `Marquee`, `Rain`, `Aurora`, `Fireworks`, `Off`), preset color swatches, plus **Speed & Direction**.

### 10. Kernel Sensors (`hwmon`)
![Kernel Sensors Grid](docs/screenshots/card-sensors.png)
- Searchable real-time grid of all Linux `hwmon` sensors (`acpitz`, `k10temp` `Tctl`/`Tccd1`/`Tccd2`, `amdgpu`, `nvme`, DDR5 `spd5118`, Wi-Fi PHY, etc.).

### 11. Appearance, Behavior & Tray
![Appearance and Behavior Settings](docs/screenshots/card-appearance.png)
- Choose **Theme** (`Dark`, `Light`, `System`), **Accent Color**, **Language** (`System`, `English`, `简体中文`), **Refresh Interval** (`1s–10s`), **Default View**, and **Close to Tray** (closing the UI exits the GUI process completely for **0 MB GUI RAM** while the tray daemon stays alive at ~5 MB RSS).

### 12. Tasks & Hardware Monitor (`revo-ctrl --monitor`)
![Tasks and Hardware Monitor](docs/screenshots/tasks.png)
Four built-in monitoring tabs:
- **Apps**: Grouped view of opened desktop applications with memory/CPU usage, `End App`, `Force Kill`, and right-click scheduling priority adjustment (`--renice` from `-10` to `+19`).
- **Processes**: Full searchable process tree with CPU/memory/thread metrics, process signaling, and priority control.
- **Performance**: Live CPU, Memory (Cache/Buf/Swap), GPU (VRAM/SM clock/power), per-thread **Logical Cores** bar grid, **Network**, and **Disks & Storage** throughput charts.
- **Hardware**: Detailed System/BIOS, CPU topology & caches, per-CCD (`CCD0`/`CCD1`) live frequencies, `ryzen_smu_drv` version & kernel PBO readback, GPU, memory, and storage details.

---

## Detailed Usage Guide & Safety Precautions

> **Important** CPU, GPU, SMU and PBO drafts take effect when you click **Apply** or **Apply PBO**. Built-in fan mode, manual duty and active fan curve edits apply automatically.

### Recommended Daily Workflow
1. **Launch & Navigate**: Open **RevoCtrl** from your app menu/dock or run `revo-ctrl`. Press **`Ctrl+M`** to switch views and **`F5`** to refresh live hardware telemetry.
2. **Check saved tuning settings.** The daemon tries to restore settings from `tuning-last.json` at startup. Reopening the window only refreshes tuning status. Review new edits in the **Pending Diff Bar** and click **Apply** or **Discard**.
3. **Save Everyday Profiles**: Create practical presets (for example: *Quiet / Office*, *Balanced*, *Gaming / External Cooler*) so you can switch cleanly without re-tuning sliders.
4. **Close to Tray**: Closing the window exits `revo-ctrl-ui` while `revo-ctrl-daemon` continues running your fan curves, cooler curves, battery turbo policy, and system tray icon.

### Shortcuts & CLI
- `Ctrl+M` — Switch between **Compact** and **Full** views
- `F5` — Refresh CPU/GPU/sensor telemetry
- `Ctrl+Q` / Close — Close UI to tray (0 MB GUI RAM)
- `revo-ctrl` / `revo-ctrl --compact` / `revo-ctrl --full` / `revo-ctrl --monitor` / `revo-ctrl --daemon-only` / `revo-ctrl --hw --help`

### Important Safety Precautions
> **Warning — Hardware Tuning Risks**  
> RevoCtrl writes directly to Linux sysfs, NVIDIA NVML/`nvidia-smi`, AMD SMU mailboxes, and laptop EC/fan interfaces. Misconfiguration can cause system crashes, thermal throttling, or data corruption. Use at your own risk.

- **Do NOT run extreme parameters continuously**: Avoid keeping aggressive negative PBO Curve Optimizer offsets (e.g. `-30` to `-50`), pinned maximum GPU/CPU frequencies, maxed power limits, or artificially low fan speeds enabled 24/7. Long-term extreme tuning accelerates thermal wear and can introduce silent instability.
- **Tune PBO / Curve Optimizer incrementally**: Step down gradually (`-5` or `-10` at a time) and run dedicated stability tests (e.g. `CoreCycler`, `y-cruncher`, `mprime`) across both single-core boost and all-core loads. An unstable undervolt may appear fine at full load yet freeze or corrupt files at idle. Always back up important data first; click **`Reset 0`** (or reboot) to restore default CO values.
- **Ensure adequate cooling at all times**: Verify custom fan curves ramp reliably above `75–85°C`. When using an external liquid cooler under heavy load, never leave the pump `Off` or at an insufficient voltage, and verify coolant flow.
- **Avoid running conflicting control daemons**: Do not run multiple fan/hardware control tools (e.g. TUXEDO Control Center + RevoCtrl, or two RevoCtrl daemons) simultaneously—conflicting EC keepalive loops will cause rapid fan-speed oscillation (~0.5s).

---

## Build from Source

`./setup.sh` works directly inside a source checkout — it automatically installs build tools (`build-essential`, `cmake`, `pkg-config`, `libwayland-dev`, `wayland-protocols`, `libwayland-bin`, `libxkbcommon-dev`, `libcairo2-dev`, `libfreetype-dev`, `libharfbuzz-dev`, `libfontconfig1-dev`, `libx11-dev`, `libdbus-1-dev`, `librsvg2-dev`, `cargo`, `rustc`), compiles release binaries, and installs with authorization rules.

Build all distributable multi-distro release packages (`.deb`, `.run`, `.tar.gz`, `SHA256SUMS.txt`):

```bash
chmod +x setup.sh uninstall.sh packaging/revo-ctrl packaging/build-release-packs.sh packaging/polkit/install.sh
./packaging/build-release-packs.sh releases
```

User-local install (`~/.local/opt/revo-ctrl`) without modifying `/usr/local`:

```bash
./packaging/install-local.sh
sudo sh packaging/polkit/install.sh --local
```

---

## License & Credits

- Licensed under **[GPL-3.0-only](LICENSE)** (provided **"AS IS"**, without warranty of any kind).
- **Upstream Base Project**: Derived from **[RevoPanel](https://github.com/leychan/revo-panel)** by **[leychan](https://github.com/leychan)** (`GPL-3.0-only`).
- **UI Design & Hardware Protocol / Driver References**:
  - **[OpenRevo](https://github.com/faintonce/open-revo)** by **[faintonce](https://github.com/faintonce)** *(UI design & hardware protocol reference)*
  - **[iteglow](https://github.com/JeanElsner/iteglow)** by **JeanElsner**
  - **[TUXEDO Control Center](https://github.com/tuxedocomputers/tuxedo-control-center)** & **[tuxedo-drivers](https://gitlab.com/tuxedocomputers/development/packages/tuxedo-drivers)** by **TUXEDO Computers**
  - **[ryzen_smu](https://github.com/leogx9r/ryzen_smu)** by **Leonardo Gates (`leogx9r`)**
