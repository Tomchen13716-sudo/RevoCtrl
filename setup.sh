#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
APP_NAME="RevoCtrl"
INSTALL_LIBEXEC="/usr/local/libexec/revo-ctrl"
INSTALL_BIN="/usr/local/bin/revo-ctrl"
DESKTOP_DIR="/usr/local/share/applications"
ICON_DIR="/usr/local/share/icons/hicolor/scalable/apps"
UDEV_RULE_DST="/etc/udev/rules.d/99-revo-ctrl.rules"

AUTO_YES=0
WITH_AUTH=1
FORCE_SOURCE=0

usage() {
    cat <<'EOF'
RevoCtrl Guided Linux Setup

Usage:
  ./setup.sh [options]

Options:
  -y, --yes       Non-interactive install (accept recommended defaults)
      --no-auth   Install app without passwordless polkit/udev authorization
      --source    Build from source even if prebuilt binaries exist
  -h, --help      Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        -y|--yes) AUTO_YES=1 ;;
        --no-auth) WITH_AUTH=0 ;;
        --source) FORCE_SOURCE=1 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "Unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
    shift
done

info() { printf '\033[1;34m==>\033[0m %s\n' "$*"; }
ok()   { printf '\033[1;32m[ok]\033[0m %s\n' "$*"; }
warn() { printf '\033[1;33m[warn]\033[0m %s\n' "$*"; }
err()  { printf '\033[1;31m[err]\033[0m %s\n' "$*" >&2; }

ask_yes_no() {
    local prompt="$1"
    local default="$2" # Y or N
    if (( AUTO_YES )); then
        [[ "$default" == "Y" ]]
        return
    fi
    local hint="[Y/n]"
    [[ "$default" == "N" ]] && hint="[y/N]"
    local reply
    read -r -p "$prompt $hint " reply || reply=""
    reply="${reply:-$default}"
    [[ "$reply" =~ ^[Yy]$ ]]
}

if [[ $EUID -eq 0 ]]; then
    REAL_USER="${SUDO_USER:-}"
else
    REAL_USER="$(id -un)"
fi

REAL_HOME=""
if [[ -n "$REAL_USER" && "$REAL_USER" != "root" ]]; then
    REAL_HOME="$(getent passwd "$REAL_USER" | cut -d: -f6 || true)"
fi

as_root() {
    if [[ $EUID -eq 0 ]]; then
        "$@"
    else
        sudo "$@"
    fi
}

as_user() {
    if [[ $EUID -eq 0 && -n "$REAL_USER" && "$REAL_USER" != "root" ]]; then
        sudo -u "$REAL_USER" "$@"
    else
        "$@"
    fi
}

echo ""
echo "========================================"
echo "  $APP_NAME — Guided Setup & Authorization"
echo "========================================"
echo ""

# 1. System preflight
if [[ "$(uname -m)" != "x86_64" ]]; then
    err "RevoCtrl currently supports x86_64 Linux only (detected: $(uname -m))."
    exit 1
fi

PKG_MGR=""
if command -v apt-get >/dev/null 2>&1 && command -v dpkg-query >/dev/null 2>&1; then
    PKG_MGR="apt"
elif command -v pacman >/dev/null 2>&1; then
    PKG_MGR="pacman"
elif command -v dnf >/dev/null 2>&1; then
    PKG_MGR="dnf"
elif command -v zypper >/dev/null 2>&1; then
    PKG_MGR="zypper"
else
    warn "No supported package manager (apt/pacman/dnf/zypper) detected; dependencies must already be installed."
fi

HAS_PREBUILT=0
HAS_SOURCE=0
HAS_BUNDLE=0
if [[ -x "$ROOT_DIR/bin/revo-ctrl-daemon" && -x "$ROOT_DIR/bin/revo-ctrl-hw" && -x "$ROOT_DIR/bin/revo-ctrl-ui" ]]; then
    HAS_PREBUILT=1
fi
if [[ -x "$ROOT_DIR/lib/ld-linux-x86-64.so.2" && -x "$ROOT_DIR/revo-ctrl-daemon" && -x "$ROOT_DIR/revo-ctrl-ui" && -x "$ROOT_DIR/revo-ctrl-hw" ]]; then
    HAS_BUNDLE=1
