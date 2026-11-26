# Anyka AK3918AV130 — Custom firmware & OpenIPC port

Custom cloud-free firmware for the GNCC GP5 PTZ camera (Anyka AK3918AV130 SoC),
with local RTSP streaming, full PTZ motor control, and Wi-Fi OTA updates.
Part of the [Renewvan](https://github.com/renewvan) project.

## What this does

- **Local RTSP** — 2304x1296 H.264 + G.711A audio on port 554, no cloud
- **PTZ** — absolute pan/tilt via named pipe, homed at boot, accurate to ±1 degree
- **Wi-Fi OTA** — full reflash over telnet + HTTP, no serial cable, no disassembly
- **OpenIPC AV130** — first confirmed buildable OpenIPC image for this chip (see `openipc/`)

## Hardware

| Part | Detail |
|---|---|
| SoC | Anyka AK3918AV130 (ARM926EJ-S, 64MB DDR2) |
| Flash | ZB25VQ64 — 8MB SPI NOR |
| Sensor | SmartSens SC3A3F — 2304x1296 MIPI CSI-2 |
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

This tripped every OTA flash attempt until the root cause was found. Any OpenIPC
port that uses GPIO 46 for PTZ will reproduce this.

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

### SC3A3F sensor

I2C address `0x30`, 2304x1296, MIPI 2-lane. ISP config:
`isp_sc3a3f_mipi_2lane_av130.conf`. The `.ko` is added to the OpenIPC
`anyka-osdrv-ak3918av130` package in this repo.

## OTA flash procedure

No serial cable required after initial setup.

```sh
# 1. Host: serve the new image
cd ~/projects/gp5-firmware && python3 -m http.server 8765 --bind <host-ip>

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

## OpenIPC AV130 build

This repo contains the first confirmed buildable and bootable OpenIPC image for the
AK3918AV130 chip. Build from [OpenIPC/firmware](https://github.com/OpenIPC/firmware):

```sh
# Add SC3A3F sensor module to the upstream osdrv package
cp openipc/sensor_sc3a3f.ko \
  <openipc-firmware>/general/package/anyka-osdrv-ak3918av130/files/kmod/

# Build
cd <openipc-firmware>
make BOARD=ak3918av130_lite
```

Build result:
```
uImage:          1645KB / 2048KB slot  (kernel, mtd2)
rootfs.squashfs: 4636KB / 5120KB cap  (rootfs, flashed to mtd4)
```

The vendor `mtd3` slot (960KB) is too small for the OpenIPC rootfs (4.6MB).
The rootfs goes to `mtd4` (4736KB). See `docs/openipc-flash.md` for the full
OTA procedure including U-Boot env patching to set `root=/dev/mtdblock4`.

## Repository layout

```
build-app-image.sh    builds the squashfs APP image
start.sh              camera boot script
rtsp.ini              stream config (sensor, resolution, codec)
ptz_daemon.c          named-pipe PTZ daemon (absolute angles)
motor_ctl.c           raw ioctl helper for /dev/gv-motor
motor_ctl.sh          pipe-writer wrapper script
flashcp_static.c      static erase+write+verify for /dev/mtd*
mtdtool.c             MTD dump/erase/write + /dev/mem peek/poke
FLASHING.md           serial flash procedure (U-Boot, flash.py)
docs/                 technical notes
openipc/              OpenIPC build artifacts and sensor module
```

## Related

- [Renewvan project](https://github.com/renewvan) — van monitoring system
- [OpenIPC firmware](https://github.com/OpenIPC/firmware) — upstream
- [AnyCloud39AV130 SDK](https://github.com/Link-WQS/ANYKA_130L_SDK) — vendor kernel + drivers
- [thingino discussion #1387](https://github.com/themactep/thingino-firmware/discussions/1387) — community research on this camera

## License

Original code (`ptz_daemon.c`, `motor_ctl.c`, `flashcp_static.c`, `mtdtool.c`,
`build-app-image.sh`, `start.sh`): MIT.

Vendor SDK libraries and kernel modules: proprietary Anyka. Not redistributed.
`openipc/sensor_sc3a3f.ko`: extracted from vendor firmware for research purposes.
