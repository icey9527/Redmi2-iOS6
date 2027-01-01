#!/bin/sh
# hfsx_journal.sh [--check] <volume-or-device-or-image>
#
# Make an HFSX/HFS+ root volume journaled before it is written to the card,
# so a hard power-off boots by replaying the journal instead of running a
# full fsck -fy in launchctl (which asks for a restart this port cannot do
# and panics / sits at the logo ~30 s later; docs/BOOT-TIME.md).
#
# This is the standalone form of the journal step in tools/sd_update.sh, for
# images produced by a repack step that bypasses sd_update.sh (a fresh
# image without a journal is the usual cause of the dirty-volume hang).
#
# NEVER hand-clear the volume header's dirty/unmounted bits, and never fake
# a journal info block: the catalog may really be inconsistent, clearing
# the bit just carries the damage into the system, and a journal needs a
# real .journal file plus the info-block pointer only the tools below
# allocate. There is no fsck boot-arg on iOS either; launchctl already
# runs fsck -q / -fy itself.
#
# macOS (volume mounted, or a /dev/diskNsM device):
#   fsck_hfs -fy (up to 3 passes) -> mount -> diskutil enableJournal ->
#   verify `mount` reports "journaled". An already-dirty card is repaired
#   in place this way; it does not need a full rewrite.
# Linux (image file or block device):
#   check-only with fsck.hfsplus -n when present. Enabling a journal on an
#   existing volume is not something hfsprogs does safely in place, so
#   this script refuses and says so: create the volume with
#   `mkfs.hfsplus -J` (not yet device-verified) or run the macOS path
#   before writing the card. It never edits header bytes itself.
# --check: report only, change nothing (exit 0 = journaled and clean).
set -eu

CHECK=0
case "${1:-}" in
    --check) CHECK=1; shift ;;
    -h|--help) sed -n '2,30p' "$0"; exit 0 ;;
esac
TARGET=${1:-}
[ -n "$TARGET" ] || { echo "usage: $0 [--check] <volume-or-device-or-image>" >&2; exit 2; }

case "$(uname -s)" in
Darwin)
    # Resolve a mount point to its device; accept a device directly.
    if [ -d "$TARGET" ]; then
        DEV=$(df "$TARGET" | awk 'NR == 2 { print $1 }')
        VOL=$TARGET
    else
        DEV=$TARGET
        VOL=$(mount | sed -n "s|^$DEV on \(.*\) (.*|\1|p")
    fi
    case "$DEV" in
        /dev/disk*) ;;
        *) echo "$TARGET: $DEV is not a disk device" >&2; exit 1 ;;
    esac
    if [ -n "$VOL" ] && mount | grep "^$DEV on " | grep -q journaled; then
        echo "journal: already on ($DEV on $VOL)"
        [ "$CHECK" = 1 ] && exit 0
    elif [ "$CHECK" = 1 ]; then
        echo "journal: NOT on ($DEV${VOL:+ on $VOL}); run without --check to repair + enable" >&2
        exit 1
    fi
    [ "$(id -u)" = 0 ] || { echo "asking for sudo (fsck/enableJournal need root)"; exec sudo "$0" "$TARGET"; }
    if [ -n "$VOL" ]; then
        diskutil unmount "$DEV" >/dev/null
    fi
    ok=0
    for try in 1 2 3; do
        echo "fsck_hfs -fy $DEV (pass $try)"
        if /sbin/fsck_hfs -fy "$DEV"; then ok=1; break; fi
    done
    [ "$ok" = 1 ] || { echo "fsck_hfs could not repair $DEV; journal NOT enabled, do not write this card" >&2; exit 1; }
    for try in 1 2 3 4 5 6 7 8 9 10; do
        diskutil mount "$DEV" >/dev/null 2>&1 || true
        VOL=$(mount | sed -n "s|^$DEV on \(.*\) (.*|\1|p")
        [ -n "$VOL" ] && break
        sleep 1
    done
    [ -n "$VOL" ] || { echo "$DEV did not mount again after fsck" >&2; exit 1; }
    if mount | grep "^$DEV on " | grep -q journaled; then
        echo "journal: already on ($DEV on $VOL)"
    elif diskutil enableJournal "$VOL" >/dev/null && mount | grep "^$DEV on " | grep -q journaled; then
        echo "journal: turned on and verified ($DEV on $VOL)"
    else
        echo "journal: enableJournal failed or not verified; iOS will full-check at each start" >&2
        exit 1
    fi
    echo "next: eject cleanly (diskutil eject \"$VOL\"), then boot; a hard power-off should replay, not full-fsck"
    ;;
Linux)
    [ -e "$TARGET" ] || { echo "$TARGET: no such file/device" >&2; exit 1; }
    if command -v fsck.hfsplus >/dev/null 2>&1; then
        echo "checking (read-only): fsck.hfsplus -n $TARGET"
        fsck.hfsplus -n "$TARGET" || {
            echo "volume is dirty/damaged: repair it on macOS (fsck_hfs -fy + enableJournal);" >&2
            echo "do NOT hand-clear the dirty bit in the volume header" >&2
            exit 1
        }
    else
        echo "fsck.hfsplus not installed (hfsprogs); cannot check $TARGET here" >&2
    fi
    if [ "$CHECK" = 1 ]; then
        echo "note: clean != journaled; this check cannot prove a journal exists"
        exit 0
    fi
    echo "refusing to enable a journal in place on Linux: hfsprogs has no safe" >&2
    echo "equivalent of diskutil enableJournal for an existing volume, and this" >&2
    echo "script never hand-writes journal structures or header bits." >&2
    echo "Options: (1) create the volume journaled: mkfs.hfsplus -J (unverified" >&2
    echo "on device), then populate it; (2) run this script on macOS against the" >&2
    echo "mounted card/image before writing; (3) reuse an already-journaled" >&2
    echo "template image and update it incrementally (tools/sd_update.sh path)." >&2
    exit 1
    ;;
*)
    echo "unsupported host $(uname -s): use macOS (diskutil) or Linux (check-only)" >&2
    exit 1
    ;;
esac
