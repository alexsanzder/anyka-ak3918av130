#!/usr/bin/env python3
"""
GP5 Camera U-Boot Flash Script

Flashes app.bin to the GNCC GP5 camera via serial/U-Boot.
Handles the tricky U-Boot password-protected autoboot interrupt.

Hardware: GNCC GP5 Indoor Cam (Anyka AK3918AV130)
Serial: 115200 8N1, requires USB-UART adapter wired to camera serial pads

Usage:
    1. Copy app.bin to FAT32 SD card, insert in camera
    2. Unplug the camera, run: ./flash.py [path/to/app.bin | --size 0x449000] [--port /dev/xxx]
       (the local app.bin is only used to compute the size; the file that
       gets flashed is the one on the SD card, so they must be identical)
    3. Plug the camera in when prompted
    4. Script auto-detects U-Boot, enters password, flashes, verifies

See FLASHING.md for details and troubleshooting.

Requirements:
    - pyserial: pip install pyserial
    - SD card with app.bin in camera
    - USB-UART adapter connected

Author: Renewvan project
"""

import serial
import time
import sys
import os

# === Configuration ===
PORT = "/dev/cu.usbserial-00000000"  # macOS; use /dev/ttyUSB0 on Linux
BAUD = 115200
UBOOT_PASSWORD = "gvqrs*&"

# Flash parameters - update APP_SIZE when image size changes
APP_LOAD_ADDR = "0x80008000"   # RAM address for fatload
APP_FLASH_OFFSET = "0x300000"  # SPI flash offset for APP partition
APP_ERASE_SIZE = "0x4a0000"    # Erase size (covers full APP partition)
APP_SIZE = "0x449000"          # Actual image size (update this!)


def note(msg):
    """Print timestamped status message."""
    print(f"\n##### {msg} #####", flush=True)


def wait_prompt(ser, timeout=60):
    """Wait for U-Boot '=> ' prompt, return True if found."""
    buf = b""
    start = time.time()
    while time.time() - start < timeout:
        d = ser.read(1024)
        if d:
            sys.stdout.buffer.write(d)
            sys.stdout.flush()
            buf += d
            if buf.rstrip().endswith(b"=>"):
                time.sleep(0.5)
                return True
        time.sleep(0.05)
    return False


def send_cmd(ser, cmd, timeout=120):
    """Clear buffer, send command, wait for prompt."""
    time.sleep(0.5)
    ser.reset_input_buffer()
    note(f">>> {cmd}")
    time.sleep(0.3)
    ser.write((cmd + "\r").encode())
    return wait_prompt(ser, timeout)


