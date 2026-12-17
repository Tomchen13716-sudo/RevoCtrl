#!/usr/bin/env bash
set -euo pipefail
umask 0022

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
VERSION="$(awk -F'"' '/^version[[:space:]]*=/{print $2; exit}' "$ROOT_DIR/Cargo.toml")"
OUT_DIR="${1:-$ROOT_DIR/dist}"

PACK_NAME="revo-ctrl-${VERSION}-linux-x86_64-setup"
ARCHIVE_PATH="$OUT_DIR/${PACK_NAME}.tar.gz"
RUN_PATH="$OUT_DIR/revo-ctrl-${VERSION}-linux-x86_64.run"
DEB_PATH="$OUT_DIR/revo-ctrl_${VERSION}_amd64.deb"
SUMS_PATH="$OUT_DIR/SHA256SUMS.txt"

echo "[1/5] Running Rust tests & building release binaries..."
(cd "$ROOT_DIR" && (cargo test --locked --offline --lib && cargo test --locked --offline --bins || (cargo test --locked --lib && cargo test --locked --bins)))
REMAP_FLAGS="--remap-path-prefix=${HOME}=/build --remap-path-prefix=${ROOT_DIR}=/src"
(cd "$ROOT_DIR" && RUSTFLAGS="${RUSTFLAGS:+$RUSTFLAGS }${REMAP_FLAGS}" cargo build --release --locked --offline || RUSTFLAGS="${RUSTFLAGS:+$RUSTFLAGS }${REMAP_FLAGS}" cargo build --release --locked)

echo "[2/5] Building & testing native Wayland/X11 Cairo C++20 UI (release)..."
cmake -B "$ROOT_DIR/ui/build" -S "$ROOT_DIR/ui" -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build "$ROOT_DIR/ui/build" -j
ctest --test-dir "$ROOT_DIR/ui/build" --output-on-failure
if command -v strip >/dev/null 2>&1; then
    strip --strip-unneeded "$ROOT_DIR/ui/build/revo-ctrl-ui"
fi

STAGE_PARENT="$(mktemp -d)"
trap 'rm -rf "$STAGE_PARENT"' EXIT
mkdir -p "$OUT_DIR"

echo "[3/5] Packaging Universal Linux Setup Pack (.tar.gz) -> $ARCHIVE_PATH"
STAGE_DIR="$STAGE_PARENT/$PACK_NAME"
mkdir -p "$STAGE_DIR/bin" "$STAGE_DIR/assets" "$STAGE_DIR/packaging/polkit" "$STAGE_DIR/packaging/udev" "$STAGE_DIR/src" "$STAGE_DIR/ui"

install -m 0644 "$ROOT_DIR/README.md" "$STAGE_DIR/README.md"
[[ -f "$ROOT_DIR/README.zh-CN.md" ]] && install -m 0644 "$ROOT_DIR/README.zh-CN.md" "$STAGE_DIR/README.zh-CN.md"
[[ -f "$ROOT_DIR/README.zh-TW.md" ]] && install -m 0644 "$ROOT_DIR/README.zh-TW.md" "$STAGE_DIR/README.zh-TW.md"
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

install -m 0755 "$ROOT_DIR/packaging/revo-ctrl" "$STAGE_DIR/packaging/revo-ctrl"
install -m 0755 "$ROOT_DIR/packaging/revo-ctrl" "$STAGE_DIR/bin/revo-ctrl"
install -m 0755 "$ROOT_DIR/packaging/revo-ctrl" "$STAGE_DIR/revo-ctrl"
install -m 0755 "$ROOT_DIR/target/release/revo-ctrl-daemon" "$STAGE_DIR/bin/revo-ctrl-daemon"
install -m 0755 "$ROOT_DIR/target/release/revo-ctrl-hw" "$STAGE_DIR/bin/revo-ctrl-hw"
install -m 0755 "$ROOT_DIR/ui/build/revo-ctrl-ui" "$STAGE_DIR/bin/revo-ctrl-ui"

# --- Bundle the runtime: glibc loader, every shared library closure, fonts ---
LOCAL_LIB_DIR=""
for cand in /usr/lib/x86_64-linux-gnu /lib/x86_64-linux-gnu /usr/lib64 /lib64; do
    [[ -d "$cand" ]] && { LOCAL_LIB_DIR="$cand"; break; }
