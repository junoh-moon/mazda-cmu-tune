# Wireless Android Auto (waa): WPP head-unit core and its tests.
#   make test      host: unit tests, fuzz-lite, C/Python vector cross-check, sanitizer run, PTY e2e
#   make test-arm  ARM (m3 toolchain) under qemu-arm against the stock rootfs; see tests/wpp/run_arm.sh.
#                  The script exits 77 (SKIP) when the toolchain, qemu or rootfs is missing; GNU make
#                  turns any non-zero recipe status into its own 2, so call the script directly when
#                  the 77 must be seen.
#   make arm       ARM binaries only (ARM_CC must be set)
CC ?= cc
PYTHON ?= python3
BUILD = build
WARN = -std=c99 -Wall -Wextra -Wshadow -Wconversion -pedantic -Werror
CFLAGS_HOST = -O2 $(WARN) -Iwpp
SAN = -O1 -g $(WARN) -Iwpp -fsanitize=address,undefined -fno-sanitize-recover=all

CORE = wpp/wpp_proto.c wpp/wpp_hu.c
CORE_H = wpp/wpp_proto.h wpp/wpp_hu.h
DEMO = wpp/wpp_demo.c wpp/wpp_pty.c

ARM_CC ?=
ARM_FLAGS = -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=softfp -marm
ARM_BUILD = $(BUILD)/arm

.PHONY: all test test-arm arm clean
all: $(BUILD)/test_wpp $(BUILD)/test_fuzz $(BUILD)/test_smallcap $(BUILD)/test_pty $(BUILD)/vectors $(BUILD)/wpp_demo

$(BUILD)/test_wpp: $(CORE) $(CORE_H) tests/wpp/test_wpp.c
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS_HOST) $(CORE) tests/wpp/test_wpp.c -o $@
$(BUILD)/test_fuzz: $(CORE) $(CORE_H) tests/wpp/test_fuzz.c
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS_HOST) $(CORE) tests/wpp/test_fuzz.c -o $@
# A queue too small for a required frame: must fail loudly, not stall (review A2).
SMALLCAP = -DWPP_HU_OUT_CAP=100 -DWPP_HU_NO_OUT_CAP_CHECK
$(BUILD)/test_smallcap: $(CORE) $(CORE_H) tests/wpp/test_smallcap.c
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS_HOST) $(SMALLCAP) $(CORE) tests/wpp/test_smallcap.c -o $@
$(BUILD)/test_pty: $(CORE) $(CORE_H) $(DEMO) wpp/wpp_pty.h tests/wpp/test_pty.c
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS_HOST) $(CORE) wpp/wpp_pty.c tests/wpp/test_pty.c -lrt -o $@
$(BUILD)/vectors: wpp/wpp_proto.c wpp/wpp_proto.h tests/wpp/vectors.c
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS_HOST) wpp/wpp_proto.c tests/wpp/vectors.c -o $@
$(BUILD)/wpp_demo: $(CORE) $(CORE_H) $(DEMO) wpp/wpp_pty.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS_HOST) $(CORE) $(DEMO) -lrt -o $@

