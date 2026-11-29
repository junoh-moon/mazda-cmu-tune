# Included by waa/Makefile. The private header cache is only a development fallback.
DAEMON_SRC = $(wildcard daemon/*.c) shim/sha256.c $(CORE) wpp/wpp_pty.c
DAEMON_HEADERS = shim/sha256.h $(wildcard daemon/*.h) $(CORE_H) wpp/wpp_pty.h
DBUS_CACHE = $(dir $(shell git rev-parse --path-format=absolute --git-common-dir))/private/research/aa-dr-107/dbus/root
ifeq ($(shell pkg-config --exists dbus-1 && echo yes),yes)
DBUS_CFLAGS ?= $(shell pkg-config --cflags dbus-1)
DBUS_LIBS ?= $(shell pkg-config --libs dbus-1)
else
DBUS_CFLAGS ?= -I$(DBUS_CACHE)/usr/include/dbus-1.0 -I$(DBUS_CACHE)/usr/lib/x86_64-linux-gnu/dbus-1.0/include
DBUS_LIBS ?= -l:libdbus-1.so.3
endif
DAEMON_FLAGS = -Os -std=c99 -Wall -Wextra -Werror -Iwpp
ifeq ($(ARM_WITH_PSI),1)
DAEMON_FLAGS += -DARM_WITH_PSI
endif
$(BUILD)/waa-daemon-psi $(ARM_BUILD)/waa-daemon-psi: DAEMON_FLAGS += -DARM_WITH_PSI
$(BUILD)/waa-daemon $(BUILD)/waa-daemon-psi: $(DAEMON_SRC) $(DAEMON_HEADERS)
	@mkdir -p $(@D)
	$(CC) $(DAEMON_FLAGS) $(DBUS_CFLAGS) $(DAEMON_SRC) $(DBUS_LIBS) -lrt -o $@
$(BUILD)/fake_bca: ../aa-dr/tests/collector/fake_bca.c
	@mkdir -p $(@D)
	$(CC) -O2 -std=c99 $(DBUS_CFLAGS) $< $(DBUS_LIBS) -o $@
$(ARM_BUILD)/waa-daemon $(ARM_BUILD)/waa-daemon-psi: $(DAEMON_SRC) $(DAEMON_HEADERS)
	@mkdir -p $(@D)
	$(ARM_CC) $(DAEMON_FLAGS) $(ARM_FLAGS) -I$(ARM_SYSROOT)/usr/include/dbus-1.0 -I$(ARM_SYSROOT)/usr/lib/dbus-1.0/include $(DAEMON_SRC) -ldbus-1 -lrt -o $@

# The stream fixture cross-built for QEMU: the daemon's self-test re-run with the REAL payload script
# under the stock BusyBox ash (tests/daemon/selftest_live.py).
$(ARM_BUILD)/stream_fixture: tests/daemon/stream_fixture.c daemon/stream.c daemon/storage.c daemon/snapshot.c daemon/resources.c daemon/fwread.c daemon/chsw.c daemon/video.c shim/sha256.c wpp/wpp_pty.c $(CORE) $(DAEMON_HEADERS)
	@mkdir -p $(@D)
	$(ARM_CC) $(DAEMON_FLAGS) $(ARM_FLAGS) -Idaemon -I$(ARM_SYSROOT)/usr/include/dbus-1.0 -I$(ARM_SYSROOT)/usr/lib/dbus-1.0/include $(filter %.c,$^) -ldbus-1 -lrt -o $@

.PHONY: daemon daemon-psi test-daemon test-daemon-arm test-psi-option
daemon: $(BUILD)/waa-daemon
daemon-psi: $(BUILD)/waa-daemon-psi
test: test-daemon test-psi-option
# One option for a study package: ARM_WITH_PSI=1 in the environment gives the packaged daemon the psi
# list (the packager builds the ordinary target names) and the package the psi recipe (patches/wl128x_fw.py).
test-psi-option:
	@ARM_WITH_PSI=1 $(MAKE) -s -n -B $(BUILD)/waa-daemon ARM_BUILD=$(BUILD)/arm-n $(BUILD)/arm-n/waa-daemon | grep -c -- -DARM_WITH_PSI | grep -qx 2 || { echo 'FAIL ARM_WITH_PSI=1 builds the packaged daemon names with the psi list'; exit 1; }
	@! env -u ARM_WITH_PSI $(MAKE) -s -n -B $(BUILD)/waa-daemon ARM_BUILD=$(BUILD)/arm-n $(BUILD)/arm-n/waa-daemon | grep -q -- -DARM_WITH_PSI || { echo 'FAIL the default daemon carries the psi list'; exit 1; }
	@echo 'ok ARM_WITH_PSI=1 selects the psi list for the packaged daemon; the default build does not'
test-daemon: daemon daemon-psi $(BUILD)/fake_bca $(BUILD)/test_guard $(BUILD)/radio-fixture.so
	$(PYTHON) tests/daemon/test_daemon.py $(abspath $(BUILD))/waa-daemon
	WAA_TESTS="Trial.test_radio_first_challenger_survives_native_guard_status Trial.test_radio_psi_session_follows_the_built_list" $(PYTHON) tests/daemon/test_daemon.py $(abspath $(BUILD))/waa-daemon-psi
	$(PYTHON) tests/daemon/test_evidence.py $(abspath $(BUILD))/waa-daemon
	$(PYTHON) tests/daemon/test_tune.py $(abspath $(BUILD))/waa-daemon
test-daemon-arm:
	sh tests/daemon/run_arm.sh

$(BUILD)/test_guard: daemon/guard.c tests/daemon/guard_fixture.c tests/daemon/kernel_fixture.c $(DAEMON_HEADERS) wpp/wpp_pty.c $(CORE)
	@mkdir -p $(@D)
	$(CC) $(DAEMON_FLAGS) $(DBUS_CFLAGS) daemon/guard.c wpp/wpp_pty.c $(CORE) tests/daemon/guard_fixture.c tests/daemon/kernel_fixture.c \
	    -Wl,--wrap=socket,--wrap=getsockopt,--wrap=ioctl,--wrap=fopen $(DBUS_LIBS) -o $@
.PHONY: test-ap-guard
test-ap-guard: $(BUILD)/test_guard
	$(PYTHON) tests/daemon/test_guard.py $(abspath $(BUILD))/test_guard
test: test-ap-guard

# The channel-switch sender against constructed netlink buffers (no kernel).
$(BUILD)/test_chsw: daemon/chsw.c daemon/chsw.h tests/daemon/chsw_test.c
	@mkdir -p $(@D)
	$(CC) $(DAEMON_FLAGS) daemon/chsw.c tests/daemon/chsw_test.c -lrt -o $@
.PHONY: test-chsw
test-chsw: $(BUILD)/test_chsw
	./$(BUILD)/test_chsw
test: test-chsw

# The reader of the diagnostic wl12xx.ko (fwread.c) against a fake nl80211 peer and debugfs (no kernel).
$(BUILD)/test_fwread: daemon/fwread.c daemon/chsw.c daemon/fwread.h daemon/chsw.h tests/daemon/fwread_test.c
	@mkdir -p $(@D)
	$(CC) $(DAEMON_FLAGS) $(DBUS_CFLAGS) -Idaemon $(filter %.c,$^) -ldl -lrt -o $@
$(ARM_BUILD)/test_fwread: daemon/fwread.c daemon/chsw.c daemon/fwread.h daemon/chsw.h tests/daemon/fwread_test.c
	@mkdir -p $(@D)
	$(ARM_CC) $(DAEMON_FLAGS) $(ARM_FLAGS) -Idaemon -I$(ARM_SYSROOT)/usr/include/dbus-1.0 -I$(ARM_SYSROOT)/usr/lib/dbus-1.0/include $(filter %.c,$^) -ldl -lrt -o $@
.PHONY: test-fwread
test-fwread: $(BUILD)/test_fwread
	./$(BUILD)/test_fwread
test: test-fwread

# The reader of the hands-free voice link (calllink.c) against a constructed /proc tree (no Bluetooth stack);
# the same reader beside the stock ARM stack, cross-built for QEMU (tests/daemon/run_arm.sh).
$(BUILD)/test_calllink: daemon/calllink.c shim/sha256.c tests/daemon/calllink_test.c $(DAEMON_HEADERS)
	@mkdir -p $(@D)
	$(CC) $(DAEMON_FLAGS) $(DBUS_CFLAGS) -Idaemon $(filter %.c,$^) -Wl,--wrap=waa_sha256_file,--wrap=pread64 -o $@
$(ARM_BUILD)/calllink_stack: daemon/calllink.c shim/sha256.c tests/daemon/calllink_stack.c $(DAEMON_HEADERS)
	@mkdir -p $(@D)
	$(ARM_CC) $(DAEMON_FLAGS) $(ARM_FLAGS) -Idaemon -I$(ARM_SYSROOT)/usr/include/dbus-1.0 -I$(ARM_SYSROOT)/usr/lib/dbus-1.0/include $(filter %.c,$^) -rdynamic -ldl -o $@
.PHONY: test-calllink
test-calllink: $(BUILD)/test_calllink
	./$(BUILD)/test_calllink
test: test-calllink

$(BUILD)/radio-fixture.so: tests/daemon/kernel_fixture.c
	@mkdir -p $(@D)
	$(CC) $(DAEMON_FLAGS) $(DBUS_CFLAGS) -fPIC -shared -DTEST_PRELOAD $< -ldl -o $@

$(ARM_BUILD)/radio-fixture.so: tests/daemon/kernel_fixture.c
	@mkdir -p $(@D)
	$(ARM_CC) $(DAEMON_FLAGS) $(ARM_FLAGS) -I$(ARM_SYSROOT)/usr/include/dbus-1.0 -I$(ARM_SYSROOT)/usr/lib/dbus-1.0/include -fPIC -shared -DTEST_PRELOAD $< -ldl -o $@

$(BUILD)/test_storage: tests/daemon/storage_fixture.c shim/sha256.c daemon/storage.c daemon/snapshot.c daemon/resources.c daemon/fwread.c daemon/chsw.c daemon/video.c $(DAEMON_HEADERS)
	@mkdir -p $(@D)
	$(CC) $(DAEMON_FLAGS) $(DBUS_CFLAGS) $(filter %.c,$^) -Wl,--wrap=write,--wrap=fsync,--wrap=rename,--wrap=statvfs,--wrap=sendto,--wrap=recv,--wrap=fwr_read_file,--wrap=fwr_read_state,--wrap=poll,--wrap=socket,--wrap=bind,--wrap=recvfrom -o $@
.PHONY: test-storage
test-storage: $(BUILD)/test_storage $(BUILD)/test_fwread $(BUILD)/test_calllink $(BUILD)/gap_test $(BUILD)/stream_fixture \
              $(BUILD)/waa-daemon $(BUILD)/fake_bca $(BUILD)/radio-fixture.so
	$(PYTHON) tests/daemon/test_storage.py $(abspath $(BUILD))/test_storage
test: test-storage

$(BUILD)/stream_fixture: tests/daemon/stream_fixture.c daemon/stream.c daemon/storage.c daemon/snapshot.c daemon/resources.c daemon/fwread.c daemon/chsw.c daemon/video.c shim/sha256.c wpp/wpp_pty.c $(CORE) $(DAEMON_HEADERS)
	@mkdir -p $(@D)
	# --wrap=opendir: the fixture counts the daemon's /proc walks (the D7 poll cost) without patching stream.c;
	# --wrap=fsync: it counts the syncs of daemon.log (C10)
	$(CC) $(DAEMON_FLAGS) -Idaemon $(DBUS_CFLAGS) $(filter %.c,$^) -Wl,--wrap=opendir,--wrap=fsync $(DBUS_LIBS) -lrt -o $@
.PHONY: test-stream
test-stream: $(BUILD)/stream_fixture
	$(PYTHON) tests/daemon/test_stream.py $(abspath $(BUILD))/stream_fixture
test: test-stream

# The arrival-gap ring and its records (aacfix/gaps.c) on the host: the detection table, then gaps.c -> the
# daemon's agap rows -> the reader (tests/daemon/agap.py)
$(BUILD)/gap_test: aacfix/gaps.c aacfix/gaps.h aacfix/playmeter.h tests/aacfix/gap_test.c
	@mkdir -p $(@D)
	$(CC) -O2 -std=c99 -Wall -Wextra -Wconversion -Werror aacfix/gaps.c tests/aacfix/gap_test.c -o $@
.PHONY: test-agap
test-agap: $(BUILD)/gap_test $(BUILD)/stream_fixture
	$(PYTHON) tests/daemon/test_agap.py $(abspath $(BUILD))/gap_test $(abspath $(BUILD))/stream_fixture
test: test-agap

$(BUILD)/video_fixture: tests/daemon/video_fixture.c daemon/video.c daemon/storage.c daemon/snapshot.c daemon/resources.c daemon/fwread.c daemon/chsw.c shim/sha256.c $(DAEMON_HEADERS)
	@mkdir -p $(@D)
	$(CC) $(DAEMON_FLAGS) -Idaemon $(DBUS_CFLAGS) $(filter %.c,$^) -o $@
.PHONY: test-video
test-video: $(BUILD)/video_fixture
	$(PYTHON) tests/daemon/test_video.py $(abspath $(BUILD))/video_fixture
test: test-video
$(BUILD)/vwin_fixture: tests/daemon/vwin_fixture.c daemon/vwin.c daemon/storage.c daemon/snapshot.c daemon/resources.c daemon/fwread.c daemon/chsw.c daemon/video.c shim/sha256.c wpp/wpp_pty.c $(CORE) $(DAEMON_HEADERS)
	@mkdir -p $(@D)
	$(CC) $(DAEMON_FLAGS) -Idaemon $(DBUS_CFLAGS) $(filter %.c,$^) $(DBUS_LIBS) -lrt -o $@
.PHONY: test-vwin
test-vwin: $(BUILD)/vwin_fixture
	$(PYTHON) tests/daemon/test_vwin.py $(abspath $(BUILD))/vwin_fixture
test: test-vwin

# The U-APSD arm (daemon/arm.c): the boot's choice, the guard and the decision across simulated boots, with power
# cuts at every write (--wrap=rename) and an hour between boots (--wrap=wpp_now_ms)
$(BUILD)/arm_fixture: tests/daemon/arm_fixture.c aacfix/gaps.c aacfix/gaps.h daemon/stream.c daemon/arm.c daemon/vwin.c daemon/storage.c daemon/snapshot.c daemon/resources.c daemon/fwread.c daemon/chsw.c daemon/video.c shim/sha256.c wpp/wpp_pty.c $(CORE) $(DAEMON_HEADERS)
	@mkdir -p $(@D)
	$(CC) $(DAEMON_FLAGS) -Idaemon $(DBUS_CFLAGS) $(filter %.c,$^) -Wl,--wrap=rename,--wrap=wpp_now_ms,--wrap=fsync,--wrap=fwr_firmware_unverified,--wrap=fwr_firmware_claim,--wrap=hfp_window $(DBUS_LIBS) -lrt -o $@
.PHONY: test-radio-arm
# The study fixture also exercises the two psi challengers.
$(BUILD)/arm_fixture_psi: tests/daemon/arm_fixture.c aacfix/gaps.c aacfix/gaps.h daemon/stream.c daemon/arm.c daemon/vwin.c daemon/storage.c daemon/snapshot.c daemon/resources.c daemon/fwread.c daemon/chsw.c daemon/video.c shim/sha256.c wpp/wpp_pty.c $(CORE) $(DAEMON_HEADERS)
	@mkdir -p $(@D)
	$(CC) $(DAEMON_FLAGS) -DARM_WITH_PSI -Idaemon $(DBUS_CFLAGS) $(filter %.c,$^) -Wl,--wrap=rename,--wrap=wpp_now_ms,--wrap=fsync,--wrap=fwr_firmware_unverified,--wrap=fwr_firmware_claim,--wrap=hfp_window $(DBUS_LIBS) -lrt -o $@
test-radio-arm: $(BUILD)/arm_fixture $(BUILD)/arm_fixture_psi
	$(PYTHON) tests/daemon/test_arm.py $(abspath $(BUILD))/arm_fixture
	$(PYTHON) tests/daemon/test_arm.py $(abspath $(BUILD))/arm_fixture_psi
test: test-radio-arm
