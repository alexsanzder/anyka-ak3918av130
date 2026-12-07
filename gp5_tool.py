#!/usr/bin/env python3
"""
GP5 unit-2 serial tool (U-Boot over UART, 115200 8N1). Requires pyserial.

  sensor-id       RAM-only boot to /bin/sh (bootargs changed in RAM, never saved),
                  identify the image sensor, then reset. No SPI flash writes.
                  -> gp5b-sensor.log  (+ sensor_id/result.txt on the SD card)
  restore-check   Dry run of the stock restore: fatload gp5b_full.bin from SD,
                  verify size + CRC32, compare it with what is in flash now.
                  No SPI flash writes.  -> gp5b-restore-check.log
  restore-stock   Write the stock backup back: U-Boot env (0x3c000, 4K) and
                  0x40000-0x800000. NEVER touches 0x0-0x3c000 (U-Boot code).
                  Requires --yes-write-flash.  -> gp5b-restore-stock.log
  flash-app       Path (a): write app.bin from the SD card to the app partition
                  (0x300000) only, after size+CRC check; read back and compare.
                  Needs --size, --crc and --yes-write-flash.  -> gp5b-flash-app.log

Usage: python3 gp5_tool.py <mode> --port /dev/cu.usbserial-XXXX [--yes-write-flash]
"""
import re
import sys
import time

import serial

BAUD = 115200
UBOOT_PASSWORD = "gvqrs*&"
BACKUP_NAME = "gp5b_full.bin"
BACKUP_SIZE = 0x800000
BACKUP_CRC = "39b2a279"
RAM_A = 0x80008000          # backup image (8MB -> 0x80808000)
RAM_B = 0x80900000          # flash readback (8MB -> 0x81100000), below fdtcontroladdr
UBOOT_END = 0x3C000         # 0x0-0x3c000 = U-Boot code: never erased/written
ENV_OFF, ENV_LEN = 0x3C000, 0x1000

# U-Boot commands that this tool must never send in read-only modes
WRITE_CMDS = ("sf erase", "sf write", "sf update", "saveenv", "env save",
              "gvsdupdate", "mw", "mmc erase", "mmc write", "fatwrite")


def note(msg):
    print(f"\n##### {msg} #####", flush=True)


class Cam:
    def __init__(self, port, log, allow_write=False):
        self.path, self.allow_write = port, allow_write
        self.log = open(log, "ab")
        self.ser = None
        self._open()

    def _open(self):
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
            self._open()
            return b""
        if d:
            sys.stdout.buffer.write(d)
            sys.stdout.flush()
            self.log.write(d)
            self.log.flush()
        return d

    def write(self, b):
        self.ser.write(b)

    def drain(self, secs):
        t = time.time()
        while time.time() - t < secs:
            self.read()

    # ---------- U-Boot ----------
    def catch_uboot(self):
        note("POWER-CYCLE THE CAMERA NOW - will catch autoboot")
        buf, state, start = b"", "watch", time.time()
        until = pw_start = 0.0
        while time.time() - start < 90:
            buf = (buf + self.read())[-8192:]
            now = time.time()
            if state == "watch" and b"autoboot" in buf:
                for _ in range(10):
                    self.write(b"\x03")
                    time.sleep(0.03)
                state, until, buf = "pw", now + 1.0, b""
            if state == "pw":
                if now < until:
                    self.write(b"\x03")
                if b"*" in buf:
                    state, pw_start, buf = "sendpw", now, b""
            if state == "sendpw":
                if now - pw_start < 8:
                    self.write((UBOOT_PASSWORD + "\r").encode())
                    time.sleep(0.3)
                if b"=> " in buf:
                    note("GOT U-BOOT PROMPT")
                    time.sleep(1.5)
                    self.ser.reset_input_buffer()
                    return True
            time.sleep(0.01)
        note("FAILED to reach U-Boot prompt")
        return False

    def ub(self, cmd, timeout=60):
        low = cmd.strip().lower()
        if any(low.startswith(w) for w in WRITE_CMDS) and not self.allow_write:
            raise SystemExit(f"REFUSING flash-writing command in read-only mode: {cmd}")
        time.sleep(0.3)
        self.ser.reset_input_buffer()
        note(f">>> {cmd}")
        self.write((cmd + "\r").encode())
        buf, start = b"", time.time()
        while time.time() - start < timeout:
            buf += self.read()
            if buf.rstrip().endswith(b"=>"):
                return buf.decode(errors="replace")
        raise SystemExit(f"TIMEOUT after: {cmd} (camera left at U-Boot; do not power-cycle "
                         f"if a write was in progress - report first)")

    # ---------- Linux shell (init=/bin/sh) ----------
    def sh(self, cmd, timeout=30, marker=None):
        """Send one shell line; wait for a unique end marker echoed after it."""
        tag = marker or f"__END{int(time.time() * 1000) % 100000}__"
        self.ser.reset_input_buffer()
        note(f"$ {cmd}")
        self.write((f"{cmd}; echo {tag[:3]}''{tag[3:]}\r").encode())
        buf, start = b"", time.time()
        while time.time() - start < timeout:
            buf += self.read()
            if tag.encode() in buf:
                return buf.decode(errors="replace")
        note(f"(no end marker after {timeout}s)")
        return buf.decode(errors="replace")


