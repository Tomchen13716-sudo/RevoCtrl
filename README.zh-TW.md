# RevoCtrl

[English](README.md) | [简体中文](README.zh-CN.md) | **繁體中文**

一款專為 Linux 筆記型電腦打造的輕量級原生性能、散熱、RGB 燈效與硬體監控控制面板，採用 **Rust + C++20（Wayland/X11 + Cairo）** 雙行程架構設計。

> **上游來源與開源社群聲明（GPL-3.0-only）**  
> 本軟體基於 **[leychan](https://github.com/leychan)** 開發的 **[RevoPanel](https://github.com/leychan/revo-panel)**（`GPL-3.0-only` 授權條款）進行深度改良與重構，且**介面（UI）設計參考了 [faintonce](https://github.com/faintonce) 的 [OpenRevo](https://github.com/faintonce/open-revo)**。  
> 依據 `GPL-3.0-only` 條款與開源社群共識，本專案延續 `GPL-3.0-only` 授權並明確註明主要修改內容：以原生雙行程架構（無介面 Rust D-Bus 系統匣背景服務 + 隨開隨關的 C++20 Wayland/X11 Cairo 介面）取代原本的 WebKitGTK/Tauri 前端，並新增 AMD PBO / Curve Optimizer 與 SMU 調校、NVIDIA RTX 功耗牆與鎖頻、內建風扇曲線與 EC 校準、工作與硬體監控檢視、設定檔預設集及多桌面環境支援。完整致謝請見文末 [授權條款與致謝](#授權條款與致謝)。

> **AI 參與開發與人工驗證聲明**  
> 本軟體由 AI 高度參與開發，並開放接受人工驗證、程式碼審查與社群實測。由於 RevoCtrl 會直接操作底層硬體介面（`sysfs`、AMD SMU、EC 控制器與 GPU），建議在長期日常使用前配合自身硬體環境充分核驗，也歡迎開發者共同審閱原始碼並提交改進。

---

## 介面預覽

### 完整工作區檢視（Full，`Ctrl+M`）
![RevoCtrl 完整工作區檢視](docs/screenshots/full.png)

### 工作與效能監控檢視（Tasks，`revo-ctrl --monitor`）
![RevoCtrl 工作與效能監控檢視](docs/screenshots/tasks.png)

### 精簡面板檢視（Compact，`revo-ctrl --compact`）
<p align="center">
  <img src="docs/screenshots/compact.png" alt="RevoCtrl 精簡面板檢視" width="420" />
</p>

---

## 硬體相容性、首款驗證機型與未測試版本聲明

### 首款驗證機型
- **機型**：**機械革命 蒼龍 16 Ultra**（`CANGLONG Series`）
- **處理器**：AMD Ryzen 9 9955HX3D（16 核心 32 執行緒，Granite Ridge Zen 5）
- **顯示卡**：NVIDIA GeForce RTX 5090 Laptop GPU
- **驗證環境**：Ubuntu 24.04 / 26.04 LTS（`x86_64`）、KDE Plasma、`tuxedo_io`（`0.3.9`）、`ryzen_smu`（`0.1.7`）、NVIDIA 專有驅動程式

### 跨硬體平台相容性說明（顯示卡／CPU／主機板品牌）

#### 0. 顯示卡世代（NVIDIA RTX 30／40／50 系）
- **已適配 30 系（Ampere）、40 系（Ada）、50 系（Blackwell）**：功耗牆上限、SM／記憶體鎖頻與監控皆走 NVIDIA 官方 `nvidia-smi`／NVML 介面，不依賴特定型號白名單。
- **欄位相容**：自動探測 `enforced.power.limit` 與舊驅動的 `power.limit` 欄位，任一可用即可讀取功耗設定與約束；監控路徑同樣相容兩套欄位。
- **受限時的回退**：若驅動／OEM 拒絕直接寫入功耗牆（筆電常見），介面回退為 SM 頻率調節守護程序以逼近目標功耗；未暴露或不支援的項目顯示為不可用，不會誤報成功。
- **前提**：需要 NVIDIA 專有驅動與 `nvidia-smi`（核心層廠商驅動不隨包分發）。

#### 1. CPU 品牌（Intel／AMD）
- **通用調校（兩家皆支援）**：CPU 頻率／調控器／EPP／Boost、標準核心 `powercap` RAPL 功耗限制。Boost 自動偵測 Intel `intel_pstate/no_turbo`（反向語意）與 AMD／通用 `cpufreq/boost`；`amd_pstate` 專屬 status／動態 EPP 節點不存在時介面隱藏對應列。僅暴露全域 Boost 開關的平台，只有請求涵蓋全部 CPU Policy 且值一致時才寫入；局部或互相衝突的單一策略 Boost 請求會如實回報錯誤。
- **AMD 專屬調校**：SMU／進階功耗調校與 PBO／Curve Optimizer 依賴 `ryzen_smu` 核心驅動或 `ryzenadj`／`ryzenadj-ng`；驅動就緒時啟用，缺失時顯示不可用。

#### 2. 主機板／模具品牌（EC 與風扇）
- **同方／Uniwill EC 能力查詢與寫入**：固定暫存器 EC 路徑僅在已驗證的主板名稱上啟用（目前為 `CANGLONG Series-X6xR55xY`）。其他同方／Uniwill 品牌機型使用標準核心路徑；品牌字串或 `/proc/acpi/call` 存在本身不會開啟固定暫存器 EC 路徑。
- **其他品牌／模具**：燈控依賴 ITE 8291/8233 USB HID 與特定 `report_descriptor`，僅同款控制器可用；風扇依 `/dev/tuxedo_io` → 標準 `hwmon` PWM → `ec_sys`（需在 `/etc/revo-ctrl/fan-ec` 提供機型 EC 設定）三級回退。
- **燈光控制（不相容）**：`src/lighting.rs` 硬編碼比對了 ITE 8291/8233 的 USB HID 裝置（`048d:600b`／`048d:7001`）及特定的 `report_descriptor`，僅支援搭載同款 ITE 控制器之機械革命／同方（Tongfang）／Uniwill 模具，其他模具無法辨識。
- **風扇控制（部分相容）**：`src/fan.rs` 依以下優先順序自動退回：
  1. `/dev/tuxedo_io`（Uniwill／機械革命專用，見 `src/tuxedo.rs`）；
  2. **標準核心 `hwmon` PWM 節點（`/sys/class/hwmon`）**：只要目標筆電的核心驅動程式暴露了標準 `hwmon` PWM 介面即可通用控制；
  3. **`ec_sys` debugfs（`/sys/kernel/debug/ec/ec0/io`，見 `src/fan_ec.rs`）**：需在 `/etc/revo-ctrl/fan-ec` 手動提供對應機型的 EC 暫存器設定。

### 未測試環境與版本聲明
- **Fedora / RHEL / Rocky（`dnf`）**、**Arch / Manjaro（`pacman`）**、**openSUSE（`zypper`）** 安裝腳本依各發行版標準套件規範撰寫且自帶執行期函式庫，**但尚未逐發行版在實機驗證**。
- **顯示卡／CPU 世代適配屬程式碼層相容**：RTX 30/40/50 系與 Intel／AMD 欄位探測及回退已依介面規格實作並通過單元測試，但目前僅在 9955HX3D + RTX 5090 實機完整驗證；30/40 系、Intel 平台及其他主機板品牌仍需社群實機測試。
- **原生 GNOME、XFCE、Cinnamon、純 X11 工作階段**尚未經過完整測試。
- 歡迎社群回報實機測試結果、提交 Issue 或硬體相容性 PR。

---

## 主流 Linux 發行版快速安裝（`x86_64`）

開箱即用的發行安裝檔位於 [`releases/`](releases/) 目錄（可使用 `cd releases && sha256sum -c SHA256SUMS.txt` 驗證雜湊完整性）：

### 方式一：Debian / Ubuntu / Linux Mint / Pop!_OS（`.deb`，自帶執行期函式庫）

在軟體中心雙擊 `revo-ctrl_<version>_amd64.deb`，或在終端機執行：

```bash
sudo apt install ./releases/revo-ctrl_*_amd64.deb
```

> 套件已內含 glibc 載入器、全部共用函式庫與後備字型，無需安裝任何執行期函式庫；系統授權相依 `pkexec`／polkit 仍會單獨檢查，缺少時透過系統套件管理器補裝（桌面發行版預設已有）。隨時可透過 `sudo apt remove revo-ctrl` 完整移除。

### 方式二：全主流發行版一鍵自解壓安裝檔（`.run`）

內含 glibc 載入器、全部共用函式庫與後備字型，支援 **Ubuntu/Debian**、**Fedora/RHEL/Rocky**、**Arch/Manjaro**、**openSUSE** 等 x86_64 發行版；僅在系統缺少 `pkexec`／polkit 時呼叫對應套件管理器補齊：

```bash
chmod +x releases/revo-ctrl-*-linux-x86_64.run
./releases/revo-ctrl-*-linux-x86_64.run
```

- 非互動式套用預設值安裝：`./releases/revo-ctrl-*-linux-x86_64.run --yes`
- 僅解壓縮檢視而不安裝：`./releases/revo-ctrl-*-linux-x86_64.run --extract-only ./revo-ctrl-src`

### 方式三：通用安裝壓縮檔（`.tar.gz`）

```bash
tar -xzf releases/revo-ctrl-*-linux-x86_64-setup.tar.gz
cd revo-ctrl-*-linux-x86_64-setup
./setup.sh
```

- 非互動預設安裝：`./setup.sh --yes`
- 不設定免密碼提權規則：`./setup.sh --no-auth`
- 完整解除安裝：`sudo /usr/local/libexec/revo-ctrl/uninstall.sh`

### 環境需求與限制說明
- **架構與離線執行**：僅支援 `x86_64` Linux（不支援 ARM64）。發行包自帶 `lib/ld-linux-x86-64.so.2`、55 個共用函式庫閉包與 DejaVu／WQY 字型，正常執行**無需安裝系統執行期函式庫**；若系統缺少 `pkexec`／polkit，安裝器會透過套件管理器補裝（此步驟可能需要連網）。
- **仍屬系統級前置**：`pkexec`／polkit（常規桌面發行版預設已裝；缺失時安裝腳本會嘗試透過系統套件管理器補齊）；GPU 控制需要 NVIDIA 專有驅動，AMD PBO／SMU 需要 `ryzen_smu` 核心模組（核心驅動不隨包分發）。
- **體積**：比非捆綁版大約多 20 MB。
- **系統匣圖示顯示**：KDE Plasma、XFCE、Cinnamon 原生支援系統匣圖示；原生 GNOME 需安裝 AppIndicator 擴充功能才可顯示（不影響從應用程式選單或終端機開啟主視窗）。

---

## 免去每次修改都要輸入密碼的解決方法（Polkit 免密與 udev 設定）

CPU／GPU 調校、AMD PBO／SMU、內建風扇背景服務及行程優先權調整需透過 `pkexec` 取得系統管理員權限。若不希望每次套用設定都跳出密碼視窗，請確認以下設定：

1. **標準系統安裝（`.deb` 或預設 `./setup.sh`）**：已自動為本機活躍的 `sudo`、`admin` 或 `wheel` 群組桌面使用者寫入 Polkit 免密規則與 udev 規則，無需額外設定。
2. **若安裝時使用了 `--no-auth`，或由舊版升級後仍會詢問密碼**：
   ```bash
   sudo sh packaging/polkit/install.sh
   ```
3. **若使用本機使用者目錄安裝（`./packaging/install-local.sh`，位於 `~/.local/opt/revo-ctrl`）**：
   ```bash
   sudo sh packaging/polkit/install.sh --local
   ```
4. **確認群組權限並重新載入服務**：
   ```bash
   # 確認目前使用者屬於 sudo、admin 或 wheel 群組
   id -nG

   # 重新載入 Polkit 與 udev 規則
   sudo systemctl restart polkit
   sudo udevadm control --reload-rules
   sudo udevadm trigger --subsystem-match=tuxedo_io --subsystem-match=hidraw
   ```
   若剛將帳號加入 `sudo`/`admin`/`wheel` 群組，請登出後重新登入使權限生效。

> **安全性說明**：Polkit 規則（`packaging/polkit/99-revo-ctrl.rules`）僅嚴格白名單放行已安裝路徑下的 `revo-ctrl-hw` 執行檔與固定硬體子命令（`--tuning-apply`、`--controls-session`、`--lighting-session`、`--turbo-session`、`--pbo-read`、`--pbo-apply`、`--fan-daemon`、`--renice`）。直接執行開發除錯版（`target/debug/`）依安全設計仍會要求驗證密碼。

---

## 功能元件相依性聲明與安裝方式

即使系統缺少部分底層硬體驅動程式，RevoCtrl 仍可正常啟動，缺少驅動的對應面板會自動降級為唯讀或隱藏。

| 功能模組 | 所需驅動程式／系統服務 | 安裝與啟用方式 |
| :--- | :--- | :--- |
| **內建風扇曲線（同方／機械革命）** | `tuxedo-drivers` 核心模組（`/dev/tuxedo_io`）或標準 `hwmon` PWM | **Ubuntu/Debian**：加入 TUXEDO 官方套件源安裝 `tuxedo-drivers`，或自 [tuxedocomputers/tuxedo-drivers](https://gitlab.com/tuxedocomputers/development/packages/tuxedo-drivers) 透過 DKMS 編譯安裝<br>**Arch**：`yay -S tuxedo-drivers-dkms`<br>**載入**：`sudo modprobe tuxedo_io`<br>*（若已開啟 Secure Boot，須為 DKMS 模組完成 MOK 簽章。）* |
| **AMD PBO / Curve Optimizer / RSMU** | `ryzen_smu` 核心模組（`/sys/kernel/ryzen_smu_drv/`） | 自 [ryzen_smu](https://github.com/leogx9r/ryzen_smu) 編譯安裝 DKMS 模組*（9955HX3D 等 Zen 5／Granite Ridge 處理器請使用支援 Zen 5 之 `v0.1.7+` 或社群 Zen 5 分支）*：<br>`sudo modprobe ryzen_smu`<br>`echo ryzen_smu \| sudo tee /etc/modules-load.d/ryzen_smu.conf` |
| **AMD STAPM / Fast / Slow 備援** | `ryzenadj`*（選用，缺少 `ryzen_smu` 時的備援路徑）* | **Ubuntu/Debian**：自 [FlyGoat/RyzenAdj](https://github.com/FlyGoat/RyzenAdj) 編譯安裝<br>**Arch**：`yay -S ryzenadj-git` |
| **NVIDIA RTX 功耗牆與鎖頻監控** | NVIDIA 專有驅動程式 + `nvidia-smi` | **Ubuntu**：`sudo ubuntu-drivers install`<br>**Fedora**：`sudo dnf install akmod-nvidia`<br>**Arch**：`sudo pacman -S nvidia-dkms nvidia-utils` |
| **外接藍牙水冷機控制（BLE）** | `bluez` 藍牙服務 | **Ubuntu/Debian**：`sudo apt install bluez`<br>**Fedora**：`sudo dnf install bluez`<br>**Arch**：`sudo pacman -S bluez`<br>**啟用**：`sudo systemctl enable --now bluetooth` |
| **系統電源設定檔** | `power-profiles-daemon` | **Ubuntu/Debian**：`sudo apt install power-profiles-daemon`<br>**啟用**：`sudo systemctl enable --now power-profiles-daemon` |
| **鍵盤／上蓋 Logo／前置燈條 RGB** | ITE USB HID（`048d:600b`、`048d:7001`）+ udev 規則 | `.deb` 與 `./setup.sh` 已自動內建 `99-revo-ctrl.rules` 權限規則。 |
| **顯示器更新率、亮度與觸控板** | 桌面合成器原生工具 | KDE Plasma（`kscreen-doctor`／KWin）、GNOME（`Mutter.DisplayConfig`／GSettings）或 X11（`xrandr`／`xinput`）。 |
| **GNOME 系統匣圖示** | AppIndicator 擴充功能*（僅原生 GNOME 需要）* | **Ubuntu**：`sudo apt install gnome-shell-extension-appindicator`（Ubuntu Desktop 預設已啟用；其他原生 GNOME 發行版請於擴充功能管理員開啟）。 |

---

## 全部元件功能介紹

### 1. 頂部工具列、即時總覽卡片與快速預設集
![即時總覽與預設集列](docs/screenshots/card-overview.png)
- **頂部工具列**：顯示即時 CPU 溫度與時脈徽章、檢視切換（**Compact / Full / Tasks**）、最小化、**深色／淺色**主題切換、**EN / 中文**語系切換及關閉至系統匣按鈕。
- **即時 KPI 總覽卡**：內建 60 秒 Cairo 即時折線圖，涵蓋 **CPU 溫度**、**CPU 負載與記憶體**、**RTX 獨顯**（支援按需開關與手動更新，避免無故喚醒休眠中的獨立顯示卡）以及 **散熱／電池／USB-C PD 供電**狀態。
- **預設集列（Presets）**：可將目前的 CPU、GPU、風扇與燈效參數儲存為自訂預設集（`+ Save`），一鍵切換多種使用情境，並支援快速刪除。

### 2. 精簡模式（Compact，`revo-ctrl --compact`）
<p align="center">
  <img src="docs/screenshots/compact.png" alt="精簡模式檢視" width="400" />
</p>

寬度約 490px 的輕量單欄控制面板，適合日常快速切換：環形 KPI 儀表（CPU、GPU、記憶體、電池）、一鍵預設集、電源設定檔、CPU 渦輪加速與電池限頻、最高時脈滑桿、PBO 快速 CO、螢幕亮度／更新率、風扇與水冷快速控制及 RGB 燈效開關。

### 3. 電源與 CPU 調校（Power & CPU）
<p align="center">
  <img src="docs/screenshots/card-power-cpu.png" alt="電源與 CPU 調校卡片" width="540" />
</p>

- 一鍵切換系統 **電源模式**（省電 `Saver`／平衡 `Balanced`／高效能 `Perf`）。
- 開關 **CPU Boost（渦輪加速）** 與 **電池模式限制加速（Bat Turbo）**（使用電池時自動關閉渦輪加速省電，接上電源自動恢復）。
- 細部調整 **最低／最高 CPU 時脈**、**頻率調控器（Governor）** 與 **效能偏好（EPP）**。
- 展開 **CPU Scope, `amd_pstate` & SMU Limits** 可調整單一 Policy／全核作用域、`amd_pstate` 模式與 STAPM／Fast／Slow／Tctl 溫度牆限制。
- 在 **Power & CPU** 的摺疊區拖曳 **PL1 / PL2 / PL Peak**，再按 **套用**。原生 RAPL 依 CPU 封裝（package-0）的長期、短期和峰值限制配對，缺少的項目會停用。AMD 機型請先開啟 **AMD SMU**，三項分別調整 STAPM、Slow PPT 和 Fast PPT，名稱代表相似用途，並非 Intel 暫存器。唯寫介面顯示上次確認的設定，未知值顯示「—」。開關只解鎖編輯，關閉不會還原韌體預設值。

### 4. AMD PBO 與 Curve Optimizer 降壓超頻（AMD PBO & CO）
<p align="center">
  <img src="docs/screenshots/card-pbo.png" alt="AMD PBO 與 Curve Optimizer 卡片" width="540" />
</p>

- 直接透過 `/sys/kernel/ryzen_smu_drv/rsmu_cmd` 讀寫 SMU 暫存器，並執行**實際回讀驗證**（不盲信驅動程式單純回傳碼）。
- 支援 **全核 CO（All-Core CO）** 快速檔位（`0`、`-10`、`-15`、`-20`、`-25`、`-30` 與步進微調）、**批次設定（Set Multiple）**，以及依 **CCD0（`C0–C7`）**／**CCD1（`C8–C15`）** 分組的**逐核心精細調校（Per-Core CO）**。
- 支援 **FMax 最高加速頻率偏移（MHz）**、**PBO Scalar** 以及 **RSMU 功耗／電流牆（PPT / TDC / EDC）**，提供 `Read`（讀取）、`Reset 0`（歸零）、`Discard`（捨棄修改）與 `Apply PBO`（套用）。
- 依處理器架構自動限制安全範圍（如 Zen 3/3+ 為 `-30..+30`，Zen 4/5 為 `-50..+30`）。

### 5. 內建風扇控制與 EC 校準（Built-in Fans）
<p align="center">
  <img src="docs/screenshots/card-fans.png" alt="內建風扇控制與曲線編輯器" width="540" />
</p>

- TUXEDO 機型的**軟體自動**依所選風扇的均衡曲線調速。首次接管後，在**軟體自動**、**自訂曲線**和**手動定速**之間切換可沿用驅動程式的風扇表。從 **BIOS 自動**重新接管時，可能需要數秒重建風扇表。
- 支援 **CPU 風扇** 與 **GPU 風扇** 獨立曲線編輯，可自由指定 **測溫來源（CPU / GPU）**、滑鼠拖曳曲線節點、即時溫度準星及一鍵曲線模板（**Quiet / Balanced / Performance**）。
- 具備 udev 權限時，RevoCtrl 可直接使用 `/dev/tuxedo_io`。TUXEDO 的兩路風扇共用接管開關。首次切換至手動或曲線模式時，另一顆風扇會依自身溫度執行 **Balanced** 曲線，之後可獨立調整。GPU 曲線使用 EC 回報的獨顯溫度。缺少所需溫度或寫入失敗時，程式會嘗試將兩路一併交還韌體。
- **BIOS 自動** 同時套用至兩路風扇。顯示「恢復中」時，韌體仍在接手。背景服務正常結束時會嘗試還原控制權，異常中止後則須等下次開啟風扇控制工作階段，程式才能依還原記錄重試。
- 展開 **EC Calibration (Advanced)** 可檢視／套用由 root 擁有的 `/etc/revo-ctrl/fan-ec` 進階 EC 校準設定。

### 6. 外接藍牙水冷控制（External Liquid Cooler）
<p align="center">
  <img src="docs/screenshots/card-cooler.png" alt="外接水冷控制卡片" width="540" />
</p>

- 支援相容藍牙水冷機（如機械革命冰河／LCT22002 系列）的自動掃描（`Scan`）、一鍵連線（`Connect`）與 **自動重連（Auto-Reconnect）**。
- 可獨立控制 **水泵電壓檔位**（`7V / 8V / 11V / 12V / Off`）、**水泵 PWM**、**冷排風扇**（手動或依 CPU/GPU 溫度曲線運作）與 **水箱／冷排 RGB 燈效**，並內建水流異常保護機制。

### 7. NVIDIA RTX 顯示卡控制（NVIDIA RTX GPU）
<p align="center">
  <img src="docs/screenshots/card-gpu.png" alt="NVIDIA RTX 顯示卡控制卡片" width="540" />
</p>

- 支援動態調整 **獨顯功耗牆（Power Limit W）**（具備背景持續功耗維護）、切換 **Persist（持久模式）**，以及展開設定 **核心時脈範圍鎖定（Clock Lock / Core Range）** 與 **顯示記憶體時脈鎖定（Memory Clock Lock）**。

### 8. 顯示器與輸入裝置（Display & Input）
<p align="center">
  <img src="docs/screenshots/card-display.png" alt="顯示器與輸入裝置卡片" width="540" />
</p>

- 支援多螢幕切換、平滑調整 **螢幕亮度**、一鍵切換 **螢幕更新率**（例如 `60 Hz`／`240 Hz`／`300 Hz`）以及快速開關 **觸控板（Touchpad）**，相容 KDE Plasma、GNOME、Cinnamon/MATE 與 X11。

### 9. RGB 燈效控制（Lighting）
<p align="center">
  <img src="docs/screenshots/card-lighting.png" alt="RGB 燈效控制卡片" width="540" />
</p>

- 直接透過 USB HID 偵測 ITE 8291/8233 控制器（`048d:600b`、`048d:7001`，適用於搭載同款 ITE 控制器之機械革命／同方／Uniwill 模具），支援 **鍵盤背光（Keyboard）**、**上蓋 Logo（Lid Logo）** 與 **前置燈條（Front Light Bar）** 分區設定。
- 提供亮度調整、**10 餘種燈效**（恆亮、呼吸、波浪、按鍵觸發、彩虹、漣漪、跑馬燈、雨滴、極光、煙火、關閉）、預設色票以及 **速度與方向** 調整。

### 10. 核心感測器面板（Kernel Sensors）
![核心感測器面板](docs/screenshots/card-sensors.png)
- 支援關鍵字搜尋篩選所有 Linux `hwmon` 即時感測器讀數（包含 `acpitz`、`k10temp` `Tctl`/`Tccd1`/`Tccd2`、`amdgpu`、NVMe 固態硬碟、DDR5 記憶體 `spd5118`、無線網卡溫度等）。

### 11. 外觀、行為與系統匣設定（Appearance & Behavior）
![外觀與行為設定卡片](docs/screenshots/card-appearance.png)
- 可調整 **主題（深色／淺色／跟隨系統）**、**強調色**、**介面語言（跟隨系統／English／简体中文）**、**更新間隔（`1s–10s`）**、**預設啟動檢視** 與 **關閉至系統匣（Close to Tray）**——關閉視窗後 UI 行程完全結束（**介面 0 MB 記憶體佔用**），背景系統匣與曲線服務僅佔約 5 MB 記憶體。

### 12. 工作與硬體監控檢視（Tasks，`revo-ctrl --monitor`）
![工作與硬體監控檢視](docs/screenshots/tasks.png)
內建四個監控分頁：
- **Apps（已開啟應用程式）**：依桌面應用程式分組呈現 CPU／記憶體／執行緒用量，支援 `End App`、`Force Kill` 與右鍵調整排程優先權（`--renice`，支援 `-10` 至 `+19`）。
- **Processes（完整處理程序樹）**：支援即時搜尋、排序、結束行程與調整優先權。
- **Performance（即時效能）**：呈現 CPU、記憶體（Cache/Buf/Swap）、GPU（VRAM/時脈/功耗）、全邏輯核心逐執行緒長條圖（**Logical Cores**）、**網路流量** 與 **磁碟儲存讀寫** 即時折線圖。
- **Hardware（硬體資訊）**：顯示系統／BIOS、CPU 拓撲與快取、**CCD0／CCD1 即時核心頻率與核心 PBO 回讀狀態**、`ryzen_smu_drv` 版本、顯示卡、記憶體與儲存裝置明細。

---

## 詳細使用方法與安全注意事項

> **注意**　CPU、GPU、SMU 及 PBO 的調校草稿須點擊 **Apply** 或 **Apply PBO** 才會寫入。內建風扇的模式、手動占空比及啟用中的曲線會隨編輯自動套用。

### 建議日常操作流程
1. **啟動與檢視切換**：從應用程式選單／Dock 開啟 **RevoCtrl**，或於終端機執行 `revo-ctrl`。按 **`Ctrl+M`** 切換精簡與完整檢視，按 **`F5`** 手動重新整理硬體狀態。
2. **檢查已儲存的調校設定**。背景服務啟動時會嘗試還原 `tuning-last.json` 中的設定。重新開啟視窗只會重新整理調校狀態。修改草稿後，可在底部待套用變更列點擊 **Apply** 確認，或點擊 **Discard** 捨棄變更。
3. **建立情境預設集**：建議為日常文書、安靜續航、高效能遊戲／外接水冷各存一組預設集，一鍵切換最為省心。
4. **常駐於系統匣**：設定好風扇與水冷曲線後直接關閉主視窗即可，`revo-ctrl-daemon` 會以極低記憶體在背景持續維持溫控曲線與電池加速策略。

### 快捷鍵與命令列
- `Ctrl+M` — 切換 **Compact（精簡）** 與 **Full（完整）** 檢視
- `F5` — 重新整理 CPU／GPU／感測器狀態
- `Ctrl+Q` / 關閉視窗 — 縮至系統匣（GUI 佔用 0 MB 記憶體）
- `revo-ctrl` / `revo-ctrl --compact` / `revo-ctrl --full` / `revo-ctrl --monitor` / `revo-ctrl --daemon-only` / `revo-ctrl --hw --help`

### 重要注意事項與風險聲明
> **警告 — 硬體調校風險**  
> RevoCtrl 會直接寫入 Linux sysfs、NVIDIA `nvidia-smi`、AMD SMU 信箱與筆電 EC／風扇暫存器。不當參數可能導致系統當機、過熱降頻甚至資料毀損，請自行承擔使用風險。

- **不建議長期使用極端參數運作電腦**：請勿長期維持過於激進的 PBO 負壓偏移（例如 `-30` 至 `-50`）、長期鎖定極限高頻／滿載功耗牆，或在重負載下將風扇手動鎖定在過低轉速。長期處於極端參數不僅會加速硬體老化，亦可能造成隱性的系統不穩。
- **PBO / Curve Optimizer 請循序漸進**：建議以 `-5` 或 `-10` 為單位逐步微調，每次調整後皆進行單核加速與全核高負載穩定性測試（如 `CoreCycler`、`y-cruncher`、`mprime`）。過度降壓常在滿載時看似正常，卻在輕載或待機切頻時突然重開機或發生靜默運算錯誤。調校前請先備份重要資料；如遇不穩可點擊 **`Reset 0`** 或重新開機恢復預設。
- **務必確保足夠散熱**：自訂風扇曲線請確保在 `75–85°C` 以上具備足夠轉速；高負載使用外接水冷時，切勿將水泵設為 `Off` 或過低電壓，並注意水流狀態。
- **避免同時執行衝突的硬體控制服務**：請勿同時執行多套風扇控制軟體（例如同時啟用 TUXEDO Control Center 與 RevoCtrl，或同時執行兩個 `revo-ctrl-daemon`），否則雙方的 EC 保活輪詢會互相搶奪控制權，造成風扇轉速約每 0.5 秒來回震盪。

---

## 從原始碼建置

於原始碼目錄直接執行 `./setup.sh`，腳本會自動安裝建置工具（`build-essential`、`cmake`、`pkg-config`、`libwayland-dev`、`wayland-protocols`、`libwayland-bin`、`libxkbcommon-dev`、`libcairo2-dev`、`libfreetype-dev`、`libharfbuzz-dev`、`libfontconfig1-dev`、`libx11-dev`、`libdbus-1-dev`、`librsvg2-dev`、`cargo`、`rustc`）、編譯 release 執行檔並完成系統安裝與授權規則設定。

自行打包多發行版安裝檔（`.deb`、`.run`、`.tar.gz`、`SHA256SUMS.txt`）：

```bash
chmod +x setup.sh uninstall.sh packaging/revo-ctrl packaging/build-release-packs.sh packaging/polkit/install.sh
./packaging/build-release-packs.sh releases
```

僅安裝至個人目錄（`~/.local/opt/revo-ctrl`，不更動 `/usr/local`）：

```bash
./packaging/install-local.sh
sudo sh packaging/polkit/install.sh --local
```

---

## 授權條款與致謝

- 本專案依 **[GPL-3.0-only](LICENSE)** 開源授權條款釋出（依 **「現狀（AS IS）」** 提供，不附帶任何明示或默示保證）。
- **上游基礎專案**：衍生改良自 **[leychan](https://github.com/leychan)** 所開發之 **[RevoPanel](https://github.com/leychan/revo-panel)**（`GPL-3.0-only`）。
- **UI 設計與硬體協定／驅動參考致謝**：
  - **[OpenRevo](https://github.com/faintonce/open-revo)**（作者：**[faintonce](https://github.com/faintonce)**，UI 設計與硬體協定參考）
  - **[iteglow](https://github.com/JeanElsner/iteglow)**（作者：**JeanElsner**）
  - **[TUXEDO Control Center](https://github.com/tuxedocomputers/tuxedo-control-center)** 與 **[tuxedo-drivers](https://gitlab.com/tuxedocomputers/development/packages/tuxedo-drivers)**（作者：**TUXEDO Computers**）
  - **[ryzen_smu](https://github.com/leogx9r/ryzen_smu)**（作者：**Leonardo Gates / `leogx9r`**）
