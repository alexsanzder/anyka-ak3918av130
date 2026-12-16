# gp5-firmware - custom local-RTSP firmware app for GNCC GP5 (AK3918AV130)
# Builds against the AnyCloud39AV130 SDK using the ipcd x-tools uClibc toolchain.

# SDK checkout: defaults to a sibling directory, override with SDK=/path/to/AnyCloud39AV130_SDK_V1.03.
# The cross compiler (arm-unknown-linux-uclibcgnueabi-gcc) must be on PATH, see README "Building".
SDK   ?= $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/../AnyCloud39AV130_SDK_V1.03)
CROSS ?= arm-unknown-linux-uclibcgnueabi-
CC      = $(CROSS)gcc
STRIP   = $(CROSS)strip

PROJ = gp5_ipcd

CFLAGS = -c -Werror -D_GNU_SOURCE -std=c99 -mlittle-endian \
         -fno-builtin -nostdlib -O2 -mlong-calls \
         -I. -I$(SDK)/platform/include

# lib set validated for AK3918AV130 RTSP sample (see skill gp5-custom-firmware)
LIBS = -Xlinker "-(" \
  -lplat_common -lplat_mem -lplat_thread -lpthread -lplat_log -lplat_osal \
  -lmpi_venc -lplat_dbg -lplat_audio_detect -lrtsp_server -lapp_its -lapp_video \
  -lplat_timer -lakaudiofilter -lakaudiocodec \
  -lplat_vi -lplat_isp_sdk -lplat_vpss -lmpi_aenc -lplat_ai -lplat_vqe \
  -lakmp3 -lakaac -lakamr \
  -Xlinker "-)"

LDFLAGS_EXTRA = -L$(SDK)/platform/lib

OBJS = aas_ini_parser.o ak_rtsp_server_sample.o ak_rtsp_stream.o gp5_tweaks.o gp5_daynight.o

all: $(PROJ) gp5_webui ptz_daemon

# on-camera tools: plain static builds (not the SDK-style CFLAGS above)
gp5_webui: gp5_webui.c
	$(CC) -static -O2 -Wall -o $@ $< -lm
	$(STRIP) $@

ptz_daemon: ptz_daemon.c
	$(CC) -static -O2 -Wall -o $@ $<
	$(STRIP) $@

$(PROJ): $(OBJS)
	$(CC) $(OBJS) $(LIBS) $(LDFLAGS_EXTRA) -o $@
	$(STRIP) $@

%.o: %.c
	$(CC) $(CFLAGS) $< -o $@

clean:
	rm -f $(OBJS) $(PROJ) gp5_webui ptz_daemon

.PHONY: all clean
