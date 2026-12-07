# Stock GP5 `ipc` – video / IR / PTZ / audio pipeline (reverse-engineered)

Target: `unit2/ex/app/bin/ipc` (sha256 `a513703d…e905`, ARM uClibc, stripped, static libplat_vi V3.4.26,
libplat_vpss V3.1.01, libmpi_venc V3.0.00, libplat_isp_sdk V9.1.00) and `unit2/ex/app/lib/libgv_ipc.so`
(cloud-side glue that drives the platform layer). Static analysis only (Ghidra 12.2 headless + objdump);
nothing here was observed on hardware unless it cites the stock boot log
(`unit2/stock-test/gp5b-stock-boot.log`).

Addressing: `ipc` addresses are its virtual addresses (first LOAD = file offset + 0x10000). `libgv_ipc.so`
addresses are Ghidra addresses (= file offset + 0x10000). ARMv5: no movw/movt; strings are loaded as PC-relative
literals (`ldr rX,[pc,#n]; add rX,pc,rX`), which is why raw-pointer string searches fail.

## 0. Platform API table

`ipc` exports one symbol, `gv_plat_api` (0x15838c), which returns a function table at 0x2a6418 that
libgv_ipc.so calls by offset. Relevant slots:

| off | idx | addr | role |
|---|---|---|---|
| 0x08 | 2 | 0x15aecc | `gv_plat_sys_init`: `ak_sdk_init({0})`, then sensor probe + insmod (0x15edc0) |
| 0x10 | 4 | 0x15afec | `gv_plat_video_init`: module opens (VPSS id 10, VI id 7), then `start_vi` (0x159f48) |
| 0x14 | 5 | 0x15b14c | video_uninit: disable chn 0, 1, 16; disable dev; `ak_vi_close` |
| 0x18 | 6 | 0x15b1f4 | `gv_plat_video_query_capability` |
| 0x1c | 7 | 0x15b4ac | `gv_plat_video_start(enc)`: venc open + bind + activate |
| 0x20 | 8 | 0x15a980 | snapshot: `ak_vi_get_frame_ex(16)` + `ak_venc_encode_frame` |
| 0x28 | 10 | 0x15b7b0 | video_stop (unbind / close) |
| 0x2c | 11 | 0x15b934 | request IDR |
| 0x30 | 12 | 0x15b9d4 | `video_ctrl(handle, cmd, arg)`: bitrate/fps, flip, AE/AWB stats, crop, etc. (see below) |
| 0x34 | 13 | 0x15c2a4 | set ISP day/night mode → `ak_vi_switch_mode` |
| 0x70 | 28 | 0x15d280 | IO init (GPIO table, /dev/gv-gpio) |
| 0x78 | 30 | 0x15d088 | IO get |
| 0x7c | 31 | 0x15d1ac | IO set |

## 1. Video

### 1.1 Sensor probe and driver load – **the key finding** (0x15edc0, 0x15eccc, 0x15ebd8)

`gv_plat_sys_init` walks a probe table at 0x2a6630 (13-int rows). For each row it reads two 16-bit-address
chip-ID registers over I²C and compares them with a hex string. The SC3336 row:

```
{"CC41", "SC3336", "sensor_sc3336.ko", "", 2, i2c=0x30, reg_hi=0x3107, reg_lo=0x3108, reg16=1}
```

If the ID matches, it runs `insmod /app/ak/modules/<ko> check_id=1 SENSOR_I2C_ADDR=0x%02X [extra]`. For
`"CC41"` only, `extra` is built as `sprintf("SENSOR_ID=0x%02X", 0x2b3a)`:

```
insmod /app/ak/modules/sensor_sc3336.ko check_id=1 SENSOR_I2C_ADDR=0x30 SENSOR_ID=0x2B3A
```

(`sensor_drin.sh` is commented out in `load_ak_driver.sh`, so this is the only sensor load.)

