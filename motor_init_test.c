/*
 * motor_init_test.c - GP5 PTZ bring-up tester.
 *
 * Run from telnet shell: /tmp/mt [model] [step]
 *   /tmp/mt             -- init model 0, then get status
 *   /tmp/mt 0 50        -- init model 0, step motor 0 fwd 50 steps
 *   /tmp/mt 1 50        -- init model 1, step motor 0 fwd 50 steps
 *   /tmp/mt en          -- just enable TMI8152B via /dev/gv-gpio (GPIO 46)
 *
 * GPIO 46 = GV_IO_NAME_TMI8152B_PTZ_EN (from libgv_ipc.so id->gpio table).
 * /dev/gv-gpio: write 16 bytes: {gpio_num(u32), direction(u32), value(u32), pad(u32)}.
 *
 * Init struct (48 bytes = 12 ints), from PTZ-NOTES.md:
 *   w0,w1 = max_step motor0/1  (ptz_circle_step * max_angle / 360)
 *   w2    = mode (must be != 0)
 *   w3    = gpio model (0 or 1)
 *   w4,w5 = speed (ctrl speed = 6; <100 clamped to 100 by driver)
 *   w6,w7 = start step (-1 means max/2)
 *   w8,w9 = limit_min
 *   w10,w11 = limit_max
 *
 * factory.json values:
 *   circle_step=4096, h_max_angle=355, v_max_angle=85
 *   h_max_steps = 4096*355/360 = 4038
 *   v_max_steps = 4096*85/360  = 967
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>

#define GV_DEV        "/dev/gv-motor"
#define GV_GPIO_DEV   "/dev/gv-gpio"
#define TMI_EN_GPIO   46

/* gv-gpio ioctl cmds (gv-gpio.ko, type 'G'=0x47, dispatch: (cmd+0xbffbb892)&0xff <= 3)
 * case 0 (0x4004476e) = gpio_request_one (init as input/output)
 * case 1 (0x4004476f) = gpio_free
 * case 2 (0x40044770) = gpiod_set_raw_value (set output)
 * case 3 (0x40044771) = gpiod_get_raw_value (read)
 * struct: {gpio_num u32, flags/value u32, pad u32, pad u32} = 16 bytes
 */
#define GV_GPIO_REQUEST  0x4004476Eu  /* gpio_request_one; flags: 1=out,3=out+high */
#define GV_GPIO_FREE     0x4004476Fu
#define GV_GPIO_SET      0x40044770u  /* set value: {gpio, value, 0, 0} */
#define GV_GPIO_GET      0x40044771u

/* ioctl commands (see motor_ctl.c for derivation) */
#define CMD_INIT      0x40044D6Eu
#define CMD_SET_STEP  0x40044D70u
#define CMD_GET_STATUS 0x40044D76u
#define CMD_DUMP      0x40044D73u

struct gv_init {
    int max_step_h;    /* w0: horizontal max steps */
    int max_step_v;    /* w1: vertical max steps */
    int mode;          /* w2: must be != 0, try 1 */
    int gpio_model;    /* w3: 0 or 1 (pins set) */
    int speed_h;       /* w4 */
    int speed_v;       /* w5 */
    int start_step_h;  /* w6: -1 = auto (max/2) */
    int start_step_v;  /* w7: -1 = auto (max/2) */
    int limit_min_h;   /* w8 */
    int limit_min_v;   /* w9 */
    int limit_max_h;   /* w10 */
    int limit_max_v;   /* w11 */
};

struct gv_step_cmd {
    int motor_index;
    int direction;
    int step;
    int extra;
};

struct gv_status_cmd {
    int motor_index;
    int status;
};

/* gv-gpio: 16-byte write struct */
struct gv_gpio_cmd {
    unsigned int gpio;
    unsigned int dir;   /* 1=out */
    unsigned int value;
    unsigned int pad;
};

static int tmi_enable(void)
{
    /* no-op: GPIO 46 is a SPI flash pin (DTB spiflash_pins) — driving it
     * corrupts flash reads. Motors homed/moved fine without an enable pin. */
    printf("NOTE: no enable pin needed (GPIO 46 is a flash pin - never drive it)\n");
    return 0;
}

int main(int argc, char **argv)
{
    int gpio_model = 0;
    int do_step = 0, step_count = 0;

    if (argc >= 2 && strcmp(argv[1], "en") == 0) {
        return tmi_enable();
    }
    if (argc >= 2) gpio_model = atoi(argv[1]);
    if (argc >= 3) { do_step = 1; step_count = atoi(argv[2]); }

    /* 1. Enable TMI8152B */
    printf("Step 1: motor enable check...\n");
    tmi_enable();
    usleep(50000);  /* 50ms settle */

    /* 2. Open motor device */
    int fd = open(GV_DEV, O_RDWR);
    if (fd < 0) { perror(GV_DEV); return 1; }
    printf("Step 2: opened %s\n", GV_DEV);

    /* 3. INIT command */
    struct gv_init ini = {
        .max_step_h  = 4038,
        .max_step_v  = 967,
        .mode        = 1,
        .gpio_model  = gpio_model,
        .speed_h     = 6,
        .speed_v     = 6,
        .start_step_h = -1,
        .start_step_v = -1,
        .limit_min_h = 0,
        .limit_min_v = 0,
        .limit_max_h = 4038,
        .limit_max_v = 967,
    };
    printf("Step 3: CMD_INIT gpio_model=%d speed=6 max_h=%d max_v=%d...\n",
           gpio_model, ini.max_step_h, ini.max_step_v);
    int rc = ioctl(fd, CMD_INIT, &ini);
    if (rc < 0) { perror("ioctl CMD_INIT"); close(fd); return 1; }
    printf("  INIT ok (rc=%d)\n", rc);

    /* 4. Wait for self-check/homing to complete (status 2 = busy).
     * Keep fd open the whole time — close() triggers uninit which aborts homing. */
    if (do_step) {
        printf("Step 4: waiting up to 40s for homing to finish (WATCH CAMERA)...\n");
        int waited = 0;
        int homing_done = 0;
        while (waited < 40) {
            sleep(2); waited += 2;
            /* probe with direction=1 (dir=0 may be "stop"); EBUSY = still homing */
            struct gv_step_cmd probe = { 0, 1, 1, 0 };
            int r2 = ioctl(fd, CMD_SET_STEP, &probe);
            if (r2 == 0) {
                printf("  homing done at t=%ds, probe step accepted (dir=1)!\n", waited);
                homing_done = 1;
                break;
            }
            if (errno == EBUSY) {
                printf("  t=%ds: still homing (EBUSY)...\n", waited);
                continue;
            }
            printf("  t=%ds: error %d (%s)\n", waited, errno, strerror(errno));
            break;
        }
        if (!homing_done)
            printf("  homing poll timed out or errored\n");
    }

    /* 5. CMD_DUMP to console/dmesg */
    printf("Step 5: CMD_DUMP (watch dmesg)...\n");
    ioctl(fd, CMD_DUMP);

    /* 6. Optional tiny step */
    if (do_step) {
        printf("Step 6: stepping motor 0 dir=1 steps=%d (WATCH THE CAMERA)...\n", step_count);
        struct gv_step_cmd s = { 0, 1, step_count, 0 };
        rc = ioctl(fd, CMD_SET_STEP, &s);
        if (rc < 0) perror("ioctl CMD_SET_STEP");
        else printf("  step issued (rc=%d) - wait 2s...\n", rc);
        sleep(2);

    /* post-step status via DUMP */
    ioctl(fd, CMD_DUMP);
    }

    close(fd);
    return 0;
}
