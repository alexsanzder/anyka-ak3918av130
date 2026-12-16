#!/bin/sh
# Host test of gp5_flash.sh with shims: fake MTD file, fake flashcp/killall/reboot.
# Proves: good write -> verify -> reboot; corrupt write -> 3 tries -> failed, NO
# reboot; unreadable partition (jammed pinmux) -> failed before any write.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
T=$(mktemp -d)
SH=$HERE/../gp5_flash.sh
mkdir -p "$T/shim"
printf '#!/bin/sh\nexit 0\n' > "$T/shim/killall"
printf '#!/bin/sh\necho reboot >> %s/events\n' "$T" > "$T/shim/reboot"
chmod +x "$T/shim/killall" "$T/shim/reboot"
fails=0
ok() { if [ "$2" = 1 ]; then echo "PASS $1"; else echo "FAIL $1"; fails=$((fails+1)); fi; }

head -c 65536 /dev/urandom > "$T/img"; printf 'hsqs' | dd of="$T/img" conv=notrunc 2>/dev/null
MD5=$(md5sum "$T/img" | sed 's/ .*//'); SIZE=65536

run() {  # $1 = flashcp behaviour: good|bad ; $2 = initial MTD head
    rm -f "$T/events" "$T/gp5_update.state" "$T/gp5_flash.log" "$T/tries"
    head -c 65536 /dev/zero > "$T/mtd"; printf '%s' "$2" | dd of="$T/mtd" conv=notrunc 2>/dev/null
    if [ "$1" = good ]; then
        printf '#!/bin/sh\ncp "$1" "$2"\n' > "$T/flashcp_static"
    else
        printf '#!/bin/sh\necho x >> %s/tries\nhead -c 65536 /dev/zero > "$2"\n' "$T" > "$T/flashcp_static"
    fi
    chmod +x "$T/flashcp_static"
    PATH="$T/shim:$PATH" GP5_UPDATE_DIR=$T GP5_MTD=$T/mtd sh "$SH" "$T/img" "$MD5" "$SIZE"
}

run good hsqs
ok "good write ends in rebooting" $([ "$(cat $T/gp5_update.state)" = rebooting ] && echo 1 || echo 0)
ok "good write calls reboot" $([ -f $T/events ] && echo 1 || echo 0)
ok "partition matches image" $(cmp -s "$T/img" "$T/mtd" && echo 1 || echo 0)

run bad hsqs
ok "bad write -> failed state" $(grep -q '^failed: write/verify failed 3x' $T/gp5_update.state && echo 1 || echo 0)
ok "bad write tried 3 times" $([ "$(wc -l < $T/tries)" = 3 ] && echo 1 || echo 0)
ok "bad write does NOT reboot" $([ ! -f $T/events ] && echo 1 || echo 0)

run good "$(printf '\356\356\356\356')"
ok "jammed partition -> failed before writing" $(grep -q 'not readable' $T/gp5_update.state && echo 1 || echo 0)
ok "jammed partition left untouched" $(! cmp -s "$T/img" "$T/mtd" && echo 1 || echo 0)

[ "$fails" = 0 ] && echo "ALL PASSED" || { echo "FAILED: $fails"; exit 1; }
