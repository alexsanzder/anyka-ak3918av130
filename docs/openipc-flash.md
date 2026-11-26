# OpenIPC AK3918AV130 — flash procedure

This document covers flashing the OpenIPC AV130 image onto a camera that is
currently running the vendor firmware (or the custom gp5-firmware from this repo).
No serial cable required; uses the Wi-Fi OTA path documented in the main README.

## Partition layout mismatch

The OpenIPC rootfs (4.6MB) does not fit in the vendor `mtd3` slot (960KB).
It fits in `mtd4` (4736KB), which the vendor uses for the APP partition.

Plan:
- `mtd2` (1792KB): OpenIPC kernel `uImage.ak3918av130` (1645KB — fits)
- `mtd4` (4736KB): OpenIPC rootfs `rootfs.squashfs.ak3918av130` (4636KB — fits)
- `mtd0` env: patch U-Boot `bootargs` to `root=/dev/mtdblock4`

After this flash, `mtd3` (old rootfs) and the config (`mtd5`) are untouched.
U-Boot (`mtd0`) is never touched — recovery path stays intact.

## Step 1: stage files on the camera

```sh
# on the host
cd /path/to/anyka-ak3918av130/openipc
python3 -m http.server 8765 --bind <host-ip>

# on the camera via telnet
wget -O /tmp/uImage.ak3918av130 http://<host>:8765/uImage.ak3918av130
wget -O /tmp/rootfs.squashfs.ak3918av130 http://<host>:8765/rootfs.squashfs.ak3918av130
wget -O /tmp/mtdtool http://<host>:8765/mtdtool
wget -O /tmp/flashcp_static http://<host>:8765/flashcp_static
chmod +x /tmp/mtdtool /tmp/flashcp_static

# verify md5sums
md5sum /tmp/uImage.ak3918av130 /tmp/rootfs.squashfs.ak3918av130
# compare against *.md5sum files in this directory
```

## Step 2: restore GPIO 46 mux (SPI0_CLK)

If ptz_daemon has run since last boot, GPIO 46 may be jammed in GPIO mode,
which causes all MTD reads to return 0xEE and erases to time out.

```sh
# read the mux register
/tmp/mtdtool peek /dev/mem 0x08000188

# bits 18-20 must be 2 (SPI0_CLK).
# example: if you read 0x1b412480 (bits 18-20 = 0, jammed):
/tmp/mtdtool poke32 /dev/mem 0x08000188 0x1b492480

# verify: mtd4 first bytes should show squashfs magic (68 73 71 73), not ee ee...
/tmp/mtdtool dump /dev/mtd4 0 0x10
```

## Step 3: patch U-Boot environment

The vendor U-Boot passes `root=/dev/mtdblock3` in bootargs. We need `mtdblock4`.

```sh
# scan mtd0 for the env block (look for "bootargs" string)
/tmp/mtdtool text /dev/mtd0 0 0x40000
```

TODO: document the fw_setenv procedure once the env block offset is confirmed
on this unit. The env CRC32 must be recalculated after any change.

Alternative: once OpenIPC boots, use `fw_setenv` from within OpenIPC to fix
the bootargs permanently.

## Step 4: flash kernel to mtd2

```sh
busybox setsid /tmp/flashcp_static /tmp/uImage.ak3918av130 /dev/mtd2 \
  > /tmp/flash_kernel.log 2>&1 &

# poll until done
cat /tmp/flash_kernel.log   # expect "Verifying... Done."
```

## Step 5: flash rootfs to mtd4

```sh
busybox setsid /tmp/flashcp_static /tmp/rootfs.squashfs.ak3918av130 /dev/mtd4 \
  > /tmp/flash_rootfs.log 2>&1 &

cat /tmp/flash_rootfs.log   # expect "Verifying... Done."
```

## Step 6: reboot

```sh
reboot
```

The camera will attempt to boot the OpenIPC kernel from mtd2. If U-Boot
bootargs still point to mtdblock3, the kernel boots but fails to mount rootfs
(kernel panic). In that case: power cycle, U-Boot drops to prompt (or use
the GPIO46/pin-6 trick to get a U-Boot shell), then:

```
=> setenv bootargs 'console=ttySAK0,115200n8 root=/dev/mtdblock4 rootfstype=squashfs init=/init mem=64M memsize=64M'
=> saveenv
=> boot
```

## First boot (OpenIPC)

OpenIPC ships unclaimed (no root password). The WebUI is reachable at
`http://<camera-ip>/` — set a password there to claim the camera and
enable RTSP (Digest authenticated).

Default credentials after claiming: set via WebUI on first boot.

## Rollback

Flash the custom firmware back to mtd4:

```sh
wget -O /tmp/app.bin http://<host>:8765/app.bin
busybox setsid /tmp/flashcp_static /tmp/app.bin /dev/mtd4 > /tmp/flash_rollback.log 2>&1 &
```

Also restore U-Boot bootargs to `root=/dev/mtdblock3` if you changed them.
