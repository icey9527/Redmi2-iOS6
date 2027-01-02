#!/bin/sh
# rootfs_trim_emmc.sh MOUNT -- eMMC (p30/disk0s1) daily-use trim for
# iOS 6.1.3 (10B329) on Redmi 2 wt88047. Unlike rootfs_trim.sh (530 MB md0
# RAM disk, Lock Screen only), this keeps Chinese UI/input, Emoji, default
# wallpaper/ringtone, and daily apps.
set -eu

M=${1:?usage: rootfs_trim_emmc.sh MOUNT}
DRY_RUN=${DRY_RUN:-1}
KEEP_LANG=${KEEP_LANG:-zh_CN,en}
KEEP_APPS=${KEEP_APPS:-}
TRIM_LPROJ=${TRIM_LPROJ:-0}
TRIM_DAEMONS=${TRIM_DAEMONS:-0}
MANIFEST=${MANIFEST:-./rootfs-trim-manifest.txt}

[ -x "$M/sbin/launchd" ] && [ -f "$M/System/Library/CoreServices/SystemVersion.plist" ] ||
    { echo "$M is not an iOS root filesystem" >&2; exit 1; }
# eMMC invariant: fstab must exist and match the p30 mapping.
[ -f "$M/private/etc/fstab" ] ||
    { echo "missing $M/private/etc/fstab; refusing" >&2; exit 1; }
grep -qx '/dev/disk0s1 / hfs rw 0 1' "$M/private/etc/fstab" ||
    { echo "fstab is not '/dev/disk0s1 / hfs rw 0 1'; refusing" >&2; exit 1; }
# Red lines must exist before trim.
for p in System/Library/Caches/com.apple.dyld \
         System/Library/Fonts/Cache \
         System/Library/TextInput; do
    [ -e "$M/$p" ] || { echo "red-line path missing: $p" >&2; exit 1; }
done
ls "$M/System/Library/Fonts/Cache"/STHeiti-*.ttc >/dev/null 2>&1 ||
    { echo "STHeiti missing; Chinese would break, refusing" >&2; exit 1; }

: > "$MANIFEST"
total_kb=0
note() { # path action
    [ -e "$M/$1" ] || [ -L "$M/$1" ] || return 0
    kb=$(du -sk "$M/$1" 2>/dev/null | awk 'NR==1{print $1}' || true)
    case "${kb:-}" in ''|*[!0-9]*) kb=0 ;; esac
    total_kb=$((total_kb + kb))
    printf '%s\t%s KB\t%s\n' "$2" "$kb" "$1" >> "$MANIFEST"
    if [ "$DRY_RUN" != 1 ]; then
        case "$2" in
            rm) rm -rf -- "$M/$1" ;;
            disable-daemon) mv "$M/$1" "$M/$1.bak" ;;
        esac
    fi
}

