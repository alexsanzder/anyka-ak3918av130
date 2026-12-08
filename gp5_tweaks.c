/* gp5_tweaks.c - per-unit image settings for gp5_ipcd (our code, not SDK).
 *
 * Hooked from the (untracked, SDK-derived) ak_rtsp_stream.c start_vi():
 *   gp5_vi_pre_attr(dev_id);    right before ak_vi_set_dev_attr()
 *   gp5_vi_post_enable(dev_id); right after ak_vi_enable_dev() succeeds
 *
 * Settings come from environment variables that start.sh fills from /conf:
 *   GP5_3DNR_KB  3DNR Y-plane buffer size in KB, U/V get a quarter each (0/unset = SDK default; the SDK warns
 *                "3DNR yuv size out of range" when it is not set)
 *   GP5_FLIP     1 = vertical flip      (camera mounted upside down)
 *   GP5_MIRROR   1 = horizontal mirror  (flip+mirror = 180 degree rotation)
 */
#ifndef __CHIP_AK3918AV130_SERIES
#define __CHIP_AK3918AV130_SERIES
#endif
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>

#include "ak_common.h"
#include "ak_vpss.h"
/* prototypes from SDK ak_vi.h / ak_vpss.h (ak_vpss.h needs a long include chain) */
int ak_vi_set_dev_3DNR_YUVsize(int dev_id, const int y_size, const int u_size, const int v_size);

void gp5_daynight_start(int dev_id);

static int env_int(const char *name)
{
    const char *v = getenv(name);
    return v ? atoi(v) : 0;
}

int gp5_env_int(const char *name, int def)
{
    const char *v = getenv(name);
    int r = (v && *v) ? atoi(v) : def;
    if (v) printf("gp5: %s=%d\n", name, r);
    return r;
}

void gp5_vi_pre_attr(int dev_id)
{
    int kb = env_int("GP5_3DNR_KB");
    if (kb > 0) {
        /* Y plane size in KB; U and V are a quarter each (YUV420).
         * 2304x1296 needs Y >= 1458 KB, U/V >= 365 KB. */
        int uv = (kb + 3) / 4;
        int ret = ak_vi_set_dev_3DNR_YUVsize(dev_id, kb, uv, uv);
        printf("gp5: 3DNR yuv size %d/%d/%d KB -> ret %d\n", kb, uv, uv, ret);
    }
}

void gp5_vi_post_enable(int dev_id)
{
    int flip = env_int("GP5_FLIP") ? 1 : 0;
    int mirror = env_int("GP5_MIRROR") ? 1 : 0;
    /* GP5_TNR=0 disables the ISP temporal noise reduction (3DNR) */
    if (getenv("GP5_TNR")) {
        static struct vpss_isp_3d_nr_attr a;
        int i, en = atoi(getenv("GP5_TNR")) ? 1 : 0;
        int r1 = ak_vpss_get_3d_nr_attr(dev_id, &a), r2;
        printf("gp5: 3dnr mode=%d manual.tnr_enable=%d refFmt=%d\n", a._3d_nr_mode,
               a.manual_3d_nr.tnr_enable, a.manual_3d_nr.tnr_refFrame_format);
        a.manual_3d_nr.tnr_enable = en;
        for (i = 0; i < 16; i++) a.linkage_3d_nr[i].tnr_enable = en;
        r2 = ak_vpss_set_3d_nr_attr(dev_id, &a);
        printf("gp5: TNR=%d get %d set %d\n", en, r1, r2);
    }
    if (flip || mirror) {
        int ret = ak_vpss_switch_flip_mirror(dev_id, flip, mirror);
        printf("gp5: flip=%d mirror=%d -> ret %d\n", flip, mirror, ret);
    }    gp5_daynight_start(dev_id);
}

/* GP5_CROP="left,top,width,height" in sensor (pre-flip) coordinates, e.g. to
 * drop a damaged strip of sensor rows. rtsp.ini [video0] width/height must not
 * exceed the cropped size. */
void gp5_vi_crop(int *left, int *top, int *width, int *height)
{
    const char *v = getenv("GP5_CROP");
    int l, t, w, h;
    if (v && sscanf(v, "%d,%d,%d,%d", &l, &t, &w, &h) == 4) {
        *left = l; *top = t; *width = w; *height = h;
        printf("gp5: crop %d,%d %dx%d\n", l, t, w, h);
    }
}

/* microphone: GP5_AI_GAIN = analog ADC gain (SDK sample uses 5),
 * GP5_AI_VOL = digital volume in dB (-90..20). Unset = SDK defaults. */
