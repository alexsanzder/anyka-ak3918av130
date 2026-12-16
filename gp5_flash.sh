#!/bin/sh
# gp5_flash.sh - write a verified app image to the app partition (/dev/mtd4).
#
# Started by gp5_webui (POST /update) as a detached process, from a COPY in
# /tmp: /app is the squashfs being overwritten, so nothing here may be read
# from /app after the write starts. flashcp_static and mtdtool are copied to
# /tmp next to this script for the same reason.
#
# Usage: gp5_flash.sh <image> <md5> <size-bytes>
# Progress is written to $GP5_UPDATE_DIR/gp5_update.state (read by GET /update):
#   writing | verifying | rebooting | failed: <reason>
# Env: GP5_UPDATE_DIR (default /tmp), GP5_MTD (default /dev/mtd4),
#      GP5_FLASH_DRYRUN=1 (test: validate and report, never touch flash).

IMG=$1; MD5=$2; SIZE=$3
DIR=${GP5_UPDATE_DIR:-/tmp}
MTD=${GP5_MTD:-/dev/mtd4}
STATE=$DIR/gp5_update.state
LOG=$DIR/gp5_flash.log

state() { echo "$1" > "$STATE"; echo "$(date +%T) $1" >> "$LOG"; }
fail()  { state "failed: $1"; exit 1; }

[ -f "$IMG" ] && [ -n "$MD5" ] && [ -n "$SIZE" ] || fail "bad arguments"

if [ "$GP5_FLASH_DRYRUN" = 1 ]; then
    state "dryrun: would write $SIZE bytes (md5 $MD5) to $MTD"
    exit 0
fi

state "writing"

# 1. Stop everything that touches flash, video or the motors. The webui and
#    wpa_supplicant stay up so progress can still be polled.
killall ptz_daemon 2>/dev/null
killall gp5_ipcd 2>/dev/null
sleep 2

# 2. SPI0_CLK pad (GPIO 46) must be in SPI mode or every flash access fails
#    (reads return 0xEE, erase times out). Field = bits 18-20 of 0x08000188, 2 = SPI0_CLK.
if [ -x "$DIR/mtdtool" ]; then
    V=$("$DIR/mtdtool" peek /dev/mem 0x08000188 | sed 's/.*= //')
    case "$V" in 0x*) ;; *) fail "cannot read pinmux ($V)";; esac
    if [ $(( (V >> 18) & 7 )) -ne 2 ]; then
        NEW=$(printf '0x%08x' $(( (V & ~(7 << 18)) | (2 << 18) )))
        echo "pin 46 mux was $V, restoring to $NEW" >> "$LOG"
        "$DIR/mtdtool" poke32 /dev/mem 0x08000188 "$NEW" >> "$LOG" 2>&1
    fi
else
    echo "no mtdtool, pinmux not checked" >> "$LOG"
fi

# 3. The partition must be readable before anything is erased. A jammed pin
#    reads as ee ee ee; the current squashfs starts with "hsqs".
HEAD=$(dd if="$MTD" bs=4 count=1 2>/dev/null)
[ "$HEAD" = "hsqs" ] || fail "app partition not readable (flash pinmux?), nothing written"

# 4. Write + verify, up to three attempts (a partly written partition is
#    only recovered by a successful write).
BLOCKS=$(( SIZE / 512 ))
OK=0
for TRY in 1 2 3; do
    state "writing"
    echo "flashcp try $TRY" >> "$LOG"
    if "$DIR/flashcp_static" "$IMG" "$MTD" >> "$LOG" 2>&1; then
        state "verifying"
        GOT=$(dd if="$MTD" bs=512 count=$BLOCKS 2>/dev/null | md5sum | sed 's/ .*//')
        if [ "$GOT" = "$MD5" ]; then OK=1; break; fi
        echo "verify mismatch: $GOT != $MD5" >> "$LOG"
    fi
done
[ "$OK" = 1 ] || fail "write/verify failed 3x - do NOT reboot; recover via serial/SD (see FLASHING.md)"

state "rebooting"
sync
sleep 2
reboot