# --- Space: safe data/resource removal (binaries stay) ---
note private/var/mobile/Library/PreinstalledAssets rm
note System/Library/Assistant rm
note System/Library/SpringBoardPlugins/Assistant.uibundle rm
note System/Library/PrivateFrameworks/VoiceServices.framework/TTSResources rm
note System/Library/PrivateFrameworks/VoiceServices.framework/RecognitionResources rm
note System/Library/PrivateFrameworks/SportsWorkout.framework/voices rm
note System/Library/PrivateFrameworks/CoreHandwriting.framework/CDModel-bin rm
note System/Library/CoreServices/VoiceOverTouch.app rm
note usr/standalone/update rm
note Developer rm
note System/Library/Frameworks/GameKit.framework/GameKit@2x.artwork rm
note System/Library/Frameworks/GameKit.framework/GameKit@2x~iphone.artwork rm
for p in "$M"/System/Library/PrivateFrameworks/GeoServices.framework/*.shieldpack; do
    [ -e "$p" ] && note "System/Library/PrivateFrameworks/GeoServices.framework/$(basename "$p")" rm
done

# Ringtones: keep Marimba/Alarm/Opening/default so sounds stay usable.
for p in "$M"/Library/Ringtones/*; do
    [ -e "$p" ] || continue
    case "$(basename "$p")" in
        Marimba.m4r|Alarm.m4r|Opening.m4r|*Default*|*default*) ;;
        *) note "${p#"$M"/}" rm ;;
    esac
done
# Wallpapers: keep the iPhone directory and first wallpaper pair (100.*).
if [ -d "$M/Library/Wallpaper/iPhone" ]; then
    for p in "$M"/Library/Wallpaper/iPhone/*; do
        [ -e "$p" ] || continue
        case "$(basename "$p")" in
            100.*|100@2x.*|101.*|101@2x.*|*Default*|*default*) ;;
            *) note "${p#"$M"/}" rm ;;
        esac
    done
fi

# --- Language: keep zh_CN + en + emoji TextInput bundles ---
for t in "$M"/System/Library/TextInput/*.bundle; do
    [ -e "$t" ] || continue
    b=$(basename "$t")
    keep=0
    case "$b" in *emoji*|*Emoji*) keep=1 ;; esac
    case ",$KEEP_LANG," in *,zh_CN,*) case "$b" in *zh*|*Chinese*|*Pinyin*|*Cangjie*|*Zhuyin*|*Stroke*|*Wubi*) keep=1;; esac;; esac
    case ",$KEEP_LANG," in *,en,*) case "$b" in *TextInput_en*|*_en.*) keep=1;; esac;; esac
    [ "$keep" = 1 ] || note "System/Library/TextInput/$b" rm
done

# --- Apps: only when KEEP_APPS is explicitly set ---
if [ -n "$KEEP_APPS" ]; then
    for a in "$M"/Applications/*.app; do
        [ -e "$a" ] || continue
        b=$(basename "$a" .app); keep=0
        for k in $KEEP_APPS; do [ "$b" = "$k" ] && keep=1; done
        case "$b" in Setup|Preferences|kbd) keep=1;; esac
        [ "$keep" = 1 ] || note "Applications/$b.app" rm
    done
fi

# --- Optional lproj pruning: apps only, never frameworks ---
if [ "$TRIM_LPROJ" = 1 ]; then
    for l in "$M"/Applications/*.app/*.lproj; do
        [ -e "$l" ] || continue
        b=$(basename "$l" .lproj); keep=0
        case ",$KEEP_LANG," in *",$b,"*) keep=1;; esac
        case "$b" in en|English|zh_CN|zh-Hans|Base) keep=1;; esac
        [ "$keep" = 1 ] || note "${l#"$M"/}" rm
    done
fi

# --- LaunchDaemons: rename to .bak, tiered (reversible) ---
if [ "$TRIM_DAEMONS" = 1 ] || [ "$TRIM_DAEMONS" = 2 ]; then
    TIER1="OTACrashCopier OTATaskingAgent mobile.softwareupdated \
softwareupdateservicesd appsupport.cplogd apsd.tcpdump.en0 \
apsd.tcpdump.pdp_ip0 marcoagent DumpPanic awdd daily adid printd \
assistivetouchd SubmitDiagInfo"
    TIER2="apsd atc gamed itunescloudd itunesstored AOSNotification \
dataaccess.dataaccessd assistantd searchd syncdefaultsd mstreamd passd ubd"
    for d in $TIER1; do
        note "System/Library/LaunchDaemons/com.apple.$d.plist" disable-daemon
    done
    if [ "$TRIM_DAEMONS" = 2 ]; then
        for d in $TIER2; do
            note "System/Library/LaunchDaemons/com.apple.$d.plist" disable-daemon
        done
    fi
fi

printf 'TOTAL\t%s KB (~%s MB) dry_run=%s\n' "$total_kb" "$((total_kb/1024))" "$DRY_RUN" >> "$MANIFEST"
cat "$MANIFEST"
exit 0