What `SENSOR_ID` does inside unit 2's stock `sensor_sc3336.ko` (v1.0.7; `.data+8`, default 0x3336, MAX_FPS
default 30):
- `ak_sensor_probe` (0x11fc) sets the reported resolution: 0x2B3A → **1920×1080**, 0x1B5A → 1280×720,
  otherwise 2304×1296.
- `ak_sensor_init_func` (0xb78) selects a different register table: 0x2B3A → 159 regs at `.data+0x9a8`,
  default → 143 regs at `.data+0x4f0`. The only differences are the 16 window registers:

  | reg | default table | SENSOR_ID=0x2B3A |
  |---|---|---|
  | 0x3200–0x3207 (array window) | not written (power-on 0..0x907 × 0..0x517) | cols 0x000–0x907, rows **0x06c–0x4ab** |
  | 0x3208/0x320a (output size) | not written (2304×1296) | **0x780 × 0x438 = 1920×1080** |
  | 0x3210/0x3211, 0x3212/0x3213 (offsets) | not written | H offset **0x00c4 (196)**, V offset 4 |

  VTS is 0x550 in both tables, and every other register is identical.
- `sensor_id_func` / `read_id_func` return `SENSOR_ID`, so the ISP/VI layer then sees sensor id **0x2B3A**.

Because of that, `start_vi` (below) selects the **`isp_sc2b3ak_mipi_2lane_av130.conf`** tuning instead of
`isp_sc3336…`. Its header comment reads `2025/10/27 sc3336crop sc2b3ak`; it is the same size as the sc3336
conf but 9268 bytes differ. `gv_plat_video_query_capability` (0x15b1f4) prints
`apeman model is GP5_A10S14A5` **only** when the selected table entry is `sc2b3ak` or `sc3b2aq`. The stock
boot log prints that line, which confirms that unit 2's stock firmware runs the SC2B3AK (cropped SC3336) path.

The window crops (2304−1920)/2 = 192 px from each side and (1296−1080)/2 = 108 rows from the top and the bottom.
**That matches where our artifacts are:** about 150–190 px of stripes at the start of each line and about 100
corrupted rows at the bottom.

### 1.2 `start_vi` (0x159f48) – exact sequence

1. `ak_vi_open(0)` (0x1c2c98).
2. `gv_json_rdconf("/tmp/gv_tag", …)` reads a tag (default −1). If the table entry's tag differs, it calls
   `reboot` (sc2b3ak tag = −1, so no reboot).
3. `ak_vi_get_sensor_id(0, &id)` (0x1c7850), followed by a debug register read that prints
   `reg_addr 0 value 0` (seen in the boot log).
4. Looks up `id` in the per-sensor table at 0x24d8f0 (12 × 0x50 bytes). The sc2b3ak (0x2b3a) entry and the
   sc3336 (0x3336) entry are identical apart from the name: main 2304×1296, sub 640×360, third 640×360,
   `mode_flag=1`.
5. Conf by id: 0x2b3a → `/app/ak/sensor/isp_sc2b3ak_mipi_2lane_av130.conf`, 0x3336 → `isp_sc3336…`, and so on.
   Then `ak_vi_load_sensor_cfg(0, path)`. 0x1c38b8 is `mov r2,#0; b load_sensor_cfg_ex`, i.e. it loads with
   `VI_MODE_DAY_OUTDOOR`.
6. `ak_vi_get_sensor_resolution(0, &res)`, which returns 1920×1080 on the 0x2B3A path.
7. `VI_DEV_ATTR` (memset 0):
   `crop = {0, 0, res.w, res.h}`, `max_width/height = 2304/1296`, `sub_max = 640/360`.
   `interf_mode = 0`, `data_path = 0`, `data_type = 0`, **`frame_rate = 0`** (left 0, so the conf/sensor
   value is used). Then `ak_vi_set_dev_attr(0, &attr)` (0x21b878).
