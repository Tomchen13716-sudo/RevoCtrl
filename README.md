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

### Cross-Hardware Compatibility (GPU / CPU / Board Brand)

#### 0. GPU Generations (NVIDIA RTX 30 / 40 / 50 series)
- **Adapted for RTX 30 (Ampere), 40 (Ada), and 50 (Blackwell)**: power limits, SM/memory clock locks, and monitoring all use NVIDIA's `nvidia-smi` / NVML interfaces, with no model whitelist per generation.
- **Field compatibility**: probes both `enforced.power.limit` and the older-driver `power.limit`; either one is enough to read the power profile and constraints. The monitor path accepts both key sets too.
- **Fallback when restricted**: if the driver/OEM refuses a direct power-limit write (common on laptops), the UI falls back to the SM-clock governor to track the target draw; unsupported or unexposed controls show as unavailable rather than reporting success. A power profile is accepted only when the driver actually reports an enforced ceiling, so missing readback is never replaced with a guessed wattage.
- **Prerequisite**: NVIDIA proprietary driver and `nvidia-smi` (kernel-level vendor driver, not bundled).

#### 1. CPU Vendors (Intel / AMD)
- **General tuning (both)**: frequency / governor / EPP / Boost and standard kernel `powercap` RAPL limits (`/sys/class/powercap`). Boost auto-detects Intel `intel_pstate/no_turbo` (inverted) and AMD/generic `cpufreq/boost`; `amd_pstate`-only status / dynamic EPP rows are hidden when their sysfs nodes are absent. On platforms that expose only a global boost switch, a boost request is applied only when it covers every CPU policy with the same value; partial or conflicting per-policy requests are reported as errors.
- **AMD-specific tuning**: SMU / advanced power tuning and PBO / Curve Optimizer (`src/pbo.rs`) require the `ryzen_smu` kernel driver (`/sys/kernel/ryzen_smu_drv`) or `ryzenadj` / `ryzenadj-ng`; enabled when present, shown unavailable otherwise.

#### 2. Board / Chassis Brands (EC & Fans)
- **Uniwill EC capability queries and writes**: the fixed-register EC path is enabled only on board names verified for this protocol (currently `CANGLONG Series-X6xR55xY`). Other Uniwill/Tongfang-branded machines use the standard kernel paths; brand strings or `/proc/acpi/call` alone never open the fixed-register EC path.
- **Other brands/chassis**: RGB (`src/lighting.rs`) depends on ITE 8291/8233 USB HID (`048d:600b` / `048d:7001`) and a specific `report_descriptor`, so only the same ITE controller works; fans fall back `/dev/tuxedo_io` → standard `hwmon` PWM → `ec_sys` (needs a model EC profile in `/etc/revo-ctrl/fan-ec`).
- **RGB Lighting (Incompatible)**: `src/lighting.rs` hardcodes matching for ITE 8291/8233 USB HID devices (`048d:600b` / `048d:7001`) and specific `report_descriptor` structures. Only MECHREVO / Tongfang / Uniwill chassis equipped with the same ITE controller are supported; other chassis will not be recognized.
- **Fan Control (Partially Compatible)**: `src/fan.rs` automatically falls back in the following priority order:
  1. `/dev/tuxedo_io` (Uniwill / MECHREVO-specific, see `src/tuxedo.rs`);
  2. **Standard kernel `hwmon` PWM nodes (`/sys/class/hwmon`)**: works generically as long as the target laptop's kernel driver exposes standard `hwmon` PWM interfaces;
  3. **`ec_sys` debugfs (`/sys/kernel/debug/ec/ec0/io`, see `src/fan_ec.rs`)**: requires manually providing an EC register profile for the target model in `/etc/revo-ctrl/fan-ec`.

### Untested Environments & Versions Notice
- Packaging and installers for **Fedora / RHEL / Rocky (`dnf`)**, **Arch / Manjaro (`pacman`)**, and **openSUSE (`zypper`)** follow standard package conventions and ship a bundled runtime, **but have not been verified distro-by-distro on bare metal**.
- **GPU/CPU generation adaptation is code-level compatibility**: RTX 30/40/50 and Intel/AMD field probing and fallbacks are implemented to spec and covered by unit tests, but only 9955HX3D + RTX 5090 has been fully verified on hardware; RTX 30/40, Intel platforms, and other board brands still need community testing—some controls may appear read-only or unavailable depending on your driver/EC.
- **Stock GNOME, XFCE, Cinnamon, and X11-only sessions** have not been comprehensively tested.
- Community testing reports, bug fixes, and hardware compatibility PRs are very welcome.

---

## Quick Install on Mainstream Linux (`x86_64`)

Ready-to-use release packages are available in [`releases/`](releases/) (verify integrity with `cd releases && sha256sum -c SHA256SUMS.txt`):

### Option 1: Debian / Ubuntu / Linux Mint / Pop!_OS (`.deb`, bundled runtime)

Double-click `revo-ctrl_<version>_amd64.deb` in your software center, or run:

```bash
sudo apt install ./releases/revo-ctrl_*_amd64.deb
```

> The package bundles the glibc loader, all shared libraries, and fallback fonts—no runtime libraries need installing. System authorization packages (`pkexec`/polkit) are still checked and, if missing, installed with your package manager (present by default on desktop distros). Uninstall anytime with `sudo apt remove revo-ctrl`.

### Option 2: Universal Linux One-Click Installer (`.run`)

Ships the glibc loader, full shared-library closure, and fallback fonts; supports **Ubuntu/Debian**, **Fedora/RHEL/Rocky**, **Arch/Manjaro**, **openSUSE** and other x86_64 distros. The package manager is only invoked to supply `pkexec`/polkit if missing:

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
- **Architecture & offline runtime**: `x86_64` Linux only (ARM64 is not supported). Release packages bundle `lib/ld-linux-x86-64.so.2`, a 55-library closure, and DejaVu/WQY fonts; normal installation and use need no network and no system runtime libraries.
- **Still system-level prerequisites**: `pkexec`/polkit (preinstalled on normal desktop distros; the installer tries the system package manager if absent); GPU controls need the NVIDIA proprietary driver and AMD PBO/SMU needs the `ryzen_smu` kernel module (vendor kernel drivers are not bundled).
- **Size**: about 20 MB larger than an unbundled build (glibc plus the Mesa/GTK/D-Bus closure).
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
- In the **Power & CPU** expander, drag **PL1 / PL2 / PL Peak** and click **Apply**. Native RAPL uses the long-term, short-term and peak constraints of package-0. Missing limits are disabled. On AMD, enable **AMD SMU Power** to edit STAPM, Slow PPT and Fast PPT respectively. These are functional analogues of the Intel controls. Write-only limits show the last accepted setting or “—” if unknown. The switch only unlocks editing. Turning it off does not reset firmware limits.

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
