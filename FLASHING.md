# Flashing the GP5 camera (U-Boot over serial)

Tool: `flash.py` (pyserial). Flashes `app.bin` into the APP partition.

## Setup
- USB-UART adapter on the camera serial pads, 115200 8N1 (`/dev/cu.usbserial-00000000` on the Mac).
- `app.bin` on a FAT32 SD card, card in the camera.
- `pip install pyserial`

## Run
```
./flash.py app.bin                # size taken from the local file
./flash.py --size 0x453000        # or give the size explicitly (the SD card file is what gets flashed)
./flash.py ... --port /dev/ttyUSB0
```
Order matters:
1. Copy `app.bin` to the SD card (FAT32), put the card in the camera.
2. **Unplug the camera's power.**
3. Start the script. It prints `PLUG IN / POWER CYCLE CAMERA NOW`.
4. Plug the camera in. Leave the terminal open and watch it: all output is live (do not pipe it through `tail`/`grep`).

The flash takes ~2-5 minutes (erase ~1 min, write ~1-4 min).

## What you see on screen (verified run, 4534272-byte image = 0x453000)
Each stage prints a `##### ... #####` banner, then the raw U-Boot output:

| Stage | Banner / key output | Healthy result |
|---|---|---|
| Waiting | `PLUG IN / POWER CYCLE CAMERA NOW` | the old firmware's `VENC ... encode fps` lines scroll until you cut power |
| U-Boot banner | `U-Boot 2019.10.0-V4.0.27`, `Flash: SF: Detected ZB25VQ64`, `MMC: card PLUGED` | card must be detected |
| Autoboot | `AUTOBOOT DETECTED - sending Ctrl-C burst`, then `PASSWORD PROMPT - sending password` | `Password is correct` |
| Prompt | `GOT U-BOOT PROMPT!` and `=>` | |
| Load | `fatload mmc 0 0x80008000 app.bin` -> `4534272 bytes read in 512 ms` | byte count equals the file size |
| Erase | `sf erase 0x300000 0x4a0000` -> `Erased: OK` | ~1 min |
| Write | `sf write 0x80008000 0x300000 0x453000` -> `4534272 bytes @ 0x300000 Written: OK` | |
| Verify | `sf read 0x81000000 ...` then `cmp.b ...` -> **`Total of 4534272 byte(s) were the same`** | this line is the proof; anything else means re-flash |
| DTB dump | `sf read 0x80008000 0x40000 0x10000`, `fatwrite mmc 0 ... my_dtb.bin 0x10000` | writes `my_dtb.bin` (current DTB) to the SD card |
| Reset + boot | `resetting ...`, U-Boot again, `Booting kernel`, Linux 4.4.302 boot log | |

## After flashing: checklist
In the boot log look for (all appeared in the verified run):
- `VFS: Mounted root (squashfs ...)` and the 7 MTD partitions (`app` at `0x300000-0x7a0000`)
- `gv-gpio initialized`
- `udhcpc: lease of 10.129.3.194 obtained` (Wi-Fi up)
- `gp5: loaded sensor modules` (sc3a3f is the live one), `gp5: insmod gv_step_motor gpioV=0,1,2,3 gpioH=0,1,2,3`
- `gp5: telnetd started`, `rtsp_param.isp_conf[0]: .../isp_sc3a3f_mipi_2lane_av130.conf`, `sensor id: 0x3a3f0f`
- `encode fps:19/20` repeating

Then from the Mac:
```
nc -z 10.129.3.194 23 && nc -z 10.129.3.194 554
ffprobe -rtsp_transport tcp rtsp://10.129.3.194:554/dev0/vs0     # h264 2304x1296 + pcm_alaw
```
The camera keeps its IP because the DHCP lease/config partition (`/conf`) survives a reflash.

