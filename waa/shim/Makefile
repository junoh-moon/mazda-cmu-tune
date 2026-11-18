# waa_shim: jciAAPA preload for native wireless AA (NA 74.00.324A only).
# Same ARM flags as aa-dr's product objects (aa-dr/Makefile ARM_FLAGS), C99/gnu99, PIC,
# hidden by default with the seven hook symbols exported.
MAIN := $(shell git -C $(CURDIR) rev-parse --path-format=absolute --git-common-dir 2>/dev/null | xargs -r dirname)
CROSS_COMPILE ?= $(MAIN)/aa-dr/tools/m3-toolchain/bin/arm-cortexa9_neon-linux-gnueabi-
CC := $(CROSS_COMPILE)gcc
READELF := $(CROSS_COMPILE)readelf
ARM_FLAGS = -march=armv7-a -mtune=cortex-a9 -mfpu=neon -mfloat-abi=softfp -marm
CFLAGS = -std=gnu99 -Os -Wall -Wextra -Werror -fPIC -fvisibility=hidden -fno-omit-frame-pointer $(ARM_FLAGS)
OUT ?= $(CURDIR)/build
# Test-only negative controls (waa/tests/blm/run.sh --mutations); never set for the product.
MUTATION ?= 0
ifneq ($(MUTATION),0)
CFLAGS += -DWAA_MUTATION=$(MUTATION)
endif
EXPORTS = CDRP_ConnectedDeviceSignal_enable CDRP_SetConfirmationDialogResult CDRP_SetDeviceSettings aap_device_connection_status \
          aap_start_session eDevMgrGetDeviceSettings eDevMgrRegisterProcess

all: $(OUT)/libwaa-jciaapa.so

$(OUT)/libwaa-jciaapa.so: waa_shim.c sha256.c sha256.h waa_abi.h Makefile
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) -shared -Wl,-z,defs -Wl,-soname,libwaa-jciaapa.so -o $@ waa_shim.c sha256.c -ldl -lpthread
	@! $(READELF) -d $@ | grep -q TEXTREL || { echo 'TEXTREL in $@'; rm -f $@; exit 1; }
	@needed=$$($(READELF) -d $@ | sed -n 's/.*Shared library: \[\(.*\)\]/\1/p' | sort | tr '\n' ' '); \
	  [ "$$needed" = "libc.so.6 libdl.so.2 libpthread.so.0 " ] || { echo "unexpected NEEDED: $$needed"; rm -f $@; exit 1; }
	@exp=$$($(READELF) --dyn-syms -W $@ | awk '$$4=="FUNC" && $$5=="GLOBAL" && $$7!="UND" && $$8!="_init" && $$8!="_fini" {print $$8}' | sort | tr '\n' ' '); \
	  [ "$$exp" = "$(EXPORTS) " ] || { echo "unexpected exports: $$exp"; rm -f $@; exit 1; }
	@vers=$$($(READELF) -V $@ | grep -o 'GLIBC_[0-9.]*' | sort -u | tr '\n' ' '); \
	  [ "$$vers" = "GLIBC_2.4 " ] || { echo "unexpected symbol versions: $$vers"; rm -f $@; exit 1; }
	@echo "built $@"

clean:
	rm -rf $(OUT)

.PHONY: all clean
