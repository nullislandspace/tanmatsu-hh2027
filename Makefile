PORT ?= /dev/ttyACM0
# BadgeLink transport. Empty (the default) means raw USB through libusb, the
# only thing the P4 exposes in BadgeLink mode (16d0:0f9a, vendor interface
# ff:00:00, no CDC-ACM, so there is no /dev/ttyACM* for it). host:port
# selects a TCP proxy, anything else a serial device.
BADGELINKPORT ?=

SHELL := /usr/bin/env bash

# App installation settings
# The slug the launcher knows this app by, and where it lives on the card.
# /sd/apps/ rather than /int/apps/ because the emulator writes its own files
# there: the badge's flash (main/main.c save_flash) sits beside app.so, and a
# player who wants to keep what the badge saved copies one card, not two.
APP_SLUG_NAME ?= at.cavac.hh2027emu
APP_INSTALL_BASE_PATH ?= /sd/apps/
APP_INSTALL_PATH = $(APP_INSTALL_BASE_PATH)$(APP_SLUG_NAME)

# ESP-IDF tools path (needed for the RISC-V cross-compiler)
IDF_PATH ?= $(shell cat .IDF_PATH 2>/dev/null || echo `pwd`/esp-idf)
IDF_TOOLS_PATH ?= $(shell cat .IDF_TOOLS_PATH 2>/dev/null || echo `pwd`/esp-idf-tools)
IDF_VERSION ?= v6.0.2
IDF_GITHUB_ASSETS ?= dl.espressif.com/github_assets

# The ESP-IDF environment script. Only mode_badgelink needs it (for pyserial
# out of the IDF python env -- the app build itself just needs the toolchain
# via IDF_TOOLS_PATH). Honours an IDF_SOURCE already exported by the shell.
IDF_SOURCE ?= $(shell cat .IDF_PATH 2>/dev/null && echo '$(IDF_PATH)/export.sh' || test -d `pwd`/esp-idf && echo '$(IDF_PATH)/export.sh' || echo '$(HOME)/.espressif/tools/activate_idf_$(IDF_VERSION).sh')

export IDF_TOOLS_PATH
export IDF_GITHUB_ASSETS

BUILD ?= build

MAKEFLAGS += --silent

####

.PHONY: all
all: build

.PHONY: build
build:
	@echo "=== Building app.so ==="
	mkdir -p $(BUILD)
	cd $(BUILD) && cmake .. && make
	@echo "=== Build complete: $(BUILD)/app.so ==="

# SynthEngine3D, the 3D engine: not part of the template, added per app as a
# git submodule (CMakeLists.txt builds it when synthengine3D/ is there, and is
# untouched otherwise). Run this once in a new app that wants 3D; afterwards a
# fresh clone needs `git clone --recursive` or `git submodule update --init`.
ENGINE_URL ?= git@github.com:nullislandspace/synthengine3D.git
ENGINE_REF ?= main

.PHONY: engine
engine:
	if test -d synthengine3D; then \
	  echo "synthengine3D/ is already there -- 'git submodule update --remote synthengine3D' updates it"; exit 1; \
	fi
	git submodule add -b $(ENGINE_REF) $(ENGINE_URL) synthengine3D
	git submodule update --init --recursive synthengine3D
	@echo "=== SynthEngine3D added. Commit .gitmodules and synthengine3D, then #include \"synthengine3d.h\" ==="

# Test automation (main/testkit/devtest.h, tools/testrun.py). Opt-in:
# the app has to compile main/testkit/*.c and call devtest_start(). See
# README, "Automated device tests".
#
#   make testrun TEST="perf scene=title secs=20"      the app must be running
#   make cycle   TEST="shots scene=title ms=0,2500"   build, install, run, test
#   make testrefs    TEST="shots ..."                 cycle, then store the shot hashes as references
#   make testcompare TEST="shots ..."                 cycle, then compare against them
#   make recover                                      after a crash or a hang
#
# The app runs the test and returns to the launcher by itself, so the
# whole cycle is hands-free. Shot images stay on the SD card; the hashes
# come back over the console, which is what a regression check compares.
# TESTFLAGS=--fetch downloads the images too (slow).
TEST ?=
TESTFLAGS ?=

.PHONY: testrun cycle testrefs testcompare recover
testrun:
	source "$(IDF_SOURCE)" >/dev/null && \
	python3 -u tools/testrun.py --port "$(PORT)" --badgelink-conn "$(BADGELINK_CONN)" $(TESTFLAGS) -- $(TEST)

cycle: build install run
	$(MAKE) testrun

testrefs:
	$(MAKE) cycle TESTFLAGS="--capture-refs"

testcompare:
	$(MAKE) cycle TESTFLAGS="--compare"