def crc_of(out):
    m = re.search(r"==>\s*([0-9a-fA-F]{8})", out)
    return m.group(1).lower() if m else None


def bytes_read(out):
    m = re.search(r"(\d+) bytes read", out)
    return int(m.group(1)) if m else -1


def probe_flash(c):
    out = c.ub("sf probe 0", 15)
    if "ZB25VQ64" not in out or "erase size 4 KiB" not in out or "total 8 MiB" not in out:
        raise SystemExit("Unexpected flash chip/erase size - stopping")


def load_backup(c):
    out = c.ub(f"fatload mmc 0 0x{RAM_A:x} {BACKUP_NAME}", 120)
    n = bytes_read(out)
    if n != BACKUP_SIZE:
        raise SystemExit(f"{BACKUP_NAME}: read {n} bytes, expected {BACKUP_SIZE} - stopping")
    crc = crc_of(c.ub(f"crc32 0x{RAM_A:x} 0x{BACKUP_SIZE:x}", 60))
    note(f"backup CRC32 {crc} (expected {BACKUP_CRC})")
    if crc != BACKUP_CRC:
        raise SystemExit("Backup CRC mismatch - stopping, nothing written")


def compare_region(c, off, length):
    """Read flash [off, off+len) to RAM_B and cmp against backup in RAM_A."""
    c.ub(f"sf read 0x{RAM_B + off:x} 0x{off:x} 0x{length:x}", 180)
    out = c.ub(f"cmp.b 0x{RAM_A + off:x} 0x{RAM_B + off:x} 0x{length:x}", 120)
    same = f"Total of {length} byte(s) were the same" in out
    return same, out


# ---------------- modes ----------------
def mode_restore_check(port):
    c = Cam(port, "gp5b-restore-check.log")
    if not c.catch_uboot():
        return 1
    probe_flash(c)
    load_backup(c)
    report = {}
    for name, off, ln in (("uboot", 0x0, UBOOT_END), ("env", ENV_OFF, ENV_LEN),
                          ("dtb", 0x40000, 0x10000), ("kernel", 0x50000, 0x1C0000),
                          ("rootfs", 0x210000, 0xF0000), ("app", 0x300000, 0x4A0000),
                          ("config", 0x7A0000, 0x60000)):
        same, _ = compare_region(c, off, ln)
        report[name] = "identical" if same else "DIFFERS"
    note("RESTORE-CHECK: backup OK (size+CRC). Flash vs backup: " +
         ", ".join(f"{k}={v}" for k, v in report.items()))
    note("No flash was written. Resetting to stock.")
    c.write(b"reset\r")
    c.drain(5)
    return 0


def guarded_write(c, off, length):
    if off < UBOOT_END or off + length > BACKUP_SIZE:
        raise SystemExit(f"GUARD: refusing write at 0x{off:x}+0x{length:x}")
    if off < 0x40000 and not (off == ENV_OFF and length == ENV_LEN):
        raise SystemExit("GUARD: only the exact 4K env block may be written below 0x40000")
    c.ub(f"sf erase 0x{off:x} 0x{length:x}", 300)
    c.ub(f"sf write 0x{RAM_A + off:x} 0x{off:x} 0x{length:x}", 600)
    same, _ = compare_region(c, off, length)
    if not same:
        raise SystemExit(f"VERIFY FAILED at 0x{off:x} - camera left at U-Boot, DO NOT "
                         f"power off; rerun restore-stock")
    note(f"verified 0x{off:x}+0x{length:x}")


