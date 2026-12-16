# Anyka AK3918AV130 — Custom firmware

Custom cloud-free firmware for the GNCC GP5 PTZ camera (Anyka AK3918AV130 SoC),
with local RTSP streaming, full PTZ motor control, and Wi-Fi OTA updates.
Part of the [Renewvan](https://github.com/renewvan) project.

## What this does

- **Local RTSP** — 2304x1296 H.264 + G.711A audio on port 554, no cloud
- **PTZ** — absolute pan/tilt via named pipe, homed at boot, accurate to ±1 degree
- **HTTP API** — token-protected PTZ (`/ptz`), Wi-Fi settings (`/wifi`) and remote
  firmware update (`/update`) on port 80, so telnet can be switched off
- **Wi-Fi OTA** — full reflash over HTTP (`POST /update`) or telnet, no serial cable, no disassembly

## Hardware

| Part | Detail |
|---|---|
| SoC | Anyka AK3918AV130 (ARM926EJ-S, 64MB DDR2) |
| Flash | ZB25VQ64 — 8MB SPI NOR |
| Sensor | varies by batch, I2C 0x30, 2304x1296 MIPI CSI-2: SC3A3F (unit 1) or SC3336 (unit 2, chip ID 0xcc41) — `start.sh` detects which |
| Wi-Fi | ATBM6132 5GHz |
| Motors | 2x stepper via TMI8152B driver, gv_step_motor.ko |
| Camera | GNCC GP5 (retail: `GP5_A10S14A5`) |

Flash layout (vendor, 8MB NOR):

```
mtd0  256KB  uboot
mtd1   64KB  dtb
mtd2 1792KB  kernel
mtd3  960KB  rootfs
mtd4 4736KB  app       <- this firmware lives here
mtd5  384KB  config    <- jffs2, survives reflash (/conf)
```

## Findings that matter upstream

### GPIO 46 = SPI0_CLK — never drive it

GPIO 46 is the flash clock pad (SDK: `ak3918av130_pinctrl.c` line 388,
`/* GPIO46, eMMC_MCLK, SPI0_CLK */`). `gpio_request(46)` switches the pad mux
to GPIO mode; `gpio_free` does **not** restore it.

Symptoms while jammed:
- All `/dev/mtd*` reads return solid `0xEE`
- `MEMERASE` returns `Connection timed out`
- squashfs libs unreadable, RTSP dead

Live fix without reboot — restore mux via `/dev/mem`:

```sh
# read current value at SYSCTRL+0x188 (pin 46 field = bits 18-20, value 2 = SPI0_CLK)
/tmp/mtdtool peek /dev/mem 0x08000188

# example: if register reads 0x1b412480, write back with bits 18-20 set to 2:
/tmp/mtdtool poke32 /dev/mem 0x08000188 0x1b492480
```

This tripped every OTA flash attempt until the root cause was found. Any port
that uses GPIO 46 for PTZ will reproduce this.

### gv_step_motor ioctl ABI (verified end-to-end)

Command base: `0x40044D6E`. Full 11-command dispatch table reverse-engineered
from `gv_step_motor.ko` disassembly:

| i | ioctl | size | purpose |
|---|---|---|---|
| 0 | CMD_INIT | 48B | `{max_h, max_v, mode, gpio_model, spd_h, spd_v, start_h, start_v, lmin_h, lmin_v, lmax_h, lmax_v}` |
| 2 | CMD_SET_STEP | 16B | `{motor_index, direction, step, extra}` |
| 3 | CMD_GET_REMAIN | 16B | readback remaining steps |
| 4 | CMD_SET_SPEED | 8B | `{motor_index, speed}` |
| 5 | CMD_DUMP | — | printk status |
| 6 | CMD_GET_STEP | 16B | readback current step |
| 7 | CMD_GET_SPEC | 56B | motor spec struct |
| 8 | CMD_GET_STATUS | 8B | `{motor_index, status}` |
| 9 | CMD_ZERO | — | home both motors |
| 10 | CMD_SET_CUR_STEP | 16B | set current position |

Limits on this unit: pan 4038 steps (355 degrees), tilt 967 steps (85 degrees).
No external enable pin needed — `libgv_ipc.so` id-to-gpio table (id=23->gpio=46)
is a red herring; that is the flash clock pin.

### Sensors differ per production batch

Same retail model, different sensors at I2C `0x30` (2304x1296, MIPI 2-lane):
SC3A3F on one unit, SC3336 (ID `0xcc41` at reg `0x3107`) on another. The vendor
sensor modules `insmod` successfully even when `check_id=1` rejects the chip, so
judge a match by the kernel log (`<name>_match fail`), never by the exit code.
`start.sh` tries each module that the unit's stock app ships and points
`rtsp.ini` at the matching `isp_<sensor>_mipi_2lane_av130.conf`. Always build
the APP image from the unit's OWN stock app partition (`build-app-image.sh
<stock-app-dir> <image>`): modules differ between batches.

## Building

Needs the Anyka SDK checkout (proprietary, not redistributed) and an ARM uClibc
cross compiler (`arm-unknown-linux-uclibcgnueabi-gcc`, e.g. the crosstool-ng build
shipped with [ipcd](https://github.com/medevil84/ipcd)) on `PATH`.

```sh
export PATH=<x-tools>/arm-unknown-linux-uclibcgnueabi/bin:$PATH
export SDK=<path>/AnyCloud39AV130_SDK_V1.03   # optional if it sits next to this directory
make                                           # gp5_ipcd, gp5_webui, ptz_daemon
./build-app-image.sh <stock-app-dir> app.bin   # the unit's own unsquashed app partition
```

## OTA flash procedure (telnet; first install only)

Use this once to get the HTTP update path onto a camera that does not have it
yet. After that, use [Remote update](#remote-update-without-telnet).

No serial cable required after initial setup.

```sh
# 1. Host: serve the new image
cd <project-dir> && python3 -m http.server 8765 --bind <host-ip>

# 2. Camera (telnet): download
wget -O /tmp/app.bin http://<host>:8765/app.bin
wget -O /tmp/flashcp_static http://<host>:8765/flashcp_static
chmod +x /tmp/flashcp_static
md5sum /tmp/app.bin   # verify before writing

# 3. Restore GPIO 46 mux if ptz_daemon ran this boot (see finding above)
# bits 18-20 of 0x08000188 must be 2

# 4. Flash DETACHED (foreground = killed on telnet disconnect)
busybox setsid /tmp/flashcp_static /tmp/app.bin /dev/mtd4 \
  > /tmp/flashcp.log 2>&1 &

# 5. Poll until "Verifying... Done."
cat /tmp/flashcp.log

# 6. Verify partition content matches image md5, then reboot
dd if=/dev/mtd4 bs=512 count=8784 | md5sum
reboot
```

## PTZ control

```sh
# Move to absolute angle (ptz_daemon homes at boot automatically)
echo "pan 90"   > /tmp/ptz_cmd   # 0-355 degrees
echo "tilt 30"  > /tmp/ptz_cmd   # 0-85 degrees
echo "home"     > /tmp/ptz_cmd
cat /tmp/ptz_pos

# Enable PTZ at boot (default: off, to prevent GPIO 46 issues)
touch /conf/gp5_ptz_enable && reboot
```

## HTTP API (gp5_webui, port 80)

Everything except `GET /` (the Wi-Fi page) needs `Authorization: Bearer <token>`,
where the token is the first line of `/conf/gp5_token` (16-128 printable
characters, no spaces). **No token file = locked**: those requests get `401`.
Tokens are compared in constant time and never logged or displayed.

```sh
# one-time, before telnet is turned off: generate on the host, store it as GP5_TOKEN in the
# hub's .env, and write the same value on the camera (telnet or serial)
python3 -c 'import secrets; print(secrets.token_hex(24))'
echo <token> > /conf/gp5_token && chmod 600 /conf/gp5_token

curl -H "Authorization: Bearer $T" http://<cam>/ptz
# {"pan_deg":177,"tilt_deg":42,"pan_max_deg":355,"tilt_max_deg":85,"moving":false}
curl -H "Authorization: Bearer $T" -d '{"pan_deg":90,"tilt_deg":20}' http://<cam>/ptz   # 202
curl -H "Authorization: Bearer $T" -d '{"home":true}' http://<cam>/ptz                  # 202, re-homes
```

| Request | Result |
|---|---|
| `GET /ptz` | `200` position JSON; `503` if `ptz_daemon` is not running (no `/conf/gp5_ptz_enable`) |
| `POST /ptz` `{"pan_deg":N,"tilt_deg":N}` (either or both) | `202`; absolute move, replaces a move in progress. Values are rounded to whole degrees |
| `POST /ptz` `{"home":true}` | `202`; re-runs homing (`moving` is true while it runs) |
| `POST /ptz` with a non-number, `NaN`, a value outside 0..355 / 0..85, an empty or mixed body | `400` |
| `POST /wifi` (urlencoded `ssid`, `psk`) | needs the token; the page on `/` sends it from a token field |
| any of the above without a valid token | `401` |

Hub side: `GP5_TOKEN` in the hub's `.env` holds the same value.

## Remote update without telnet

`POST /update` with the raw app image as the body replaces the app partition
(`/dev/mtd4`), then reboots. Same token as above.

```sh
IMG=app-unit2.bin
curl -H "Authorization: Bearer $T" -H "X-Image-MD5: $(md5sum $IMG | cut -d' ' -f1)" \
     --data-binary @$IMG http://<cam>/update            # 202 once the upload is verified
curl -H "Authorization: Bearer $T" http://<cam>/update  # {"state":"writing|verifying|rebooting|failed: ..."}
```

What the camera checks before touching flash: size is a multiple of 4096 and
<= 0x4A0000 (the partition), squashfs magic `hsqs`, md5 matches `X-Image-MD5`,
enough free space in `/tmp`, no other update running (`409`). Then
`gp5_flash.sh` (copied to `/tmp` with `flashcp_static` and `mtdtool`, because
`/app` is the squashfs being overwritten) stops `ptz_daemon` and `gp5_ipcd`,
restores the GPIO 46 SPI0_CLK mux if it is wrong, refuses to write if the
partition is not readable (jammed mux), writes with up to three attempts,
verifies by md5 of the partition, and reboots. If all three attempts fail it
does **not** reboot (state `failed: ...`); recover with the serial or SD path
(`FLASHING.md`). A power cut during the write needs the same recovery.

The first install of an image containing `/update` has to go through the
telnet OTA procedure above; later updates use only HTTP. Never stage an image
on a shared host: it contains the baked Wi-Fi credentials.

The stock vendor daemon (`/app/bin/ipc`) and its `libgv_*` libraries are dropped
from the image: `gp5_ipcd` replaces them and nothing references them. That takes
the image from 4.8 MB to 3.3 MB of the 4.7 MB app partition, leaving room to grow.

## Commissioning checklist (van)

1. Build the image (`make && ./build-app-image.sh <unit stock app> app.bin`), install it.
2. Generate a random token, write it to `/conf/gp5_token`, store it as `GP5_TOKEN` in the hub's `.env`.
3. Check `GET /ptz`, a move and `home` with the token; `401` without it; `POST /wifi` without it is `401`.
4. Test `POST /update` (re-flashing the same image is a fine test) and watch the state through `rebooting`.
5. **Last step:** `touch /conf/gp5_telnet_disable`, reboot (an HTTP update does it), and check port 23 is closed.
   Telnet can be brought back only with serial access (delete the flag) or a firmware that no longer honours it.

Host tests (no camera needed): `gcc -O2 -o /tmp/gp5_webui_host gp5_webui.c -lm &&
python3 tests/test_webui.py` and `sh tests/test_flash_script.sh`.

## Repository layout

```
build-app-image.sh    builds the squashfs APP image
start.sh              camera boot script
rtsp.ini              stream config (sensor, resolution, codec)
ptz_daemon.c          named-pipe PTZ daemon (absolute angles)
gp5_webui.c           port 80: Wi-Fi page, token-protected /ptz, /wifi, /update
gp5_flash.sh          on-camera flasher run by POST /update
tests/                host tests for gp5_webui and gp5_flash.sh
motor_ctl.c           raw ioctl helper for /dev/gv-motor
motor_ctl.sh          pipe-writer wrapper script
flashcp_static.c      static erase+write+verify for /dev/mtd*
mtdtool.c             MTD dump/erase/write + /dev/mem peek/poke
FLASHING.md           serial flash procedure (U-Boot, flash.py)
gp5_tool.py           U-Boot serial tool: backup check, sensor ID, flash-app, stock restore
gp5_probe.py          read-only boot log + U-Boot probe + full flash backup
docs/                 technical notes
```

## Related

- [Renewvan project](https://github.com/renewvan) — van monitoring system
- [AnyCloud39AV130 SDK](https://github.com/Link-WQS/ANYKA_130L_SDK) — vendor kernel + drivers
- [thingino discussion #1387](https://github.com/themactep/thingino-firmware/discussions/1387) — community research on this camera

## License

Original code (`ptz_daemon.c`, `gp5_webui.c`, `gp5_flash.sh`, `motor_ctl.c`, `flashcp_static.c`, `mtdtool.c`,
`build-app-image.sh`, `start.sh`): MIT.

Vendor SDK libraries and kernel modules: proprietary Anyka. Not redistributed.
