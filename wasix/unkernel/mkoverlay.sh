#!/bin/sh
# Builds an initramfs overlay that makes mvvm_wasix the init of an unkernel
# guest. Append it to the bundled initramfs and boot with
#   cmdline "console=hvc0 rdinit=/sbin/mvvm"
#
# usage: mkoverlay.sh -o OUT.cpio[.gz] -r RUNNER [-f SRC:DEST]... [-e ENVFILE]
#                     [-- RUNNER-ARGS...]
#   -r RUNNER   static aarch64 mvvm_wasix, installed as /sbin/mvvm
#   -f SRC:DEST copy a file or directory into the image
#   -e ENVFILE  installed as /etc/mvvm/env (KEY=VALUE lines)
#   RUNNER-ARGS one per line in /etc/mvvm/cmdline (module first, after any
#               mvvm_wasix options)
# OUT ending in .gz is gzip-compressed.
set -eu

out= runner= envfile=
files=
while getopts o:r:f:e: opt; do
    case $opt in
        o) out=$OPTARG ;;
        r) runner=$OPTARG ;;
        f) files="$files
$OPTARG" ;;
        e) envfile=$OPTARG ;;
        *) sed -n '2,15p' "$0" >&2; exit 2 ;;
    esac
done
shift $((OPTIND - 1))
[ -n "$out" ] && [ -n "$runner" ] || { sed -n '2,15p' "$0" >&2; exit 2; }

stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
mkdir -p "$stage/sbin" "$stage/etc/mvvm" "$stage/workspace" "$stage/opt/mvvm"
install -m 0755 "$runner" "$stage/sbin/mvvm"

printf '%s\n' "$files" | while IFS= read -r spec; do
    [ -n "$spec" ] || continue
    src=${spec%%:*} dest=${spec#*:}
    mkdir -p "$stage$(dirname "$dest")"
    if [ -d "$src" ]; then
        mkdir -p "$stage$dest"
        cp -a "$src/." "$stage$dest/"
    else
        cp -a "$src" "$stage$dest"
    fi
done

[ -z "$envfile" ] || install -m 0644 "$envfile" "$stage/etc/mvvm/env"
: > "$stage/etc/mvvm/cmdline"
for a in "$@"; do
    printf '%s\n' "$a" >> "$stage/etc/mvvm/cmdline"
done

tmp=$out.tmp
(cd "$stage" && find . -mindepth 1 | LC_ALL=C sort |
    cpio --quiet -o -H newc -R 0:0) > "$tmp"
case $out in
    *.gz) gzip -9 -n -c "$tmp" > "$out"; rm -f "$tmp" ;;
    *) mv "$tmp" "$out" ;;
esac
ls -l "$out"
