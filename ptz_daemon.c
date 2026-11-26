/*
 * ptz_daemon.c - Background PTZ daemon for GP5 gv_step_motor.ko.
 *
 * Opens /dev/gv-motor ONCE, homes both motors at startup, then listens on
 * a named pipe /tmp/ptz_cmd for step commands. Keeps the fd open for the
 * camera's lifetime (closing the fd stops the step timer immediately).
 *
 * Command pipe protocol (write one line, newline-terminated):
 *   step <motor> <dir> <steps>   e.g. "step 0 1 500"
 *   pan <deg>                    absolute pan angle 0-355
 *   tilt <deg>                   absolute tilt angle 0-85
 *   home                         re-home both motors
 *   pos                          print current positions to /tmp/ptz_pos
 *   quit                         exit daemon
 *
 * Usage:
 *   ptz_daemon &              start in background
 *   echo "pan 90"  > /tmp/ptz_cmd
 *   echo "tilt 30" > /tmp/ptz_cmd
 *   cat /tmp/ptz_pos          read current position
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/stat.h>

#define GV_DEV          "/dev/gv-motor"
#define GV_GPIO_DEV     "/dev/gv-gpio"
#define CMD_PIPE        "/tmp/ptz_cmd"
#define POS_FILE        "/tmp/ptz_pos"
#define PID_FILE        "/var/run/ptz_daemon.pid"
/* WARNING: GPIO 46 is a SPI flash pin (DTB spiflash_pins: 47,42,46,43,45,44).
 * Driving it corrupts squashfs reads. The real TMI8152B enable pin is unknown;
 * motors homed and moved fine WITHOUT any external enable. Never drive GPIO 46. */

#define GV_CMD(i)       (0x40044D6Eu + (i))
#define CMD_INIT        GV_CMD(0)
#define CMD_SET_STEP    GV_CMD(2)
#define CMD_GET_REMAIN  GV_CMD(3)
#define CMD_SET_SPEED   GV_CMD(4)
#define CMD_DUMP        GV_CMD(5)
#define CMD_GET_STEP    GV_CMD(6)
#define CMD_GET_STATUS  GV_CMD(8)

#define GV_GPIO_REQUEST 0x4004476Eu
#define GV_GPIO_SET     0x40044770u

#define PAN_MAX_STEPS   4038
#define TILT_MAX_STEPS   967
#define PAN_MAX_DEG      355
#define TILT_MAX_DEG      85
#define MOTOR_SPEED        6

struct gv_init   { int max_h,max_v,mode,gpio_model,spd_h,spd_v,start_h,start_v,lmin_h,lmin_v,lmax_h,lmax_v; };
struct gv_step   { int motor_index, direction, step, extra; };
struct gv_speed  { int motor_index, speed; };
struct gv_status { int motor_index, status; };

static int g_fd = -1;
static int g_pan = 0, g_tilt = 0;

static void tmi_enable(void)
{
    /* no-op: GPIO 46 is a flash pin, never drive it. Motors need no enable. */
}

static int get_status(int motor)
{
    struct gv_status st = { motor, 0 };
    if (ioctl(g_fd, CMD_GET_STATUS, &st) < 0) return -1;
    return st.status;
}

static int get_step(int motor)
{
    struct gv_step st = { motor, 0, 0, 0 };
    if (ioctl(g_fd, CMD_GET_STEP, &st) < 0) return -1;
    return st.step;
}

static void wait_idle(int motor, int timeout_s)
{
    for (int i = 0; i < timeout_s * 4; i++) {
        usleep(250000);
        int s = get_status(motor);
        if (s == 0 || s < 0) return;
    }
}

static void do_step(int motor, int dir, int steps)
{
    if (steps <= 0) return;
    struct gv_step s = { motor, dir, steps, 0 };
    ioctl(g_fd, CMD_SET_STEP, &s);
    wait_idle(motor, steps / 80 + 5);
    if (motor == 0) g_pan  = get_step(0);
    else            g_tilt = get_step(1);
}