recover:
	source "$(IDF_SOURCE)" >/dev/null && python3 tools/recover.py --port "$(PORT)"

# Host runs of the badge: the core, its peripherals and the badge level,
# compiled for this PC instead of for the P4. No screen, no graceloader -- and
# a PC interpreter is orders of magnitude faster than the one inside app.so,
# which is where long soaks, instruction traces and the row-timing checks
# belong.
#
#   make host
#   ./work/hh_host  --image assets/ledmatrix.bin --seconds 30 --ascii 500
#   ./work/hh_trace --image assets/ledmatrix.bin --n 5000
#
HOST_CC ?= cc
HOST_DIR ?= work
# The platform-free three: nothing in here knows about pax-gfx or ESP-IDF.
HOST_CORE := main/hh2027/badge.c main/hh2027/ch643.c main/hh2027/rv32.c
HOST_CFLAGS ?= -std=gnu11 -O2 -Wall -Wextra

.PHONY: host
host:
	mkdir -p $(HOST_DIR)
	$(HOST_CC) $(HOST_CFLAGS) -I main/hh2027 tools/host/hh_host.c $(HOST_CORE) -o $(HOST_DIR)/hh_host -lm
	$(HOST_CC) $(HOST_CFLAGS) -I main/hh2027 tools/host/hh_trace.c $(HOST_CORE) -o $(HOST_DIR)/hh_trace -lm
	@echo "=== $(HOST_DIR)/hh_host and $(HOST_DIR)/hh_trace built ==="

# The virtual graceloader (../virtual-tanmatsu-graceloader): this same app.so,
# run on this PC by an RV32 interpreter with an SDL window for the screen and
# the keyboard for the badge's four buttons. `hh2027` is one of the apps its
# Makefile knows, and `hh2027-install` stages what metadata.json lists --
# app.so and ledmatrix.bin -- onto a host directory the emulator exports as
# /sd, so the app finds its firmware beside itself here exactly as it does on
# a card.
#
#   make emu-run                  build, stage, run until the window closes
#   make emu-run EMU_SECS=20      ... and quit by itself after 20 s
#   make emu-build                build the emulator only
#   make emu-test                 run the test manifest, tools/emutests.txt
#
# Keys on the emulator's window: Return/Select/Space A, Left/Up C, Backspace/Esc
# B, Right/Down D (the board's letters, in menu.c's horizontal layout); F1
# leaves to the launcher.
#
# Note that staging replaces the install directory, so every emu-install starts
# from a factory-fresh badge: the badge.flash `make emu-run` kept from last
# time is gone. Shots are written outside the install dir, under /sd/hh2027/test.
EMU_DIR ?= ../virtual-tanmatsu-graceloader
EMU_BIN ?= $(EMU_DIR)/build/graceloader-emulator
EMU_INT ?= $(EMU_DIR)/int
EMU_SD ?= $(EMU_DIR)/sd
EMU_CARD ?= $(EMU_DIR)/card
# Seconds to run before quitting by itself; 0 runs until the window closes.
EMU_SECS ?= 0
EMU_GUEST_PATH = $(APP_INSTALL_PATH)/app.so
EMU_ARGS = --int $(EMU_INT) --sd $(EMU_SD) --card $(EMU_CARD) $(EMU_GUEST_PATH)

.PHONY: emu emu-build emu-install emu-run
emu-build:
	$(MAKE) -C $(EMU_DIR) build

emu-install: build
	$(MAKE) -C $(EMU_DIR) hh2027-install

emu-run: emu-install
	@if [ "$(EMU_SECS)" -gt 0 ]; then \
	  timeout -k 2 "$(EMU_SECS)" "$(EMU_BIN)" $(EMU_ARGS) || test $$? -eq 124; \
	else \
	  "$(EMU_BIN)" $(EMU_ARGS); \
	fi

emu: emu-run

# The same debug console the badge runs (main/testkit/debugcon.c), driven
# through the emulator: the emulator backs USB-serial/JTAG with stdin, so a
# command piped in is a command the app receives, its @@SR-*@@ records come out
# on stdout, and the app leaves to the launcher -- which ends the emulator --
# when the line says EXIT.
#
#   make emu-test
#
# What runs lives in tools/emutests.txt, one launch per line, ';' between the
# commands of one launch: a run is reproducible and reviewable instead of
# retyped. Everything the app printed is kept in results/emulator/latest.log
# and the screenshots land in $(EMU_SD)/hh2027/test/, which is where the app
# was told to write them (SCREENSHOT_DIR in CMakeLists.txt).
#
# Console verbs (main/main.c console_line): SHOT <name>, WAIT <badge_ms>,
# KEY <1..4> <0|1>, CPI <n> (0 unpins), STATUS, RESET, SAVE, EXIT.
EMU_TEST_FILE ?= tools/emutests.txt
EMU_TEST_LOG  ?= results/emulator/latest.log
EMU_SHOTS     ?= $(EMU_SD)/hh2027/test
# Per test. The app exits by itself at the end of a line, so this only fires
# if one hangs.
EMU_TEST_SECS ?= 240