done
LOADER_SRC="$(readlink -f "${LOCAL_LIB_DIR:-/lib64}/ld-linux-x86-64.so.2" 2>/dev/null || true)"
[[ -f "$LOADER_SRC" ]] || LOADER_SRC="$(readlink -f /lib64/ld-linux-x86-64.so.2 2>/dev/null || true)"
if [[ ! -f "${LOADER_SRC:-}" ]]; then
    echo "ERROR: glibc loader (ld-linux-x86-64.so.2) not found" >&2
    exit 1
fi
install -d "$STAGE_DIR/lib" "$STAGE_DIR/fonts" "$STAGE_DIR/etc/fonts"
install -m 0755 "$LOADER_SRC" "$STAGE_DIR/lib/ld-linux-x86-64.so.2"
declare -A BUNDLED_LIBS=()
for binary in \
    "$ROOT_DIR/target/release/revo-ctrl-daemon" \
    "$ROOT_DIR/target/release/revo-ctrl-hw" \
    "$ROOT_DIR/ui/build/revo-ctrl-ui"; do
    while IFS= read -r line; do
        case "$line" in
            *"=> not found"*)
                echo "ERROR: unresolved shared library in $(basename "$binary"): $line" >&2
                exit 1
                ;;
            *"=> /"*)
                lib="${line#*=> }"
                lib="${lib%% (*}"
                ;;
            *)
                continue
                ;;
        esac
        base="$(basename "$lib")"
        [[ "$base" == "ld-linux-x86-64.so.2" || "$base" == "linux-vdso.so.1" ]] && continue
        [[ -z "${BUNDLED_LIBS[$base]:-}" ]] || continue
        real="$(readlink -f "$lib")"
        if [[ ! -f "$real" ]]; then
            echo "ERROR: shared library not found: $lib" >&2
            exit 1
        fi
        BUNDLED_LIBS[$base]=1
        install -m 0644 "$real" "$STAGE_DIR/lib/$base"
    done < <(ldd "$binary")
done
# glibc NSS helpers so username/group lookups keep working under the bundled libc.
for nss in "${LOCAL_LIB_DIR:-/lib/x86_64-linux-gnu}"/libnss_files.so.2 "${LOCAL_LIB_DIR:-/lib/x86_64-linux-gnu}"/libnss_dns.so.2; do
    if [[ -f "$nss" && -z "${BUNDLED_LIBS[$(basename "$nss")]:-}" ]]; then
        install -m 0644 "$nss" "$STAGE_DIR/lib/$(basename "$nss")"
    fi
done
# Fallback fonts: UI's default sans/mono + a CJK face for Chinese labels.
for font in \
    /usr/share/fonts/truetype/dejavu/DejaVuSans.ttf \
    /usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf \
    /usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf \
    /usr/share/fonts/truetype/wqy/wqy-microhei.ttc; do
    [[ -f "$font" ]] && install -m 0644 "$font" "$STAGE_DIR/fonts/$(basename "$font")"
done
for lic in /usr/share/doc/fonts-dejavu-core/copyright /usr/share/doc/fonts-wqy-microhei/copyright; do
    [[ -f "$lic" ]] && install -m 0644 "$lic" "$STAGE_DIR/fonts/LICENSE-$(basename "$(dirname "$lic")")"
done
install -m 0644 "$ROOT_DIR/packaging/fonts.conf" "$STAGE_DIR/etc/fonts/fonts.conf"
for name in revo-ctrl-daemon revo-ctrl-hw revo-ctrl-ui; do
    install -m 0755 "$ROOT_DIR/packaging/bundled-wrapper.sh" "$STAGE_DIR/$name"
done
echo "Bundled $(find "$STAGE_DIR/lib" -maxdepth 1 -type f | wc -l) runtime libraries ($(du -sh "$STAGE_DIR/lib" | cut -f1))."

install -m 0644 "$ROOT_DIR/assets/revo-ctrl.desktop.in" "$STAGE_DIR/assets/revo-ctrl.desktop.in"
install -m 0644 "$ROOT_DIR/assets/revo-ctrl.svg" "$STAGE_DIR/assets/revo-ctrl.svg"

install -m 0644 "$ROOT_DIR/packaging/polkit/app.revo.ctrl.policy" "$STAGE_DIR/packaging/polkit/app.revo.ctrl.policy"
install -m 0644 "$ROOT_DIR/packaging/polkit/99-revo-ctrl.rules" "$STAGE_DIR/packaging/polkit/99-revo-ctrl.rules"
install -m 0755 "$ROOT_DIR/packaging/polkit/install.sh" "$STAGE_DIR/packaging/polkit/install.sh"
install -m 0644 "$ROOT_DIR/packaging/udev/99-revo-ctrl.rules" "$STAGE_DIR/packaging/udev/99-revo-ctrl.rules"

