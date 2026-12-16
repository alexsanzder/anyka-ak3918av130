/*
 * ptz_daemon.c - PTZ daemon for the GP5 gv_step_motor.ko (our code).
 *
 * Opens /dev/gv-motor ONCE (closing it stops the step timer), homes both
 * motors, then serves commands from the FIFO /tmp/ptz_cmd without blocking:
 * a new command always takes effect immediately, even mid-move. Behaviour
 * follows the stock app (docs/stock-ipc-re.md section 3):
 *   - speed level 1..10 -> (level-1)*40+90 steps/s (stock default level 6 = 290)
 *   - continuous move = one long step command towards the limit, "stop" on release
 *   - stop = step command with 0 steps
 *
 * Commands (one per line):
 *   move <left|right|up|down> [speed]   continuous move until stop/limit
 *   stop                                stop both motors
 *   speed <1..10>                       default speed level
 *   pan <deg> / tilt <deg>              absolute position (pan 0-355, tilt 0-85)
 *   step <motor> <dir> <steps>          raw relative move
 *   home | pos | dump | quit
 * Position: /tmp/ptz_pos (updated while moving).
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
#include <sys/select.h>

#define GV_DEV          "/dev/gv-motor"
#define CMD_PIPE        "/tmp/ptz_cmd"
#define POS_FILE        "/tmp/ptz_pos"
#define PID_FILE        "/var/run/ptz_daemon.pid"
/* WARNING: GPIO 46 is a SPI flash pin. Never drive it; the motors need no enable. */

#define GV_CMD(i)       (0x40044D6Eu + (i))
#define CMD_INIT        GV_CMD(0)
#define CMD_SET_STEP    GV_CMD(2)
#define CMD_SET_SPEED   GV_CMD(4)
#define CMD_DUMP        GV_CMD(5)
#define CMD_GET_STEP    GV_CMD(6)
#define CMD_GET_STATUS  GV_CMD(8)

#define PAN_MAX_STEPS   4038
#define TILT_MAX_STEPS   967
#define PAN_MAX_DEG      355
#define TILT_MAX_DEG      85
#define DEF_LEVEL          6

/* direction 0 = towards larger step counts */
struct gv_init   { int max_h,max_v,mode,gpio_model,spd_h,spd_v,start_h,start_v,lmin_h,lmin_v,lmax_h,lmax_v; };
struct gv_step   { int motor_index, direction, step, extra; };
struct gv_speed  { int motor_index, speed; };
struct gv_status { int motor_index, status; };

static int g_fd = -1;
static int g_pos[2];
static int g_cur_speed[2] = { -1, -1 };
static int g_level = DEF_LEVEL;
static const int g_max[2] = { PAN_MAX_STEPS, TILT_MAX_STEPS };
static const int g_maxdeg[2] = { PAN_MAX_DEG, TILT_MAX_DEG };

static int lvl2sps(int level)
{
    if (level < 1) level = 1;
    if (level > 10) level = 10;
    return (level - 1) * 40 + 90;
}

static int get_status(int m)
{
    struct gv_status st = { m, 0 };
    if (ioctl(g_fd, CMD_GET_STATUS, &st) < 0) return -1;
    return st.status;
}

static int get_step(int m)
{
    struct gv_step st = { m, 0, 0, 0 };
    if (ioctl(g_fd, CMD_GET_STEP, &st) < 0) return -1;
    return st.step;
}

static int g_homing;    /* 1 while do_home() runs */

static void write_pos(void)
{
    int moving = g_homing || get_status(0) > 0 || get_status(1) > 0;
    FILE *f = fopen(POS_FILE, "w");
    if (!f) return;
    fprintf(f, "pan_step=%d pan_deg=%d tilt_step=%d tilt_deg=%d speed=%d moving=%d\n",
            g_pos[0], g_pos[0] * PAN_MAX_DEG / PAN_MAX_STEPS,
            g_pos[1], g_pos[1] * TILT_MAX_DEG / TILT_MAX_STEPS, g_level, moving);
    fclose(f);
}

static void refresh_pos(void)
{
    int m, s;
    for (m = 0; m < 2; m++)
        if ((s = get_step(m)) >= 0) g_pos[m] = s;
    write_pos();
}

static void set_speed(int m, int sps)
{
    struct gv_speed sp = { m, sps };
    if (sps == g_cur_speed[m]) return;          /* stock: only when it changes */
    if (ioctl(g_fd, CMD_SET_SPEED, &sp) == 0) g_cur_speed[m] = sps;
}

static void motor_stop(int m)
{
    struct gv_step s = { m, 0, 0, 0 };
    ioctl(g_fd, CMD_SET_STEP, &s);
}

/* start a relative move; returns immediately */
static void motor_go(int m, int dir, int steps, int level)
{
    struct gv_step s = { m, dir, steps, 0 };
    if (steps <= 0) { motor_stop(m); return; }
    set_speed(m, lvl2sps(level));
    if (ioctl(g_fd, CMD_SET_STEP, &s) < 0)
        fprintf(stderr, "ptz: step m%d d%d n%d: %s\n", m, dir, steps, strerror(errno));
}

static void motor_goto(int m, int target, int level)
{
    int cur = get_step(m), diff;
    if (cur >= 0) g_pos[m] = cur;
    if (target < 0) target = 0;
    if (target > g_max[m]) target = g_max[m];
    diff = target - g_pos[m];
    if (diff == 0) motor_stop(m);
    else motor_go(m, diff > 0 ? 0 : 1, abs(diff), level);
}

