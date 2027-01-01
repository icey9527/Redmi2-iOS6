#!/bin/sh
# rootfs_trim_emmc.sh MOUNT -- eMMC (p30/disk0s1) daily-use trim for
# iOS 6.1.3 (10B329) on Redmi 2 wt88047. Unlike rootfs_trim.sh (530 MB md0
# RAM disk, Lock Screen only), this keeps Chinese UI/input and daily apps.
#
# Safety invariants (never violated here):
#  - dyld_shared_cache, frameworks/dylibs, STHeiti, zh/en TextInput kept
#  - /private/etc/fstab must stay "/dev/disk0s1 / hfs rw 0 1" (checked)
#  - journaling is neither created nor removed here; run
#    tools/hfsx_journal.sh --check on the image/card before/after.
#  - LaunchDaemons are renamed *.plist.bak (reversible), never deleted,
#    and only when TRIM_DAEMONS=1. keybagd/VirtualAudio handling in
#    build_rootfs.sh is untouched (not re-added, not re-removed).
#  - DRY_RUN=1 (default) only prints a manifest with sizes.
#
# Knobs:
#  DRY_RUN=0|1            default 1
#  KEEP_LANG=zh_CN,en     languages whose TextInput/lproj survive
#  KEEP_APPS="Setup Preferences MobilePhone MobileSMS ..."  app basenames
#                         without .app; empty = keep ALL apps (default)
#  TRIM_LPROJ=0|1         default 0 (opt-in; apps only, never frameworks)
#  TRIM_DAEMONS=0|1       default 0; 1 = safe tier, 2 = +cautious tier
#  MANIFEST=path          default ./rootfs-trim-manifest.txt
set -eu

if [ "${1:-}" = "--estimate" ]; then
    cat <<'EOF'
rootfs_trim_emmc estimate (no IPSW measured here; ranges are typical
10B329 N94 values, PreinstalledAssets 186 MB is from rootfs_trim.sh):
  PreinstalledAssets            ~186 MB
  Siri/Assistant+VoiceServices  ~120-220 MB (TTS/Recognition/handwriting)
  VoiceOverTouch                ~10-30 MB
  usr/standalone/update         ~30-60 MB (baseband fw, unusable here)
  Developer                     ~20-50 MB
  Wallpaper+Ringtones (keep 1)  ~30-80 MB saved
  GeoServices shieldpacks       ~5-20 MB
  GameKit artwork               ~5-15 MB
  Non-zh/en TextInput+LinguisticData (zh/en kept) ~40-120 MB
  Optional app removal          varies; KEEP_APPS empty keeps all
  Total typical saving          ~450-750 MB on a 4 GB volume
  LaunchDaemons tier1+2         ~0 MB space; RAM/CPU/wakeups only
Run with a real mount + DRY_RUN=1 for exact per-path du numbers.
EOF
    exit 0
fi

M=${1:?usage: rootfs_trim_emmc.sh MOUNT | --estimate}
DRY_RUN=${DRY_RUN:-1}
KEEP_LANG=${KEEP_LANG:-zh_CN,en}
KEEP_APPS=${KEEP_APPS:-}
TRIM_LPROJ=${TRIM_LPROJ:-0}
TRIM_DAEMONS=${TRIM_DAEMONS:-0}
MANIFEST=${MANIFEST:-./rootfs-trim-manifest.txt}

[ -x "$M/sbin/launchd" ] && [ -f "$M/System/Library/CoreServices/SystemVersion.plist" ] ||
    { echo "$M is not an iOS root filesystem" >&2; exit 1; }
# eMMC invariant: refuse to trim a tree whose fstab is not the p30 mapping,
# so an md0/SD tree is never silently converted by this script.
if [ -f "$M/private/etc/fstab" ]; then
    grep -qx '/dev/disk0s1 / hfs rw 0 1' "$M/private/etc/fstab" ||
        { echo "fstab is not '/dev/disk0s1 / hfs rw 0 1'; refusing" >&2; exit 1; }
fi
# Red lines must exist before and after.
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
    kb=$(du -sk "$M/$1" 2>/dev/null | awk '{print $1}')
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
note System/Library/Frameworks/CoreLocation.framework/Support/factory.db rm
for p in "$M"/System/Library/PrivateFrameworks/GeoServices.framework/*.shieldpack; do
    [ -e "$p" ] && note "System/Library/PrivateFrameworks/GeoServices.framework/$(basename "$p")" rm
done
# Wallpapers/ringtones: keep the directory (SpringBoard fallback), drop bulk.
# (Old script removed whole dirs; daily use keeps defaults working.)
for p in "$M"/Library/Wallpaper/* "$M"/Library/Ringtones/*; do
    [ -e "$p" ] || continue
    case "$(basename "$p")" in
        *Default*|*default*) ;;
        *) note "${p#"$M"/}" rm ;;
    esac
done

# --- Language: keep zh_CN + en input; drop other TextInput bundles ---
# LinguisticData/mecabra/tokenizer/langid are KEPT (old script deleted
# them: Chinese candidate prediction/tokenizing breakage risk).
for t in "$M"/System/Library/TextInput/*.bundle; do
    [ -e "$t" ] || continue
    b=$(basename "$t")
    keep=0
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
        # Activation/settings/keyboard are never removable here.
        case "$b" in Setup|Preferences|kbd) keep=1;; esac
        [ "$keep" = 1 ] || note "Applications/$b.app" rm
    done
fi

# --- Optional lproj pruning: kept apps only, never frameworks ---
if [ "$TRIM_LPROJ" = 1 ]; then
    for l in "$M"/Applications/*.app/*.lproj; do
        [ -e "$l" ] || continue
        b=$(basename "$l" .lproj); keep=0
        case ",$KEEP_LANG," in *",$b,"*) keep=1;; esac
        case "$b" in en|English|zh_CN|zh-Hans|Base) keep=1;; esac
        [ "$keep" = 1 ] || note "${l#"$M"/}" rm
    done
fi

# --- LaunchDaemons: rename to .bak, tiered (see report table) ---
if [ "$TRIM_DAEMONS" != 0 ]; then
    TIER1="OTACrashCopier OTATaskingAgent mobile.softwareupdated \
softwareupdateservicesd appsupport.cplogd apsd.tcpdump.en0 \
apsd.tcpdump.pdp_ip0 marcoagent DumpPanic awdd daily adid printd \
assitivetouchd SubmitDiagInfo"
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
    # Never touched: fairplayd installd BTServer mediaserverd configd wifid
    # networkd mDNSResponder backboardd SpringBoard powerd lockdownd
    # CommCenter syslogd mobileassetd securityd accountsd fseventsd notifyd
    # distnoted locationd imagent identityservicesd accessoryd aggregated
    # (locationd/imagent/accessoryd/aggregated: hardware paths still being
    # brought up -- GPS/headset/mic -- so excluded even from tier 2.)
fi

printf 'TOTAL\t%s KB (~%s MB) dry_run=%s\n' "$total_kb" "$((total_kb/1024))" "$DRY_RUN" >> "$MANIFEST"
cat "$MANIFEST"
[ "$DRY_RUN" = 1 ] && echo "dry-run only; re-run DRY_RUN=0 to apply, then hfsx_journal.sh --check + hfs_perms.py --check"
exit 0