tar -C "$STAGE_PARENT" --owner=0 --group=0 --numeric-owner -czf "$ARCHIVE_PATH" "$PACK_NAME"

echo "[4/5] Packaging Universal Linux One-Click Installer (.run) -> $RUN_PATH"
cat > "$RUN_PATH" <<EOF
#!/usr/bin/env sh
# RevoCtrl ${VERSION} self-extracting Linux x86_64 installer
# Supports Ubuntu/Debian (apt), Fedora/RHEL (dnf), Arch/Manjaro (pacman), openSUSE (zypper).
set -eu

PACK_NAME="${PACK_NAME}"
EXTRACT_ONLY=""
if [ "\${1:-}" = "--extract-only" ]; then
    EXTRACT_ONLY="\${2:-./\$PACK_NAME}"
    shift
    [ "\$#" -gt 0 ] && shift
fi

PAYLOAD_LINE=\$(LC_ALL=C awk '/^__REVO_CTRL_ARCHIVE_BELOW__\$/ { print NR + 1; exit 0; }' "\$0")
if [ -z "\$PAYLOAD_LINE" ]; then
    echo "Corrupted installer: payload marker not found." >&2
    exit 1
fi

if [ -n "\$EXTRACT_ONLY" ]; then
    mkdir -p "\$EXTRACT_ONLY"
    tail -n "+\$PAYLOAD_LINE" "\$0" | tar -xz --strip-components=1 -C "\$EXTRACT_ONLY"
    echo "Extracted to \$EXTRACT_ONLY"
    exit 0
fi

TMP_DIR=\$(mktemp -d "\${TMPDIR:-/tmp}/revo-ctrl-install.XXXXXX")
trap 'rm -rf "\$TMP_DIR"' EXIT INT TERM
tail -n "+\$PAYLOAD_LINE" "\$0" | tar -xz -C "\$TMP_DIR"
rc=0
bash "\$TMP_DIR/\$PACK_NAME/setup.sh" "\$@" || rc=\$?
exit "\$rc"
__REVO_CTRL_ARCHIVE_BELOW__
EOF
cat "$ARCHIVE_PATH" >> "$RUN_PATH"
chmod 0755 "$RUN_PATH"

ARTIFACTS=("$(basename "$ARCHIVE_PATH")" "$(basename "$RUN_PATH")")

