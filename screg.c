/* screg.c - read/write SmartSens sensor registers (16-bit reg, 8-bit value)
 * on /dev/i2c-0 addr 0x30. Sensor registers are volatile (reset on power-up).
 * usage: screg r <reg> [count]     e.g. screg r 0x3200 20
 *        screg w <reg> <val>
 */
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define ADDR 0x30

static int rd(int fd, int reg, unsigned char *v)
{
	unsigned char r[2] = { reg >> 8, reg & 0xff };
	struct i2c_msg m[2] = {
		{ .addr = ADDR, .flags = 0, .len = 2, .buf = r },
		{ .addr = ADDR, .flags = I2C_M_RD, .len = 1, .buf = v },
	};
	struct i2c_rdwr_ioctl_data d = { .msgs = m, .nmsgs = 2 };
	return ioctl(fd, I2C_RDWR, &d) == 2 ? 0 : -1;
}

static int wr(int fd, int reg, int val)
{
	unsigned char b[3] = { reg >> 8, reg & 0xff, val & 0xff };
	struct i2c_msg m = { .addr = ADDR, .flags = 0, .len = 3, .buf = b };
	struct i2c_rdwr_ioctl_data d = { .msgs = &m, .nmsgs = 1 };
	return ioctl(fd, I2C_RDWR, &d) == 1 ? 0 : -1;
}

int main(int argc, char **argv)
{
	int fd, reg, i, n;
	unsigned char v;
	if (argc < 3) { fprintf(stderr, "usage: screg r <reg> [n] | w <reg> <val>\n"); return 2; }
	fd = open("/dev/i2c-0", O_RDWR);
	if (fd < 0) { perror("i2c-0"); return 1; }
	reg = strtol(argv[2], NULL, 0);
	if (argv[1][0] == 'w' && argc > 3) {
		if (wr(fd, reg, strtol(argv[3], NULL, 0))) { perror("write"); return 1; }
		if (!rd(fd, reg, &v)) printf("0x%04x = 0x%02x\n", reg, v);
		return 0;
	}
	n = argc > 3 ? atoi(argv[3]) : 1;
	for (i = 0; i < n; i++) {
		if (rd(fd, reg + i, &v)) { printf("0x%04x read fail\n", reg + i); continue; }
		printf("0x%04x = 0x%02x\n", reg + i, v);
	}
	return 0;
}