def mode_restore_stock(port, yes):
    if not yes:
        print("restore-stock writes SPI flash; rerun with --yes-write-flash")
        return 2
    c = Cam(port, "gp5b-restore-stock.log", allow_write=True)
    if not c.catch_uboot():
        return 1
    probe_flash(c)
    load_backup(c)
    guarded_write(c, 0x40000, BACKUP_SIZE - 0x40000)
    guarded_write(c, ENV_OFF, ENV_LEN)
    same, _ = compare_region(c, 0x0, UBOOT_END)
    note(f"U-Boot region untouched and identical to backup: {same}")
    note("STOCK RESTORE COMPLETE - resetting")
    c.write(b"reset\r")
    c.drain(30)
    return 0


SENSOR_FALLBACK = r"""
D=/tmp/sid; mkdir -p $D; LOG=/dev/null
M=/app/ak/modules
for k in ak_i2c ak_ion ak_pcm ak_isp; do insmod $M/$k.ko && echo "SID: loaded $k"; done
try() { n=$1; shift; dmesg -c >/dev/null; if insmod $M/$n.ko "$@" 2>/dev/null; then echo "SID: FOUND $n $*"; dmesg | tail -n 20; return 0; fi; echo "SID: no $n"; return 1; }
try sensor_sc3b2aq check_id=1 SENSOR_I2C_ADDR=0x30 || try sensor_sc3336 check_id=1 SENSOR_I2C_ADDR=0x30 addr0=0x32 addr1=0x34 SENSOR_ID=0x2b3a || try sensor_sc3336 check_id=1 addr0=0x30 || try sensor_sc3332 check_id=1 SENSOR_I2C_ADDR=0x30 || try sensor_sc2a4f check_id=1 SENSOR_I2C_ADDR=0x30 || try sensor_sc1b3aq check_id=1 addr0=0x30 || try sensor_f26a check_id=1 SENSOR_I2C_ADDR=0x40 || try sensor_f2x_f3x check_id=1 SENSOR_I2C_ADDR=0x40 || try sensor_f22_f23_f28_f28p_f35_f37 check_id=1 SENSOR_I2C_ADDR=0x40 || try sensor_h63_h63p check_id=1 SENSOR_I2C_ADDR=0x40 || echo "SID: NO SENSOR MATCHED"
cat /proc/modules
""".strip().splitlines()


def mode_sensor_id(port):
    c = Cam(port, "gp5b-sensor.log")
    if not c.catch_uboot():
        return 1
    # RAM-only: setenv without saveenv; reset/power-cycle restores the stock env.
    c.ub("setenv bootargs console=ttySAK0,115200n8 root=/dev/mtdblock3 rootfstype=squashfs "
         "init=/bin/sh ${mtdparts} ${mem} ${memsize}", 10)
    c.ub("printenv bootargs", 10)
    c.ub("run read_kernel", 60)
    c.ub("run read_dtb", 30)
    note(">>> bootm (RAM-only boot to /bin/sh)")
    c.ser.reset_input_buffer()
    c.write(b"bootm ${loadaddr} - ${fdtcontroladdr}\r")
    buf, start, booted = b"", time.time(), False
    while time.time() - start < 60:
        buf = (buf + c.read())[-4096:]
        if b"Freeing unused kernel memory" in buf:
            booted = True
        if booted and buf.rstrip().endswith(b"#"):
            break
        if b"Kernel panic" in buf:
            note("KERNEL PANIC in RAM boot - nothing was written; power-cycle returns to stock")
            return 1
    else:
        note("No shell prompt seen within 60s - trying anyway")
    c.drain(3)
    c.write(b"\r")
    c.drain(1)
    c.sh("export PATH=/bin:/sbin:/usr/bin:/usr/sbin")
    c.sh("mount -t proc proc /proc; mount -t sysfs sysfs /sys; mount -t tmpfs tmpfs /tmp")
    c.sh("[ -e /dev/null ] || mount -t devtmpfs devtmpfs /dev; ls /dev | head -50")
    c.sh("cat /proc/mtd; cat /proc/filesystems")
    c.sh("mount -t squashfs -o ro /dev/mtdblock4 /app && ls /app/ak/modules")
    c.sh("echo 8 > /proc/sys/kernel/printk")
    c.sh("insmod /app/ak/modules/ak_mci.ko; sleep 3; ls /dev/mmc*", 20)
    out = c.sh("mount -t vfat /dev/mmcblk0p1 /mnt || mount -t vfat /dev/mmcblk0 /mnt; "
               "ls /mnt/sensor_id && echo SD__OK", 20)
    if "SD__OK" in out.replace("echo SD__OK", ""):
        c.sh("sh /mnt/sensor_id/sensor_id.sh", 180)
        c.sh("sync; umount /mnt", 20)
    else:
        note("SD not usable - running inline fallback over serial")
        for line in SENSOR_FALLBACK:
            c.sh(line, 120)
    note("SENSOR-ID DONE. No flash written. Rebooting to stock.")
    c.write(b"reboot -f\r")
    c.drain(10)
    return 0