fi
if [[ -f "$ROOT_DIR/Cargo.toml" && -f "$ROOT_DIR/ui/CMakeLists.txt" ]]; then
    HAS_SOURCE=1
fi

MODE=""
if (( ! FORCE_SOURCE && HAS_PREBUILT )); then
    MODE="prebuilt"
elif (( HAS_SOURCE )); then
    MODE="source"
else
    err "Neither prebuilt binaries (bin/) nor source files (Cargo.toml) were found in $ROOT_DIR."
    exit 1
fi

if [[ "$MODE" == "prebuilt" && $HAS_BUNDLE -eq 0 ]]; then
    GLIBC_VER="$(ldd --version 2>/dev/null | head -n1 | grep -oE '[0-9]+\.[0-9]+$' || echo "0.0")"
    if [[ "$(printf '%s\n' "2.39" "$GLIBC_VER" | sort -V | head -n1)" != "2.39" ]]; then
        warn "Prebuilt binaries require glibc >= 2.39 (detected glibc $GLIBC_VER)."
        if (( HAS_SOURCE )); then
            info "Switching automatically to source build for this Linux environment."
            MODE="source"
        else
            err "Prebuilt binaries are incompatible with this system and source files are absent."
            exit 1
        fi
    fi
fi

ADMIN_GROUP="sudo"
for g in sudo admin wheel; do
    if getent group "$g" >/dev/null 2>&1; then
        ADMIN_GROUP="$g"
        break
    fi
done

if (( WITH_AUTH )) && [[ -n "$REAL_USER" ]] && ! id -nG "$REAL_USER" | tr ' ' '\n' | grep -qxE 'sudo|admin|wheel'; then
    warn "User '$REAL_USER' is not in sudo/admin/wheel."
    warn "Automatic passwordless authorization applies to active local admin users."
fi

info "Install mode: $MODE -> $INSTALL_LIBEXEC"
info "Target launcher: $INSTALL_BIN"
if (( WITH_AUTH )); then
    info "Authorization: Automatic polkit + udev rules for active '$ADMIN_GROUP' users"
else
    info "Authorization: Base polkit policy only (prompts for password)"
fi
echo ""

if ! ask_yes_no "Proceed with installation?" "Y"; then
    echo "Cancelled."
    exit 0
fi

