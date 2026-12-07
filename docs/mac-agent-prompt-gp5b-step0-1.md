You are continuing work on a second GNCC/Apeman GP5 IP camera (GP5_A10S14A5, Anyka
AK3918AV130, 8MB SPI NOR ZB25VQ64) wired to a USB-UART adapter on THIS Mac.
A verified full flash backup already exists (~/gp5-unit2/gp5b_full.bin, 8388608 bytes,
CRC32 39b2a279, md5 168a07c091e2007869c9066b71cd64a0) and a copy is on the camera's SD card.

This session = STEP 0 (restore dry run) + STEP 1 (sensor identification).
BOTH ARE READ-ONLY FOR THE CAMERA'S SPI FLASH.

HARD SAFETY RULES
- Only run the two modes below: `restore-check` and `sensor-id`.
- NEVER run `restore-stock` and never pass --yes-write-flash in this session.
- Never type U-Boot or shell commands by hand. If the tool stops with an error, a
  timeout, a GUARD/REFUSING message or a CRC mismatch: STOP and report; do not retry
  with changed commands.
- Never type any password or credential; the tool sends the U-Boot password itself.
- Do not put any file named akv130Lall.bin / akv130Lsd.bin / akv130Lota.bin on the SD
  card (stock U-Boot auto-flashes those).

SETUP
1. Fetch the kit from the Linux host (use the ssh alias of the Linux build host that worked last time):
     mkdir -p ~/gp5-unit2/kit && cd ~/gp5-unit2/kit
     scp <linux-host>:~/projects/gp5-firmware/unit2/gp5b-kit.tgz .
     md5 gp5b-kit.tgz      # must be 65efe4b85011557acf4d68886d2404df
     tar xzf gp5b-kit.tgz
   Contents: gp5_tool.py, sensor_id/sensor_id.sh, sensor_id/i2c_id (ARM static binary).
2. Prepare the SD card (camera powered OFF, card in the Mac):
   - Keep gp5b_full.bin in the card root (the restore check needs it). Confirm its md5
     on the card is 168a07c091e2007869c9066b71cd64a0.
   - Copy the folder:  cp -R ~/gp5-unit2/kit/sensor_id /Volumes/<CARD>/
   - Remove macOS junk: dot_clean /Volumes/<CARD>; rm -rf /Volumes/<CARD>/.Spotlight-V100
     /Volumes/<CARD>/.fseventsd 2>/dev/null
   - Eject, insert the card into the camera. Leave camera power OFF.
3. Port: ls /dev/cu.usbserial-*   ; ensure nothing else holds the port.

STEP 0 - restore dry run (no flash writes)
   python3 gp5_tool.py restore-check --port /dev/cu.usbserial-XXXX
   Ask me (the human) to power the camera on when it prints "POWER-CYCLE THE CAMERA NOW".
   It catches U-Boot, loads gp5b_full.bin from SD, verifies size+CRC32, compares every
   flash region against the backup, then resets. ~3-5 minutes.
   Expected final line: "RESTORE-CHECK: backup OK ... uboot=identical, env=identical,
   dtb=identical, kernel=identical, rootfs=identical, app=identical, config=..."
   (config may DIFFER - the stock app writes settings there at runtime; that is fine.)
   Log: gp5b-restore-check.log

STEP 1 - sensor identification (RAM-only boot, no flash writes)
   python3 gp5_tool.py sensor-id --port /dev/cu.usbserial-XXXX
   Ask me to power-cycle the camera when prompted. The tool changes bootargs IN RAM
   ONLY (no saveenv), boots the stock kernel to a /bin/sh shell, mounts the stock app
   partition read-only, runs sensor_id.sh from the SD card (or an inline fallback if
   the SD card can't be mounted), then reboots to stock. ~3-5 minutes.
   Log: gp5b-sensor.log ; the SD card also gets sensor_id/result.txt.
   Afterwards confirm the camera boots normally to stock (login prompt appears).

DELIVER
   - Power the camera off, take out the SD card, copy sensor_id/result.txt from it (if
     present) as gp5b-sensor-result.txt, put the card back.
   - scp gp5b-restore-check.log gp5b-sensor.log gp5b-sensor-result.txt \
         <linux-host>:~/projects/gp5-firmware/unit2/

REPORT BACK (quote real output, never guess):
   1. STEP 0 final RESTORE-CHECK line verbatim, and the backup CRC32 it printed.
   2. STEP 1: every line starting with "SID:" (or from result.txt), especially
      "FOUND ...", "NO SENSOR MATCHED" and any "I2C_ID ..." lines.
   3. Did the RAM boot reach a shell? Was the SD card mounted or was the fallback used?
   4. Did the camera return to the normal stock boot afterwards?
   5. Anything that failed or looked unusual (panics, timeouts, refusals).