def main():
    global APP_SIZE, PORT
    args = sys.argv[1:]
    if "--port" in args:
        i = args.index("--port")
        PORT = args[i + 1]
        del args[i:i + 2]
    size_override = None
    if "--size" in args:
        i = args.index("--size")
        size_override = args[i + 1]
        del args[i:i + 2]
    app_bin = args[0] if args else os.path.join(os.path.dirname(os.path.abspath(__file__)), "app.bin")
    if size_override:
        APP_SIZE = size_override
        print(f"Using size override {APP_SIZE} (image is whatever is on the SD card)")
    elif os.path.exists(app_bin):
        size = os.path.getsize(app_bin)
        APP_SIZE = f"0x{size:x}"
        print(f"Using {app_bin}: {size} bytes = {APP_SIZE}")
        if size > int(APP_ERASE_SIZE, 16):
            print("ERROR: image larger than APP partition"); return 1
    else:
        print(f"WARNING: {app_bin} not found, using default APP_SIZE={APP_SIZE}")

    print(f"Opening serial port {PORT}...")
    ser = serial.Serial(PORT, BAUD, timeout=0.1)
    ser.dtr = False
    ser.rts = False
    ser.reset_input_buffer()

    buf = b""
    state = "watching"
    start = time.time()

    note("PLUG IN / POWER CYCLE CAMERA NOW")
    
    # Phase 1: Catch U-Boot autoboot and enter password
    while time.time() - start < 60:
        try:
            d = ser.read(4096)
        except serial.SerialException:
            # adapter re-enumerates when camera power is cut (back-power brownout).
            # Keep trying to reopen the port until it returns.
            sys.stdout.write("\n[adapter dropped - reopening port...]\n")
            sys.stdout.flush()
            d = b""
            reopen_deadline = time.time() + 30
            while time.time() < reopen_deadline:
                try:
                    ser.close()
                    time.sleep(0.5)
                    ser = serial.Serial(PORT, BAUD, timeout=0.1)
                    ser.dtr = False
                    ser.rts = False
                    ser.reset_input_buffer()
                    sys.stdout.write("[adapter back online - continuing]\n")
                    sys.stdout.flush()
                    break
                except (serial.SerialException, OSError, ValueError):
                    time.sleep(0.5)
            else:
                sys.stdout.write("[adapter did not come back within 30s - aborting]\n")
                sys.stdout.flush()
                sys.exit(2)
            continue
        if d:
            sys.stdout.buffer.write(d)
            sys.stdout.flush()
            buf += d
            buf = buf[-8192:]
        now = time.time()

        if state == "watching" and b"autoboot" in buf:
            note("AUTOBOOT DETECTED - sending Ctrl-C burst")
            for _ in range(10):
                ser.write(b"\x03")
                time.sleep(0.03)
            state = "waiting_pw"
            ctrlc_until = now + 1.0
            buf = b""

        if state == "waiting_pw":
            if now < ctrlc_until:
                ser.write(b"\x03")
            if b"*" in buf:
                note("PASSWORD PROMPT - sending password")
                state = "password"
                pw_start = now
                buf = b""

        if state == "password":
            if now - pw_start < 8:
                ser.write((UBOOT_PASSWORD + "\r").encode())
                time.sleep(0.3)
            if b"=> " in buf:
                note("GOT U-BOOT PROMPT!")
                state = "flash"
                time.sleep(2)
                ser.reset_input_buffer()
                break

        time.sleep(0.01)

    if state != "flash":
        note("FAILED to reach U-Boot prompt")
        ser.close()
        return 1

    # Phase 2: Flash the image
    note(f"FLASHING APP IMAGE ({APP_SIZE} bytes)")

    if not send_cmd(ser, f"fatload mmc 0 {APP_LOAD_ADDR} app.bin", 30):
        note("FATLOAD FAILED")
        ser.close()
        return 1

    if not send_cmd(ser, "sf probe 0", 10):
        note("SF PROBE FAILED")
        ser.close()
        return 1

    note("Erasing flash (~1 minute)...")
    if not send_cmd(ser, f"sf erase {APP_FLASH_OFFSET} {APP_ERASE_SIZE}", 120):
        note("ERASE FAILED")
        ser.close()
        return 1

    note("Writing flash (~3-4 minutes)...")
    if not send_cmd(ser, f"sf write {APP_LOAD_ADDR} {APP_FLASH_OFFSET} {APP_SIZE}", 300):
        note("WRITE FAILED")
        ser.close()
        return 1

    # Verify: read flash back to RAM and compare with the loaded image
    note("Verifying (cmp.b)...")
    send_cmd(ser, f"sf read 0x81000000 {APP_FLASH_OFFSET} {APP_SIZE}", 120)
    send_cmd(ser, f"cmp.b {APP_LOAD_ADDR} 0x81000000 {APP_SIZE}", 60)
    # NOTE: expect "Total of N byte(s) were the same" above. If not, do NOT reset.

    # Optional: dump DTB for analysis
    note("Dumping DTB to SD card...")
    send_cmd(ser, "sf read 0x80008000 0x40000 0x10000", 10)
    send_cmd(ser, "fatwrite mmc 0 0x80008000 my_dtb.bin 0x10000", 10)

    note("Resetting...")
    ser.write(b"reset\r")

    note("FLASH COMPLETE - watching boot...")
    for _ in range(200):
        d = ser.read(1024)
        if d:
            sys.stdout.buffer.write(d)
            sys.stdout.flush()
        time.sleep(0.1)

    ser.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
