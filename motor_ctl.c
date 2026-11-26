/*
 * motor_ctl.c - PTZ control helper for the GP5 gv_step_motor.ko driver.
 *
 * Key facts (reverse-engineered from the .ko binary):
 *   - misc char device /dev/gv-motor
 *   - ioctl cmd base 0x40044D6E (11 commands, cases 0-10 via jump table)
 *   - OPEN resets driver state (uninit fires on every open)
 *   - CMD_INIT (case 0) MUST be called after every open to set up GPIO/timer
 *   - SET_STEP starts a timer; fd must stay open until movement completes
 *     (close() stops the timer immediately via motor_dev_io_down)
 *   - Speed is clamped to minimum 100 steps/sec by the driver
 *   - Direction: 1 = move, 0 = move reverse
 *   - GPIO sequences from /conf/factory.json: "0,1,2,3" for both H and V
 *     (module loaded with g_motor_gpioH_seq=0,1,2,3 g_motor_gpioV_seq=0,1,2,3)
 *   - TMI8152B enable: GPIO 46 via /dev/gv-gpio ioctl 0x4004476e {46,3,0,0}
 *
 * Hardware (from factory.json):
 *   Pan  (motor 0): max 4038 steps = 355 deg, start 0 deg
 *   Tilt (motor 1): max  967 steps =  85 deg, start 45 deg (step 483)
 *
 * Usage:
 *   motor_ctl home              home both motors (~10s, WATCH CAMERA)
 *   motor_ctl step <m> <d> <n>  move motor m, dir d (1=fwd 0=rev), n steps
 *   motor_ctl pan  <deg>        pan to absolute angle 0-355
 *   motor_ctl tilt <deg>        tilt to absolute angle 0-85
 *   motor_ctl status <motor>    get status (0=idle 2=busy)
 *   motor_ctl getstep <motor>   current step position
 *   motor_ctl remain <motor>    remaining steps in current move
 *   motor_ctl speed <m> <spd>   set speed (min 100, default 100)
 *   motor_ctl dump              kernel dmesg state dump
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>

#define GV_DEV          "/dev/gv-motor"
#define GV_GPIO_DEV     "/dev/gv-gpio"
#define TMI_EN_GPIO     46

#define GV_CMD(i)       (0x40044D6Eu + (i))
#define CMD_INIT        GV_CMD(0)   /* 48B: {max_h,max_v,mode,gpio_model,spd_h,spd_v,start_h,start_v,lmin_h,lmin_v,lmax_h,lmax_v} */
#define CMD_SET_STEP    GV_CMD(2)   /* 16B: {motor_index, direction, step, extra} */
#define CMD_GET_REMAIN  GV_CMD(3)   /* 16B readback */
#define CMD_SET_SPEED   GV_CMD(4)   /*  8B: {motor_index, speed} */
#define CMD_DUMP        GV_CMD(5)   /* no arg */
#define CMD_GET_STEP    GV_CMD(6)   /* 16B readback */
#define CMD_GET_STATUS  GV_CMD(8)   /*  8B: {motor_index, status} */
#define CMD_SET_CUR     GV_CMD(10)  /* 16B */

#define GV_GPIO_REQUEST 0x4004476Eu /* gpio_request_one: {gpio, flags, 0, 0}; flags 3=out+high */
#define GV_GPIO_SET     0x40044770u /* gpiod_set_raw_value: {gpio, value, 0, 0} */

/* Factory values from /conf/factory.json */
#define PAN_MAX_STEPS   4038
#define TILT_MAX_STEPS   967
#define PAN_MAX_DEG      355
#define TILT_MAX_DEG      85
#define MOTOR_SPEED        6   /* clamped to 100 by driver */

struct gv_init   { int max_h, max_v, mode, gpio_model, spd_h, spd_v,
                       start_h, start_v, lmin_h, lmin_v, lmax_h, lmax_v; };
struct gv_step   { int motor_index, direction, step, extra; };
struct gv_speed  { int motor_index, speed; };
struct gv_status { int motor_index, status; };

/* Enable TMI8152B motor driver chip — REMOVED.
 * GPIO 46 is a SPI flash pin (DTB spiflash_pins) — driving it corrupts
 * flash reads. Motors homed/moved fine without any external enable. */
