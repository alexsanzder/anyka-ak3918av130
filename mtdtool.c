/* mtdtool - minimal MTD manipulation for the GP5 camera (ARM uclibc, static)
 * Usage:
 *   mtdtool dump  <dev> <offset> <len>     hex dump (telnet-safe ASCII)
 *   mtdtool text  <dev> <offset> <len>     printable-ASCII runs with offsets
 *   mtdtool erase <dev> <offset> <len>     MEMERASE a range, report result
 *   mtdtool write <dev> <offset> <file>    write file at offset, verify readback
 *   mtdtool peek  <file> <offset>          read 4 bytes at offset as hex
 *   mtdtool poke32 <file> <offset> <val>   write 32-bit value at offset
 * (peek/poke work on /dev/mem for physical registers, or on files)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <mtd/mtd-user.h>

static int open_dev(const char *d) { return open(d, O_RDWR); }

static int do_dump(int fd, unsigned off, unsigned len)
{
    unsigned char buf[256];
    while (len > 0) {
        unsigned n = len > sizeof(buf) ? sizeof(buf) : len;
        if (pread(fd, buf, n, (off_t)off) != (ssize_t)n) {
            printf("READ_FAIL at 0x%x\n", off);
            return 1;
        }
        for (unsigned i = 0; i < n; i += 16) {
            printf("%08x: ", off + i);
            for (unsigned j = 0; j < 16 && i + j < n; j++) printf("%02x", buf[i+j]);
            printf("  ");
            for (unsigned j = 0; j < 16 && i + j < n; j++) {
                unsigned char c = buf[i+j];
                putchar(c >= 0x20 && c < 0x7f ? c : '.');
            }
            printf("\n");
        }
        off += n; len -= n;
    }
    return 0;
}

static int do_text(int fd, unsigned off, unsigned len)
{
    unsigned char buf[4096];
    char out[256];
    unsigned run_start = 0, in_run = 0, out_len = 0;
    while (len > 0) {
        unsigned n = len > sizeof(buf) ? sizeof(buf) : len;
        if (pread(fd, buf, n, (off_t)off) != (ssize_t)n) {
            printf("READ_FAIL at 0x%x\n", off);
            return 1;
        }
        for (unsigned i = 0; i < n; i++) {
            unsigned char c = buf[i];
            unsigned addr = off + i;
            if (c >= 0x20 && c < 0x7f) {
                if (!in_run) { run_start = addr; in_run = 1; out_len = 0; }
                if (out_len < sizeof(out) - 1) out[out_len++] = c;
            } else {
                if (in_run) {
                    unsigned rl = addr - run_start;
                    out[out_len] = 0;
                    if (rl >= 6) printf("%08x (%u): %s\n", run_start, rl, out);
                    in_run = 0; out_len = 0;
                }
            }
        }
        off += n; len -= n;
    }
    return 0;
}

static int do_erase(int fd, unsigned off, unsigned len)
{
    struct erase_info_user ei;
    int rc = 0;
    while (len > 0) {
        ei.start = off; ei.length = 0x1000;
        if (ioctl(fd, MEMERASE, &ei) < 0) {
            printf("ERASE_FAIL 0x%x\n", off);
            rc = 1;
            break;
        }
        off += 0x1000; len -= 0x1000;
        if ((off & 0xffff) == 0) { printf("erased up to 0x%x\n", off); fflush(stdout); }
    }
    printf("ERASE_%s (next off 0x%x)\n", rc ? "FAILED" : "OK", off);
    return rc;
}

static int do_write(int fd, unsigned off, const char *file)
{
    int f = open(file, O_RDONLY);
    if (f < 0) { printf("OPEN_FILE_FAIL\n"); return 1; }
    unsigned char wbuf[256], rbuf[256];
    unsigned pos = off;
    ssize_t n;
    while ((n = read(f, wbuf, sizeof(wbuf))) > 0) {
        if (pwrite(fd, wbuf, n, (off_t)pos) != n) { printf("WRITE_FAIL at 0x%x\n", pos); close(f); return 1; }
        if (pread(fd, rbuf, n, (off_t)pos) != n) { printf("READBACK_FAIL at 0x%x\n", pos); close(f); return 1; }
        if (memcmp(wbuf, rbuf, n) != 0) { printf("VERIFY_FAIL at 0x%x\n", pos); close(f); return 1; }
        pos += n;
    }
    close(f);
    printf("WRITE_OK up to 0x%x (%u bytes)\n", pos, pos - off);
    return 0;
}

static int do_peek(const char *path, unsigned off)
{
    int fd = open(path, O_RDWR | O_SYNC);
    if (fd < 0) { printf("OPEN_FAIL %s\n", path); return 1; }
    unsigned char *m = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, off & ~0xfffUL);
    if (m == MAP_FAILED) { printf("MAP_FAIL\n"); close(fd); return 1; }
    unsigned v = *(volatile unsigned *)(m + (off & 0xfff));
    printf("0x%08x = 0x%08x\n", off, v);
    munmap(m, 4096); close(fd);
    return 0;
}

static int do_poke32(const char *path, unsigned off, unsigned val)
{
    int fd = open(path, O_RDWR | O_SYNC);
    if (fd < 0) { printf("OPEN_FAIL %s\n", path); return 1; }
    unsigned char *m = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, off & ~0xfffUL);
    if (m == MAP_FAILED) { printf("MAP_FAIL\n"); close(fd); return 1; }
    *(volatile unsigned *)(m + (off & 0xfff)) = val;
    unsigned rb = *(volatile unsigned *)(m + (off & 0xfff));
    printf("0x%08x <- 0x%08x (readback 0x%08x %s)\n", off, val, rb, rb == val ? "OK" : "MISMATCH");
    munmap(m, 4096); close(fd);
    return rb == val ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc < 4) { printf("usage: mtdtool dump|text|erase|write|peek|poke32 dev off [len|file|val]\n"); return 2; }
    const char *cmd = argv[1], *dev = argv[2];
    unsigned off = strtoul(argv[3], 0, 0);
    if (!strcmp(cmd, "peek"))  return do_peek(dev, off);
    if (!strcmp(cmd, "poke32")) {
        if (argc < 5) { printf("poke32 needs value\n"); return 2; }
        return do_poke32(dev, off, strtoul(argv[4], 0, 0));
    }
    int fd = open_dev(dev);
    if (fd < 0) { printf("OPEN_DEV_FAIL %s\n", dev); return 1; }
    if (!strcmp(cmd, "dump"))  return do_dump(fd, off, strtoul(argv[4], 0, 0));
    if (!strcmp(cmd, "text"))  return do_text(fd, off, strtoul(argv[4], 0, 0));
    if (!strcmp(cmd, "erase")) return do_erase(fd, off, strtoul(argv[4], 0, 0));
    if (!strcmp(cmd, "write")) return do_write(fd, off, argv[4]);
    printf("unknown cmd\n"); return 2;
}
