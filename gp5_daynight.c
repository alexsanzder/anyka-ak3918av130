/* gp5_daynight.c - day/night (IR-cut + IR LED + ISP mode) for gp5_ipcd. Our code.
 *
 * Behaviour follows the stock GP5 app (docs/stock-ipc-re.md section 2):
 *   IR-cut  : H-bridge on GPIO17 (A) / GPIO18 (B), 300 ms pulse, then both low.
 *             GPIO17 pulse = filter OUT (night), GPIO18 pulse = filter IN (day)
 *             (verified on unit 2: colour turns IR-pink after the 17 pulse).
 *   IR LED  : GPIO56, active high.
 *   ISP     : ak_vi_switch_mode(dev, VI_MODE_DAY_OUTDOOR / VI_MODE_NIGHTTIME).
 *   Order   : ISP mode, IR-cut, IR LED (as stock).
 *   Decision: "software light sensor" from the ISP exposure value
 *             (ak_vpss_get_ev()/100, larger = darker), averaged over
 *             GP5_DN_SAMPLES samples taken every 500 ms.
 *             day -> night: avg > GP5_D2N (stock 200000 for sensor id 0x2b3a)
 *             night -> day: averaged colour difference (|G-R|+|G-B|)/G in per mille
 *                           > GP5_N2D_COLOR (150) and avg ev < GP5_N2D (100000).
 *             Measured on unit 2 in night mode: IR LEDs only -> ~10+48 = 58,
 *             room light + IR -> ~195+375 = 570. Exposure alone cannot tell
 *             room light from our own IR (both ~18000-30000), as stock found.
 *             If night returns quickly after a night->day switch 3 times in a
 *             row (IR reflection loop), night is locked for GP5_DN_LOCK_S (120 s).
 *
 * Control:
 *   GP5_DAYNIGHT = auto|day|night|off  boot default (start.sh, from /conf/gp5_daynight)
 *   /tmp/gp5_daynight                  runtime override, same words, re-read every 0.5 s
 *   /tmp/gp5_daynight.state            current state + averaged ev (for tuning)
 */
#ifndef __CHIP_AK3918AV130_SERIES
#define __CHIP_AK3918AV130_SERIES
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <pthread.h>

#include "ak_common.h"
#include "ak_vpss.h"

int ak_vi_switch_mode(int dev_id, int mode);   /* ak_vi.h: 0 day, 1 night */

#define GPIO_IRCUT_A 17
#define GPIO_IRCUT_B 18
#define GPIO_IRLED   56
#define MAX_SAMPLES  64

static int dn_dev;

/* IR-light colour test: under IR the raw R and B channels run far from G
 * (pink picture), under visible light the AWB stats stay close to grey.
 * Returns |G-R|/G and |G-B|/G in per mille, or -1 if stats unavailable. */
static void colour_diff(int *rd, int *bd)
{
    static struct vpss_isp_awb_stat_info a;
    unsigned long long R = 0, G = 0, B = 0;
    int i;
    *rd = *bd = -1;
    if (ak_vpss_get_awb_stat_info(dn_dev, &a) != 0) return;
    for (i = 0; i < 10; i++) { R += a.total_R[i]; G += a.total_G[i]; B += a.total_B[i]; }
    if (!G) return;
    *rd = (int)((R > G ? R - G : G - R) * 1000 / G);
    *bd = (int)((B > G ? B - G : G - B) * 1000 / G);
}

static int env_def(const char *n, int d)
{
    const char *v = getenv(n);
    return (v && *v) ? atoi(v) : d;
}

static void wr(const char *path, const char *s)
{
    int fd = open(path, O_WRONLY);
    if (fd >= 0) { if (write(fd, s, strlen(s)) < 0) {} close(fd); }
}

static void gpio_prep(int g)
{
    char p[64], s[8];
    snprintf(p, sizeof p, "/sys/class/gpio/gpio%d/value", g);
    if (access(p, F_OK) != 0) {
        snprintf(s, sizeof s, "%d", g);
        wr("/sys/class/gpio/export", s);
    }
    snprintf(p, sizeof p, "/sys/class/gpio/gpio%d/direction", g);
    wr(p, "low");                  /* output, initially low */
}

static void gpio_set(int g, int v)
{
    char p[64];
    snprintf(p, sizeof p, "/sys/class/gpio/gpio%d/value", g);
    wr(p, v ? "1" : "0");
}

static long now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec;
}

static void apply(int night)
{
    int r = ak_vi_switch_mode(dn_dev, night ? 1 : 0);
    if (night) usleep(300000);
    gpio_set(night ? GPIO_IRCUT_A : GPIO_IRCUT_B, 1);
    usleep(300000);
    gpio_set(GPIO_IRCUT_A, 0);
    gpio_set(GPIO_IRCUT_B, 0);
    gpio_set(GPIO_IRLED, night);
    printf("gp5: daynight -> %s (isp ret %d)\n", night ? "NIGHT" : "DAY", r);
    fflush(stdout);
}

