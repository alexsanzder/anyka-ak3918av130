/* flashcp_static.c — minimal static flashcp for Anyka AK3918AV130
 *
 * Usage: flashcp_static <file> <mtd-device>
 *
 * Erases the MTD device block by block, writes the file, verifies readback.
 * Statically linked so it runs from /tmp without shared libs.
 *
 * IMPORTANT: run from a detached process (busybox setsid ...) — a foreground
 * telnet session is killed on disconnect, taking the write with it.
 *
 * IMPORTANT: GPIO 46 must be in SPI0_CLK mux mode before calling this.
 * If ptz_daemon has run since boot, restore with:
 *   mtdtool poke32 /dev/mem 0x08000188 <value-with-bits-18-20=2>
 * Otherwise MEMERASE returns ETIMEDOUT (110 = "Connection timed out").
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <mtd/mtd-user.h>
#include <errno.h>

static int erase_mtd(int fd, struct mtd_info_user *mi, off_t size)
{
    struct erase_info_user ei;
    off_t pos = 0;

    printf("Erasing /dev/mtd* (%lld bytes)...\n", (long long)size);
    fflush(stdout);

    while (pos < size) {
        ei.start  = (uint32_t)pos;
        ei.length = mi->erasesize;
        if (ioctl(fd, MEMERASE, &ei) < 0) {
            fprintf(stderr, "\nMEMERASE at 0x%llx: %s\n",
                    (long long)pos, strerror(errno));
            return -1;
        }
        pos += mi->erasesize;
    }
    printf("\n");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: flashcp_static <file> <mtd-device>\n");
        return 2;
    }

    const char *file   = argv[1];
    const char *devstr = argv[2];

    /* open source file */
    int ffd = open(file, O_RDONLY);
    if (ffd < 0) { perror(file); return 1; }

    struct stat st;
    if (fstat(ffd, &st) < 0) { perror("fstat"); return 1; }
    off_t fsize = st.st_size;

    /* open MTD device */
    int mfd = open(devstr, O_RDWR);
    if (mfd < 0) { perror(devstr); return 1; }

    struct mtd_info_user mi;
    if (ioctl(mfd, MEMGETINFO, &mi) < 0) { perror("MEMGETINFO"); return 1; }

    if (fsize > (off_t)mi.size) {
        fprintf(stderr, "file (%lld) > mtd size (%u)\n",
                (long long)fsize, mi.size);
        return 1;
    }

    /* erase */
    off_t erase_size = ((fsize + mi.erasesize - 1) / mi.erasesize) * mi.erasesize;
    if (erase_mtd(mfd, &mi, erase_size) < 0) return 1;

    /* write */
    printf("Writing %lld bytes...\n", (long long)fsize);
    fflush(stdout);

    unsigned char buf[4096];
    off_t written = 0;
    ssize_t n;
    lseek(ffd, 0, SEEK_SET);
    lseek(mfd, 0, SEEK_SET);

    while ((n = read(ffd, buf, sizeof(buf))) > 0) {
        if (write(mfd, buf, n) != n) {
            fprintf(stderr, "\nwrite at 0x%llx: %s\n",
                    (long long)written, strerror(errno));
            return 1;
        }
        written += n;
        if ((written % (256*1024)) == 0 || written == fsize) {
            printf("  %lld/%lld (%d%%)\n",
                   (long long)written, (long long)fsize,
                   (int)(written * 100 / fsize));
            fflush(stdout);
        }
    }

    /* verify */
    printf("Verifying...\n");
    fflush(stdout);

    unsigned char vbuf[4096];
    off_t pos = 0;
    lseek(ffd, 0, SEEK_SET);
    lseek(mfd, 0, SEEK_SET);

    while (pos < fsize) {
        ssize_t rn = read(ffd, buf, sizeof(buf));
        if (rn <= 0) break;
        ssize_t vn = read(mfd, vbuf, rn);
        if (vn != rn) {
            fprintf(stderr, "verify read mismatch at 0x%llx\n", (long long)pos);
            return 1;
        }
        if (memcmp(buf, vbuf, rn) != 0) {
            fprintf(stderr, "verify data mismatch at 0x%llx\n", (long long)pos);
            return 1;
        }
        pos += rn;
    }

    close(ffd);
    close(mfd);
    printf("Done.\n");
    return 0;
}