8. Three channels, each built as a 0xac-byte app wrapper (globals 0x34b6a4 + n·0xac): `+0x14` VI chn,
   `+0x18` venc handle, `+0x1c` `VI_CHN_ATTR_EX`, `+0x50` `venc_param`, `+0x90` `venc_rc_param`.
   `ak_vi_set_chn_attr_ex` is called for wrappers 0, 1 and 3; wrapper 2 is a second encoder on VI chn 1.

   | VI chn | res | fps | frame_depth | data_type | **mode** | crop | max_res |
   |---|---|---|---|---|---|---|---|
   | 0 | 2304×1296 | 20 | 2 | 0 (NV12) | **1 = SLICE_MODE** (entry flag) | 0 | 0×0 |
   | 1 | 640×360 | 20 | 2 | 0 | 0 FRAME | 0 | 640×360 |
   | 16 | 640×360 | 20 | 2 | 0 | 0 FRAME | 0 | 640×360 |

   Chn 0 requests 2304×1296 although the sensor window is 1920×1080. This is inferred, not observed: the ISP
   main path scales it up.
9. `ak_vi_enable_dev(0)`, then `ak_vi_enable_chn(0)`, `(1)`, `(16)`.

Calls that stock does **not** make anywhere: `ak_vi_set_dev_3DNR_memsize`/`_YUVsize` (the memsize API exists in
V3.4.26 at 0x1c60d8 but has no callers; the default comes from the lib or env `vi%d_3DNR_memsize`),
`ak_vpss_set_3d_nr_attr`, `ak_vpss_set_auto_day_night_param` / `get_auto_day_night_level` (present, no
callers), and any AE/AWB/ISP tuning at init. The only ISP call at start-up is contrast:
`ak_vpss_get/set_contrast_attr` with value 0 (`__gv_set_isp_contrast`, 0x159b98; boot log shows `contrast:0`).

### 1.3 Encoders – `gv_plat_video_start(enc)` (0x15b4ac)

`ak_venc_open_ex(&w->venc_param, &w->rc_param, &w->handle)`, then `ak_app_video_bind_chn(&src, &dst, &bind)`
(0x1924a4), the request-IDR call (0x1998ec), and `ak_app_video_set_dst_chn_active(&dst, 1)` (0x191fa4).
`src = {MODULE_ID_VI(7), vi_chn}`, `dst = {MODULE_ID_VENC(13), handle}`.

`venc_param` values (offsets per SDK `struct venc_param`; `rc_param` is all zero except `enable_MMA = 1`):

| enc | VI chn | size | fps | gop | target/max kbps | profile / type | br_mode | init/min/max QP | chroma | level | smart | bind fps / depth / mode |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 0 (hd) | 0 | 2304×1296 | 20 | 60 | 1228 / 1228 | MAIN / H.264 | **4 = AVBR** | 50 / 27 / 43 | 4:2:0 | 30 | off (goplen 100, q 50) | 20 / 200 / **KERNEL_ENCODE_MODE** |
| 1 (sd) | 1 | 640×360 | 20 | 60 | 1024 / 1024 | MAIN / H.264 | AVBR | 50 / 27 / 43 | 4:2:0 | 30 | off | 20 / 200 / USER |
| 2 | 1 | 640×360 | 20 | 60 | 1024 / 1024 | JPEG / MJPEG | AVBR | 50 / 35 / 48 | 4:2:0 | 30 | off | **15** / 200 / USER |
| (3) | 16 | 640×360 | – | – | – | JPEG / MJPEG (minqp 20) | – | – | – | – | – | not bound: snapshot via `ak_vi_get_frame_ex(16)` |

Boot log: opened 0, 1, 2; the external DMA pools were 1119744 bytes (= 2304·1296·3/8, main) and 262144 bytes
each for the other two. Bind order was 2, 1, 0. `app_video_vi_stream_do_venc` logs only Chn[1] (int 50 ms) and
Chn[2] (int 66 ms), which fits enc 0 running in kernel/slice mode. Main is H.264 (no HEVC). At runtime
`video_ctrl` cmd 0 can change kbps and fps through `ak_venc_get/set_attr` (0x19ba4c/0x19b8f8) and
`ak_vi_change_chn_fps`.

