# aacfix: aap_service preload for wireless starts in stream mode aac (NA 74.00.324A only). README.md.
# Same ARM flags as waa/shim; exactly the hook exports (audio: aacfix.c, video measurement: vidmon.c, loop quit: loopquit.c);
# libc/libdl/libpthread only.
MAIN := $(shell git -C $(CURDIR) rev-parse --path-format=absolute --git-common-dir 2>/dev/null | xargs -r dirname)
CROSS_COMPILE ?= $(MAIN)/aa-dr/tools/m3-toolchain/bin/arm-cortexa9_neon-linux-gnueabi-
CC := $(CROSS_COMPILE)gcc
READELF := $(CROSS_COMPILE)readelf
ARM_FLAGS = -march=armv7-a -mtune=cortex-a9 -mfpu=neon -mfloat-abi=softfp -marm
CFLAGS = -std=gnu99 -Os -Wall -Wextra -Werror -fPIC -fvisibility=hidden -fno-omit-frame-pointer $(ARM_FLAGS)
OUT ?= $(CURDIR)/build
# the gates' fault builds only: the own decode path's element chain (aacfix.c WAA_OWN_CHAIN)
OWN_CHAIN ?=
ifneq ($(OWN_CHAIN),)
CFLAGS += -DWAA_OWN_CHAIN='"$(OWN_CHAIN)"'
endif
# ... and a cold decoder: its streaming thread stalls this many ms at its first buffer (aacfix.c WAA_COLD_MS)
ifneq ($(COLD_MS),)
CFLAGS += -DWAA_COLD_MS=$(COLD_MS)
endif
# ... a decoder that stalls after this many buffers of every pipeline; one whose first this many pipelines give nothing
ifneq ($(STALL_AFTER),)
CFLAGS += -DWAA_STALL_AFTER=$(STALL_AFTER)
endif
ifneq ($(FAIL_FIRST),)
CFLAGS += -DWAA_FAIL_FIRST=$(FAIL_FIRST)
endif
# ... and a rescue player that refuses every push from the n-th of a Start on
ifneq ($(REFUSE_AFTER),)
CFLAGS += -DWAA_REFUSE_AFTER=$(REFUSE_AFTER)
endif
# ... and no playout cushion: the feeder never starts, every Start pushes directly as before it (its fallback 2)
ifneq ($(NO_CUSHION),)
CFLAGS += -DWAA_NO_CUSHION
endif
# ... and a playout cushion back from WIDE after CLEAN_MS ms clean, shrinking a unit every SHRINK_MS ms (W46)
ifneq ($(CLEAN_MS),)
CFLAGS += -DCU_CLEAN_MS=$(CLEAN_MS) -DCU_SHRINK_MS=$(SHRINK_MS)
endif
# ... and a playout cushion that appends its ticks, hand-offs and puts to the file $WAA_CU_TRACE (gate --trace)
ifneq ($(CU_TRACE),)
CFLAGS += -DWAA_CU_TRACE
endif
EXPORTS = fopen g_main_loop_quit gst_bus_add_watch gst_element_factory_make gst_media_audio_player_deinit gst_media_audio_player_play \
	gst_media_audio_player_push_buffer gst_media_audio_player_stop gst_media_video_player_appsrc_push_buffer \
	gst_media_video_player_deinit gst_media_video_player_play snd_pcm_writei

all: $(OUT)/libwaa-aacfix.so

$(OUT)/libwaa-aacfix.so: aacfix.c chswap.c gaps.c gaps.h loopquit.c own_sched.c ping.c state.c vidmon.c vwin.c Makefile
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) -shared -Wl,-z,defs -Wl,-soname,libwaa-aacfix.so -o $@ aacfix.c chswap.c gaps.c loopquit.c own_sched.c ping.c state.c vidmon.c vwin.c -ldl -lpthread
	@! $(READELF) -d $@ | grep -q TEXTREL || { echo 'TEXTREL in $@'; rm -f $@; exit 1; }
	@needed=$$($(READELF) -d $@ | sed -n 's/.*Shared library: \[\(.*\)\]/\1/p' | sort | tr '\n' ' '); \
	  [ "$$needed" = "libc.so.6 libdl.so.2 libpthread.so.0 " ] || { echo "unexpected NEEDED: $$needed"; rm -f $@; exit 1; }
	@exp=$$($(READELF) --dyn-syms -W $@ | awk '$$4=="FUNC" && $$5=="GLOBAL" && $$7!="UND" && $$8!="_init" && $$8!="_fini" {print $$8}' | sort | tr '\n' ' '); \
	  [ "$$exp" = "$(EXPORTS) " ] || { echo "unexpected exports: $$exp"; rm -f $@; exit 1; }
	@vers=$$($(READELF) -V $@ | grep -o 'GLIBC_[0-9.]*' | sort -u | tr '\n' ' '); \
	  [ "$$vers" = "GLIBC_2.4 " ] || { echo "unexpected symbol versions: $$vers"; rm -f $@; exit 1; }
	@echo "built $@"

clean:
	rm -f $(OUT)/libwaa-aacfix.so

.PHONY: all clean
