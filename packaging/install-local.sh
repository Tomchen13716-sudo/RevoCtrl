#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OPT_DIR="$HOME/.local/opt/revo-ctrl"
BIN_DIR="$HOME/.local/bin"
APP_DIR="$HOME/.local/share/applications"
ICON_DIR="$HOME/.local/share/icons/hicolor/scalable/apps"

echo "[1/4] Building Rust daemon & hardware helper (release)..."
(cd "$ROOT_DIR" && (cargo build --release --locked --offline || cargo build --release --locked))

echo "[2/4] Building native Wayland/X11 Cairo C++20 UI (release)..."
cmake -B "$ROOT_DIR/ui/build" -S "$ROOT_DIR/ui" -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build "$ROOT_DIR/ui/build" -j

echo "[3/4] Installing standalone bundle to $OPT_DIR ..."
mkdir -p "$OPT_DIR" "$BIN_DIR" "$APP_DIR" "$ICON_DIR"
install -m 0755 "$ROOT_DIR/target/release/revo-ctrl-daemon" "$OPT_DIR/revo-ctrl-daemon"
install -m 0755 "$ROOT_DIR/target/release/revo-ctrl-hw" "$OPT_DIR/revo-ctrl-hw"
install -m 0755 "$ROOT_DIR/ui/build/revo-ctrl-ui" "$OPT_DIR/revo-ctrl-ui"
install -m 0755 "$ROOT_DIR/packaging/revo-ctrl" "$BIN_DIR/revo-ctrl"

echo "[4/4] Installing desktop entry and icon..."
install -m 0644 "$ROOT_DIR/assets/revo-ctrl.svg" "$ICON_DIR/revo-ctrl.svg"
rm -f "$APP_DIR/revo-ctrl.desktop"
sed "s|@BIN_DIR@|$BIN_DIR|g" "$ROOT_DIR/assets/revo-ctrl.desktop.in" > "$APP_DIR/app.revo.ctrl.desktop"
chmod 0644 "$APP_DIR/app.revo.ctrl.desktop"
command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$APP_DIR" 2>/dev/null || true
command -v gtk-update-icon-cache >/dev/null 2>&1 && gtk-update-icon-cache -f -t "$HOME/.local/share/icons/hicolor" 2>/dev/null || true

echo ""
echo "Installed RevoCtrl completely standalone at:"
echo "  Launcher : $BIN_DIR/revo-ctrl"
echo "  Binaries : $OPT_DIR/"
echo "  Desktop  : $APP_DIR/app.revo.ctrl.desktop"
echo ""
echo "Optional (udev RGB HID access + passwordless polkit elevation):"
echo "  sudo sh \"$ROOT_DIR/packaging/polkit/install.sh\" --local"