### 1.4 `video_ctrl` (0x15b9d4) commands worth knowing

- cmd 1 – flip/mirror → `ak_vpss_switch_flip_mirror(0, flip, mirror)`:
  0 → (0,0), 1 → (0,1) mirror, 2 → (1,0) flip, 3 → (1,1).
  Stock boot uses `imageFlipSw = 0`, which the boot log shows as `Image flip off`.
- cmd 2 – light-detection stats for the soft light sensor (0x159924): `ev = ak_vpss_get_ev()/100`,
  AE info, and AWB-stat sums giving `|ΣG−ΣR|` and `|ΣG−ΣB|`.
- cmd 3 – per-sensor default day/night thresholds `{d2n_exp, n2d_exp, u32 @8, u32 @0xc}`:
  - default {30000, 3000, 150, 1}
  - 0x2b3a / 0x3b2a / 0x3332 / 0x1b3a / 0x1b5a / 0x2a4f → **{200000, 50000, 150, 1}**
  - 0x841 → {100000, 12000, 1, 0x12c}; 0x848 → {200000, 10000, 140, …}; 0x852 → {40000, 10000, …}
- cmd 5 – `ak_vi_switch_mode(0, …)`; cmd 8/10 – sharpness/brightness via `ak_vpss_effect_set`; cmd 0x11 – crop
  via `ak_venc_set_crop` on encoders 0 and 1.

## 2. IR night mode

### 2.1 IO table (0x15d280, product_type 1, `/conf/gv_device.dtb` absent)

Rows are 6 ints `{gpio/chn, dir, val, ?, active_level, type}`, indexed by GV_IO_NAME:

| idx | name | value |
|---|---|---|
| 0 | speaker enable | gpio 67, out, active 0 |
| 1 | reset key | gpio 70, in |
| 3 | IR LED | **gpio 56, out, active 1** |
| 4 | light sensor | ADC chn 0, active 1 |
| 5 | IRCUT_A | **gpio 17, out, active 0** |
| 6 | IRCUT_B | **gpio 18, out, active 0** |
| 7 | status LED A | gpio 68, active 1 |
| 8 | flood light | PWM chn 3, active 1 |
| 10 | status LED B | gpio 69, active 1 |

`_flip_io_active_level` takes `{io, flag}` pairs built in libgv_ipc (0x2c768): io0←spk_flip, 2←white_light_flip,
3←irled_flip, 4←light_sensor_flip, **5←ircut_flip, 6←ircut_flip**, 8←flood_light_flip, 7/10←indicator flips,
0x1e←fill_light_flip. With `ircut_flip=1`, both IR-cut pins become **active-high**.

Every GPIO output is then requested (`ioctl 0x4004476e`) at its *inactive* level (`val = active_level==0`),
so 17/18 start low and 56 starts low.

IO set (0x15d1ac) writes `on ? active_level : !active_level` with `ioctl 0x40044770`.
IO get (0x15d088) uses `0x40044771`. For ADC rows it reads `/sys/bus/iio/devices/iio:device0/in_voltage0_raw`:
> 1200 → 1, < 900 → 0.

### 2.2 IR-cut pulse (libgv_ipc 0x1960c), with ircut_flip=1

```
ircut(day_filter):           // day_filter = (isp_mode != 1)
  io_set(5, !day_filter); io_set(6, day_filter); msleep(300); io_set(5,0); io_set(6,0);
```

| state | GPIO17 | GPIO18 | then |
|---|---|---|---|
| Day (filter in) | 0 | 1 | 300 ms, both 0 |
| Night (filter out) | 1 | 0 | 300 ms, both 0 |