int ak_ai_set_gain(int ai_handle_id, int gain);
int ak_ai_set_volume(int ai_handle_id, int db);
int ak_ai_set_frame_length(int ai_handle_id, int frame_length);
void gp5_ai_tune(int ai)
{
    const char *g = getenv("GP5_AI_GAIN"), *v = getenv("GP5_AI_VOL"), *f = getenv("GP5_AI_FRAME");
    /* frame length in bytes of 16-bit PCM (8 kHz mono: 512..4096). The RTSP
     * library sends one audio frame per poll (~20/s), so 32 ms frames (512 B)
     * cannot keep up and it falls behind and skips; 1024 B = 64 ms does. */
    if (f && *f) printf("gp5: ai frame %s B -> ret %d\n", f, ak_ai_set_frame_length(ai, atoi(f)));
    if (g && *g) printf("gp5: ai gain %s -> ret %d\n", g, ak_ai_set_gain(ai, atoi(g)));
    if (v && *v) printf("gp5: ai volume %s dB -> ret %d\n", v, ak_ai_set_volume(ai, atoi(v)));
}

/* Audio RTP timestamps: the AI capture timestamps (ms) jitter by up to ~150 ms
 * between 32 ms frames, which RTSP clients turn into a big jitter buffer
 * (~1 s audio delay in the browser). G.711 = 1 byte per sample at 8 kHz, so
 * derive the timestamp from the sample count instead, re-anchoring to the
 * capture clock only if they drift apart by more than 300 ms (real gap). */
unsigned long long gp5_audio_ts(unsigned long long ts, int len)
{
    static unsigned long long base_ts, samples;
    static int init;
    unsigned long long out;
    if (!init || (long long)(ts - (base_ts + samples / 8)) > 300 ||
                 (long long)((base_ts + samples / 8) - ts) > 300) {
        base_ts = ts;
        samples = 0;
        init = 1;
    }
    out = base_ts + samples / 8;
    samples += (unsigned long long)len;
    {   /* debug: bytes/s out of the encoder */
        static unsigned long long t0, bytes; static int frames, resyncs; static unsigned long long last_base;
        if (!t0) t0 = ts;
        if (base_ts != last_base) { resyncs++; last_base = base_ts; }
        bytes += len; frames++;
        if (getenv("GP5_AUDIO_DEBUG") && ts - t0 >= 5000) {
            struct timespec m; clock_gettime(CLOCK_MONOTONIC, &m);
            printf("gp5: audio %llu B in %llu ms (%d frames, len %d, resyncs %d) mono-ts %lld ms\n",
                   bytes, ts - t0, frames, len, resyncs,
                   (long long)(m.tv_sec * 1000LL + m.tv_nsec / 1000000) - (long long)ts);
            fflush(stdout);
            t0 = ts; bytes = 0; frames = 0; resyncs = 0;
        }
    }
    return out;
}

/* Audio chunking: the RTSP library polls audio ~13 times/s and only takes the
 * newest queued frame, so 32 ms encoder frames lose more than half the audio
 * and players buffer up (~1 s delay). Group GP5_AUDIO_CHUNK frames (default 4
 * = 128 ms) into one ring-buffer entry. Returns 1 when a chunk is ready. */
int gp5_audio_chunk(const unsigned char *d, int len, unsigned long long ts,
                    unsigned char **out, int *olen, unsigned long long *ots)
{
    static unsigned char buf[8192];
    static int n, have, want = -1;
    static unsigned long long first_ts;
    if (want < 0) {
        const char *v = getenv("GP5_AUDIO_CHUNK");
        want = (v && *v) ? atoi(v) : 1;
        if (want < 1) want = 1;
    }
    if (have + len > (int)sizeof(buf)) { n = 0; have = 0; }
    if (n == 0) first_ts = ts;
    memcpy(buf + have, d, len);
    have += len;
    if (++n < want) return 0;
    *out = buf; *olen = have; *ots = first_ts;
    n = 0; have = 0;
    return 1;
}

#include <sys/time.h>
void gp5_audio_dbg_get(int h, int len, unsigned long long ts)
{
    static long t0; static int calls, empty, got, bytes; static unsigned long long lts; static int tsjump;
    struct timeval tv; long now;
    if (!getenv("GP5_AUDIO_DEBUG")) return;
    gettimeofday(&tv, NULL); now = tv.tv_sec * 1000 + tv.tv_usec / 1000;
    if (!t0) t0 = now;
    calls++;
    if (len < 0) empty++; else { got++; bytes += len; if (lts && ts - lts > 200) tsjump++; lts = ts; }
    if (now - t0 >= 5000) {
        printf("gp5: rtsp audio h%d: %d calls, %d empty, %d frames, %d B, %d ts-gaps in %ld ms\n",
               h, calls, empty, got, bytes, tsjump, now - t0);
        fflush(stdout);
        t0 = now; calls = empty = got = bytes = tsjump = 0;
    }
}

void gp5_video_dbg(unsigned long long ts)
{
    static long long last;
    struct timespec m; long long now;
    if (!getenv("GP5_AUDIO_DEBUG")) return;
    clock_gettime(CLOCK_MONOTONIC, &m);
    now = m.tv_sec * 1000LL + m.tv_nsec / 1000000;
    if (now - last >= 5000) {
        printf("gp5: video mono-ts %lld ms\n", now - (long long)ts);
        fflush(stdout);
        last = now;
    }
}
