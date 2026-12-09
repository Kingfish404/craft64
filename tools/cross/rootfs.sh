#!/bin/sh
# Stage resolved runtime objects under both toolchain and guest loader paths.
set -eu
sysroot=$(realpath -e "${1:?AArch64 sysroot required}")
dest=${2:?destination required}
probe=$(dirname "$0")/../../tests/fixtures/rootfs/probe.txt

stage() {
    if [ ! -L "$2" ] && [ -f "$2" ] && cmp -s "$1" "$2" && [ "$(stat -c %a "$2")" = "$3" ]; then
        return
    fi
    mkdir -p "$(dirname "$2")"
    temp=$(mktemp "$2.tmp.XXXXXXXX")
    trap 'rm -f "$temp"' EXIT
    install -m "$3" "$1" "$temp"
    mv -f "$temp" "$2"
    trap - EXIT
}

resolve_object() {
    object="$sysroot/lib/$1"
    depth=0
    while [ -L "$object" ]; do
        depth=$((depth + 1))
        [ "$depth" -le 40 ] || return 1
        link=$(readlink "$object")
        case $link in
            "$sysroot"/*) object=$link ;;
            /usr/aarch64-linux-gnu/*) object="$sysroot/${link#/usr/aarch64-linux-gnu/}" ;;
            /*) object="$sysroot$link" ;;
            *) object="$(dirname "$object")/$link" ;;
        esac
    done
    object=$(realpath -e "$object") || return 1
    case $object in "$sysroot"/*) [ -f "$object" ] && printf '%s\n' "$object" ;; *) return 1 ;; esac
}

for soname in ld-linux-aarch64.so.1 libc.so.6 libm.so.6 libgcc_s.so.1 libstdc++.so.6 libpthread.so.0 libdl.so.2; do
    source=$(resolve_object "$soname") || { echo "Cannot resolve $soname in $sysroot" >&2; exit 1; }
    resolved="$dest/usr/aarch64-linux-gnu/lib/$soname"
    stage "$source" "$resolved" 755
    case $soname in
        ld-linux-*) target="$dest/lib/$soname" ;;
        *) target="$dest/lib/aarch64-linux-gnu/$soname" ;;
    esac
    # Keep both guest lookup paths available without storing each ELF twice.
    if [ ! "$resolved" -ef "$target" ] || [ -L "$target" ]; then
        mkdir -p "$(dirname "$target")"
        temp=$(mktemp -d "$(dirname "$target")/.stage.XXXXXXXX")
        trap 'rm -rf -- "$temp"' EXIT
        ln "$resolved" "$temp/object" || install -m755 "$resolved" "$temp/object"
        mv -f "$temp/object" "$target"
        rmdir "$temp"
        trap - EXIT
    fi
done
stage "$probe" "$dest/probe.txt" 644
mkdir -p "$dest/tmp"
