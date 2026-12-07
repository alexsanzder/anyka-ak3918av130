You are helping me probe a second GNCC/Apeman GP5 IP camera (retail model GP5_A10S14A5,
SoC Anyka AK3918AV130, 8MB SPI NOR) over a USB-UART adapter attached to THIS Mac.
Goal of this session: READ-ONLY information gathering + a full flash backup. Nothing
gets written to the camera's SPI flash in this session.

HARD SAFETY RULES
- Never run: sf erase, sf write, sf update, saveenv/env save, setenv, gvsdupdate,
  run <anything>, mw, mmc erase. The probe script refuses these; do not work around it.
- Do not type any password or credential other than what the script sends itself.
- If anything unexpected happens (no prompt, garbage, CRC mismatch), STOP and report.
  Do not improvise U-Boot commands.

SETUP
1. Get the script from my Linux host (same LAN; Tailscale fallback):
     scp <user>@<linux-host>:~/projects/gp5-firmware/gp5_probe.py .
     # fallback: scp <user>@<linux-host-vpn>:~/projects/gp5-firmware/gp5_probe.py .
   Expected md5: aa502fb711a912d2d33bd08e25b15fb8   (md5 gp5_probe.py)
2. python3 -c "import serial" || python3 -m pip install --user pyserial
3. Find the adapter: ls /dev/cu.usbserial-*   (use that path as --port below)
4. Serial is 115200 8N1. Wiring is already done and verified (camera TX -> Mac works;
   I previously captured a stock runtime log with the "AnyCloud-uc1_1 login:" prompt).
   Make sure no other program (screen, minicom, another script) has the port open.

STEP A - full stock boot log (no interruption)
   python3 gp5_probe.py --boot-log --port /dev/cu.usbserial-XXXX
   When it prints "POWER-CYCLE THE CAMERA NOW", tell me (the human) to unplug and
   replug the camera's power. It captures until 20s after the login prompt.
   Output: gp5b-boot.log
   If the adapter disappears when camera power is cut, the script retries for 30s;
   if it doesn't come back, unplug/replug the USB adapter and rerun.

STEP B - U-Boot read-only probe + 8MB flash backup to the SD card
   Precondition: a FAT32 microSD card is in the camera (any size, >= 16MB free).
   python3 gp5_probe.py --uboot --port /dev/cu.usbserial-XXXX
   Again ask me to power-cycle when prompted. The script catches autoboot, sends
   Ctrl-C + the U-Boot password itself, then runs: version, bdinfo, printenv,
   mtdparts, help, mmc info, fatls, sf probe, sf read of the whole flash into RAM,
   crc32, and (if U-Boot has fatwrite) writes gp5b_full.bin to the SD card, reads it
   back and compares CRC32. Then it resets the camera back to stock.
   Output: gp5b-uboot.log
   Takes ~5-8 minutes. Do not interrupt it during sf read / fatwrite.

STEP C - collect the backup (only if Step B printed "MATCH")
   Power the camera off, take the SD card out, copy gp5b_full.bin to the Mac, then:
     ls -l gp5b_full.bin          # must be exactly 8388608 bytes
     crc32 gp5b_full.bin          # must equal the CRC32 printed in the log
     md5 gp5b_full.bin
   Put the card back in the camera afterwards.

DELIVER
   Copy gp5b-boot.log, gp5b-uboot.log and gp5b_full.bin to my Linux host:
     scp gp5b-boot.log gp5b-uboot.log gp5b_full.bin \
         <user>@<linux-host>:~/projects/gp5-firmware/unit2/
     (ssh <user>@<linux-host> mkdir -p ~/projects/gp5-firmware/unit2 first)
   Keep a copy of gp5b_full.bin on the Mac too - it is this camera's only rollback image.

REPORT BACK (short, factual, quote real output - never guess):
   1. Did Step A capture the bootloader banner? Quote the "U-Boot ..." line.
   2. From gp5b-boot.log: any line containing sensor_id / sensor / 0x3a3f / 0x3b2a,
      the kernel command line (bootargs / mtdparts), and the hostname at login.
   3. Did Step B reach the "=>" prompt? Was fatwrite available?
   4. CRC32 flash vs SD readback: MATCH or MISMATCH (quote both values),
      file size and md5 of gp5b_full.bin.
   5. Anything that failed or looked unusual.
