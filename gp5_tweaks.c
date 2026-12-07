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
