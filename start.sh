#!/bin/sh
# gp5-firmware: replaces the stock cloud daemon (/tmp/daemon @ipc).
# Runs the local RTSP camera app. Called from /app/init/app_init.sh.
export PATH=/bin:/sbin:/usr/bin:/usr/sbin:/app/bin
export LD_LIBRARY_PATH=/lib:/app/lib

# --- Wi-Fi credentials -------------------------------------------------------
# /conf (jffs2, writable, survives reflashes) takes priority, so changing
# networks (e.g. the van router) only needs a new /conf/gp5_wifi.conf —
# no reflash. Fall back to the credentials baked into the image.
WPA_CONF=/app/config/wpa_supplicant.conf
[ -f /conf/gp5_wifi.conf ] && WPA_CONF=/conf/gp5_wifi.conf

# --- Wi-Fi bring-up ----------------------------------------------------------
# ATBM6132 driver (fullmac); insmod -> wlan0 -> wpa_supplicant -> udhcpc.
WIFI_KO=/app/drivers/atbm6132c_wifi_usb.ko
mkdir -p /var/run/wpa_supplicant
if [ -f "$WPA_CONF" ]; then
    [ -d /sys/class/net/wlan0 ] || insmod $WIFI_KO 2>/dev/null
    sleep 1
    if [ -d /sys/class/net/wlan0 ]; then
        ifconfig wlan0 up
        wpa_supplicant -B -i wlan0 -c $WPA_CONF -P /var/run/wpa_supplicant.pid
        udhcpc -i wlan0 -b -p /var/run/udhcpc.pid
    else
        echo "gp5: wlan0 did not appear after insmod" >&2
    fi
fi

# --- sensor driver -----------------------------------------------------------
# Stock's load_ak_driver.sh has sensor_drin.sh COMMENTED OUT: the stock cloud
# daemon loaded the sensor in-process, AFTER ak_isp had started MCLK (the sensor
# needs MCLK before it answers I2C). start.sh runs late enough.
# GP5 units ship different sensors at I2C 0x30 (unit 1: SC3A3F, unit 2: SC3336).
# The vendor modules insmod successfully even when check_id rejects the chip, so
# the verdict is the kernel log ("<name>_match fail"), not the insmod exit code.
SENSOR_KO_DIR=/app/ak/modules
SENSOR=""
for S in sc3a3f sc3336; do
    [ -f $SENSOR_KO_DIR/sensor_$S.ko ] || continue
    dmesg -c > /dev/null
    echo "gp5: insmod sensor_$S (addr 0x30)"
    # SC3336: the stock app loads it with SENSOR_ID=0x2B3A, which selects the
    # driver's centred 1920x1080 crop mode ("sc3336crop"); full 2304x1296 gives
    # comb/stripe artifacts in the margins on this ISP. See docs/stock-ipc-re.md.
    EXTRA=""
    [ $S = sc3336 ] && EXTRA="SENSOR_ID=0x2B3A"
    if insmod $SENSOR_KO_DIR/sensor_$S.ko check_id=1 SENSOR_I2C_ADDR=0x30 $EXTRA 2>&1 \
            && ! dmesg | grep -qi "match fail"; then
        SENSOR=$S
        break
    fi
    grep -q "^sensor_$S " /proc/modules && rmmod sensor_$S
done
echo "gp5: sensor = ${SENSOR:-NONE}"

# rtsp.ini names the ISP tuning file; point it at the detected sensor's.
CONF=/tmp/rtsp.ini
ISP=/app/ak/sensor/isp_${SENSOR}_mipi_2lane_av130.conf
SIZE=""
if [ "$SENSOR" = sc3336 ]; then
    # crop mode reports sensor id 0x2b3a -> stock tuning file for it, 1080p main
    ISP=/app/ak/sensor/isp_sc2b3ak_mipi_2lane_av130.conf
    SIZE="s/^width\( *\)= 2304/width\1= 1920/; s/^height\( *\)= 1296/height\1= 1080/;"
fi
if [ -n "$SENSOR" ] && [ -f "$ISP" ]; then
    sed "$SIZE s|^isp_conf = .*|isp_conf = $ISP|" /app/config/rtsp.ini > $CONF
else
    cp /app/config/rtsp.ini $CONF
fi
grep "^isp_conf" $CONF

# --- PTZ motor driver --------------------------------------------------------
# gv_step_motor.ko: misc device /dev/gv-motor, ioctl base 0x40044D6E (11 cmds).
# GPIO sequences confirmed from /conf/factory.json: "0,1,2,3" for both H and V.
# TMI8152B motor driver chip enable: GPIO 46 (gv-gpio ioctl 0x4004476e, flags=3).
# motor_ctl in /app/bin/ drives pan/tilt. Direction=1=move, 0=stop.
# Homing takes ~8s. Pan: 4038 steps=355deg. Tilt: 967 steps=85deg.
# Non-fatal: PTZ must never block RTSP video.
MOTOR_KO=/app/drivers/gv_step_motor.ko
if [ -f "$MOTOR_KO" ] && ! grep -q gv_step_motor /proc/modules 2>/dev/null; then
    echo "gp5: insmod gv_step_motor gpioV=0,1,2,3 gpioH=0,1,2,3"
    insmod $MOTOR_KO g_motor_gpioV_seq=0,1,2,3 g_motor_gpioH_seq=0,1,2,3 2>&1 \
        || echo "gp5: motor insmod failed (non-fatal)"
    sleep 1
    echo "gp5: motor node: $(ls /dev/gv-motor 2>/dev/null || echo not found)"
