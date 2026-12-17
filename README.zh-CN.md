# RevoCtrl

[English](README.md) | **简体中文** | [繁體中文](README.zh-TW.md) | [故障发现与修复日志](docs/fan-fixes-2026-12-14.md)

一款面向 Linux 笔记本的轻量级原生性能、散热、RGB 灯效与硬件监控控制面板，采用 **Rust + C++20（Wayland/X11 + Cairo）** 双进程架构打造。

> **上游来源与开源社区声明（GPL-3.0-only）**  
> 本软件基于 **[leychan](https://github.com/leychan)** 开发的 **[RevoPanel](https://github.com/leychan/revo-panel)**（`GPL-3.0-only` 许可协议）进行深度改良与重构，且**界面（UI）设计参考了 [faintonce](https://github.com/faintonce) 的 [OpenRevo](https://github.com/faintonce/open-revo)**。  
> 遵循 `GPL-3.0-only` 条款与开源社区共识，本项目延续 `GPL-3.0-only` 许可证并明确说明主要改动：使用原生双进程架构（无头 Rust D-Bus 托盘守护进程 + 按需启停的 C++20 Wayland/X11 Cairo 界面）替代原有的 WebKitGTK/Tauri 前端，并新增 AMD PBO / Curve Optimizer 与 SMU 调优、NVIDIA RTX 功耗墙与锁频、内置风扇曲线与 EC 校准、任务/硬件监控视图、配置预设及多桌面环境适配。完整致谢见文末 [许可证与致谢](#许可证与致谢)。

> **AI 参与开发与人工验证声明**  
> 本软件由 AI 高度参与开发，并开放接受人工验证、代码审查与社区实测。由于 RevoCtrl 会直接操作底层硬件接口（`sysfs`、AMD SMU、EC 控制器与 GPU），建议在长期日常使用前结合自身硬件环境充分核验，也欢迎开发者共同审阅源码并提交改进。

---

## 界面预览

### 完整工作区视图（Full，`Ctrl+M`）
![RevoCtrl 完整工作区视图](docs/screenshots/full.png)

### 任务与性能监控视图（Tasks，`revo-ctrl --monitor`）
![RevoCtrl 任务与性能监控视图](docs/screenshots/tasks.png)

### 精简面板视图（Compact，`revo-ctrl --compact`）
<p align="center">
  <img src="docs/screenshots/compact.png" alt="RevoCtrl 精简面板视图" width="420" />
</p>

---

## 硬件兼容性、首个验证机型与未测试版本声明

### 首个验证机型
- **机型**：**机械革命 苍龙 16 Ultra**（`CANGLONG Series`）
- **处理器**：AMD Ryzen 9 9955HX3D（16 核 32 线程，Granite Ridge Zen 5）
- **显卡**：NVIDIA GeForce RTX 5090 Laptop GPU
- **验证环境**：Ubuntu 24.04 / 26.04 LTS（`x86_64`）、KDE Plasma、`tuxedo_io`（`0.3.9`）、`ryzen_smu`（`0.1.7`）、NVIDIA 专有驱动

### 跨硬件平台兼容性说明（显卡 / CPU / 主板品牌）

#### 0. 显卡代际（NVIDIA RTX 30 / 40 / 50 系）
- **已适配 30 系（Ampere）、40 系（Ada）、50 系（Blackwell）**：功耗墙上限、SM/显存锁频与监控均走 NVIDIA 官方 `nvidia-smi` / NVML 接口，不依赖某一代的型号白名单。
- **字段兼容**：自动探测 `enforced.power.limit` 与旧驱动的 `power.limit` 字段，两者任一可用即可读取功耗配置与约束；监控路径同样兼容两套字段。
- **受限时的回退**：若驱动/OEM 拒绝直接写功耗墙（移动端常见），界面回退为 SM 频率调节守护进程来逼近目标功耗；驱动未暴露或 GPU 不支持的项目按不可用显示，不会误报成功。
- **前提**：需要 NVIDIA 专有驱动与 `nvidia-smi`（驱动本身属系统内核级前置，不随包分发）。

#### 1. CPU 品牌（Intel / AMD）
- **通用调校（两家均支持）**：CPU 频率 / 调速器（governor）/ EPP / Boost、标准内核 `powercap` RAPL 功耗限制（`/sys/class/powercap`）。Boost 自动探测 Intel `intel_pstate/no_turbo`（反向语义）与 AMD/通用 `cpufreq/boost`；`amd_pstate` 专属的 status / 动态 EPP 节点不存在时界面隐藏对应行，不会显示无效控件。仅暴露全局 Boost 开关的平台，只有请求覆盖全部 CPU Policy 且值一致时才写入；局部或互相冲突的单策略 Boost 请求会如实报错。
- **AMD 专属调校**：SMU 与功耗高级调校（以及 `src/pbo.rs` 中的 PBO / Curve Optimizer）依赖 `ryzen_smu` 内核驱动（`/sys/kernel/ryzen_smu_drv`）或 `ryzenadj` / `ryzenadj-ng` 工具；驱动就绪时启用，缺失时按不可用显示。

#### 2. 主板/模具品牌（EC 与风扇）
- **同方/Uniwill EC 能力查询与写入**：固定寄存器 EC 路径仅在已验证的主板名称上启用（当前为 `CANGLONG Series-X6xR55xY`）。其他同方/Uniwill 品牌机型使用标准内核路径；品牌字符串或 `/proc/acpi/call` 存在本身不会开启固定寄存器 EC 路径。
- **其他品牌/模具**：灯控 `src/lighting.rs` 依赖 ITE 8291/8233 USB HID（`048d:600b` / `048d:7001`）及特定 `report_descriptor`，仅同款 ITE 控制器可用；风扇按 `/dev/tuxedo_io` → 标准 `hwmon` PWM → `ec_sys`（需在 `/etc/revo-ctrl/fan-ec` 提供机型 EC 配置）三级回退。
- **灯光控制（不兼容）**：`src/lighting.rs` 硬编码匹配了 ITE 8291/8233 的 USB HID 设备（`048d:600b` / `048d:7001`）及特定的 `report_descriptor`，仅支持搭载同款 ITE 控制器的机械革命 / 同方（Tongfang）/ Uniwill 模具，其他模具无法识别。
- **风扇控制（部分兼容）**：`src/fan.rs` 按以下优先级自动回退：
  1. `/dev/tuxedo_io`（Uniwill / 机械革命专用，见 `src/tuxedo.rs`）；
  2. **标准内核 `hwmon` PWM 节点（`/sys/class/hwmon`）**：只要目标笔记本的内核驱动暴露了标准 `hwmon` PWM 接口即可通用控制；
  3. **`ec_sys` debugfs（`/sys/kernel/debug/ec/ec0/io`，见 `src/fan_ec.rs`）**：需在 `/etc/revo-ctrl/fan-ec` 手动提供对应机型的 EC 寄存器配置。

### 未测试环境与版本声明
- **Fedora / RHEL / Rocky（`dnf`）**、**Arch / Manjaro（`pacman`）**、**openSUSE（`zypper`）** 的安装脚本按对应发行版标准包规范编写，发布包已内置运行库；**但尚未在实机裸机环境中逐发行版验证**。
- **显卡/CPU 代际适配为代码级兼容**：RTX 30/40/50 系、Intel 与 AMD 平台的字段探测与回退已按接口规范实现并通过单元测试，但目前仅在 9955HX3D + RTX 5090 实机上完整验证；30/40 系显卡、Intel 平台及其他主板品牌仍需社区实机测试，部分控制项可能因驱动或 EC 差异显示为只读或不可用。
- **原生 GNOME、XFCE、Cinnamon、纯 X11 会话**尚未经过完整测试。
- 欢迎社区提交实机测试反馈、Issue 与兼容性 PR。

---

## 主流 Linux 发行版快速安装（`x86_64`）

开箱即用的发布包位于 [`releases/`](releases/) 目录（可使用 `cd releases && sha256sum -c SHA256SUMS.txt` 校验文件完整性）：

### 方式一：Debian / Ubuntu / Linux Mint / Pop!_OS（`.deb`，自带运行库）

在软件中心双击 `revo-ctrl_<version>_amd64.deb`，或在终端执行：

```bash
sudo apt install ./releases/revo-ctrl_*_amd64.deb
```

> 包内已包含 glibc 加载器、全部共享库与后备字体，无需安装任何运行库；系统授权依赖 `pkexec`/polkit 仍会单独检查，缺失时通过系统包管理器补装（桌面发行版默认已有）。随时可通过 `sudo apt remove revo-ctrl` 完整卸载。

### 方式二：全主流发行版一键自解压安装包（`.run`）

内置 glibc 加载器、全部共享库与后备字体，支持 **Ubuntu/Debian**、**Fedora/RHEL/Rocky**、**Arch/Manjaro**、**openSUSE** 等 x86_64 发行版；仅在系统缺少 `pkexec`/polkit 时调用对应包管理器补齐：

```bash
chmod +x releases/revo-ctrl-*-linux-x86_64.run
./releases/revo-ctrl-*-linux-x86_64.run
```

- 静默接受默认选项安装：`./releases/revo-ctrl-*-linux-x86_64.run --yes`
- 仅解压查看而不安装：`./releases/revo-ctrl-*-linux-x86_64.run --extract-only ./revo-ctrl-src`

### 方式三：通用安装压缩包（`.tar.gz`）

```bash
tar -xzf releases/revo-ctrl-*-linux-x86_64-setup.tar.gz
cd revo-ctrl-*-linux-x86_64-setup
./setup.sh
```

- 非交互默认安装：`./setup.sh --yes`
- 不配置免密提权规则：`./setup.sh --no-auth`
- 完整卸载：`sudo /usr/local/libexec/revo-ctrl/uninstall.sh`

### 环境要求与限制说明
- **架构与离线运行**：仅支持 `x86_64` Linux（不支持 ARM64）。发布包自带 `lib/ld-linux-x86-64.so.2`、55 个共享库闭包及 DejaVu/WQY 字体，正常运行**无需安装系统运行库**；若系统缺少 `pkexec`/polkit，安装器会通过包管理器补装（此步骤可能需要联网）。
- **仍属系统级前置的项**：`pkexec`/polkit（常规桌面发行版默认已装；缺失时安装脚本会尝试通过系统包管理器补齐）；GPU 控制需要 NVIDIA 专有驱动，AMD PBO/SMU 需要 `ryzen_smu` 内核模块（内核驱动无法随包分发）。
- **体积**：比非捆绑版大约多 20 MB（glibc 与 Mesa/GTK/D-Bus 等完整闭包）。
- **系统托盘可见性**：KDE Plasma、XFCE、Cinnamon 原生显示托盘图标；原生 GNOME 需安装 AppIndicator 扩展才能看到系统托盘（不影响从应用菜单或终端打开主界面）。

---

## 免去每次改动都输密码的解决办法（Polkit 免密与 udev 配置）

CPU/GPU 调优、AMD PBO/SMU、风扇守护进程及进程优先级调整需要通过 `pkexec` 提权。如果你不想每次点击 Apply 或切换参数时反复弹窗输密码，请按以下方式配置：

1. **标准系统安装（`.deb` 或默认 `./setup.sh`）**：已自动为本地活跃的 `sudo` / `admin` / `wheel` 组桌面用户安装 Polkit 免密规则与 udev 规则，无需额外操作。
2. **如果安装时使用了 `--no-auth`，或从旧版升级后仍提示输密码**：
   ```bash
   sudo sh packaging/polkit/install.sh
   ```
3. **如果使用用户本地目录安装（`./packaging/install-local.sh`，位于 `~/.local/opt/revo-ctrl`）**：
   ```bash
   sudo sh packaging/polkit/install.sh --local
   ```
4. **确认用户组并重载服务**：
   ```bash
   # 确认当前用户属于 sudo、admin 或 wheel 组
   id -nG

   # 重载 Polkit 与 udev 规则
   sudo systemctl restart polkit
   sudo udevadm control --reload-rules
   sudo udevadm trigger --subsystem-match=tuxedo_io --subsystem-match=hidraw
   ```
   如果刚将当前用户加入 `sudo`/`admin`/`wheel` 组，请注销并重新登录后生效。

> **安全说明**：Polkit 规则（`packaging/polkit/99-revo-ctrl.rules`）仅严格白名单放行已安装路径下的 `revo-ctrl-hw` 以及固定硬件子命令（`--tuning-apply`、`--controls-session`、`--lighting-session`、`--turbo-session`、`--pbo-read`、`--pbo-apply`、`--fan-daemon`、`--renice`）。直接运行源码调试编译产物（`target/debug/`）属于非白名单路径，按安全设计仍会要求输入密码。

---

## 功能组件依赖声明及安装方式

即使目标机器缺少部分底层硬件驱动，RevoCtrl 依然可以正常启动，缺失驱动对应的功能卡片会自动降级为只读或隐藏。

| 功能模块 | 所需驱动 / 系统服务 | 安装与启用方式 |
| :--- | :--- | :--- |
| **内置风扇曲线（同方 / 机械革命）** | `tuxedo-drivers` 内核模块（`/dev/tuxedo_io`）或标准 `hwmon` PWM | **Ubuntu/Debian**：添加 TUXEDO 官方源安装 `tuxedo-drivers`，或从 [tuxedocomputers/tuxedo-drivers](https://gitlab.com/tuxedocomputers/development/packages/tuxedo-drivers) 通过 DKMS 编译安装<br>**Arch**：`yay -S tuxedo-drivers-dkms`<br>**加载**：`sudo modprobe tuxedo_io`<br>*（若开启了 Secure Boot，需对 DKMS 模块进行 MOK 签名。）* |
| **AMD PBO / Curve Optimizer / RSMU** | `ryzen_smu` 内核模块（`/sys/kernel/ryzen_smu_drv/`） | 从 [ryzen_smu](https://github.com/leogx9r/ryzen_smu) 编译安装 DKMS 模块*（9955HX3D 等 Zen 5 / Granite Ridge 处理器请使用支持 Zen 5 的 `v0.1.7+` 或社区 Zen 5 分支）*：<br>`sudo modprobe ryzen_smu`<br>`echo ryzen_smu \| sudo tee /etc/modules-load.d/ryzen_smu.conf` |
| **AMD STAPM / Fast / Slow 备选** | `ryzenadj`*（可选，无 `ryzen_smu` 时的备选路径）* | **Ubuntu/Debian**：从 [FlyGoat/RyzenAdj](https://github.com/FlyGoat/RyzenAdj) 编译安装<br>**Arch**：`yay -S ryzenadj-git` |
| **NVIDIA RTX 功耗墙与锁频监控** | NVIDIA 专有驱动 + `nvidia-smi` | **Ubuntu**：`sudo ubuntu-drivers install`<br>**Fedora**：`sudo dnf install akmod-nvidia`<br>**Arch**：`sudo pacman -S nvidia-dkms nvidia-utils` |
| **外置蓝牙水冷机控制（BLE）** | `bluez` 蓝牙服务 | **Ubuntu/Debian**：`sudo apt install bluez`<br>**Fedora**：`sudo dnf install bluez`<br>**Arch**：`sudo pacman -S bluez`<br>**启用**：`sudo systemctl enable --now bluetooth` |
| **系统电源档位** | `power-profiles-daemon` | **Ubuntu/Debian**：`sudo apt install power-profiles-daemon`<br>**启用**：`sudo systemctl enable --now power-profiles-daemon` |
| **键盘 / A面 Logo / 前置灯带 RGB** | ITE USB HID（`048d:600b`、`048d:7001`）+ udev 规则 | `.deb` 与 `./setup.sh` 已自动内置 `99-revo-ctrl.rules` 权限规则。 |
| **显示刷新率、亮度与触控板** | 桌面合成器原生工具 | KDE Plasma（`kscreen-doctor` / KWin）、GNOME（`Mutter.DisplayConfig` / GSettings）或 X11（`xrandr` / `xinput`）。 |
| **GNOME 系统托盘图标** | AppIndicator 扩展*（仅原生 GNOME 需要）* | **Ubuntu**：`sudo apt install gnome-shell-extension-appindicator`（Ubuntu Desktop 默认已启用；其他发行版原生 GNOME 需在扩展管理器中开启）。 |

---

## 全部组件功能介绍

### 1. 顶栏、实时总览卡片与快捷预设
![实时总览与预设栏](docs/screenshots/card-overview.png)
- **顶栏**：显示实时 CPU 温度与主频徽标、视图切换（**Compact / Full / Tasks**）、最小化、**深色/浅色**主题切换、**EN / 中文**语言切换以及关闭到托盘按钮。
- **实时 KPI 总览卡**：内置 60 秒 Cairo 实时折线图，涵盖 **CPU 温度**、**CPU 负载与内存**、**RTX 独显**（支持按需开关与手动刷新，避免无谓唤醒休眠独显）以及 **散热 / 电池 / USB-C PD 供电**状态。
- **预设栏（Presets）**：可将当前 CPU、GPU、风扇、灯效等参数保存为自定义预设（`+ Save`），一键切换不同场景（如离水性能、高性能、静音、办公等），并支持快速删除。

### 2. 精简模式（Compact，`revo-ctrl --compact`）
<p align="center">
  <img src="docs/screenshots/compact.png" alt="精简模式视图" width="400" />
</p>

约 490px 宽的轻量单栏控制面板，适合日常高频操作：环形 KPI 仪表（CPU、GPU、内存、电池）、一键预设、电源档位、CPU 睿频与电池限频、最大频率滑块、PBO 快捷 CO、屏幕亮度/刷新率、风扇与水冷快捷控制以及 RGB 灯效开关。

### 3. 电源与 CPU 调优（Power & CPU）
<p align="center">
  <img src="docs/screenshots/card-power-cpu.png" alt="电源与 CPU 调优卡片" width="540" />
</p>

- 一键切换系统 **电源模式**（省电 `Saver` / 均衡 `Balanced` / 性能 `Perf`）。
- 开关 **CPU Boost（睿频）** 与 **电池模式限制睿频（Bat Turbo）**（拔电自动限频省电，插电自动恢复）。
- 精细调节 **最小/最大 CPU 频率**、**调度策略（Governor）** 与 **能效偏好（EPP）**。
- 展开 **CPU Scope, `amd_pstate` & SMU Limits** 可切换单 Policy/全核作用域、`amd_pstate` 模式及 STAPM/Fast/Slow/Tctl 温度墙限制。
- 在 **Power & CPU** 的折叠区拖动 **PL1 / PL2 / PL Peak**，再点 **应用**。原生 RAPL 按 CPU 封装（package-0）的长期、短期和峰值约束匹配，缺失项置灰。AMD 机型请先打开 **AMD SMU 功耗墙**，三项分别调节 STAPM、Slow PPT 和 Fast PPT，名称表示相近用途，并非 Intel 寄存器。只写接口显示上次确认的设置，未知值显示 “—”。开关只解锁编辑，关闭不会恢复固件默认值。

### 4. AMD PBO 与 Curve Optimizer 降压超频（AMD PBO & CO）
<p align="center">
  <img src="docs/screenshots/card-pbo.png" alt="AMD PBO 与 Curve Optimizer 卡片" width="540" />
</p>

- 直接通过 `/sys/kernel/ryzen_smu_drv/rsmu_cmd` 读写 SMU 寄存器，并执行**真实回读校验**（而非仅盲信驱动返回码）。
- 支持 **全核 CO（All-Core CO）** 快捷挡位（`0`、`-10`、`-15`、`-20`、`-25`、`-30` 与步进微调）、**批量设定（Set Multiple）**，以及按 **CCD0（`C0–C7`）** / **CCD1（`C8–C15`）** 分组的**逐核精细调优（Per-Core CO）**。
- 支持 **FMax 最大加速频率偏移（MHz）**、**PBO Scalar** 以及 **RSMU 功耗/电流墙（PPT / TDC / EDC）**，提供 `Read`（读取）、`Reset 0`（归零）、`Discard`（放弃修改）与 `Apply PBO`（应用）。
- 按处理器代际自动约束安全范围（如 Zen 3/3+ 为 `-30..+30`，Zen 4/5 为 `-50..+30`）。

### 5. 内置风扇控制与 EC 校准（Built-in Fans）
<p align="center">
  <img src="docs/screenshots/card-fans.png" alt="内置风扇控制与曲线编辑器" width="540" />
</p>

- TUXEDO 机型的**软件自动**按所选风扇的均衡曲线调速。首次接管后，在**软件自动**、**自定义曲线**和**手动固定**之间切换可直接复用驱动风扇表。从 **BIOS 自动**重新接管则可能需要数秒建表。
- 支持 **CPU 风扇** 与 **GPU 风扇** 独立曲线编辑，可分别指定 **测温源（CPU / GPU）**、可视化拖拽曲线节点、实时温度准星以及一键曲线模板（**Quiet / Balanced / Performance**）。
- 有 udev 权限时，RevoCtrl 可直接使用 `/dev/tuxedo_io`。TUXEDO 的两路风扇共用接管开关。首次切到手动或曲线时，另一只风扇会按自身温度运行 **Balanced** 曲线，可再单独调整。GPU 曲线使用 EC 报告的独显温度。所需温度缺失或写入失败时，程序会尝试将两路一起交还固件。
- **BIOS 自动** 对两路同时生效。界面显示“恢复中”时，固件交接仍在进行。正常退出守护进程会尝试恢复控制，异常中止后则要等下次打开风扇控制会话时，程序才能根据恢复记录重试。
- 展开 **EC Calibration (Advanced)** 可查看/应用 root 专属配置 `/etc/revo-ctrl/fan-ec` 下的高级 EC 参数。

### 6. 外置蓝牙水冷控制（External Liquid Cooler）
<p align="center">
  <img src="docs/screenshots/card-cooler.png" alt="外置水冷控制卡片" width="540" />
</p>

- 支持兼容蓝牙水冷机（如机械革命冰河 / LCT22002 系列）的自动扫描（`Scan`）、一键连接（`Connect`）与 **自动重连（Auto-Reconnect）**。
- 可独立控制 **水泵挡位电压**（`7V / 8V / 11V / 12V / Off`）、**水泵 PWM**、**冷排风扇**（手动或按 CPU/GPU 温度自动曲线）及 **水箱/冷排 RGB 灯效**，并内置水流异常保护门控。

### 7. NVIDIA RTX 独显控制（NVIDIA RTX GPU）
<p align="center">
  <img src="docs/screenshots/card-gpu.png" alt="NVIDIA RTX 显卡控制卡片" width="540" />
</p>

- 支持动态调整 **独显功耗墙（Power Limit W）**（配套后台持久化功耗控制）、切换 **Persist（持久模式）**，以及展开设置 **核心频率范围锁定（Clock Lock / Core Range）** 与 **显存频率锁定（Memory Clock Lock）**。

### 8. 显示与输入设备（Display & Input）
<p align="center">
  <img src="docs/screenshots/card-display.png" alt="显示与输入控制卡片" width="540" />
</p>

- 支持多显示器切换、平滑调节 **屏幕亮度**、一键切换 **屏幕刷新率**（如 `60 Hz` / `240 Hz` / `300 Hz`）以及快捷开关 **触控板（Touchpad）**，兼容 KDE Plasma、GNOME、Cinnamon/MATE 与 X11。

### 9. RGB 灯光控制（Lighting）
<p align="center">
  <img src="docs/screenshots/card-lighting.png" alt="RGB 灯光控制卡片" width="540" />
</p>

- 直接通过 USB HID 识别 ITE 8291/8233 控制器（`048d:600b`、`048d:7001`，适用于搭载同款 ITE 控制器的机械革命 / 同方 / Uniwill 模具），支持 **键盘背光（Keyboard）**、**A面 Logo（Lid Logo）** 与 **前置灯带（Front Light Bar）** 分区控制。
- 提供亮度调节、**10 余种灯效**（常亮、呼吸、波浪、按键响应、彩虹、涟漪、跑马灯、雨滴、极光、烟花、关闭）、预设调色板以及 **速度与方向** 调节。

### 10. 内核传感器面板（Kernel Sensors）
![内核传感器面板](docs/screenshots/card-sensors.png)
- 支持关键字搜索过滤全部 Linux `hwmon` 实时传感器数据（包括 `acpitz`、`k10temp` `Tctl`/`Tccd1`/`Tccd2`、`amdgpu`、NVMe 固态硬盘、DDR5 内存 `spd5118`、无线网卡温度等）。

### 11. 外观、行为与托盘设置（Appearance & Behavior）
![外观与行为设置卡片](docs/screenshots/card-appearance.png)
- 可配置 **主题（深色 / 浅色 / 跟随系统）**、**强调色**、**界面语言（跟随系统 / English / 简体中文）**、**刷新间隔（`1s–10s`）**、**默认启动视图** 与 **关闭到托盘（Close to Tray）**——关闭窗口后 UI 进程完全退出（**界面 0 MB 内存占用**），后台托盘与曲线守护进程仅占约 5 MB 内存。

### 12. 任务与硬件监控视图（Tasks，`revo-ctrl --monitor`）
![任务与硬件监控视图](docs/screenshots/tasks.png)
内置四个监控子标签页：
- **Apps（已打开应用）**：按桌面应用聚合展示 CPU/内存/线程占用，支持 `End App`、`Force Kill` 及右键调整进程调度优先级（`--renice`，支持 `-10` 至 `+19`）。
- **Processes（全部进程树）**：支持实时搜索、排序、结束进程与优先级调整。
- **Performance（实时性能）**：展示 CPU、内存（Cache/Buf/Swap）、GPU（VRAM/频率/功耗）、全逻辑核心逐线程柱状图（**Logical Cores**）、**网络流量** 与 **磁盘存储读写** 实时曲线。
- **Hardware（硬件详情）**：展示系统/BIOS 信息、CPU 拓扑与缓存、**CCD0/CCD1 实时核心频率与内核 PBO 回读状态**、`ryzen_smu_drv` 版本、显卡、内存与存储信息。

---

## 详细使用方法与安全注意事项

> **注意**　CPU、GPU、SMU 和 PBO 的调优草稿需要点击 **Apply** 或 **Apply PBO** 才会写入。内置风扇的模式、手动占空比和启用中的曲线会随编辑自动应用。

### 推荐日常使用流程
1. **启动与切换视图**：从桌面应用菜单/Dock 启动 **RevoCtrl**，或在终端执行 `revo-ctrl`。按 **`Ctrl+M`** 在精简与完整视图间切换，按 **`F5`** 手动刷新硬件状态。
2. **核对已保存的调优设置**。守护进程启动时会尝试恢复 `tuning-last.json` 中的设置。重新打开窗口只刷新调优状态。修改草稿后，可在底部待应用变更栏点击 **Apply** 确认，或点击 **Discard** 放弃修改。
3. **建立场景预设**：建议为日常办公、静音续航、高负载游戏/水冷分别保存预设，一键切换而无需每次拖动多个滑块。
4. **最小化到托盘常驻**：调好风扇/水冷曲线后直接关闭窗口即可，`revo-ctrl-daemon` 会在后台极低内存下持续维持曲线与电池睿频策略。

### 快捷键与命令行
- `Ctrl+M` — 在 **Compact（精简）** 与 **Full（完整）** 视图之间切换
- `F5` — 刷新 CPU / GPU / 传感器数据
- `Ctrl+Q` / 关闭窗口 — 退回系统托盘（GUI 占 0 MB 内存）
- `revo-ctrl` / `revo-ctrl --compact` / `revo-ctrl --full` / `revo-ctrl --monitor` / `revo-ctrl --daemon-only` / `revo-ctrl --hw --help`

### 重要注意事项与风险提示
> **警告 — 硬件调优风险**  
> RevoCtrl 会直接写入 Linux sysfs、NVIDIA `nvidia-smi`、AMD SMU 邮箱与笔记本 EC/风扇寄存器。不当的参数可能导致系统死机、过热降频甚至数据损坏，请自行承担调优风险。

- **不建议长期使用极端参数运行电脑**：请勿长期保持过于激进的 PBO 负压偏移（例如 `-30` 到 `-50`）、长期锁定极限高主频/满载功耗墙，或在重负载下将风扇手动固定在过低转速。长期极端参数不仅会加速硬件老化，还可能引发隐蔽的不稳定问题。
- **PBO / Curve Optimizer 务必循序渐进**：建议每次以 `-5` 或 `-10` 为步长递减，并在每次调整后进行单核与全核压力测试（如 `CoreCycler`、`y-cruncher`、`mprime`）。过激降压往往在满载时看似正常，却在轻载/待机切频时突然黑屏重启或引发静默计算错误。调优前请备份重要数据；如不稳定可点击 **`Reset 0`** 或重启恢复默认。
- **始终保障有效散热**：自定义风扇曲线时请确保在 `75–85°C` 以上具有足够的转速余量；连接外置水冷在高负载运行时，切勿将水泵设为 `Off` 或过低电压，并留意水流状态。
- **避免同时运行冲突的硬件守护程序**：请勿同时运行多套风扇控制软件（例如 TUXEDO Control Center 与 RevoCtrl 并行，或同时启动两个 `revo-ctrl-daemon`），否则双方的 EC 保活轮询会互相抢占导致风扇转速每 ~0.5 秒剧烈来回抖动。

---

## 从源码构建

直接在源码目录执行 `./setup.sh` 即可自动安装编译依赖（`build-essential`、`cmake`、`pkg-config`、`libwayland-dev`、`wayland-protocols`、`libwayland-bin`、`libxkbcommon-dev`、`libcairo2-dev`、`libfreetype-dev`、`libharfbuzz-dev`、`libfontconfig1-dev`、`libx11-dev`、`libdbus-1-dev`、`librsvg2-dev`、`cargo`、`rustc`）、编译 release 二进制并完成安装与授权配置。

自行打包全发行版安装包（`.deb`、`.run`、`.tar.gz`、`SHA256SUMS.txt`）：

```bash
chmod +x setup.sh uninstall.sh packaging/revo-ctrl packaging/build-release-packs.sh packaging/polkit/install.sh
./packaging/build-release-packs.sh releases
```

仅安装到当前用户目录（`~/.local/opt/revo-ctrl`，不改动 `/usr/local`）：

```bash
./packaging/install-local.sh
sudo sh packaging/polkit/install.sh --local
```

---

## 许可证与致谢

- 本项目采用 **[GPL-3.0-only](LICENSE)** 开源许可证发布（按 **"原样（AS IS）"** 提供，不附带任何明示或暗示的担保）。
- **上游基础项目**：基于 **[leychan](https://github.com/leychan)** 的 **[RevoPanel](https://github.com/leychan/revo-panel)**（`GPL-3.0-only`）改良衍生。
- **UI 设计与硬件协议 / 驱动参考致谢**：
  - **[OpenRevo](https://github.com/faintonce/open-revo)**（作者：**[faintonce](https://github.com/faintonce)**，UI 设计与硬件协议参考）
  - **[iteglow](https://github.com/JeanElsner/iteglow)**（作者：**JeanElsner**）
  - **[TUXEDO Control Center](https://github.com/tuxedocomputers/tuxedo-control-center)** 与 **[tuxedo-drivers](https://gitlab.com/tuxedocomputers/development/packages/tuxedo-drivers)**（作者：**TUXEDO Computers**）
  - **[ryzen_smu](https://github.com/leogx9r/ryzen_smu)**（作者：**Leonardo Gates / `leogx9r`**）
