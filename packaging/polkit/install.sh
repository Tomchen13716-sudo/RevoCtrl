#!/bin/sh
# Run as root to enable passwordless hardware session escalation via polkit
# and udev access for fan/RGB hardware nodes:
#   sudo sh packaging/polkit/install.sh
# Pass --local only for developer user-home installs (~/.local/opt/revo-ctrl).
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)

install -d -m 0755 /usr/share/polkit-1/actions /etc/polkit-1/rules.d
install -o root -g root -m 0644 "$here/app.revo.ctrl.policy" /usr/share/polkit-1/actions/app.revo.ctrl.policy

if [ "${1:-}" = "--local" ]; then
    target_user="${SUDO_USER:-$(id -un)}"
    tmp=$(mktemp)
    trap 'rm -f "$tmp"' EXIT
    cat > "$tmp" <<EOF
/* Local developer rule for RevoCtrl (~/.local/opt/revo-ctrl). */
polkit.addRule(function (action, subject) {
    var LOCAL = /^\/home\/[^/]+\/\.local\/opt\/revo-ctrl\/revo-ctrl-hw$/;
    var MODES = /^--(tuning-apply|controls-session|lighting-session|turbo-session|pbo-read|pbo-apply|fan-daemon|renice)(\s|$)/;
    if (action.id != "org.freedesktop.policykit.exec")
        return polkit.Result.NOT_HANDLED;
    if (!(subject.user == "$target_user" && subject.local && subject.active))
        return polkit.Result.NOT_HANDLED;
    var path = action.lookup("program") || action.lookup("org.freedesktop.policykit.exec.path") || "";
    var cmdline = action.lookup("command_line") || "";
    var space = cmdline.indexOf(" ");
    var args = (space >= 0 ? cmdline.slice(space + 1) : (action.lookup("org.freedesktop.policykit.exec.argv1") || "")).replace(/^\s+/, "");
    if (LOCAL.test(path) && MODES.test(args))
        return polkit.Result.YES;
    return polkit.Result.NOT_HANDLED;
});
EOF
    install -o root -g root -m 0644 "$tmp" /etc/polkit-1/rules.d/99-revo-ctrl.rules
    echo "Installed local polkit rule for user '$target_user'."
else
    install -o root -g root -m 0644 "$here/99-revo-ctrl.rules" /etc/polkit-1/rules.d/99-revo-ctrl.rules
    # Polkit < 0.106 (e.g. Ubuntu 22.04) uses .pkla localauthority files instead of JS rules.
    pk_ver=$(pkaction --version 2>/dev/null | awk '{print $NF}')
    if [ -d /etc/polkit-1/localauthority/50-local.d ] && [ -n "$pk_ver" ] && \
       [ "$(printf '%s\n0.106\n' "$pk_ver" | sort -V | head -n1)" != "0.106" ]; then
        tmp_pkla=$(mktemp)
        trap 'rm -f "$tmp_pkla"' EXIT
        cat > "$tmp_pkla" <<'EOF'
[Allow RevoCtrl hardware actions for local admin group]
Identity=unix-group:sudo;unix-group:admin;unix-group:wheel
Action=app.revo.ctrl.hw.*
ResultAny=no
ResultInactive=no
ResultActive=yes
EOF
        install -o root -g root -m 0644 "$tmp_pkla" /etc/polkit-1/localauthority/50-local.d/99-revo-ctrl.pkla
        echo "Installed legacy polkit localauthority (.pkla) rule for polkit $pk_ver."
    fi
    echo "Installed system polkit policy and rule for sudo/admin/wheel users."
fi

admin_group="sudo"
for g in sudo admin wheel; do
    if getent group "$g" >/dev/null 2>&1; then
        admin_group="$g"
        break
    fi
done

if [ -f "$here/../udev/99-revo-ctrl.rules" ]; then
    install -d -m 0755 /etc/udev/rules.d
    tmp_udev=$(mktemp)
    sed "s/__ADMIN_GROUP__/$admin_group/g" "$here/../udev/99-revo-ctrl.rules" > "$tmp_udev"
    install -o root -g root -m 0644 "$tmp_udev" /etc/udev/rules.d/99-revo-ctrl.rules
    rm -f "$tmp_udev"
    if command -v udevadm >/dev/null 2>&1; then
        udevadm control --reload-rules 2>/dev/null || true
        udevadm trigger --subsystem-match=tuxedo_io --subsystem-match=hidraw 2>/dev/null || true
    fi
    echo "Installed udev rules for '$admin_group' group (/etc/udev/rules.d/99-revo-ctrl.rules)."
fi

systemctl restart polkit 2>/dev/null || true