## Getting files onto the camera without reflashing
Files in `/tmp` live in RAM and are lost on reboot; the real fix is to bake tools into the image.
- **wget** from a host on the main LAN. The IoT VLAN blocks camera->LAN by default, so a UniFi allow rule is needed:
  source camera `10.129.3.194`, destination the file-server host, TCP `8765`, placed above the IoT->LAN block rule.
  Then on the camera (telnet): `wget -T 8 -O /tmp/x http://<host>:8765/x; md5sum /tmp/x`.
  (A Mac with the macOS application firewall on will accept the TCP connection but not answer HTTP; use the Linux host.)
- **Telnet push** when wget is unavailable: BusyBox `echo -ne '\0NNN...' >> /tmp/file` in ~180-byte chunks, then compare `md5sum`. ~1 min for 95 KB.
- **SD card**: `mount -t vfat -o ro /dev/mmcblk0p1 /mnt` on the camera. A stale mount from before the card was written shows an empty dir: `umount /mnt` (repeat) and mount again.
- There is no `nc`, `mtd`, `flash_erase`, `base64` or `od` on the camera, so `mtd write` over telnet is **not** available: reflash through U-Boot.
- The serial console shows a `login:` prompt but the root password is unknown, so serial is only useful for U-Boot, not as a shell.

## What it does
1. Waits for `Hit CTRL+C to stop autoboot`, sends a short Ctrl-C burst.
2. Waits for the `*` password prompt, then sends ONLY the password `gvqrs*&` + `\r`.
3. At the `=>` prompt, runs (one command at a time, waiting for `=>` after each):
   ```
   fatload mmc 0 0x80008000 app.bin
   sf probe 0
   sf erase 0x300000 0x4a0000
   sf write 0x80008000 0x300000 <size-hex>
   sf read 0x81000000 0x300000 <size-hex>      # verify
   cmp.b 0x80008000 0x81000000 <size-hex>
   reset
   ```

## Flash layout (SPI NOR 8 MiB)
uboot 0x0-0x40000, dtb 0x40000, kernel 0x50000, rootfs 0x210000, **app 0x300000 (4736K = 0x4a0000)**, config 0x7a0000 (jffs2, /conf).

## Lessons learned (each cost hours)
- **Size must be exact.** `<size-hex>` = `printf '%x' $(stat -f %z app.bin)` (macOS). Writing 4 KiB short
  (0x449000 vs 0x44a000 for a 4497408-byte image) gives
  `SQUASHFS error: unable to read id index table` and `/app` fails to mount. `flash.py` computes it from the local file.
- **Load address is `0x80008000`**, not `0x80000000`.
- **Do not mix Ctrl-C and the password.** Ctrl-C bytes in the password buffer make it time out
  (`wait password timeout 10s`) and the board boots Linux. Stop Ctrl-C once `*` appears, then send the password alone.
- **Wait for `=>` between commands.** Sending commands on fixed delays truncated `sf write` (`sf write 0x800080`) and
  got `gvqrs*&` echoed as a command (`syntax error`, harmless).
- **Python, not bash.** Bash read loops are too slow for the ~1 s autoboot window.
- If the camera is already booted, power cycle it; the script only reacts to the U-Boot banner.
- `sd_rx_data_cpu,crc fail` during fatload means a flaky SD read: the `cmp.b` verify step catches a bad image. Re-flash if it does not report all bytes the same.
- Fallback if the autoboot window is never caught: short flash chip pin 6 (SCLK) to GND at power-on for 2-3 s, release, Ctrl-C, password.
- Stock APP backup: `app_stock_backup.bin` (on the SD card and in this directory).

## Boot-time fixes that made video work (for reference)
- Sensor must be `insmod`ed AFTER `ak_isp` (ISP supplies the sensor MCLK; before that the I2C is NACKed).
- I2C address `0x30` (DTB `camera@0x30` on i2c0). This unit has an **SC3A3F** sensor, so rtsp.ini must use
  `isp_sc3a3f_mipi_2lane_av130.conf`.
- `start.sh` tries sensor modules in turn: sc3a3f, sc3b2aq, sc3336. Wrong ones fail harmlessly.
- RTSP: `ffprobe -rtsp_transport tcp rtsp://<ip>:554/dev0/vs0` (H.264 2304x1296@20 + G.711A audio). Sub stream 640x360.