IR LED (0x19790): `io_set(3, on)`, i.e. GPIO56 = 1 when on.
ISP (0x196e8): plat slot 13 → `ak_vi_switch_mode(0, mode)` with 0 = day, 1 = NIGHTTIME (IR/B&W), 2 =
USR_DEFINE_1 (full-colour night), then `msleep(300)` when mode==1. It also stores a contrast/fps-like value
(20 / 12 / 8) and re-applies contrast.

`_update_io_status` (0x19c34) applies the changes in this order: ISP mode, IR-cut, IR LED, white/flood light.
`factory.light_ctrl_mode` (+0xe) 3 forces day and 4 forces IR night; the auto path follows the light-detector
result.

### 2.3 Day/night decision (software light sensor; `disable_light_sensor=1`)

Init at libgv 0xa6f0 → 0x363d4. Thresholds come from plat cmd 3, overridden by factory.json keys when ≥ 0:
`day_to_night_exp_val`, `night_to_day_exp_val`, `night_to_day_g_r_diff`, `night_to_day_g_b_diff`.
For the 0x2b3a sensor id this gives **d2n = 200000, n2d = 50000, colour threshold 150·1**.

`sensor_light_det` (0x364ac) takes samples via cmd 2 and averages N = 2·`sensor_det_measure_time_s` of them.
A sampling period of about 500 ms is inferred, not confirmed.
- **Day → Night**: `avg_ev > d2n`. If this happens within 5·measure_time s of the last night → day switch
  (reflection loop), it locks night for `disable_sensor_det_protect_lock_s` s and raises the n2d threshold.
- **Night → Day**: `avg_ev < n2d` (adaptive) **and** `avg(rdiff·bdiff) ≤ g_r_diff·g_b_diff`.
- Stable 5 s delay after each change.

The callback sets the night flag, and `_update_io_status` then applies it.
The SDK `ak_vpss_*auto_day_night*` API is **not** used.

## 3. PTZ (libgv_ipc `gv_ptz_*`, /dev/gv-motor)

`gv_ptz_init` (0x35540) runs:

```
insmod /app/drivers/gv_step_motor.ko g_motor_gpioV_seq=<f+0xcc> g_motor_gpioH_seq=<f+0xc0>
```

It waits up to 3 s for `/dev/gv-motor`, then sends `ioctl 0x40044d6e` (INIT, 48 bytes):
- w0/w1: max steps = `ptz_circle_step·gear_ratio_h/v · h/v_max_angle / 360`
- w2: `ptz_self_check`
- w3: gpio model (plat slot 37)
- w4/w5: speed = `(ctrl_speed − 1)·40 + 90` steps/s
- w6/w7: init position = `steps·init_angle/360`
- w8–w11: limit min/max in steps

Then `ioctl 0x40044d73` (no arg) starts homing/self-check. If self_check==2 it first restores saved positions
with `0x40044d78`. The fd stays open for the life of the process.

| call | ioctl | arg |
|---|---|---|
| speed | 0x40044d72 | {motor, (speed−1)·40+90}, speed 1..10 → 90..450 steps/s; sent only when it changes |
| turn(dir 0..3, angle) | 0x40044d70 | {motor=dir>>1, direction=((dir&1)^cfg_flip)==h/v_flip, steps=total·angle/360, 0} |
| stop(motor) | 0x40044d70 | {motor, 0, 0, 0} |
| turn_abs | 0x40044d75 | {motor, 0, abs_steps, 0} |
| get_abs | 0x40044d74 | {motor} → [2] = step |
| is_stop | 0x40044d76 | {motor, busy} |
| turn_auto | 0x40044d77 | {motor, 4} |
| recheck | 0x40044d6f, then INIT again | – |

Continuous moves in the UI are `turn(dir, large angle)` followed by `stop` on release.

## 4. Audio (brief, from boot log + ipc)

- AI and AO at 8 kHz, mono, 16-bit. Device volume 4; mapped gains 4.17 (AO) / 14.0 (AI).
- AI VQE:
  - NR on (−40 dB)
  - EQ HPF 300 Hz
  - AGC on (level 11468, max gain 5)
  - ASLC 14 dB
  - howling suppression on (alg 2)
  - AEC disabled at start