.PHONY: emu-test
emu-test: emu-install
	@rm -f $(EMU_SHOTS)/*.png
	@mkdir -p $(dir $(EMU_TEST_LOG))
	@: > $(EMU_TEST_LOG)
	@n=0; fail=0; \
	 while IFS= read -r line; do \
	   case "$$line" in ''|'#'*) continue;; esac; \
	   n=$$((n+1)); \
	   echo "--- $$line"; \
	   out=$$(mktemp); \
	   printf '%s\n' "$$line" | tr ';' '\n' | timeout -k 2 $(EMU_TEST_SECS) "$(EMU_BIN)" $(EMU_ARGS) > "$$out" 2>&1; \
	   rc=$$?; \
	   cat "$$out" >> "$(EMU_TEST_LOG)"; \
	   grep -aE '@@SR-[A-Z]+@@' "$$out" | sed 's/^/    /'; \
	   rm -f "$$out"; \
	   if [ $$rc -ne 0 ] && [ $$rc -ne 124 ]; then echo "    exit $$rc"; fail=1; fi; \
	 done < $(EMU_TEST_FILE); \
	 echo "--- $$n test(s) -> $(EMU_TEST_LOG); shots in $(EMU_SHOTS)"; \
	 test $$fail -eq 0

# Badgelink
.PHONY: badgelink
badgelink:
	rm -rf badgelink
	#git clone https://github.com/badgeteam/esp32-component-badgelink.git badgelink
	git clone https:///github.com/nullislandspace/esp32-component-badgelink.git badgelink
	cd badgelink/tools; ./install.sh

# Determine badgelink connection argument: --tcp for host:port, --port for serial
# devices, nothing at all for raw USB (badgelink.py then uses libusb)
BADGELINK_CONN := $(if $(BADGELINKPORT),$(if $(findstring :,$(BADGELINKPORT)),--tcp $(BADGELINKPORT),--port $(BADGELINKPORT)),)

.PHONY: install
install: build
	@echo "=== Installing to device ==="
	@echo "Creating directory $(APP_INSTALL_PATH)..."
	cd badgelink/tools; ./badgelink.sh $(BADGELINK_CONN) fs mkdir $(APP_INSTALL_PATH) || true
	@echo "Uploading metadata.json..."
	cd badgelink/tools; ./badgelink.sh $(BADGELINK_CONN) fs upload $(APP_INSTALL_PATH)/metadata.json ../../metadata/metadata.json
	@echo "Uploading icon16.png..."
	cd badgelink/tools; ./badgelink.sh $(BADGELINK_CONN) fs upload $(APP_INSTALL_PATH)/icon16.png ../../metadata/icon16.png
	@echo "Uploading icon32.png..."
	cd badgelink/tools; ./badgelink.sh $(BADGELINK_CONN) fs upload $(APP_INSTALL_PATH)/icon32.png ../../metadata/icon32.png
	@echo "Uploading icon64.png..."
	cd badgelink/tools; ./badgelink.sh $(BADGELINK_CONN) fs upload $(APP_INSTALL_PATH)/icon64.png ../../metadata/icon64.png
	@echo "Uploading app.so..."
	cd badgelink/tools; ./badgelink.sh $(BADGELINK_CONN) fs upload $(APP_INSTALL_PATH)/app.so ../../$(BUILD)/app.so
	@echo "Uploading ledmatrix.bin..."
	# The badge's firmware, on the card and not inside app.so: it is the
	# original image, byte for byte, and it stays replaceable -- a new badge
	# revision is a file, not a rebuild (assets/ledmatrix.bin).
	cd badgelink/tools; ./badgelink.sh $(BADGELINK_CONN) fs upload $(APP_INSTALL_PATH)/ledmatrix.bin ../../assets/ledmatrix.bin
	@echo "=== Installation complete ==="

GRACELOADER_SLUG ?= at.cavac.graceloader

.PHONY: run
run:
	cd badgelink/tools; ./badgelink.sh $(BADGELINK_CONN) start $(GRACELOADER_SLUG) $(APP_INSTALL_PATH)/app.so

# USB mode switching
#
# The device's USB peripheral is in one of two modes: BadgeLink (USB_DEVICE),
# which is what install / run need, or flash-and-monitor (USB_DEBUG). An
# `install` that fails to reach the device usually means the launcher left it
# in debug mode -- `make mode_badgelink` puts it back.
#
# Ask the firmware (in USB_DEBUG mode) to switch its USB into BadgeLink mode
# by sending the token "BADGELINK\n" on the USB-serial/JTAG peripheral. The
# launcher listens for it (see ../tanmatsu-launcher/main/usb_device.c), so
# this only works against firmware that implements the listener.
#
# PORT accepts either a local device path (e.g. /dev/ttyACM0) or an rfc2217://
# URL pointing at ../tanmatsu-badgefs/rfc2217proxy when the device is
# forwarded over the network.
.PHONY: mode_badgelink
mode_badgelink:
	source "$(IDF_SOURCE)" >/dev/null && \
	python3 -c "import serial, sys; s=serial.serial_for_url('$(PORT)', timeout=1); s.write(b'BADGELINK\n'); s.flush(); sys.stdout.write(s.read(128).decode(errors='replace')); s.close()"

# The other direction: ask the firmware (in BadgeLink mode) to switch its USB
# back to flash/monitor mode, through BadgeLink's own `mode` command. Uses the
# badgelink checkout that `make badgelink` creates, and the same BADGELINK_CONN
# as install / run, so it follows a networked device too.
BADGELINK_SH := badgelink/tools/badgelink.sh

.PHONY: mode_debug
mode_debug:
	if [ ! -x "$(BADGELINK_SH)" ]; then \
	  echo "$(BADGELINK_SH) not found -- run 'make badgelink' first"; \
	  exit 1; \
	fi; \
	echo "Using $(BADGELINK_SH)"; \
	"$(BADGELINK_SH)" $(BADGELINK_CONN) mode debug

APP_REPO_PATH ?= ../tanmatsu-app-repository/$(APP_SLUG_NAME)

.PHONY: apprepo
apprepo: build
	@echo "=== Updating app repository ==="
	mkdir -p $(APP_REPO_PATH)
	cp metadata/metadata.json $(APP_REPO_PATH)/metadata.json
	cp metadata/icon16.png $(APP_REPO_PATH)/icon16.png
	cp metadata/icon32.png $(APP_REPO_PATH)/icon32.png
	cp metadata/icon64.png $(APP_REPO_PATH)/icon64.png
	cp $(BUILD)/app.so $(APP_REPO_PATH)/app.so
	# The badge's firmware travels with the app: metadata.json lists it in
	# `assets`, so the installer copies it next to app.so, and the app reads
	# it from there. Without it the repository copy boots into "ledmatrix.bin
	# is missing beside app.so".
	cp assets/ledmatrix.bin $(APP_REPO_PATH)/ledmatrix.bin
	@echo "=== App repository updated at $(APP_REPO_PATH) ==="

# Preparation

.PHONY: prepare
prepare: sdk

.PHONY: sdk
sdk:
	if test -d "$(IDF_PATH)"; then echo -e "ESP-IDF target folder exists!\r\nPlease remove the folder or un-set the environment variable."; exit 1; fi
	if test -d "$(IDF_TOOLS_PATH)"; then echo -e "ESP-IDF tools target folder exists!\r\nPlease remove the folder or un-set the environment variable."; exit 1; fi
	git clone --recursive --branch "$(IDF_VERSION)" https://github.com/espressif/esp-idf.git "$(IDF_PATH)" --depth=1 --shallow-submodules
	cd "$(IDF_PATH)"; git submodule update --init --recursive
	cd "$(IDF_PATH)"; bash install.sh all

.PHONY: reinstallsdk
reinstallsdk:
	cd "$(IDF_PATH)"; bash install.sh all

.PHONY: removesdk
removesdk:
	rm -rf "$(IDF_PATH)"
	rm -rf "$(IDF_TOOLS_PATH)"

.PHONY: refreshsdk
refreshsdk: removesdk sdk

# Verification

.PHONY: verify
verify: build
	@echo "=== Verifying symbols ==="
	@MISSING=$$(comm -23 \
	  <(nm -D --undefined-only $(BUILD)/app.so | awk '{print $$2}' | sort -u) \
	  <(nm -D --defined-only fakelib/liball.so | awk '{print $$3}' | sort -u)); \
	if [ -n "$$MISSING" ]; then \
	  echo "ERROR: app.so requires symbols not in fakelib:"; \
	  echo "$$MISSING"; \
	  exit 1; \
	else \
	  echo "All symbols satisfied."; \
	fi

# Cleaning

.PHONY: clean
clean:
	rm -rf $(BUILD)

.PHONY: fullclean
fullclean: clean

# Formatting

.PHONY: format
format:
	find main/ -iname '*.h' -o -iname '*.c' -o -iname '*.cpp' | xargs clang-format -i
