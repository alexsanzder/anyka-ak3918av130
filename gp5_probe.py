#!/usr/bin/env python3
"""
GP5 read-only probe (second unit). NEVER erases or writes SPI flash.

Modes:
  --boot-log   capture a full, uninterrupted stock boot (power-cycle when told)
               -> gp5b-boot.log
  --uboot      interrupt autoboot (Ctrl-C + password), run read-only U-Boot
               commands, back up the full 8MB SPI flash to the SD card
               (gp5b_full.bin) if fatwrite exists, verify by CRC, then reset
               -> gp5b-uboot.log

Usage: python3 gp5_probe.py --boot-log|--uboot [--port /dev/cu.usbserial-XXXX]
Requires pyserial. 115200 8N1.
"""
import re
import sys
import time

import serial

PORT = "/dev/cu.usbserial-00000000"
BAUD = 115200
UBOOT_PASSWORD = "gvqrs*&"
RAM = "0x80008000"
RAM2 = "0x81000000"
FLASH_SIZE = "0x800000"

# Commands allowed in --uboot mode. Nothing here touches SPI flash contents.
FORBIDDEN = ("sf erase", "sf write", "sf update", "saveenv", "env save",
             "setenv", "env set", "gvsdupdate", "run ", "boot", "mw", "mmc erase")


class Port:
    def __init__(self, path, log):
        self.path, self.log = path, open(log, "ab")
        self.ser = None
        self.open()

    def open(self):
        deadline = time.time() + 30
        while True:
            try:
                self.ser = serial.Serial(self.path, BAUD, timeout=0.1)
                self.ser.dtr = False
                self.ser.rts = False
                return
            except (serial.SerialException, OSError):
                if time.time() > deadline:
                    raise
                time.sleep(0.5)

    def read(self):
        try:
            d = self.ser.read(4096)
        except (serial.SerialException, OSError):
            sys.stdout.write("\n[adapter dropped - reopening]\n")
            try:
                self.ser.close()
            except Exception:
                pass
            self.open()
            return b""
        if d:
            sys.stdout.buffer.write(d)
            sys.stdout.flush()
            self.log.write(d)
            self.log.flush()
        return d

    def write(self, b):
        self.ser.write(b)


def note(msg):
    print(f"\n##### {msg} #####", flush=True)


def boot_log(port):
    p = Port(port, "gp5b-boot.log")
    note("POWER-CYCLE THE CAMERA NOW (do not press anything). Capturing 120s...")
    buf, start, login_at = b"", time.time(), None
    while time.time() - start < 120:
        d = p.read()
        buf = (buf + d)[-4096:]
        if login_at is None and b"login:" in buf:
            login_at = time.time()
            note("login prompt seen - capturing 20s more")
        if login_at and time.time() - login_at > 20:
            break
    note("done -> gp5b-boot.log")


def run(p, cmd, timeout=60):
    low = cmd.lower()
    if any(low.startswith(f) or f" {f}" in f" {low}" for f in FORBIDDEN):
        raise SystemExit(f"REFUSING forbidden command: {cmd}")
    time.sleep(0.3)
    p.ser.reset_input_buffer()
    note(f">>> {cmd}")
    p.write((cmd + "\r").encode())
    buf, start = b"", time.time()
    while time.time() - start < timeout:
        buf += p.read()
        if buf.rstrip().endswith(b"=>"):
            return buf.decode(errors="replace")
    note(f"TIMEOUT waiting for prompt after: {cmd}")
    return buf.decode(errors="replace")


def get_uboot(p):
    note("POWER-CYCLE THE CAMERA NOW - will catch autoboot")
    buf, state, start = b"", "watch", time.time()
    while time.time() - start < 90:
        buf = (buf + p.read())[-8192:]
        now = time.time()
        if state == "watch" and b"autoboot" in buf:
            note("AUTOBOOT - Ctrl-C burst")
            for _ in range(10):
                p.write(b"\x03"); time.sleep(0.03)
            state, until, buf = "pw", now + 1.0, b""
        if state == "pw":
            if now < until:
                p.write(b"\x03")
            if b"*" in buf:
                note("PASSWORD PROMPT")
                state, pw_start, buf = "sendpw", now, b""
        if state == "sendpw":
            if now - pw_start < 8:
                p.write((UBOOT_PASSWORD + "\r").encode()); time.sleep(0.3)
            if b"=> " in buf:
                note("GOT U-BOOT PROMPT")
                time.sleep(1.5)
                p.ser.reset_input_buffer()
                return True
        time.sleep(0.01)
    return False


def crc_of(out):
    m = re.search(r"==>\s*([0-9a-fA-F]{8})", out)
    return m.group(1).lower() if m else None


def uboot(port):
    p = Port(port, "gp5b-uboot.log")
    if not get_uboot(p):
        note("FAILED to reach U-Boot prompt (see gp5b-uboot.log)")
        return 1
    for c in ("version", "bdinfo", "printenv", "mtdparts", "help",
              "mmc rescan", "mmc info", "fatls mmc 0"):
        run(p, c, 30)
    run(p, "sf probe 0", 15)
    out = run(p, f"sf read {RAM} 0 {FLASH_SIZE}", 180)
    if "OK" not in out:
        note("sf read did not report OK - stopping (no backup)")
        return 1
    crc_flash = crc_of(run(p, f"crc32 {RAM} {FLASH_SIZE}", 60))
    note(f"CRC32 of flash image in RAM: {crc_flash}")
    h = run(p, "help fatwrite", 10)
    if "Unknown command" in h or "fatwrite" not in h.split(">>>")[-1].split("\n", 1)[-1]:
        note("NO fatwrite in this U-Boot - backup must be done from Linux instead")
    else:
        run(p, f"fatwrite mmc 0 {RAM} gp5b_full.bin {FLASH_SIZE}", 300)
        out = run(p, f"fatload mmc 0 {RAM2} gp5b_full.bin", 120)
        crc_sd = crc_of(run(p, f"crc32 {RAM2} {FLASH_SIZE}", 60))
        note(f"CRC32 flash={crc_flash} sd_readback={crc_sd} "
             f"{'MATCH' if crc_flash and crc_flash == crc_sd else 'MISMATCH'}")
    note("Resetting camera back to stock")
    p.write(b"reset\r")
    t = time.time()
    while time.time() - t < 5:
        p.read()
    return 0


def main():
    global PORT
    a = sys.argv[1:]
    if "--port" in a:
        i = a.index("--port"); PORT = a[i + 1]; del a[i:i + 2]
    if a == ["--boot-log"]:
        return boot_log(PORT)
    if a == ["--uboot"]:
        return uboot(PORT)
    print(__doc__); return 2


if __name__ == "__main__":
    sys.exit(main() or 0)