- AO VQE: ASLC (limit 30 %, 10–14 dB), HS on, NR disabled after open. Period 1024 B × 16.
- ipc delivers raw PCM; the codec is chosen in the cloud layer and was not traced.

## 5. Differences vs our gp5_ipcd (`ak_rtsp_stream.c`, `gp5_tweaks.c`, `start.sh`)

| item | stock | ours | relevance |
|---|---|---|---|
| sensor driver args | stock v1.0.7 `.ko` **+ `SENSOR_ID=0x2B3A`** → sensor window **1920×1080 centred** (H off 196, rows 108..1195) | rebuilt SDK sc3336 or stock `.ko` with **no SENSOR_ID** → full 2304×1296 | **high** – our stripe/comb zones are exactly the 192 px / 108-row margins stock never reads out |
| ISP conf | `isp_sc2b3ak_mipi_2lane_av130.conf` ("sc3336crop") | `isp_sc3336_mipi_2lane_av130.conf` | **high** – different tuning (BLC/LSC/AWB…) for this module; plausible cause of the magenta/warm cast |
| VI dev frame_rate | 0 | fps (20) | low |
| chn0 mode | **SLICE_MODE**, venc bound KERNEL_ENCODE_MODE | FRAME_MODE, USER_ENCODE_MODE | medium (memory/DMA path; affects 3D-DMA load) |
| channels | 0, 1, 16 (+MJPEG enc on chn1) | 0, 1 | low |
| sub chn max_res | 640×360 | 0 | low |
| 3DNR | no memsize/YUVsize calls, TNR untouched | YUVsize 2916 KB (`GP5_3DNR_KB`), optional TNR toggle | medium – stock never sized the 3DNR buffer; at 1920×1080 input the default fits |
| flip/mirror | (0,0) at boot | (1,1) | check after switching to the 0x2B3A window |
| main encoder | H.264 Main AVBR 1228 kbps, GOP 60, QP 27–43 | H.264 Main CBR (br_mode 0), 2048 kbps, GOP fps·5, QP 25–50 | cosmetic |
| day/night | soft light sensor + IR-cut pulse + `ak_vi_switch_mode` | none | feature gap |

Recommended A/B, using our SDK V1.03 libs with only these changes:
1. Load unit 2's **stock** `sensor_sc3336.ko` (v1.0.7) as
   `insmod … check_id=1 SENSOR_I2C_ADDR=0x30 SENSOR_ID=0x2B3A`.
2. Set `isp_conf` to `isp_sc2b3ak_mipi_2lane_av130.conf`.
3. Set main to 1920×1080 (or 2304×1296 as stock does).
4. Drop `GP5_3DNR_KB`.
5. Re-check rotation.

Optional: put chn0 in SLICE_MODE with KERNEL_ENCODE_MODE bind, as stock does.

The rebuilt SDK driver has no SENSOR_ID crop table. To use it, add the 0x3200–0x3213 window from §1.1 to it.

## Evidence / tools

- Decompiles: Ghidra 12.2 headless with a seed script, because the gv_plat functions are reached only through
  the API table and Ghidra does not auto-create them.
- Key functions in ipc: 0x159f48 start_vi, 0x15b4ac video_start, 0x15b9d4 video_ctrl, 0x15c2a4 day/night,
  0x15d280 IO init, 0x15edc0 sensor probe/insmod.
- Key functions in libgv_ipc.so: 0x19c34 `_update_io_status`, 0x1960c IR-cut, 0x364ac `sensor_light_det`,
  0x35540 `gv_ptz_init`.
- Sensor `.ko`: `ak_sensor_probe` 0x11fc, `ak_sensor_init_func` 0xb78, tables in `.data`.
- Not verified on hardware: the upscale of 1920×1080 → 2304×1296 on chn0, the exact `light_ctrl_mode` value on
  GP5, and the units of `ak_vpss_get_ev`.