APP_OFF, APP_LEN = 0x300000, 0x4A0000     # stock "app" partition (mtd4)
APP_NAME = "app.bin"


def mode_flash_app(port, size, crc, yes):
    """Path (a): write a custom APP squashfs (gp5_ipcd) to the app partition only.
    U-Boot, its env, dtb, kernel, stock rootfs and config are not touched.
    Rollback: restore-stock (writes the verified backup)."""
    if not yes:
        print("flash-app writes SPI flash; rerun with --yes-write-flash")
        return 2
    if size > APP_LEN:
        raise SystemExit(f"image {size} bytes > app partition {APP_LEN} - stopping")
    c = Cam(port, "gp5b-flash-app.log", allow_write=True)
    if not c.catch_uboot():
        return 1
    probe_flash(c)
    out = c.ub(f"fatload mmc 0 0x{RAM_A:x} {APP_NAME}", 120)
    n = bytes_read(out)
    if n != size:
        raise SystemExit(f"{APP_NAME}: read {n} bytes, expected {size} - stopping, nothing written")
    got = crc_of(c.ub(f"crc32 0x{RAM_A:x} 0x{size:x}", 60))
    if got != crc.lower():
        raise SystemExit(f"{APP_NAME} CRC {got} != expected {crc} - stopping, nothing written")
    note("image verified in RAM - erasing and writing the app partition")
    c.ub(f"sf erase 0x{APP_OFF:x} 0x{APP_LEN:x}", 300)
    c.ub(f"sf write 0x{RAM_A:x} 0x{APP_OFF:x} 0x{size:x}", 600)
    c.ub(f"sf read 0x{RAM_B:x} 0x{APP_OFF:x} 0x{size:x}", 180)
    out = c.ub(f"cmp.b 0x{RAM_A:x} 0x{RAM_B:x} 0x{size:x}", 120)
    if f"Total of {size} byte(s) were the same" not in out:
        raise SystemExit("VERIFY FAILED - camera left at U-Boot, DO NOT power off; "
                         "rerun flash-app or restore-stock")
    note(f"APP PARTITION WRITTEN AND VERIFIED ({size} bytes at 0x{APP_OFF:x}) - resetting")
    c.write(b"reset\r")
    c.drain(60)
    return 0


def main():
    a = sys.argv[1:]
    port = None
    if "--port" in a:
        i = a.index("--port")
        port = a[i + 1]
        del a[i:i + 2]
    yes = "--yes-write-flash" in a
    a = [x for x in a if x != "--yes-write-flash"]
    size_arg = crc_arg = None
    for flag in ("--size", "--crc"):
        if flag in a:
            i = a.index(flag)
            if flag == "--size":
                size_arg = a[i + 1]
            else:
                crc_arg = a[i + 1]
            del a[i:i + 2]
    if not port or len(a) != 1:
        print(__doc__)
        return 2
    mode = a[0]
    if mode == "sensor-id":
        return mode_sensor_id(port)
    if mode == "restore-check":
        return mode_restore_check(port)
    if mode == "restore-stock":
        return mode_restore_stock(port, yes)
    if mode == "flash-app":
        if not (size_arg and crc_arg):
            print("flash-app needs --size <bytes> --crc <crc32hex>")
            return 2
        return mode_flash_app(port, int(size_arg, 0), crc_arg, yes)
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main() or 0)