# Sanitizer build of the pure tests, when the compiler supports it.
$(BUILD)/san.ok: $(CORE) $(CORE_H) $(DEMO) wpp/wpp_pty.h tests/wpp/test_wpp.c tests/wpp/test_fuzz.c tests/wpp/test_smallcap.c tests/wpp/test_pty.c tests/wpp/fake_phone.py
	@mkdir -p $(BUILD)
	@if echo 'int main(void){return 0;}' | $(CC) -x c -fsanitize=address,undefined - -o $(BUILD)/san_probe 2>/dev/null; then \
	    $(CC) $(SAN) $(CORE) tests/wpp/test_wpp.c -o $(BUILD)/test_wpp_san && \
	    $(CC) $(SAN) $(CORE) tests/wpp/test_fuzz.c -o $(BUILD)/test_fuzz_san && \
	    $(CC) $(SAN) $(SMALLCAP) $(CORE) tests/wpp/test_smallcap.c -o $(BUILD)/test_smallcap_san && \
	    $(CC) $(SAN) $(CORE) wpp/wpp_pty.c tests/wpp/test_pty.c -lrt -o $(BUILD)/test_pty_san && \
	    $(CC) $(SAN) $(CORE) $(DEMO) -lrt -o $(BUILD)/wpp_demo_san && \
	    ./$(BUILD)/test_wpp_san && ./$(BUILD)/test_fuzz_san && ./$(BUILD)/test_smallcap_san && ./$(BUILD)/test_pty_san && \
	    $(PYTHON) tests/wpp/fake_phone.py e2e --scenario all ./$(BUILD)/wpp_demo_san && echo sanitizers > $@; \
	else echo 'NOTE: -fsanitize=address,undefined not available, sanitizer run skipped'; fi

test: all $(BUILD)/san.ok
	./$(BUILD)/test_wpp
	./$(BUILD)/test_fuzz
	./$(BUILD)/test_smallcap
	./$(BUILD)/test_pty
	./$(BUILD)/vectors > $(BUILD)/vectors.c.txt
	$(PYTHON) tests/wpp/fake_phone.py vectors > $(BUILD)/vectors.py.txt
	diff -u $(BUILD)/vectors.py.txt $(BUILD)/vectors.c.txt && echo "vectors: $$(wc -l < $(BUILD)/vectors.c.txt) frames identical (C vs Python)"
	$(PYTHON) tests/wpp/fake_phone.py e2e --scenario all ./$(BUILD)/wpp_demo

# ARM: stock glibc 2.11 (clock_gettime is in librt there).
arm: $(ARM_BUILD)/test_wpp $(ARM_BUILD)/test_fuzz $(ARM_BUILD)/test_smallcap $(ARM_BUILD)/test_pty $(ARM_BUILD)/vectors $(ARM_BUILD)/wpp_demo
$(ARM_BUILD)/test_smallcap: tests/wpp/test_smallcap.c $(CORE) $(CORE_H)
	@test -n "$(ARM_CC)" || { echo 'Set ARM_CC'; exit 1; }
	@mkdir -p $(ARM_BUILD)
	$(ARM_CC) -O2 $(WARN) $(ARM_FLAGS) $(SMALLCAP) -Iwpp $(CORE) $< -o $@
$(ARM_BUILD)/test_pty: tests/wpp/test_pty.c $(CORE) $(CORE_H) wpp/wpp_pty.c wpp/wpp_pty.h
	@test -n "$(ARM_CC)" || { echo 'Set ARM_CC'; exit 1; }
	@mkdir -p $(ARM_BUILD)
	$(ARM_CC) -O2 $(WARN) $(ARM_FLAGS) -Iwpp $(CORE) wpp/wpp_pty.c $< -lrt -o $@
$(ARM_BUILD)/%: tests/wpp/%.c $(CORE) $(CORE_H)
	@test -n "$(ARM_CC)" || { echo 'Set ARM_CC'; exit 1; }
	@mkdir -p $(ARM_BUILD)
	$(ARM_CC) -O2 $(WARN) $(ARM_FLAGS) -Iwpp $(CORE) $< -o $@
$(ARM_BUILD)/wpp_demo: $(CORE) $(CORE_H) $(DEMO) wpp/wpp_pty.h
	@test -n "$(ARM_CC)" || { echo 'Set ARM_CC'; exit 1; }
	@mkdir -p $(ARM_BUILD)
	$(ARM_CC) -O2 $(WARN) $(ARM_FLAGS) -Iwpp $(CORE) $(DEMO) -lrt -o $@

test-arm:
	sh tests/wpp/run_arm.sh

clean:
	rm -rf $(BUILD)
include daemon/Makefile.inc