static void tmi_enable(void)
{
    /* no-op */
}

/* Open /dev/gv-motor and call CMD_INIT (required after every open).
 * Returns fd on success, -1 on failure. Caller must close(). */
static int motor_open_init(void)
{
    tmi_enable();
    int fd = open(GV_DEV, O_RDWR);
    if (fd < 0) { perror(GV_DEV); return -1; }
    struct gv_init ini = {
        PAN_MAX_STEPS, TILT_MAX_STEPS, 1, 0,
        MOTOR_SPEED, MOTOR_SPEED,
        -1, -1,            /* start = auto (max/2) */
        0, 0,              /* limit min */
        PAN_MAX_STEPS, TILT_MAX_STEPS   /* limit max */
    };
    if (ioctl(fd, CMD_INIT, &ini) < 0) {
        perror("CMD_INIT"); close(fd); return -1;
    }
    return fd;
}

/* Wait for motor m to become idle (status != 2), up to timeout_s seconds. */
static void wait_motor(int fd, int motor, int timeout_s)
{
    for (int i = 0; i < timeout_s * 2; i++) {
        usleep(500000);
        struct gv_status st = { motor, 0 };
        if (ioctl(fd, CMD_GET_STATUS, &st) == 0 && st.status != 2) return;
    }
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr,
            "usage: motor_ctl home\n"
            "       motor_ctl step  <motor> <dir> <steps>\n"
            "       motor_ctl pan   <degrees 0-%d>\n"
            "       motor_ctl tilt  <degrees 0-%d>\n"
            "       motor_ctl status|getstep|remain <motor>\n"
            "       motor_ctl speed <motor> <speed>\n"
            "       motor_ctl dump\n",
            PAN_MAX_DEG, TILT_MAX_DEG);
        return 1;
    }
    const char *cmd = argv[1];

    /* --- home: re-init and home both motors -------------------------------- */
    if (!strcmp(cmd, "home")) {
        printf("Homing both motors (WATCH CAMERA)...\n");
        int fd = motor_open_init();
        if (fd < 0) return 1;
        /* Homing runs automatically as self-check; wait up to 20s */
        wait_motor(fd, 0, 20);
        wait_motor(fd, 1, 20);
        struct gv_step p = {0,0,0,0}, t = {1,0,0,0};
        ioctl(fd, CMD_GET_STEP, &p);
        ioctl(fd, CMD_GET_STEP, &t);
        printf("Homed. Pan step=%d  Tilt step=%d\n", p.step, t.step);
        close(fd);
        return 0;
    }

    /* --- dump -------------------------------------------------------------- */
    if (!strcmp(cmd, "dump")) {
        int fd = motor_open_init();
        if (fd < 0) return 1;
        ioctl(fd, CMD_DUMP);
        printf("dump issued - watch dmesg\n");
        close(fd); return 0;
    }

    /* --- status / getstep / remain ---------------------------------------- */
    if (!strcmp(cmd, "status") || !strcmp(cmd, "getstep") || !strcmp(cmd, "remain")) {
        if (argc < 3) { fprintf(stderr, "missing motor index\n"); return 1; }
        int motor = atoi(argv[2]);
        int fd = motor_open_init();
        if (fd < 0) return 1;
        if (!strcmp(cmd, "status")) {
            struct gv_status st = { motor, 0 };
            if (ioctl(fd, CMD_GET_STATUS, &st) < 0) perror("GET_STATUS");
            else printf("status: motor %d = %d\n", motor, st.status);
        } else if (!strcmp(cmd, "getstep")) {
            struct gv_step st = { motor, 0, 0, 0 };
            if (ioctl(fd, CMD_GET_STEP, &st) < 0) perror("GET_STEP");
            else printf("step: motor %d = %d\n", motor, st.step);
        } else {
            struct gv_step st = { motor, 0, 0, 0 };
            if (ioctl(fd, CMD_GET_REMAIN, &st) < 0) perror("GET_REMAIN");
            else printf("remain: motor %d = %d\n", motor, st.step);
        }
        close(fd); return 0;
    }

    /* --- speed ------------------------------------------------------------- */
    if (!strcmp(cmd, "speed") && argc >= 4) {
        int motor = atoi(argv[2]);
        int fd = motor_open_init();
        if (fd < 0) return 1;
        struct gv_speed sp = { motor, atoi(argv[3]) };
        if (ioctl(fd, CMD_SET_SPEED, &sp) < 0) perror("SET_SPEED");
        else printf("speed: motor %d = %d\n", motor, sp.speed);
        close(fd); return 0;
    }

    /* --- step: move and WAIT for completion -------------------------------- */
    if (!strcmp(cmd, "step") && argc >= 5) {
        int motor = atoi(argv[2]);
        int dir   = atoi(argv[3]);
        int steps = atoi(argv[4]);
        int fd = motor_open_init();
        if (fd < 0) return 1;
        /* Wait for any active homing to finish first */
        wait_motor(fd, motor, 15);
        struct gv_step s = { motor, dir, steps, 0 };
        if (ioctl(fd, CMD_SET_STEP, &s) < 0) {
            perror("SET_STEP"); close(fd); return 1;
        }
        printf("step: motor %d dir %d steps %d ... ", motor, dir, steps);
        fflush(stdout);
        wait_motor(fd, motor, steps / 80 + 5);  /* 80 steps/s conservative */
        struct gv_step pos = { motor, 0, 0, 0 };
        ioctl(fd, CMD_GET_STEP, &pos);
        printf("done. pos=%d\n", pos.step);
        close(fd); return 0;
    }

    /* --- pan <deg>: absolute angle ----------------------------------------- */
    if (!strcmp(cmd, "pan") && argc >= 3) {
        int deg = atoi(argv[2]);
        if (deg < 0 || deg > PAN_MAX_DEG) {
            fprintf(stderr, "pan: 0-%d deg\n", PAN_MAX_DEG); return 1;
        }
        int target = deg * PAN_MAX_STEPS / PAN_MAX_DEG;
        int fd = motor_open_init();
        if (fd < 0) return 1;
        wait_motor(fd, 0, 15);
        struct gv_step cur = {0,0,0,0};
        ioctl(fd, CMD_GET_STEP, &cur);
        int diff = target - cur.step;
        if (diff == 0) { printf("pan: already at %d deg\n", deg); close(fd); return 0; }
        struct gv_step s = { 0, diff > 0 ? 1 : 0, abs(diff), 0 };
        ioctl(fd, CMD_SET_STEP, &s);
        printf("pan: %d->%d steps (%d deg) ... ", cur.step, target, deg);
        fflush(stdout);
        wait_motor(fd, 0, abs(diff) / 80 + 5);
        struct gv_step pos = {0,0,0,0};
        ioctl(fd, CMD_GET_STEP, &pos);
        printf("done. pos=%d\n", pos.step);
        close(fd); return 0;
    }

    /* --- tilt <deg>: absolute angle ---------------------------------------- */
    if (!strcmp(cmd, "tilt") && argc >= 3) {
        int deg = atoi(argv[2]);
        if (deg < 0 || deg > TILT_MAX_DEG) {
            fprintf(stderr, "tilt: 0-%d deg\n", TILT_MAX_DEG); return 1;
        }
        int target = deg * TILT_MAX_STEPS / TILT_MAX_DEG;
        int fd = motor_open_init();
        if (fd < 0) return 1;
        wait_motor(fd, 1, 15);
        struct gv_step cur = {1,0,0,0};
        ioctl(fd, CMD_GET_STEP, &cur);
        int diff = target - cur.step;
        if (diff == 0) { printf("tilt: already at %d deg\n", deg); close(fd); return 0; }
        struct gv_step s = { 1, diff > 0 ? 1 : 0, abs(diff), 0 };
        ioctl(fd, CMD_SET_STEP, &s);
        printf("tilt: %d->%d steps (%d deg) ... ", cur.step, target, deg);
        fflush(stdout);
        wait_motor(fd, 1, abs(diff) / 80 + 5);
        struct gv_step pos = {1,0,0,0};
        ioctl(fd, CMD_GET_STEP, &pos);
        printf("done. pos=%d\n", pos.step);
        close(fd); return 0;
    }

    fprintf(stderr, "unknown command: %s\n", cmd);
    return 1;
}
