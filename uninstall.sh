#!/usr/bin/env bash
set -euo pipefail

as_root() {
    if [[ $EUID -eq 0 ]]; then
        "$@"
    else
        sudo "$@"
    fi
}

echo "Stopping running RevoCtrl instances..."
# Bundled builds run through our glibc loader, so comm/exe is ld-linux rather
# than revo-ctrl-*; match the program path in /proc/<pid>/cmdline instead.
for p in /proc/[0-9]*; do
    [ -r "$p/cmdline" ] || continue
    while IFS= read -r -d '' tok; do
        case "$tok" in
            */revo-ctrl-daemon|*/revo-ctrl-ui)
                kill "${p##*/}" 2>/dev/null || true
                break
                ;;
        esac
    done < "$p/cmdline" 2>/dev/null
done

echo "Removing RevoCtrl system files and authorization rules..."
as_root rm -rf /usr/local/libexec/revo-ctrl
as_root rm -f /usr/local/bin/revo-ctrl
as_root rm -f /usr/local/share/applications/app.revo.ctrl.desktop
as_root rm -f /usr/local/share/icons/hicolor/scalable/apps/revo-ctrl.svg
as_root rm -f /usr/share/polkit-1/actions/app.revo.ctrl.policy
as_root rm -f /etc/polkit-1/rules.d/99-revo-ctrl.rules
as_root rm -f /etc/polkit-1/localauthority/50-local.d/99-revo-ctrl.pkla
as_root rm -f /etc/udev/rules.d/99-revo-ctrl.rules

as_root update-desktop-database /usr/local/share/applications 2>/dev/null || true
as_root gtk-update-icon-cache -f -t /usr/local/share/icons/hicolor 2>/dev/null || true
as_root systemctl restart polkit 2>/dev/null || true
as_root udevadm control --reload-rules 2>/dev/null || true
as_root udevadm trigger --subsystem-match=tuxedo_io --subsystem-match=hidraw 2>/dev/null || true

REAL_USER="${SUDO_USER:-$(id -un)}"
REAL_HOME="$(getent passwd "$REAL_USER" | cut -d: -f6 || echo "${HOME:-}")"
if [[ -n "$REAL_HOME" ]]; then
    rm -f "$REAL_HOME/.config/autostart/app.revo.ctrl.desktop"
    echo "Preserved user presets/settings in $REAL_HOME/.config/revo-ctrl (remove manually if unwanted)."
fi

echo "RevoCtrl has been uninstalled."