if command -v dpkg-deb >/dev/null 2>&1; then
    echo "[5/5] Packaging Debian/Ubuntu Native Package (.deb) -> $DEB_PATH"
    DEB_ROOT="$STAGE_PARENT/deb"
    mkdir -p \
        "$DEB_ROOT/DEBIAN" \
        "$DEB_ROOT/usr/bin" \
        "$DEB_ROOT/usr/libexec/revo-ctrl" \
        "$DEB_ROOT/usr/share/applications" \
        "$DEB_ROOT/usr/share/icons/hicolor/scalable/apps" \
        "$DEB_ROOT/usr/share/polkit-1/actions" \
        "$DEB_ROOT/usr/share/polkit-1/rules.d" \
        "$DEB_ROOT/usr/lib/udev/rules.d" \
        "$DEB_ROOT/usr/share/doc/revo-ctrl"

    DEB_LIBEXEC="$DEB_ROOT/usr/libexec/revo-ctrl"
    install -d "$DEB_LIBEXEC/bin" "$DEB_LIBEXEC/lib" "$DEB_LIBEXEC/fonts" "$DEB_LIBEXEC/etc/fonts"
    install -m 0755 "$STAGE_DIR/bin/revo-ctrl-daemon" "$DEB_LIBEXEC/bin/revo-ctrl-daemon"
    install -m 0755 "$STAGE_DIR/bin/revo-ctrl-hw" "$DEB_LIBEXEC/bin/revo-ctrl-hw"
    install -m 0755 "$STAGE_DIR/bin/revo-ctrl-ui" "$DEB_LIBEXEC/bin/revo-ctrl-ui"
    cp -a "$STAGE_DIR/lib/." "$DEB_LIBEXEC/lib/"
    cp -a "$STAGE_DIR/fonts/." "$DEB_LIBEXEC/fonts/"
    install -m 0644 "$STAGE_DIR/etc/fonts/fonts.conf" "$DEB_LIBEXEC/etc/fonts/fonts.conf"
    for name in revo-ctrl-daemon revo-ctrl-hw revo-ctrl-ui; do
        install -m 0755 "$STAGE_DIR/$name" "$DEB_LIBEXEC/$name"
    done
    install -m 0755 "$ROOT_DIR/packaging/revo-ctrl" "$DEB_LIBEXEC/revo-ctrl"
    ln -s ../libexec/revo-ctrl/revo-ctrl "$DEB_ROOT/usr/bin/revo-ctrl"

    sed "s|@BIN_DIR@|/usr/bin|g" "$ROOT_DIR/assets/revo-ctrl.desktop.in" > "$DEB_ROOT/usr/share/applications/app.revo.ctrl.desktop"
    chmod 0644 "$DEB_ROOT/usr/share/applications/app.revo.ctrl.desktop"
    install -m 0644 "$ROOT_DIR/assets/revo-ctrl.svg" "$DEB_ROOT/usr/share/icons/hicolor/scalable/apps/revo-ctrl.svg"

    sed "s|/usr/local/libexec/revo-ctrl|/usr/libexec/revo-ctrl|g" "$ROOT_DIR/packaging/polkit/app.revo.ctrl.policy" > "$DEB_ROOT/usr/share/polkit-1/actions/app.revo.ctrl.policy"
    chmod 0644 "$DEB_ROOT/usr/share/polkit-1/actions/app.revo.ctrl.policy"
    install -m 0644 "$ROOT_DIR/packaging/polkit/99-revo-ctrl.rules" "$DEB_ROOT/usr/share/polkit-1/rules.d/99-revo-ctrl.rules"
    sed "s/__ADMIN_GROUP__/sudo/g" "$ROOT_DIR/packaging/udev/99-revo-ctrl.rules" > "$DEB_ROOT/usr/lib/udev/rules.d/99-revo-ctrl.rules"
    chmod 0644 "$DEB_ROOT/usr/lib/udev/rules.d/99-revo-ctrl.rules"

    install -m 0644 "$ROOT_DIR/README.md" "$DEB_ROOT/usr/share/doc/revo-ctrl/README.md"
    [[ -f "$ROOT_DIR/README.zh-CN.md" ]] && install -m 0644 "$ROOT_DIR/README.zh-CN.md" "$DEB_ROOT/usr/share/doc/revo-ctrl/README.zh-CN.md"
    [[ -f "$ROOT_DIR/README.zh-TW.md" ]] && install -m 0644 "$ROOT_DIR/README.zh-TW.md" "$DEB_ROOT/usr/share/doc/revo-ctrl/README.zh-TW.md"

    cat > "$DEB_ROOT/usr/share/doc/revo-ctrl/copyright" <<'EOF'
Format: https://www.debian.org/doc/packaging-manuals/copyright-format/1.0/
Upstream-Name: RevoCtrl
Source: https://github.com/revo-ctrl/revo-ctrl
Comment: Derived from RevoPanel by leychan (GPL-3.0-only); UI design references OpenRevo by faintonce.

