#!/bin/sh
# build-app-image.sh - pack a flashable APP partition (squashfs) for the GP5.
#
# Base: stock APP from the dumped firmware (kernel modules, sensor confs,
# Anyka runtime libs, load scripts). Replaced: the cloud daemon startup
# runs our gp5_ipcd instead of /tmp/daemon @ipc.
#
# Usage: ./build-app-image.sh [stock-app-dir] [image-name]
#   stock-app-dir: the APP partition of the unit being flashed, unsquashed
#   (default ./stock-app = unit 1). Each unit must use ITS OWN stock app:
#   kernel modules and sensor drivers differ between production batches
#   (unit 1: SC3A3F, unit 2: SC3336 + a different ak_isp/ak_hcd build).
#   image-name defaults to app.bin.

set -e

STOCK=${1:-$(dirname $0)/stock-app}
# SDK checkout (platform/lib, os/driver/external): sibling directory unless SDK=/path is set
SDK=${SDK:-$(cd "$(dirname "$0")/.." && pwd)/AnyCloud39AV130_SDK_V1.03}
test -d "$SDK/platform/lib" || { echo "SDK not found at $SDK (set SDK=/path/to/AnyCloud39AV130_SDK_V1.03)"; exit 1; }
OUT=app-image
IMG=${2:-app.bin}

test -d "$STOCK" || { echo "stock app dir not found: $STOCK"; exit 1; }
test -x gp5_ipcd || { echo "run make first"; exit 1; }
test -x gp5_webui || { echo "run make first (builds gp5_webui, ptz_daemon)"; exit 1; }
test -x flashcp_static && test -x mtdtool || { echo "flashcp_static / mtdtool missing"; exit 1; }

rm -rf $OUT
cp -a "$STOCK" $OUT

# install our app
install -D -m 755 gp5_ipcd $OUT/bin/gp5_ipcd
install -D -m 755 gp5_webui $OUT/bin/gp5_webui
install -D -m 644 rtsp.ini $OUT/config/rtsp.ini
install -D -m 600 wpa_supplicant.conf $OUT/config/wpa_supplicant.conf
install -D -m 755 start.sh $OUT/ipcd/start.sh
install -D -m 755 motor_ctl.sh $OUT/bin/motor_ctl
install -D -m 755 motor_ctl $OUT/bin/motor_ctl_raw
install -D -m 755 motor_test.sh $OUT/bin/motor_test.sh
install -D -m 755 ptz_daemon $OUT/bin/ptz_daemon
# remote-update helpers (gp5_webui POST /update copies these to /tmp before flashing)
install -D -m 755 gp5_flash.sh $OUT/bin/gp5_flash.sh
install -D -m 755 flashcp_static $OUT/bin/flashcp_static
install -D -m 755 mtdtool $OUT/bin/mtdtool

# drop the stock vendor daemon: gp5_ipcd replaces it, nothing in start.sh,
# app_init.sh or load_ak_driver.sh references it (checked), and gp5_ipcd links no libgv_*.
# Frees ~4 MB of the 4.7 MB app partition and leaves no vendor cloud code in /app/bin or /app/lib.
rm -f $OUT/bin/ipc $OUT/lib/libgv_*.so $OUT/lib/libgv_*.so.sign

# install Anyka platform libs from the SDK (stock /app/lib only has GV wrappers;
# gp5_ipcd links the plat/mpi/rtsp/app libs we built against)
SDK_LIB=$SDK/platform/lib
for L in plat_common plat_mem plat_thread plat_log plat_osal mpi_venc plat_dbg \
         plat_audio_detect rtsp_server app_its app_video plat_timer \
         akaudiofilter akaudiocodec plat_vi plat_isp_sdk plat_vpss \
         mpi_aenc plat_ai plat_vqe akmp3 akaac akamr; do
    install -m 755 "$SDK_LIB/lib$L.so" $OUT/lib/lib$L.so
done

# Encoder/ISP drivers must match the SDK V1.03 libs gp5_ipcd links
# (libmpi_venc V3.0.02 needs ak_venc_adapter V2.0.16). Older production batches
# (unit 2: ak_isp 1.0.12, ak_venc_adapter V2.0.13, ak_venc_bridge 2.0.06) lack an
# ioctl the lib uses ("venc_adaper_ioctl: cmd 1080317646 not found" -> "open venc
# failed"). If the unit's adapter differs from the SDK's, ship the SDK trio.
# Verified live on unit 2: 2304x1296 H.264 at ~20 fps with the SDK trio.
SDK_KO=$SDK/os/driver/external
if ! cmp -s "$SDK_KO/ak_venc_adapter.ko" $OUT/ak/modules/ak_venc_adapter.ko; then
    # KEEP_STOCK_ISP=1: keep the unit's own ak_isp (only swap the encoder pair).
    # Testing on unit 2: the SDK ak_isp 1.0.16 with the unit's older sensor
    # driver/tuning file is the suspect for comb lines in the last ~110 output rows.
    SWAP="ak_isp ak_venc_adapter ak_venc_bridge"
    [ "${KEEP_STOCK_ISP:-0}" = 1 ] && SWAP="ak_venc_adapter ak_venc_bridge"
    for M in $SWAP; do
        install -m 644 "$SDK_KO/$M.ko" $OUT/ak/modules/$M.ko
        echo "replaced $M.ko with the SDK V1.03 build"
    done
fi

# repoint boot: app_init.sh runs /tmp/daemon @ipc -> run our start.sh instead
sed -i 's|^\(/tmp/daemon @ipc\)$|#\1\n/app/ipcd/start.sh|' $OUT/init/app_init.sh
grep -n "daemon @ipc\|ipcd/start" $OUT/init/app_init.sh

# sensor load order: do NOT insmod the sensor in load_ak_driver.sh. The sensor
# needs MCLK from ak_isp (camera_set_sclk csi0_sclk) before it answers I2C -
# stock's daemon loads the sensor AFTER all ak modules. start.sh does it.
python3 - <<'PYEOF'
p = 'app-image/ak/load_ak_driver.sh'
s = open(p).read()
marker = '# gp5-firmware: sensor BEFORE ak_isp so the ISP probe binds it'
if marker in s:
    # remove a previously inserted block (up to the ak_isp guard line)
    start = s.index(marker)
    end = s.index('lsmod | grep "ak_isp" > /dev/null', start)
    s = s[:start] + s[end:]
    open(p, 'w').write(s)
    print('load_ak_driver.sh: sensor block removed (start.sh loads it)')
else:
    print('load_ak_driver.sh: clean, sensor loads from start.sh')
PYEOF

# pack: match stock app image parameters exactly (squashfs 4.0, xz, 64K blocks)
# xz with explicit 64K dict: the kernel 4.4 xz_dec fails on some blocks when
# mksquashfs picks larger dictionaries (defaults drifted with newer mksquashfs).
# Small dict = every block self-contained, always decodable. (-noI/-noD not set.)
mksquashfs $OUT $IMG -noappend -comp xz -b 65536 -Xdict-size 65536 -all-root

SIZE=$(stat -c %s $IMG)
MAX=4845568
echo "image: $IMG ($SIZE bytes, partition max $MAX)"
if [ "$SIZE" -gt "$MAX" ]; then
    echo "ERROR: image exceeds APP partition size"
    exit 1
fi
echo OK