fi

# --- dev shell ---------------------------------------------------------------
# telnetd gives a PASSWORDLESS root shell on port 23.
# ON by default for dev (isolated VLAN). For the van, as the LAST commissioning
# step (after /conf/gp5_token is set and POST /update has been tested):
#   touch /conf/gp5_telnet_disable   - turns it off permanently, no reflash.
# Remote firmware updates then go through the token-protected HTTP endpoint
# (POST /update, see README), or serial/SD as the fallback.
if [ ! -f /conf/gp5_telnet_disable ]; then
    echo "gp5: telnetd started (disable with touch /conf/gp5_telnet_disable)"
    telnetd -l /bin/sh 2>/dev/null &
fi

# --- web UI + HTTP API --------------------------------------------------------
# gp5_webui on :80: Wi-Fi settings page, PTZ API (/ptz) and remote update
# (/update). Everything except the page itself needs
#   Authorization: Bearer <contents of /conf/gp5_token>
# With no /conf/gp5_token the API is locked (401). Set one with:
#   echo <32+ random chars> > /conf/gp5_token; chmod 600 /conf/gp5_token
# A wrong Wi-Fi password is detected (no IP within ~35 s) and rolled back.
if [ -x /app/bin/gp5_webui ] && [ ! -f /conf/gp5_webui_disable ]; then
    echo "gp5: webui on :80 (disable with touch /conf/gp5_webui_disable)"
    busybox setsid /app/bin/gp5_webui >> /tmp/webui.log 2>&1 < /dev/null &
fi

# --- PTZ daemon --------------------------------------------------------------
# ptz_daemon keeps /dev/gv-motor open for the camera's lifetime, homes both
# motors once at boot, then accepts commands via /tmp/ptz_cmd named pipe.
# Protocol: echo "pan 90" > /tmp/ptz_cmd   (angle 0-355)
#           echo "tilt 30" > /tmp/ptz_cmd  (angle 0-85)
#           echo "home"    > /tmp/ptz_cmd  (rehome)
#           cat /tmp/ptz_pos               (read current position)
# Gate: PTZ stays OFF by default until the enable-pin question is settled
# (GPIO 46 turned out to be a SPI flash pin). Enable with:
#   touch /conf/gp5_ptz_enable && reboot
if [ -f /conf/gp5_ptz_enable ] && [ -f /app/bin/ptz_daemon ]; then
    echo "gp5: starting ptz_daemon (enabled via /conf/gp5_ptz_enable)"
    mkdir -p /var/log   # stock rootfs has no /var/log; without it the redirect fails and the daemon never starts
    busybox setsid /app/bin/ptz_daemon >> /var/log/ptz_daemon.log 2>&1 < /dev/null &
else
    echo "gp5: ptz_daemon not started (no /conf/gp5_ptz_enable)"
fi

# --- camera app --------------------------------------------------------------
# image settings (read by gp5_tweaks.c)
# 3DNR buffer: without it the SDK warns "3DNR yuv size out of range" (2304x1296: Y 1458 KB minimum; 1458 gives isp_3d_dma_overflow, use 2916)
# SC3336 crop mode: like stock, no 3DNR sizing and no ISP flip (the crop
# table already outputs the image upright). Other sensors keep the old defaults.
if [ "$SENSOR" = sc3336 ]; then
    export GP5_3DNR_KB=0 GP5_FLIP=0 GP5_MIRROR=0
else
    export GP5_3DNR_KB=2916
    [ -f /conf/gp5_3dnr_off ] && export GP5_3DNR_KB=0
    # 180-degree rotation (touch /conf/gp5_rotate_off to disable)
    if [ ! -f /conf/gp5_rotate_off ]; then export GP5_FLIP=1 GP5_MIRROR=1; fi
fi
# day/night (IR-cut + IR LEDs + ISP night mode), see gp5_daynight.c:
# auto (default) | day | night | off  - boot default from /conf/gp5_daynight,
# runtime override: echo night > /tmp/gp5_daynight
export GP5_DAYNIGHT=auto
# microphone (gp5_tweaks.c gp5_ai_tune): ADC gain + digital volume in dB.
# The SDK sample default (gain 5, no volume) left the mic near-silent.
export GP5_AI_GAIN=8 GP5_AI_VOL=10
[ -f /conf/gp5_daynight ] && export GP5_DAYNIGHT=$(cat /conf/gp5_daynight)
/app/bin/gp5_ipcd -i $CONF &
echo $! > /var/run/gp5_ipcd.pid