Files: *
Copyright: 2026 RevoCtrl Maintainers
License: GPL-3.0-only
 On Debian systems, the complete text of the GNU General Public License
 version 3 can be found in `/usr/share/common-licenses/GPL-3'.
EOF
    chmod 0644 "$DEB_ROOT/usr/share/doc/revo-ctrl/copyright"

    cat <<EOF | gzip -9n > "$DEB_ROOT/usr/share/doc/revo-ctrl/changelog.gz"
revo-ctrl (${VERSION}) unstable; urgency=medium

  * Release ${VERSION}: security, reliability, and multi-distro packaging updates.

 -- RevoCtrl Maintainers <revo-ctrl@users.noreply.github.com>  $(date -R)
EOF
    chmod 0644 "$DEB_ROOT/usr/share/doc/revo-ctrl/changelog.gz"

    INSTALLED_KB="$(du -sk "$DEB_ROOT/usr" | awk '{print $1}')"
    cat > "$DEB_ROOT/DEBIAN/control" <<EOF
Package: revo-ctrl
Version: ${VERSION}
Section: utils
Priority: optional
Architecture: amd64
Installed-Size: ${INSTALLED_KB}
Depends: pkexec | policykit-1, polkitd | policykit-1
Maintainer: RevoCtrl Maintainers <revo-ctrl@users.noreply.github.com>
Description: Native Linux laptop performance, cooling, and RGB control panel
 RevoCtrl is a lightweight native Linux control panel (Rust daemon + C++20
 Wayland/X11 Cairo UI) for laptop CPU/GPU performance tuning, fan curves,
 liquid cooler control, and ITE RGB lighting.
EOF

    cat > "$DEB_ROOT/DEBIAN/prerm" <<'EOF'
#!/bin/sh
set -e
case "$1" in
    remove|upgrade|deconfigure)
        # Bundled builds run through our glibc loader. Match only the process
        # entry: argv[0] for native binaries, or loader token 4 (real ELF).
        for p in /proc/[0-9]*; do
            [ -r "$p/cmdline" ] || continue
            if { tr '\0' '\n' < "$p/cmdline"; } 2>/dev/null | awk '
                NR == 1 { a0 = $0 }
                NR == 2 { a1 = $0 }
                NR == 4 { a3 = $0 }
                END {
                    if (a0 == "/usr/libexec/revo-ctrl/revo-ctrl-daemon" || a0 == "/usr/libexec/revo-ctrl/revo-ctrl-ui") exit 0
                    if (a0 ~ /(^|\/)ld-linux-x86-64[.]so[.]2$/ && a1 == "--library-path" &&
                        (a3 == "/usr/libexec/revo-ctrl/bin/revo-ctrl-daemon" || a3 == "/usr/libexec/revo-ctrl/bin/revo-ctrl-ui")) exit 0
                    exit 1
                }'; then
                kill "${p##*/}" 2>/dev/null || true
            fi
        done
        ;;
esac
exit 0
EOF

    cat > "$DEB_ROOT/DEBIAN/postinst" <<'EOF'
#!/bin/sh
set -e
if [ "$1" = "configure" ]; then
    command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database /usr/share/applications 2>/dev/null || true
    command -v gtk-update-icon-cache >/dev/null 2>&1 && gtk-update-icon-cache -f -t /usr/share/icons/hicolor 2>/dev/null || true
    if command -v udevadm >/dev/null 2>&1; then
        udevadm control --reload-rules 2>/dev/null || true
        udevadm trigger --subsystem-match=tuxedo_io --subsystem-match=hidraw 2>/dev/null || true
    fi
    if command -v systemctl >/dev/null 2>&1 && [ -d /run/systemd/system ]; then
        systemctl try-reload-or-restart polkit 2>/dev/null || systemctl restart polkit 2>/dev/null || true
    fi
fi
exit 0
EOF

    cat > "$DEB_ROOT/DEBIAN/postrm" <<'EOF'
#!/bin/sh
set -e
case "$1" in
    remove|purge)
        command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database /usr/share/applications 2>/dev/null || true
        command -v gtk-update-icon-cache >/dev/null 2>&1 && gtk-update-icon-cache -f -t /usr/share/icons/hicolor 2>/dev/null || true
        if command -v udevadm >/dev/null 2>&1; then
            udevadm control --reload-rules 2>/dev/null || true
            udevadm trigger --subsystem-match=tuxedo_io --subsystem-match=hidraw 2>/dev/null || true
        fi
        if command -v systemctl >/dev/null 2>&1 && [ -d /run/systemd/system ]; then
            systemctl try-reload-or-restart polkit 2>/dev/null || systemctl restart polkit 2>/dev/null || true
        fi
        ;;
esac
exit 0
EOF
    chmod 0755 "$DEB_ROOT/DEBIAN/prerm" "$DEB_ROOT/DEBIAN/postinst" "$DEB_ROOT/DEBIAN/postrm"

    dpkg-deb -Zxz --root-owner-group --build "$DEB_ROOT" "$DEB_PATH" >/dev/null
    ARTIFACTS+=("$(basename "$DEB_PATH")")
else
    echo "[5/5] Skipping .deb build (dpkg-deb not installed)."
fi

(cd "$OUT_DIR" && sha256sum "${ARTIFACTS[@]}" > "$(basename "$SUMS_PATH")")

echo ""
echo "Created RevoCtrl ${VERSION} release packages in $OUT_DIR:"
for f in "${ARTIFACTS[@]}"; do
    printf "  %-44s %6s\n" "$f" "$(du -h "$OUT_DIR/$f" | cut -f1)"
done
echo "  Checksums: $SUMS_PATH"