/* 0 auto, 1 day, 2 night, 3 off; -1 = no/unknown file */
static int parse_mode(const char *s)
{
    if (!s) return -1;
    if (!strncmp(s, "auto", 4))  return 0;
    if (!strncmp(s, "day", 3))   return 1;
    if (!strncmp(s, "night", 5)) return 2;
    if (!strncmp(s, "off", 3))   return 3;
    return -1;
}

static int read_override(void)
{
    char b[16] = {0};
    int fd = open("/tmp/gp5_daynight", O_RDONLY), n;
    if (fd < 0) return -1;
    n = read(fd, b, sizeof b - 1);
    close(fd);
    return n > 0 ? parse_mode(b) : -1;
}

static void *dn_thread(void *arg)
{
    int boot_mode = parse_mode(getenv("GP5_DAYNIGHT"));
    int d2n = env_def("GP5_D2N", 200000);
    int n2d = env_def("GP5_N2D", 100000);
    int n2d_col = env_def("GP5_N2D_COLOR", 150);
    long chist[MAX_SAMPLES], cavg = 0;
    int chn = 0, chi = 0;
    int nsamp = env_def("GP5_DN_SAMPLES", 10);          /* 10 x 0.5 s = 5 s */
    int lock_s = env_def("GP5_DN_LOCK_S", 120);
    int quick = 0;   /* consecutive quick day->night returns */
    unsigned long hist[MAX_SAMPLES];
    int hn = 0, hi = 0, night = -1, mode;
    long last_change = 0, last_to_day = -1000, lock_until = 0;
    (void)arg;

    if (boot_mode < 0) boot_mode = 0;
    if (nsamp < 1) nsamp = 1;
    if (nsamp > MAX_SAMPLES) nsamp = MAX_SAMPLES;
    gpio_prep(GPIO_IRCUT_A);
    gpio_prep(GPIO_IRCUT_B);
    gpio_prep(GPIO_IRLED);
    printf("gp5: daynight thread: boot mode %d d2n %d n2d %d colour %d samples %d\n",
           boot_mode, d2n, n2d, n2d_col, nsamp);

    for (;;) {
        unsigned int ev = 0;
        unsigned long avg = 0;
        int i, want, o = read_override();
        long t = now_s();
        mode = o >= 0 ? o : boot_mode;

        int rd, bd;
        colour_diff(&rd, &bd);
        if (ak_vpss_get_ev(dn_dev, &ev) == 0) {
            hist[hi] = ev / 100;
            hi = (hi + 1) % nsamp;
            if (hn < nsamp) hn++;
        }
        for (i = 0; i < hn; i++) avg += hist[i];
        if (hn) avg /= hn;
        if (rd >= 0) {
            chist[chi] = rd + bd;
            chi = (chi + 1) % nsamp;
            if (chn < nsamp) chn++;
        }
        cavg = 0;
        for (i = 0; i < chn; i++) cavg += chist[i];
        if (chn) cavg /= chn;

        want = night;
        if (mode == 1) want = 0;
        else if (mode == 2) want = 1;
        else if (mode == 0 && hn == nsamp && t - last_change >= 5) {
            if (night != 1 && avg > (unsigned long)d2n) {
                want = 1;
                /* IR reflection loop guard: only after 3 quick night->day->night
                 * bounces in a row (one quick bounce is usually a person, e.g.
                 * a hand over the lens), lock night for GP5_DN_LOCK_S. */
                quick = (t - last_to_day < 5L * nsamp / 2 + 5) ? quick + 1 : 0;
                if (quick >= 3) {
                    lock_until = t + lock_s;
                    quick = 0;
                    printf("gp5: daynight loop detected, night locked %d s\n", lock_s);
                }
            } else if (night != 0 && avg < (unsigned long)n2d && chn == nsamp &&
                       cavg > n2d_col && t >= lock_until) {
                want = 0;
            } else if (night < 0) {
                want = 0;                            /* start in day */
            }
        }

        if (mode != 3 && want >= 0 && want != night) {
            apply(want);
            if (night == 1 && want == 0) last_to_day = t;
            night = want;
            last_change = t;
            hn = hi = chn = chi = 0;   /* stats jump after a switch: restart averaging */
        }

        {
            char s[160];
            int fd = open("/tmp/gp5_daynight.state", O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd >= 0) {
                int n = snprintf(s, sizeof s, "mode=%s state=%s ev=%u avg=%lu rd=%d bd=%d cavg=%ld d2n=%d n2d=%d lock=%ld\n",
                                 mode == 0 ? "auto" : mode == 1 ? "day" : mode == 2 ? "night" : "off",
                                 night == 1 ? "night" : night == 0 ? "day" : "none",
                                 ev / 100, avg, rd, bd, cavg, d2n, n2d, lock_until > t ? lock_until - t : 0);
                if (write(fd, s, n) < 0) {}
                close(fd);
            }
        }
        usleep(500000);
    }
    return NULL;
}

void gp5_daynight_start(int dev_id)
{
    pthread_t th;
    if (parse_mode(getenv("GP5_DAYNIGHT")) == 3) {
        printf("gp5: daynight off\n");
        return;
    }
    dn_dev = dev_id;
    if (pthread_create(&th, NULL, dn_thread, NULL) == 0)
        pthread_detach(th);
}
