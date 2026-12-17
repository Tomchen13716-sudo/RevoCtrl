#!/bin/sh
# Bundled runtime entry point: runs bin/<name> with the bundled glibc loader
# and shared libraries so no distro runtime packages have to be installed.
set -eu
name="${0##*/}"
dir="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
loader="$dir/lib/ld-linux-x86-64.so.2"
real="$dir/bin/$name"
if [ ! -x "$loader" ] || [ ! -x "$real" ]; then
    echo "revo-ctrl: bundled runtime missing under $dir (lib/ or bin/ absent)" >&2
    exit 1
fi
if [ ! -f /etc/fonts/fonts.conf ] && [ -f "$dir/etc/fonts/fonts.conf" ]; then
    export FONTCONFIG_FILE="$dir/etc/fonts/fonts.conf"
fi
exec "$loader" --library-path "$dir/lib" "$real" "$@"