static void do_home(void)
{
    int i, sps = lvl2sps(g_level);
    struct gv_init ini = {
        PAN_MAX_STEPS, TILT_MAX_STEPS, 1, 0,
        sps, sps, -1, -1,
        0, 0, PAN_MAX_STEPS, TILT_MAX_STEPS
    };
    fprintf(stderr, "ptz: homing...\n");
    g_homing = 1;
    write_pos();
    if (ioctl(g_fd, CMD_INIT, &ini) < 0) { perror("CMD_INIT"); g_homing = 0; write_pos(); return; }
    g_cur_speed[0] = g_cur_speed[1] = sps;
    for (i = 0; i < 25 * 4; i++) {
        usleep(250000);
        if (get_status(0) <= 0 && get_status(1) <= 0) break;
    }
    g_homing = 0;
    refresh_pos();
    fprintf(stderr, "ptz: homed pan=%d tilt=%d\n", g_pos[0], g_pos[1]);
}

static void handle_cmd(char *line)
{
    char cmd[32], arg[32] = "";
    int a = 0, b = 0, c = 0, n;
    n = sscanf(line, "%31s %31s", cmd, arg);
    if (n < 1) return;
    sscanf(line, "%*s %d %d %d", &a, &b, &c);

    if (!strcmp(cmd, "quit")) {
        close(g_fd); unlink(CMD_PIPE); unlink(PID_FILE); exit(0);
    }
    if (!strcmp(cmd, "home"))  { do_home(); return; }
    if (!strcmp(cmd, "pos"))   { refresh_pos(); return; }
    if (!strcmp(cmd, "dump"))  { ioctl(g_fd, CMD_DUMP); return; }
    if (!strcmp(cmd, "stop"))  { motor_stop(0); motor_stop(1); refresh_pos(); return; }
    if (!strcmp(cmd, "speed") && n >= 2) {
        g_level = a < 1 ? 1 : a > 10 ? 10 : a;
        write_pos();
        return;
    }
    if (!strcmp(cmd, "move") && n >= 2) {
        int m, inc, level = g_level, cur;
        if (sscanf(line, "%*s %*s %d", &level) != 1) level = g_level;
        if      (!strcmp(arg, "right")) { m = 0; inc = 1; }
        else if (!strcmp(arg, "left"))  { m = 0; inc = 0; }
        else if (!strcmp(arg, "up"))    { m = 1; inc = 1; }
        else if (!strcmp(arg, "down"))  { m = 1; inc = 0; }
        else { fprintf(stderr, "ptz: bad move %s\n", arg); return; }
        cur = get_step(m);
        if (cur >= 0) g_pos[m] = cur;
        motor_go(m, inc ? 0 : 1, inc ? g_max[m] - g_pos[m] : g_pos[m], level);
        return;
    }
    if (!strcmp(cmd, "step") && n >= 2) {
        motor_go(a, b, c, g_level);
        return;
    }
    if ((!strcmp(cmd, "pan") || !strcmp(cmd, "tilt")) && n >= 2) {
        int m = cmd[0] == 'p' ? 0 : 1;
        if (a < 0) a = 0;
        if (a > g_maxdeg[m]) a = g_maxdeg[m];
        motor_goto(m, a * g_max[m] / g_maxdeg[m], g_level);
        return;
    }
    fprintf(stderr, "ptz: unknown cmd: %s\n", line);
}

int main(void)
{
    char buf[256];
    int pipe_fd, moving_polls = 0;
    FILE *pf;

    g_fd = open(GV_DEV, O_RDWR);
    if (g_fd < 0) { perror(GV_DEV); return 1; }
    pf = fopen(PID_FILE, "w");
    if (pf) { fprintf(pf, "%d\n", getpid()); fclose(pf); }

    do_home();

    unlink(CMD_PIPE);
    if (mkfifo(CMD_PIPE, 0666) < 0) { perror("mkfifo"); return 1; }
    signal(SIGPIPE, SIG_IGN);
    /* O_RDWR keeps a writer open, so the FIFO never reports EOF between clients */
    pipe_fd = open(CMD_PIPE, O_RDWR | O_NONBLOCK);
    if (pipe_fd < 0) { perror("open fifo"); return 1; }
    fprintf(stderr, "ptz: ready. write commands to %s\n", CMD_PIPE);

    for (;;) {
        fd_set rf;
        struct timeval tv = { 0, 200000 };
        FD_ZERO(&rf);
        FD_SET(pipe_fd, &rf);
        if (select(pipe_fd + 1, &rf, NULL, NULL, &tv) > 0) {
            ssize_t r = read(pipe_fd, buf, sizeof(buf) - 1);
            if (r > 0) {
                char *p = buf, *nl;
                buf[r] = 0;
                while ((nl = strchr(p, '\n')) != NULL) {
                    *nl = 0;
                    if (*p) handle_cmd(p);
                    p = nl + 1;
                }
                if (*p) handle_cmd(p);
                moving_polls = 50;   /* track position for ~10 s after a command */
            }
        }
        if (moving_polls > 0) {
            moving_polls--;
            refresh_pos();
            if (get_status(0) <= 0 && get_status(1) <= 0 && moving_polls > 2)
                moving_polls = 2;
        }
    }
    return 0;
}
