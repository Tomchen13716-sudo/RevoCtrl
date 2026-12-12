#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
VERSION="$(awk -F'"' '/^version[[:space:]]*=/{print $2; exit}' "$ROOT_DIR/Cargo.toml")"
OUT_DIR="${1:-$ROOT_DIR/dist}"
PACK_NAME="revo-ctrl-${VERSION}-ubuntu-x86_64-setup"
ARCHIVE_PATH="$OUT_DIR/${PACK_NAME}.tar.gz"

echo "[1/3] Building Rust release binaries..."
(cd "$ROOT_DIR" && (cargo build --release --locked --offline 2>/dev/null || cargo build --release --locked 2>/dev/null || cargo build --release))

echo "[2/3] Building native Wayland/X11 Cairo C++20 UI (release)..."
cmake -B "$ROOT_DIR/ui/build" -S "$ROOT_DIR/ui" -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build "$ROOT_DIR/ui/build" -j
ctest --test-dir "$ROOT_DIR/ui/build" --output-on-failure
if command -v strip >/dev/null 2>&1; then
    strip --strip-unneeded "$ROOT_DIR/ui/build/revo-ctrl-ui"
fi

echo "[3/3] Packaging Ubuntu Setup Pack -> $ARCHIVE_PATH"
STAGE_PARENT="$(mktemp -d)"
trap 'rm -rf "$STAGE_PARENT"' EXIT
STAGE_DIR="$STAGE_PARENT/$PACK_NAME"

mkdir -p "$STAGE_DIR/bin" "$STAGE_DIR/assets" "$STAGE_DIR/packaging/polkit" "$STAGE_DIR/packaging/udev" "$STAGE_DIR/src" "$STAGE_DIR/ui" "$OUT_DIR"

install -m 0644 "$ROOT_DIR/README.md" "$STAGE_DIR/README.md"
install -m 0644 "$ROOT_DIR/LICENSE" "$STAGE_DIR/LICENSE"
install -m 0644 "$ROOT_DIR/Cargo.toml" "$STAGE_DIR/Cargo.toml"
install -m 0644 "$ROOT_DIR/Cargo.lock" "$STAGE_DIR/Cargo.lock"
install -m 0755 "$ROOT_DIR/setup.sh" "$STAGE_DIR/setup.sh"
install -m 0755 "$ROOT_DIR/uninstall.sh" "$STAGE_DIR/uninstall.sh"

cp -a "$ROOT_DIR/src/." "$STAGE_DIR/src/"
install -m 0644 "$ROOT_DIR/ui/CMakeLists.txt" "$STAGE_DIR/ui/CMakeLists.txt"
cp -a "$ROOT_DIR/ui/src" "$STAGE_DIR/ui/"
if [[ -d "$ROOT_DIR/ui/tests" ]]; then
    cp -a "$ROOT_DIR/ui/tests" "$STAGE_DIR/ui/"
fi

install -m 0755 "$ROOT_DIR/packaging/revo-ctrl" "$STAGE_DIR/bin/revo-ctrl"
install -m 0755 "$ROOT_DIR/target/release/revo-ctrl-daemon" "$STAGE_DIR/bin/revo-ctrl-daemon"
install -m 0755 "$ROOT_DIR/target/release/revo-ctrl-hw" "$STAGE_DIR/bin/revo-ctrl-hw"
install -m 0755 "$ROOT_DIR/ui/build/revo-ctrl-ui" "$STAGE_DIR/bin/revo-ctrl-ui"

install -m 0644 "$ROOT_DIR/assets/revo-ctrl.desktop.in" "$STAGE_DIR/assets/revo-ctrl.desktop.in"
install -m 0644 "$ROOT_DIR/assets/revo-ctrl.svg" "$STAGE_DIR/assets/revo-ctrl.svg"

install -m 0644 "$ROOT_DIR/packaging/polkit/app.revo.ctrl.policy" "$STAGE_DIR/packaging/polkit/app.revo.ctrl.policy"
install -m 0644 "$ROOT_DIR/packaging/polkit/99-revo-ctrl.rules" "$STAGE_DIR/packaging/polkit/99-revo-ctrl.rules"
install -m 0755 "$ROOT_DIR/packaging/polkit/install.sh" "$STAGE_DIR/packaging/polkit/install.sh"
install -m 0644 "$ROOT_DIR/packaging/udev/99-revo-ctrl.rules" "$STAGE_DIR/packaging/udev/99-revo-ctrl.rules"

tar -C "$STAGE_PARENT" --owner=0 --group=0 --numeric-owner -czf "$ARCHIVE_PATH" "$PACK_NAME"
echo ""
echo "Created Ubuntu Setup Pack:"
echo "  File   : $ARCHIVE_PATH"
echo "  Size   : $(du -h "$ARCHIVE_PATH" | cut -f1)"
echo "  SHA256 : $(sha256sum "$ARCHIVE_PATH" | awk '{print $1}')"