static void write_pos(void)
{
    FILE *f = fopen(POS_FILE, "w");
    if (!f) return;
    int pan_deg  = g_pan  * PAN_MAX_DEG  / PAN_MAX_STEPS;
    int tilt_deg = g_tilt * TILT_MAX_DEG / TILT_MAX_STEPS;
    fprintf(f, "pan_step=%d pan_deg=%d tilt_step=%d tilt_deg=%d\n",
            g_pan, pan_deg, g_tilt, tilt_deg);
    fclose(f);
}

static void do_home(void)
{
    fprintf(stderr, "ptz: homing...\n");
    struct gv_init ini = {
        PAN_MAX_STEPS, TILT_MAX_STEPS, 1, 0,
        MOTOR_SPEED, MOTOR_SPEED, -1, -1,
        0, 0, PAN_MAX_STEPS, TILT_MAX_STEPS
    };
    if (ioctl(g_fd, CMD_INIT, &ini) < 0) {
        perror("CMD_INIT"); return;
    }
    wait_idle(0, 25);
    wait_idle(1, 25);
    g_pan  = get_step(0);
    g_tilt = get_step(1);
    fprintf(stderr, "ptz: homed pan=%d tilt=%d\n", g_pan, g_tilt);
    write_pos();
}

static void handle_cmd(char *line)
{
    char cmd[32]; int a, b, c;
    int n = sscanf(line, "%31s %d %d %d", cmd, &a, &b, &c);
    if (n < 1) return;

    if (!strcmp(cmd, "quit")) {
        fprintf(stderr, "ptz: quit\n");
        close(g_fd); unlink(CMD_PIPE); unlink(PID_FILE); exit(0);
    }
    if (!strcmp(cmd, "home"))  { do_home(); return; }
    if (!strcmp(cmd, "pos"))   { write_pos(); return; }
    if (!strcmp(cmd, "dump"))  { ioctl(g_fd, CMD_DUMP); return; }

    if (!strcmp(cmd, "step") && n >= 4) {
        do_step(a, b, c); write_pos(); return;
    }
    if (!strcmp(cmd, "pan") && n >= 2) {
        if (a < 0) a = 0; if (a > PAN_MAX_DEG) a = PAN_MAX_DEG;
        int target = a * PAN_MAX_STEPS / PAN_MAX_DEG;
        int diff = target - g_pan;
        if (diff != 0) do_step(0, diff > 0 ? 0 : 1, abs(diff));
        fprintf(stderr, "ptz: pan -> %d deg (step %d)\n", a, g_pan);
        write_pos(); return;
    }
    if (!strcmp(cmd, "tilt") && n >= 2) {
        if (a < 0) a = 0; if (a > TILT_MAX_DEG) a = TILT_MAX_DEG;
        int target = a * TILT_MAX_STEPS / TILT_MAX_DEG;
        int diff = target - g_tilt;
        if (diff != 0) do_step(1, diff > 0 ? 0 : 1, abs(diff));
        fprintf(stderr, "ptz: tilt -> %d deg (step %d)\n", a, g_tilt);
        write_pos(); return;
    }
    fprintf(stderr, "ptz: unknown cmd: %s\n", line);
}

static void on_signal(int sig) { (void)sig; }

int main(void)
{
    tmi_enable();
    g_fd = open(GV_DEV, O_RDWR);
    if (g_fd < 0) { perror(GV_DEV); return 1; }

    /* Write PID file */
    FILE *pf = fopen(PID_FILE, "w");
    if (pf) { fprintf(pf, "%d\n", getpid()); fclose(pf); }

    do_home();

    /* Create command pipe */
    unlink(CMD_PIPE);
    if (mkfifo(CMD_PIPE, 0666) < 0) { perror("mkfifo"); return 1; }

    signal(SIGPIPE, on_signal);
    fprintf(stderr, "ptz: ready. write commands to %s\n", CMD_PIPE);

    char buf[128];
    while (1) {
        int fd = open(CMD_PIPE, O_RDONLY);
        if (fd < 0) { sleep(1); continue; }
        ssize_t n;
        while ((n = read(fd, buf, sizeof(buf)-1)) > 0) {
            buf[n] = 0;
            /* strip newline, handle multiple commands */
            char *p = buf, *nl;
            while ((nl = strchr(p, '\n')) != NULL) {
                *nl = 0;
                if (*p) handle_cmd(p);
                p = nl + 1;
            }
            if (*p) handle_cmd(p);
        }
        close(fd);
    }
    return 0;
}
