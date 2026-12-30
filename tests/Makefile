# Host-side tests for the activity modules. Nothing here touches Zephyr or
# the board -- see README.md for what that does and does not buy you.
#
#   make            check constants, syntax-check every firmware file, run
#   make run        just the behavioural suites
#   make syntax     just the syntax pass
#   make clean
#
# Runs anywhere with gcc or clang: Linux, macOS, WSL, or MinGW on the same
# Windows box that builds the firmware.

CC      ?= cc
CFLAGS  ?= -std=c11 -O1 -g -Wall -Wextra -Werror
CFLAGS  += -I. -Istubs -I../src
LDLIBS  += -lm

SRC     := ../src/steps.c ../src/sleep.c ../src/calories.c ../src/hrv.c ../src/hr.c ../src/spo2.c
COMMON  := sim.c $(SRC)

TESTS   := test_activity test_mainloop test_hrv test_spo2 test_driver \
	   test_profile test_history test_hr test_thermo test_spot test_ota \
	   test_charge_guard

# Every .c in src/, plus the GATT layout assertions.
#
# -Wno-unused-parameter: Zephyr does not enable it, and the GATT callbacks
# legitimately ignore arguments the signature forces on them.
#
# The CONFIG_* values are the production build. Kconfig options left
# undefined take their "off" path, which is the shipping configuration; the
# bench paths are covered by the SYNTAX_BENCH pass below.
SYNTAX_SRC   := $(wildcard ../src/*.c) test_gatt_layout.c
SYNTAX_FLAGS := -std=c11 -fsyntax-only -Wall -Wextra -Werror -Wno-unused-parameter \
		-I. -Istubs -I../src \
		-D__packed='__attribute__((packed))' \
		-DCONFIG_BT_DIS_FW_REV_STR='"0.0.0"' \
		-DCONFIG_BT_DEVICE_NAME='"Ring PPG"' \
		-DCONFIG_BT_ID_MAX=1 \
		-DCONFIG_RING_HISTORY_EPOCH_S=300 \
		-DCONFIG_RING_MEASURE_PERIOD_S=60 \
		-DCONFIG_BT_ATT_TX_COUNT=3 \
		-DCONFIG_RING_ADV_SLOW_AFTER_S=0 \
		-DCONFIG_RING_PPG_LED_PA=255 -DCONFIG_RING_PPG_AVG_LOG2=2 \
		-DCONFIG_RING_SPOT_NIGHT_MIN=0 -DCONFIG_RING_SPOT_DAY_MIN=0 \
		-DCONFIG_RING_SPOT_WINDOW_S=180 \
		-DCONFIG_RING_HOT_FLASH_MODE=0 -DCONFIG_RING_HOT_FLASH_RISE_C10=10 \
		-DCONFIG_RING_CHARGE_HOT_C=40 -DCONFIG_RING_CHARGE_COLD_C=5 \
		-DCONFIG_SETTINGS
SYNTAX_BENCH := -DCONFIG_RING_BENCH -DCONFIG_RING_BENCH_POWER_LED \
		-DCONFIG_RING_IMU_WAKE_DIAG -DCONFIG_RING_GSR_MONITOR \
		-DCONFIG_RING_DIAG_OPCODES=1 -DCONFIG_RING_GSR_STATUS=1 \
		-DCONFIG_RING_CONN_PARAM_MGMT=1 \
		-DCONFIG_RING_WATCHDOG -DCONFIG_RING_WATCHDOG_TIMEOUT_MS=10000

.PHONY: all run clean check-constants syntax

all: check-constants syntax run

test_activity: test_activity.c $(COMMON)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

test_mainloop: test_mainloop.c $(COMMON)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

test_hrv: test_hrv.c $(COMMON)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

test_spo2: test_spo2.c $(COMMON)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

# The driver, not a pure-logic module: it needs the I2C and kernel calls
# stubbed, which test_driver.c supplies itself.
test_driver: test_driver.c sim.c ../src/maxm86161.c
	$(CC) $(CFLAGS) -DCONFIG_RING_PPG_AVG_LOG2=2 -o $@ $^ $(LDLIBS)

# Flash persistence. Also not pure logic: test_profile.c fakes the settings
# backend, and profile.c is built with its settings path switched on.
test_profile: test_profile.c sim.c ../src/profile.c ../src/calories.c
	$(CC) $(CFLAGS) -DCONFIG_SETTINGS -DPROFILE_TESTING -o $@ $^ $(LDLIBS)

# The history log against a fake NOR flash that counts any write landing on
# unerased bytes. history.c is built as-is; the flash and kernel calls it
# makes are supplied by test_history.c, and so are the settings calls that
# keep the seq going across a firmware update.
test_history: test_history.c sim.c ../src/history.c
	$(CC) $(CFLAGS) -DCONFIG_SETTINGS -DHISTORY_TESTING -o $@ $^ $(LDLIBS)

# The heart-rate detector against synthetic PPG: range, glitches, drift,
# no finger, noise without a pulse, strong harmonic, rate change.
test_hr: test_hr.c sim.c ../src/hr.c
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

# Hot-flash detection against synthetic ring temperature traces.
test_thermo: test_thermo.c sim.c ../src/thermo.c
	$(CC) $(CFLAGS) -DCONFIG_RING_HOT_FLASH_MODE=1 \
		-DCONFIG_RING_HOT_FLASH_RISE_C10=10 -o $@ $^ $(LDLIBS)

# The spot-reading scheduler and its validity rules.
test_spot: test_spot.c sim.c ../src/spot.c
	$(CC) $(CFLAGS) -DCONFIG_RING_SPOT_NIGHT_MIN=60 \
		-DCONFIG_RING_SPOT_DAY_MIN=60 -DCONFIG_RING_SPOT_WINDOW_S=180 \
		-o $@ $^ $(LDLIBS)

# Firmware-update decisions: when an upload may write slot 1, when the
# history takes it back, when the ring reboots to install. ota.c without
# CONFIG_MCUMGR is just the decisions.
test_ota: test_ota.c sim.c ../src/ota.c
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

# The charge temperature cutoff.
test_charge_guard: test_charge_guard.c sim.c ../src/charge_guard.c
	$(CC) $(CFLAGS) -DCONFIG_RING_CHARGE_HOT_C=40 \
		-DCONFIG_RING_CHARGE_COLD_C=5 -o $@ $^ $(LDLIBS)

run: $(TESTS)
	@fail=0; \
	for t in $(TESTS); do \
		./$$t || fail=1; \
	done; \
	if [ $$fail -eq 0 ]; then \
		echo ""; echo "all suites passed"; \
	else \
		echo ""; echo "FAILURES"; exit 1; \
	fi

# test_mainloop.c keeps its own copies of main.c's polling constants,
# because pulling them out of a file that includes half of Zephyr is not
# worth it. This makes the duplication safe: if the firmware changes a
# value and the test does not, the build stops here rather than quietly
# testing a policy the firmware no longer has.
check-constants:
	@for c in STEP_POLL_MS IDLE_POLL_MS STEP_MOTION_MG STEP_POLL_HOLD_MS; do \
		fw=`grep -E "^#define[[:space:]]+$$c[[:space:]]" ../src/main.c \
			| awk '{print $$3}'`; \
		tc=`grep -E "^#define[[:space:]]+$$c[[:space:]]" test_mainloop.c \
			| awk '{print $$3}'`; \
		if [ -z "$$fw" ]; then \
			echo "check-constants: $$c not found in ../src/main.c"; \
			exit 1; \
		fi; \
		if [ "$$fw" != "$$tc" ]; then \
			echo "check-constants: $$c is $$fw in main.c but $$tc in test_mainloop.c"; \
			exit 1; \
		fi; \
	done
	@echo "check-constants: main.c and test_mainloop.c agree"

# A syntax check, NOT a build. It proves the firmware parses and type-checks
# against stub headers -- typos, undeclared identifiers, mismatched log
# format specifiers. It does NOT prove the Zephyr API is used correctly,
# because the stubs are ours. Only the real NCS build does that.
#
# Both configurations, because they are different code: the bench
# instruments are #ifdef'd in and would otherwise never be parsed here.
syntax:
	@for f in $(SYNTAX_SRC); do \
		$(CC) $(SYNTAX_FLAGS) $$f || exit 1; \
		$(CC) $(SYNTAX_FLAGS) $(SYNTAX_BENCH) $$f || exit 1; \
	done
	@echo "syntax: `echo $(SYNTAX_SRC) | wc -w` files clean, production and bench"

clean:
	rm -f $(TESTS)
