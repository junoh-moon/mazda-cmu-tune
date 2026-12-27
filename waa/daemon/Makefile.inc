# Included by waa/Makefile. The private header cache is only a development fallback.
DAEMON_SRC = $(wildcard daemon/*.c) shim/sha256.c $(CORE) wpp/wpp_pty.c
DAEMON_HEADERS = shim/receiver_pin.h shim/waa_abi.h shim/sha256.h $(wildcard daemon/*.h) $(CORE_H) wpp/wpp_pty.h
DBUS_CACHE = $(dir $(shell git rev-parse --path-format=absolute --git-common-dir))/private/research/aa-dr-107/dbus/root
ifeq ($(shell pkg-config --exists dbus-1 && echo yes),yes)
DBUS_CFLAGS ?= $(shell pkg-config --cflags dbus-1)
DBUS_LIBS ?= $(shell pkg-config --libs dbus-1)
else
DBUS_CFLAGS ?= -I$(DBUS_CACHE)/usr/include/dbus-1.0 -I$(DBUS_CACHE)/usr/lib/x86_64-linux-gnu/dbus-1.0/include
DBUS_LIBS ?= -l:libdbus-1.so.3
endif
DAEMON_FLAGS = -Os -std=c99 -Wall -Wextra -Werror -Iwpp
$(BUILD)/waa-daemon: $(DAEMON_SRC) $(DAEMON_HEADERS)
	@mkdir -p $(@D)
	$(CC) $(DAEMON_FLAGS) $(DBUS_CFLAGS) $(DAEMON_SRC) $(DBUS_LIBS) -pthread -lrt -o $@
$(BUILD)/fake_bca: ../aa-dr/tests/collector/fake_bca.c
	@mkdir -p $(@D)
	$(CC) -O2 -std=c99 $(DBUS_CFLAGS) $< $(DBUS_LIBS) -o $@
$(ARM_BUILD)/waa-daemon: $(DAEMON_SRC) $(DAEMON_HEADERS)
	@mkdir -p $(@D)
	$(ARM_CC) $(DAEMON_FLAGS) $(ARM_FLAGS) -I$(ARM_SYSROOT)/usr/include/dbus-1.0 -I$(ARM_SYSROOT)/usr/lib/dbus-1.0/include $(DAEMON_SRC) -ldbus-1 -pthread -lrt -o $@

# The stream fixture cross-built for QEMU: the daemon's self-test re-run with the REAL payload script
# under the stock BusyBox ash (tests/daemon/selftest_live.py).
STREAM_FIXTURE_WRAP = -Wl,--wrap=opendir,--wrap=fsync,--wrap=wpp_now_ms
$(ARM_BUILD)/stream_fixture: tests/daemon/stream_fixture.c daemon/stream.c daemon/storage.c daemon/snapshot.c daemon/resources.c daemon/swin.c daemon/fwread.c daemon/video.c daemon/btsniff.c tests/daemon/btsniff_stubs.c shim/sha256.c wpp/wpp_pty.c $(CORE) $(DAEMON_HEADERS)
	@mkdir -p $(@D)
	$(ARM_CC) $(DAEMON_FLAGS) $(ARM_FLAGS) -Idaemon -I$(ARM_SYSROOT)/usr/include/dbus-1.0 -I$(ARM_SYSROOT)/usr/lib/dbus-1.0/include $(filter %.c,$^) $(STREAM_FIXTURE_WRAP) -ldbus-1 -lrt -pthread -o $@

.PHONY: daemon test-daemon test-daemon-arm
daemon: $(BUILD)/waa-daemon
test: test-daemon
test-daemon: daemon $(BUILD)/fake_bca $(BUILD)/test_guard $(BUILD)/radio-fixture.so
	$(PYTHON) tests/daemon/test_daemon.py $(abspath $(BUILD))/waa-daemon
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

$(BUILD)/test_dhcp: daemon/dhcp.c daemon/dhcp.h tests/daemon/dhcp_fixture.c
	@mkdir -p $(@D)
	$(CC) $(DAEMON_FLAGS) tests/daemon/dhcp_fixture.c -Wl,--wrap=sendto -lrt -o $@
# The parser's length bound is a sanitizer contract: the fixture's malformed
# packets and the deterministic fuzz (dhcp_fuzz.c) run on exact-size heap
# copies, so a walk past the packet is an ASan/UBSan error. Without the
# runtime the plain fixture run keeps the fixed packets alone.
DHCP_SAN = -fsanitize=address,undefined -fno-sanitize-recover=all
.PHONY: test-dhcp
$(BUILD)/test_netdiag: daemon/netdiag.c daemon/netdiag.h tests/daemon/netdiag_test.c
	@mkdir -p $(@D)
	$(CC) $(DAEMON_FLAGS) tests/daemon/netdiag_test.c -Wl,--wrap=setsockopt,--wrap=bind,--wrap=poll,--wrap=clock_gettime -pthread -lrt -o $@
test-dhcp: $(BUILD)/test_dhcp $(BUILD)/test_netdiag
	./$(BUILD)/test_netdiag
	./$(BUILD)/test_dhcp
	@if echo 'int main(void){return 0;}' | $(CC) -x c -fsanitize=address,undefined - -o $(BUILD)/dhcp_san_probe 2>/dev/null; then \
	    rm -f $(BUILD)/dhcp_san_probe; \
	    $(CC) $(DAEMON_FLAGS) $(DHCP_SAN) tests/daemon/dhcp_fixture.c -Wl,--wrap=sendto -lrt -o $(BUILD)/test_dhcp_san && \
	    ./$(BUILD)/test_dhcp_san && \
	    $(CC) $(DAEMON_FLAGS) $(DHCP_SAN) tests/daemon/dhcp_fuzz.c -Wl,--wrap=sendto -Wl,--wrap=clock_gettime -lrt -o $(BUILD)/test_dhcp_fuzz_san && \
	    ./$(BUILD)/test_dhcp_fuzz_san; \
	else echo 'NOTE: -fsanitize=address,undefined not available, DHCP sanitizer runs skipped'; fi
test: test-dhcp

# The reader of the diagnostic wl12xx.ko (fwread.c) against a fake nl80211 peer and debugfs (no kernel).
$(BUILD)/test_fwread: daemon/fwread.c daemon/fwread.h tests/daemon/fwread_test.c
	@mkdir -p $(@D)
	$(CC) $(DAEMON_FLAGS) $(DBUS_CFLAGS) -Idaemon $(filter %.c,$^) -ldl -lrt -o $@
$(ARM_BUILD)/test_fwread: daemon/fwread.c daemon/fwread.h tests/daemon/fwread_test.c
	@mkdir -p $(@D)
	$(ARM_CC) $(DAEMON_FLAGS) $(ARM_FLAGS) -Idaemon -I$(ARM_SYSROOT)/usr/include/dbus-1.0 -I$(ARM_SYSROOT)/usr/lib/dbus-1.0/include $(filter %.c,$^) -ldl -lrt -o $@
.PHONY: test-fwread
test-fwread: $(BUILD)/test_fwread
	python3 tests/daemon/fwread_timing.py ./$(BUILD)/test_fwread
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

# The automatic BT Sniff control (btsniff.c) with the ACL snapshot and BDS transport stubbed.
$(BUILD)/test_btsniff: daemon/btsniff.c tests/daemon/btsniff_test.c $(DAEMON_HEADERS)
	@mkdir -p $(@D)
	$(CC) $(DAEMON_FLAGS) $(DBUS_CFLAGS) -Idaemon tests/daemon/btsniff_test.c daemon/btsniff.c -o $@
# The BDS ReqSniff wire message (bdsreq.c) with the bus wrapped.
$(BUILD)/test_bdsreq: daemon/bdsreq.c tests/daemon/bdsreq_test.c $(DAEMON_HEADERS)
	@mkdir -p $(@D)
	$(CC) $(DAEMON_FLAGS) $(DBUS_CFLAGS) -Idaemon tests/daemon/bdsreq_test.c daemon/bdsreq.c \
	    -Wl,--wrap=bus_open,--wrap=bus_close,--wrap=dbus_connection_get_is_connected,--wrap=dbus_connection_send_with_reply_and_block,--wrap=dbus_connection_get_dispatch_status,--wrap=dbus_connection_has_messages_to_send $(DBUS_LIBS) -o $@
.PHONY: test-bdsreq
test-bdsreq: $(BUILD)/test_bdsreq
	./$(BUILD)/test_bdsreq
test: test-bdsreq

.PHONY: test-btsniff
test-btsniff: $(BUILD)/test_btsniff
	./$(BUILD)/test_btsniff
test: test-btsniff

$(BUILD)/radio-fixture.so: tests/daemon/kernel_fixture.c daemon/daemon.h tests/physical_clock.h
	@mkdir -p $(@D)
	$(CC) $(DAEMON_FLAGS) $(DBUS_CFLAGS) -fPIC -shared -DTEST_PRELOAD $< -ldl -lpthread -o $@

$(ARM_BUILD)/radio-fixture.so: tests/daemon/kernel_fixture.c daemon/daemon.h tests/physical_clock.h
	@mkdir -p $(@D)
	$(ARM_CC) $(DAEMON_FLAGS) $(ARM_FLAGS) -I$(ARM_SYSROOT)/usr/include/dbus-1.0 -I$(ARM_SYSROOT)/usr/lib/dbus-1.0/include -fPIC -shared -DTEST_PRELOAD $< -ldl -lpthread -o $@

$(BUILD)/test_storage: tests/daemon/storage_fixture.c daemon/btsniff.c tests/daemon/btsniff_stubs.c shim/sha256.c daemon/storage.c daemon/snapshot.c daemon/resources.c daemon/swin.c daemon/fwread.c daemon/video.c $(DAEMON_HEADERS)
	@mkdir -p $(@D)
	$(CC) $(DAEMON_FLAGS) $(DBUS_CFLAGS) $(filter %.c,$^) -Wl,--wrap=write,--wrap=fsync,--wrap=rename,--wrap=statvfs,--wrap=sendto,--wrap=recv,--wrap=fwr_read_file,--wrap=fwr_read_state,--wrap=poll,--wrap=socket,--wrap=bind,--wrap=recvfrom -pthread -o $@
.PHONY: test-storage
test-storage: $(BUILD)/test_storage $(BUILD)/test_fwread $(BUILD)/test_calllink $(BUILD)/gap_test $(BUILD)/stream_fixture \
              $(BUILD)/waa-daemon $(BUILD)/fake_bca $(BUILD)/radio-fixture.so
	$(PYTHON) tests/daemon/test_storage.py $(abspath $(BUILD))/test_storage
test: test-storage

# The session-start window (swin.c) against stub reads and a stub writer: the encoding, the self-limit and the
# all-or-nothing allowance; its clocks are the fixture's (--wrap=clock_gettime).
$(BUILD)/test_swin: tests/daemon/swin_test.c daemon/swin.c daemon/swin.h daemon/fwread.h daemon/daemon.h
	@mkdir -p $(@D)
	$(CC) $(DAEMON_FLAGS) $(DBUS_CFLAGS) -Idaemon tests/daemon/swin_test.c daemon/swin.c -Wl,--wrap=clock_gettime -o $@
.PHONY: test-swin
test-swin: $(BUILD)/test_swin
	./$(BUILD)/test_swin
test: test-swin
# The storage fixture cross-built for QEMU: one session-start window against this host's real kernel socket and
# a station directory, the cost of one 100 ms sample as the car's binary spends it (tests/daemon/run_arm.sh).
# -Wno-error: the toolchain's older GCC warns on the host fixture's own code; the product sources build with
# -Werror in $(ARM_BUILD)/waa-daemon.
$(ARM_BUILD)/test_storage: tests/daemon/storage_fixture.c daemon/btsniff.c tests/daemon/btsniff_stubs.c shim/sha256.c daemon/storage.c daemon/snapshot.c daemon/resources.c daemon/swin.c daemon/fwread.c daemon/video.c $(DAEMON_HEADERS)
	@mkdir -p $(@D)
	$(ARM_CC) $(DAEMON_FLAGS) -Wno-error $(ARM_FLAGS) -I$(ARM_SYSROOT)/usr/include/dbus-1.0 -I$(ARM_SYSROOT)/usr/lib/dbus-1.0/include $(filter %.c,$^) -Wl,--wrap=write,--wrap=fsync,--wrap=rename,--wrap=statvfs,--wrap=sendto,--wrap=recv,--wrap=fwr_read_file,--wrap=fwr_read_state,--wrap=poll,--wrap=socket,--wrap=bind,--wrap=recvfrom -lrt -pthread -o $@

$(BUILD)/stream_fixture: tests/daemon/stream_fixture.c daemon/stream.c daemon/storage.c daemon/snapshot.c daemon/resources.c daemon/swin.c daemon/fwread.c daemon/video.c daemon/btsniff.c tests/daemon/btsniff_stubs.c shim/sha256.c wpp/wpp_pty.c $(CORE) $(DAEMON_HEADERS)
	@mkdir -p $(@D)
	# --wrap=opendir: the fixture counts the daemon's /proc walks (the D7 poll cost) without patching stream.c;
	# --wrap=fsync: it counts the syncs of daemon.log (C10)
	$(CC) $(DAEMON_FLAGS) -Idaemon $(DBUS_CFLAGS) $(filter %.c,$^) $(STREAM_FIXTURE_WRAP) $(DBUS_LIBS) -lrt -pthread -o $@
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

$(BUILD)/video_fixture: tests/daemon/video_fixture.c daemon/video.c daemon/storage.c daemon/snapshot.c daemon/resources.c daemon/swin.c daemon/fwread.c daemon/btsniff.c tests/daemon/btsniff_stubs.c shim/sha256.c $(DAEMON_HEADERS)
	@mkdir -p $(@D)
	$(CC) $(DAEMON_FLAGS) -Idaemon $(DBUS_CFLAGS) $(filter %.c,$^) -pthread -o $@
.PHONY: test-video
test-video: $(BUILD)/video_fixture
	$(PYTHON) tests/daemon/test_video.py $(abspath $(BUILD))/video_fixture
test: test-video
$(BUILD)/vwin_fixture: tests/daemon/vwin_fixture.c daemon/vwin.c daemon/storage.c daemon/snapshot.c daemon/resources.c daemon/swin.c daemon/fwread.c daemon/video.c daemon/btsniff.c tests/daemon/btsniff_stubs.c shim/sha256.c wpp/wpp_pty.c $(CORE) $(DAEMON_HEADERS)
	@mkdir -p $(@D)
	$(CC) $(DAEMON_FLAGS) -Idaemon $(DBUS_CFLAGS) $(filter %.c,$^) $(DBUS_LIBS) -lrt -pthread -o $@
.PHONY: test-vwin
test-vwin: $(BUILD)/vwin_fixture
	$(PYTHON) tests/daemon/test_vwin.py $(abspath $(BUILD))/vwin_fixture
test: test-vwin