# 2. Check & install system dependencies
install_deps_apt() {
    local pkgs=(libwayland-client0 libwayland-cursor0 libxkbcommon0 libcairo2 libfreetype6 libharfbuzz0b libfontconfig1 libx11-6 libdbus-1-3 librsvg2-2)
    if apt-cache show pkexec >/dev/null 2>&1 && apt-cache show polkitd >/dev/null 2>&1; then
        pkgs+=(pkexec polkitd)
    else
        pkgs+=(policykit-1)
    fi
    if [[ "$MODE" == "source" ]]; then
        pkgs+=(build-essential cmake pkg-config libwayland-dev wayland-protocols libwayland-bin libxkbcommon-dev libcairo2-dev libfreetype-dev libharfbuzz-dev libx11-dev libdbus-1-dev librsvg2-dev)
        if apt-cache show libfontconfig-dev >/dev/null 2>&1; then
            pkgs+=(libfontconfig-dev)
        else
            pkgs+=(libfontconfig1-dev)
        fi
    fi
    local missing=()
    for p in "${pkgs[@]}"; do
        if ! dpkg-query -W -f='${Status}\n' "$p" 2>/dev/null | grep -qx "install ok installed"; then
            missing+=("$p")
        fi
    done
    if (( ${#missing[@]} > 0 )); then
        info "Installing missing packages via apt: ${missing[*]}"
        as_root apt-get update
        as_root apt-get install -y --no-install-recommends "${missing[@]}"
    else
        ok "All required apt packages are already installed."
    fi
}

install_deps_pacman() {
    local pkgs=(wayland libxkbcommon cairo freetype2 harfbuzz fontconfig libx11 dbus librsvg polkit)
    [[ "$MODE" == "source" ]] && pkgs+=(base-devel cmake pkgconf wayland-protocols)
    local missing=()
    for p in "${pkgs[@]}"; do
        pacman -Qi "$p" >/dev/null 2>&1 || missing+=("$p")
    done
    if (( ${#missing[@]} > 0 )); then
        info "Installing missing packages via pacman: ${missing[*]}"
        as_root pacman -Sy --needed --noconfirm "${missing[@]}"
    else
        ok "All required pacman packages are already installed."
    fi
}

install_deps_dnf() {
    local pkgs=(wayland-client wayland-cursor libxkbcommon cairo freetype harfbuzz fontconfig libX11 dbus-libs librsvg2 polkit)
    [[ "$MODE" == "source" ]] && pkgs+=(gcc-c++ cmake pkgconf-pkg-config wayland-devel wayland-protocols-devel libxkbcommon-devel cairo-devel freetype-devel harfbuzz-devel fontconfig-devel libX11-devel dbus-devel librsvg2-devel)
    local missing=()
    for p in "${pkgs[@]}"; do
        rpm -q "$p" >/dev/null 2>&1 || missing+=("$p")
    done
    if (( ${#missing[@]} > 0 )); then
        info "Installing missing packages via dnf: ${missing[*]}"
        as_root dnf install -y "${missing[@]}"
    else
        ok "All required dnf packages are already installed."
    fi
}

install_deps_zypper() {
    local pkgs=(libwayland-client0 libwayland-cursor0 libxkbcommon0 libcairo2 libfreetype6 libharfbuzz0 fontconfig libX11-6 libdbus-1-3 librsvg-2-2 polkit)
    [[ "$MODE" == "source" ]] && pkgs+=(gcc-c++ cmake pkg-config wayland-devel wayland-protocols-devel libxkbcommon-devel cairo-devel freetype2-devel harfbuzz-devel fontconfig-devel libX11-devel dbus-1-devel librsvg-devel)
    local missing=()
    for p in "${pkgs[@]}"; do
        rpm -q "$p" >/dev/null 2>&1 || missing+=("$p")
    done
    if (( ${#missing[@]} > 0 )); then
        info "Installing missing packages via zypper: ${missing[*]}"
        as_root zypper --non-interactive install --no-recommends "${missing[@]}"
    else
        ok "All required zypper packages are already installed."
    fi
}

# Bundled runtime ships the shared libraries/GUI stack, but pkexec and the
# polkit daemon are host system services and must still be checked separately.
install_auth_deps() {
    local p
    local pkgs=()
    case "$PKG_MGR" in
        apt)
            if apt-cache show pkexec >/dev/null 2>&1 && apt-cache show polkitd >/dev/null 2>&1; then
                pkgs=(pkexec polkitd)
            else
                pkgs=(policykit-1)
            fi
            ;;
        pacman|dnf|zypper) pkgs=(polkit) ;;
        *) return 0 ;;
    esac
    local missing=()
    case "$PKG_MGR" in
        apt)
            for p in "${pkgs[@]}"; do
                dpkg-query -W -f='${Status}\n' "$p" 2>/dev/null | grep -qx "install ok installed" || missing+=("$p")
            done
            if (( ${#missing[@]} > 0 )); then
                info "Installing missing system authorization packages via apt: ${missing[*]}"
                as_root apt-get update
                as_root apt-get install -y --no-install-recommends "${missing[@]}"
            else
                ok "System authorization packages (pkexec/polkit) are already installed."
            fi
            ;;
        pacman)
            for p in "${pkgs[@]}"; do
                pacman -Qi "$p" >/dev/null 2>&1 || missing+=("$p")
            done
            if (( ${#missing[@]} > 0 )); then
                info "Installing missing system authorization packages via pacman: ${missing[*]}"
                as_root pacman -Sy --needed --noconfirm "${missing[@]}"
            else
                ok "System authorization packages (polkit/pkexec) are already installed."
            fi
            ;;
        dnf)
            for p in "${pkgs[@]}"; do
                rpm -q "$p" >/dev/null 2>&1 || missing+=("$p")
            done
            if (( ${#missing[@]} > 0 )); then
                info "Installing missing system authorization packages via dnf: ${missing[*]}"
                as_root dnf install -y "${missing[@]}"
            else
                ok "System authorization packages (polkit) are already installed."
            fi
            ;;
        zypper)
            for p in "${pkgs[@]}"; do
                rpm -q "$p" >/dev/null 2>&1 || missing+=("$p")
            done
            if (( ${#missing[@]} > 0 )); then
                info "Installing missing system authorization packages via zypper: ${missing[*]}"
                as_root zypper --non-interactive install --no-recommends "${missing[@]}"
            else
                ok "System authorization packages (polkit) are already installed."
            fi
            ;;
    esac
}

if [[ "$MODE" == "prebuilt" && $HAS_BUNDLE -eq 1 ]]; then
    ok "Bundled runtime (glibc, libraries, fonts) detected; skipping system library packages."
    install_auth_deps
    if ! command -v pkexec >/dev/null 2>&1; then
        warn "pkexec is still missing; install pkexec/polkit before using elevated hardware controls."
    fi
else
    case "$PKG_MGR" in
        apt) install_deps_apt ;;
        pacman) install_deps_pacman ;;
        dnf) install_deps_dnf ;;
        zypper) install_deps_zypper ;;
    esac
fi

# 3. Prepare binaries (verify prebuilt or compile from source)
if [[ "$MODE" == "source" ]]; then
    # Preserve user's rustup toolchain even if invoked under sudo
    for cargo_bin in "${REAL_HOME:+$REAL_HOME/.cargo/bin}" "$HOME/.cargo/bin"; do
        if [[ -d "$cargo_bin" && ":$PATH:" != *":$cargo_bin:"* ]]; then
            PATH="$cargo_bin:$PATH"
        fi
    done
    rustc_ok() {
        command -v cargo >/dev/null 2>&1 && command -v rustc >/dev/null 2>&1 || return 1
        local ver
        ver="$(rustc --version 2>/dev/null | awk '{print $2}' || echo "0.0.0")"
        [[ "$(printf '%s\n' "1.82.0" "$ver" | sort -V | head -n1)" == "1.82.0" ]]
    }
    if ! rustc_ok; then
        case "$PKG_MGR" in
            pacman) as_root pacman -Sy --needed --noconfirm rust ;;
            dnf) as_root dnf install -y cargo rust ;;
            zypper) as_root zypper --non-interactive install cargo rust ;;
        esac
    fi
    if ! rustc_ok; then
        if command -v rustup >/dev/null 2>&1; then
            info "Updating Rust toolchain via rustup..."
            as_user env PATH="$PATH" rustup toolchain install stable >/dev/null 2>&1 || true
            as_user env PATH="$PATH" rustup default stable >/dev/null 2>&1 || true
        elif [[ -n "$REAL_HOME" ]] && command -v curl >/dev/null 2>&1 && ask_yes_no "Rust >= 1.82 is required to build from source. Install rustup toolchain for $REAL_USER?" "Y"; then
            curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | as_user sh -s -- -y
            PATH="$REAL_HOME/.cargo/bin:$PATH"
        fi
    fi
    if ! rustc_ok; then
        err "Rust >= 1.82 (cargo + rustc) is required for source builds. Install via https://rustup.rs and re-run ./setup.sh."
        exit 1
    fi
    info "Building Rust daemon & hardware helper (release)..."
    (cd "$ROOT_DIR" && (cargo build --release --locked --offline || cargo build --release --locked))
    info "Building native Wayland/X11 Cairo C++20 UI (release)..."
    cmake -B "$ROOT_DIR/ui/build" -S "$ROOT_DIR/ui" -DCMAKE_BUILD_TYPE=Release >/dev/null
    cmake --build "$ROOT_DIR/ui/build" -j
    BIN_DAEMON="$ROOT_DIR/target/release/revo-ctrl-daemon"
    BIN_HW="$ROOT_DIR/target/release/revo-ctrl-hw"
    BIN_UI="$ROOT_DIR/ui/build/revo-ctrl-ui"
elif [[ $HAS_BUNDLE -eq 1 ]]; then
    # Wrappers at the pack root load bin/<name> through the bundled glibc.
    BIN_DAEMON="$ROOT_DIR/revo-ctrl-daemon"
    BIN_HW="$ROOT_DIR/revo-ctrl-hw"
    BIN_UI="$ROOT_DIR/revo-ctrl-ui"
else
    BIN_DAEMON="$ROOT_DIR/bin/revo-ctrl-daemon"
    BIN_HW="$ROOT_DIR/bin/revo-ctrl-hw"
    BIN_UI="$ROOT_DIR/bin/revo-ctrl-ui"
fi

verify_binary() {
    local b="$1"
    if [[ "$MODE" == "prebuilt" && $HAS_BUNDLE -eq 1 ]]; then
        "$b" --help >/dev/null 2>&1
    else
        ! ldd "$b" 2>&1 | grep -q "not found" && "$b" --help >/dev/null 2>&1
    fi
}
for b in "$BIN_DAEMON" "$BIN_HW" "$BIN_UI"; do
    if ! verify_binary "$b"; then
        if [[ "$MODE" == "prebuilt" && $HAS_SOURCE -eq 1 ]]; then
            warn "Prebuilt $(basename "$b") is incompatible with host runtime libraries; retrying from source..."
            retry_args=(--source)
            (( AUTO_YES )) && retry_args+=(--yes)
            (( ! WITH_AUTH )) && retry_args+=(--no-auth)
            exec "$0" "${retry_args[@]}"
        fi
        err "Runtime verification failed for $(basename "$b"):"
        if [[ "$MODE" != "prebuilt" || $HAS_BUNDLE -eq 0 ]]; then
            ldd "$b" | grep "not found" >&2 || true
        fi
        exit 1
    fi
done
ok "Verified binary runtime libraries."

# 4. Stop existing instances & install system-wide
# Bundled builds run through our glibc loader, so comm/exe is ld-linux rather
# than revo-ctrl-*. Match only the process entry (argv[0] for native binaries,
# or the loader's real-ELF argument), never arbitrary argument values.
revo_procs() {
    local p a0 a1 a2 a3
    for p in /proc/[0-9]*; do
        [ -r "$p/cmdline" ] || continue
        a0="" a1="" a2="" a3=""
        { IFS= read -r -d '' a0 && IFS= read -r -d '' a1 && IFS= read -r -d '' a2 && IFS= read -r -d '' a3; } < "$p/cmdline" 2>/dev/null || true
        if [[ "$a0" == "$INSTALL_LIBEXEC/revo-ctrl-daemon" || "$a0" == "$INSTALL_LIBEXEC/revo-ctrl-ui" ]] \
           || { [[ "$a0" == */ld-linux-x86-64.so.2 && "$a1" == "--library-path" ]] \
                && [[ "$a3" == "$INSTALL_LIBEXEC/bin/revo-ctrl-daemon" || "$a3" == "$INSTALL_LIBEXEC/bin/revo-ctrl-ui" ]]; }; then
            echo "${p##*/}"
        fi
    done
}
if [[ -n "$(revo_procs)" ]]; then
    info "Stopping running RevoCtrl instances before upgrading..."
    for pid in $(revo_procs); do kill "$pid" 2>/dev/null || true; done
    sleep 0.5
fi

LAUNCHER_SRC="$ROOT_DIR/packaging/revo-ctrl"
[[ -f "$LAUNCHER_SRC" ]] || LAUNCHER_SRC="$ROOT_DIR/bin/revo-ctrl"
info "Installing RevoCtrl binaries to $INSTALL_LIBEXEC ..."
as_root install -d -m 0755 "$INSTALL_LIBEXEC" /usr/local/bin "$DESKTOP_DIR" "$ICON_DIR"
if [[ "$MODE" == "prebuilt" && $HAS_BUNDLE -eq 1 ]]; then
    info "Installing bundled runtime (loader, libraries, fonts)..."
    as_root rm -rf "$INSTALL_LIBEXEC/lib" "$INSTALL_LIBEXEC/bin" "$INSTALL_LIBEXEC/fonts" "$INSTALL_LIBEXEC/etc"
    as_root install -d -m 0755 "$INSTALL_LIBEXEC/lib" "$INSTALL_LIBEXEC/bin" "$INSTALL_LIBEXEC/fonts" "$INSTALL_LIBEXEC/etc/fonts"
    for f in "$ROOT_DIR"/lib/*; do
        [[ -f "$f" ]] || continue
        mode=0644
        [[ "$(basename "$f")" == ld-linux-x86-64.so.2 ]] && mode=0755
        as_root install -o root -g root -m "$mode" "$f" "$INSTALL_LIBEXEC/lib/$(basename "$f")"
    done
    for f in "$ROOT_DIR"/fonts/*; do
        [[ -f "$f" ]] || continue
        as_root install -o root -g root -m 0644 "$f" "$INSTALL_LIBEXEC/fonts/$(basename "$f")"
    done
    as_root install -o root -g root -m 0644 "$ROOT_DIR/etc/fonts/fonts.conf" "$INSTALL_LIBEXEC/etc/fonts/fonts.conf"
    as_root install -o root -g root -m 0755 "$ROOT_DIR/bin/revo-ctrl-daemon" "$INSTALL_LIBEXEC/bin/revo-ctrl-daemon"
    as_root install -o root -g root -m 0755 "$ROOT_DIR/bin/revo-ctrl-hw" "$INSTALL_LIBEXEC/bin/revo-ctrl-hw"
    as_root install -o root -g root -m 0755 "$ROOT_DIR/bin/revo-ctrl-ui" "$INSTALL_LIBEXEC/bin/revo-ctrl-ui"
    as_root install -o root -g root -m 0755 "$ROOT_DIR/revo-ctrl-daemon" "$INSTALL_LIBEXEC/revo-ctrl-daemon"
    as_root install -o root -g root -m 0755 "$ROOT_DIR/revo-ctrl-hw" "$INSTALL_LIBEXEC/revo-ctrl-hw"
    as_root install -o root -g root -m 0755 "$ROOT_DIR/revo-ctrl-ui" "$INSTALL_LIBEXEC/revo-ctrl-ui"
else
    as_root install -o root -g root -m 0755 "$BIN_DAEMON" "$INSTALL_LIBEXEC/revo-ctrl-daemon"
    as_root install -o root -g root -m 0755 "$BIN_HW" "$INSTALL_LIBEXEC/revo-ctrl-hw"
    as_root install -o root -g root -m 0755 "$BIN_UI" "$INSTALL_LIBEXEC/revo-ctrl-ui"
fi
as_root install -o root -g root -m 0755 "$LAUNCHER_SRC" "$INSTALL_LIBEXEC/revo-ctrl"
if [[ -f "$ROOT_DIR/uninstall.sh" ]]; then
    as_root install -o root -g root -m 0755 "$ROOT_DIR/uninstall.sh" "$INSTALL_LIBEXEC/uninstall.sh"
fi
as_root ln -sfn "$INSTALL_LIBEXEC/revo-ctrl" "$INSTALL_BIN"

info "Installing desktop entry and icon..."
as_root install -o root -g root -m 0644 "$ROOT_DIR/assets/revo-ctrl.svg" "$ICON_DIR/revo-ctrl.svg"
tmp_desktop="$(mktemp)"
sed "s|@BIN_DIR@|/usr/local/bin|g" "$ROOT_DIR/assets/revo-ctrl.desktop.in" > "$tmp_desktop"
as_root install -o root -g root -m 0644 "$tmp_desktop" "$DESKTOP_DIR/app.revo.ctrl.desktop"
rm -f "$tmp_desktop"
command -v update-desktop-database >/dev/null 2>&1 && as_root update-desktop-database "$DESKTOP_DIR" 2>/dev/null || true
command -v gtk-update-icon-cache >/dev/null 2>&1 && as_root gtk-update-icon-cache -f -t /usr/local/share/icons/hicolor 2>/dev/null || true
ok "Installed RevoCtrl binaries and desktop launcher."

# Check legacy per-user local install that could shadow /usr/local/bin/revo-ctrl
if [[ -n "$REAL_HOME" ]] && { [[ -e "$REAL_HOME/.local/bin/revo-ctrl" ]] || [[ -d "$REAL_HOME/.local/opt/revo-ctrl" ]]; }; then
    warn "Found an older user-local install under $REAL_HOME/.local/{bin,opt}/revo-ctrl."
    if ask_yes_no "Remove legacy user-local install so PATH uses $INSTALL_BIN cleanly?" "Y"; then
        rm -f "$REAL_HOME/.local/bin/revo-ctrl" \
              "$REAL_HOME/.local/share/applications/app.revo.ctrl.desktop" \
              "$REAL_HOME/.local/share/applications/revo-ctrl.desktop"
        rm -rf "$REAL_HOME/.local/opt/revo-ctrl"
        update-desktop-database "$REAL_HOME/.local/share/applications" 2>/dev/null || true
        ok "Cleaned up legacy user-local install."
    fi
fi

# 5. Hardware authorization (Polkit + udev)
if (( WITH_AUTH )); then
    if ask_yes_no "Configure automatic hardware authorization (polkit + udev for '$ADMIN_GROUP' users)?" "Y"; then
        info "Installing polkit policy and authorization rules..."
        as_root sh "$ROOT_DIR/packaging/polkit/install.sh"

        info "Installing udev rules for fan and RGB hardware..."
        tmp_udev="$(mktemp)"
        sed "s/__ADMIN_GROUP__/$ADMIN_GROUP/g" "$ROOT_DIR/packaging/udev/99-revo-ctrl.rules" > "$tmp_udev"
        as_root install -d -m 0755 /etc/udev/rules.d
        as_root install -o root -g root -m 0644 "$tmp_udev" "$UDEV_RULE_DST"
        rm -f "$tmp_udev"
        if command -v udevadm >/dev/null 2>&1; then
            as_root udevadm control --reload-rules 2>/dev/null || true
            as_root udevadm trigger --subsystem-match=tuxedo_io --subsystem-match=hidraw 2>/dev/null || true
        fi

        if pkaction --action-id app.revo.ctrl.hw >/dev/null 2>&1; then
            ok "Verified polkit action registration (app.revo.ctrl.hw)."
        else
            warn "Polkit action installed; polkitd may require a session refresh."
        fi
    else
        info "Installing base polkit policy (will prompt for admin password on hardware changes)..."
        as_root install -d -m 0755 /usr/share/polkit-1/actions
        as_root install -o root -g root -m 0644 "$ROOT_DIR/packaging/polkit/app.revo.ctrl.policy" /usr/share/polkit-1/actions/app.revo.ctrl.policy
    fi
else
    info "Installing base polkit policy (--no-auth specified)..."
    as_root install -d -m 0755 /usr/share/polkit-1/actions
    as_root install -o root -g root -m 0644 "$ROOT_DIR/packaging/polkit/app.revo.ctrl.policy" /usr/share/polkit-1/actions/app.revo.ctrl.policy
fi

# 6. Optional tray autostart & launch
if [[ -n "$REAL_HOME" && -d "$REAL_HOME" ]]; then
    if (( ! AUTO_YES )) && ask_yes_no "Start RevoCtrl automatically in the system tray when you log in?" "Y"; then
        AUTOSTART_DIR="$REAL_HOME/.config/autostart"
        as_user mkdir -p "$AUTOSTART_DIR"
        tmp_auto="$(mktemp)"
        sed -e "s|^Exec=@BIN_DIR@/revo-ctrl$|Exec=/usr/local/bin/revo-ctrl --daemon-only|" \
            -e "s|@BIN_DIR@|/usr/local/bin|g" \
            -e "/^Actions=/d" \
            "$ROOT_DIR/assets/revo-ctrl.desktop.in" > "$tmp_auto"
        awk '/^\[Desktop Action/{exit} {print}' "$tmp_auto" > "${tmp_auto}.clean"
        as_user install -m 0644 "${tmp_auto}.clean" "$AUTOSTART_DIR/app.revo.ctrl.desktop"
        rm -f "$tmp_auto" "${tmp_auto}.clean"
        ok "Enabled tray autostart at $AUTOSTART_DIR/app.revo.ctrl.desktop"
    fi

    if (( ! AUTO_YES )) && [[ -n "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ]] && [[ $EUID -ne 0 || -n "${DBUS_SESSION_BUS_ADDRESS:-}" ]] && ask_yes_no "Launch RevoCtrl now?" "Y"; then
        as_user nohup "$INSTALL_BIN" >/dev/null 2>&1 &
        ok "RevoCtrl launched."
    fi
fi

echo ""
echo "========================================"
echo "  $APP_NAME installation complete!"
echo "========================================"
echo "  Run GUI    : revo-ctrl"
echo "  Tray only  : revo-ctrl --daemon-only"
echo "  Uninstall  : sudo $INSTALL_LIBEXEC/uninstall.sh"
echo ""
