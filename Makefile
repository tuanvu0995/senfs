# Host build of the SenFS library, the senfs tool and the tests. Independent of the OS build: it uses only
# the build machine's C compiler. In this directory:
#
#   make test       build everything and run the short tests (normal and sanitizer builds)
#   make tool       just the senfs tool, in $(BUILD)/senfs
#   make test OPS=200000 ROUNDS=20 CASES=5000 SEED=7    longer runs
#
# See docs/senfs-design.md section "Tests" for what each test covers.

BUILD  ?= build
HOSTCC ?= cc
CFLAGS := -std=c11 -O2 -g -Wall -Wextra -Werror -Iinclude -Isrc
SAN    := -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer
# The sanitizer build also takes the table version of the checksum, so that the whole suite runs on both.
SAN    += -DSENFS_CRC32C_PORTABLE -DSENFS_TEST_PORTABLE_LIBRARY

# Run lengths; the defaults keep every test to a few seconds.
SEED   ?= 1
OPS    ?= 20000
FS_OPS ?= 6000
ROUNDS ?= 3
CASES  ?= 400
CRASH_OPS ?= 1500
FAULT_RUNS ?= 120

LIB_SRCS := $(wildcard src/*.c)
LIB_HDRS := $(wildcard include/*.h src/*.h tests/*.h)
HELPERS  := $(addprefix tests/,testlib.c testdev.c fsmodel.c fswl.c fswl_data.c)
TESTS    := test_unit test_crc32c test_csum test_files test_faults test_runs test_grow test_fsmodel test_model test_crash test_corrupt test_enospc test_ioerr test_repair test_limits test_full test_golden test_commit test_wbuf test_delayed
GOLDEN   := tests/golden-v1.simg

all: $(BUILD)/senfs $(TESTS:%=$(BUILD)/%) $(TESTS:%=$(BUILD)/san/%)
tool: $(BUILD)/senfs

$(BUILD)/obj/%.o: src/%.c $(LIB_HDRS)
	@mkdir -p $(dir $@)
	$(HOSTCC) $(CFLAGS) -c $< -o $@

$(BUILD)/san/obj/%.o: src/%.c $(LIB_HDRS)
	@mkdir -p $(dir $@)
	$(HOSTCC) $(CFLAGS) $(SAN) -c $< -o $@

LIB_OBJS := $(LIB_SRCS:src/%.c=$(BUILD)/obj/%.o)
SAN_OBJS := $(LIB_SRCS:src/%.c=$(BUILD)/san/obj/%.o)

$(BUILD)/senfs: $(wildcard tool/*.c) $(LIB_OBJS) tool/tool.h
	$(HOSTCC) $(CFLAGS) -Itool $(filter %.c %.o,$^) -o $@

$(BUILD)/toolstate: tests/toolstate.c $(LIB_OBJS)
	$(HOSTCC) $(CFLAGS) $^ -o $@

$(BUILD)/san/senfs: $(wildcard tool/*.c) $(SAN_OBJS) tool/tool.h
	$(HOSTCC) $(CFLAGS) $(SAN) -Itool $(filter %.c %.o,$^) -o $@

# The host tool: every command and exit code, once as built for use and once with sanitizers.
test-tool: $(BUILD)/senfs $(BUILD)/san/senfs $(BUILD)/toolstate
	python3 tests/test_tool.py $(BUILD)/senfs $(BUILD)/toolstate
	python3 tests/test_tool.py $(BUILD)/san/senfs $(BUILD)/toolstate

$(BUILD)/test_%: tests/test_%.c $(HELPERS) $(LIB_OBJS)
	$(HOSTCC) $(CFLAGS) $(filter %.c %.o,$^) -o $@

# test_limits measures the library's stack: its normal build links library objects that report every
# function entry.
PROF_OBJS := $(LIB_SRCS:src/%.c=$(BUILD)/prof/obj/%.o)

# Clang can instrument after inlining, which GCC cannot.
INSTRUMENT := $(shell $(HOSTCC) -finstrument-functions-after-inlining -x c -fsyntax-only /dev/null 2>/dev/null \
                && echo -finstrument-functions-after-inlining || echo -finstrument-functions)

$(BUILD)/prof/obj/%.o: src/%.c $(LIB_HDRS)
	@mkdir -p $(dir $@)
	$(HOSTCC) $(CFLAGS) $(INSTRUMENT) -c $< -o $@

$(BUILD)/test_limits: tests/test_limits.c $(HELPERS) $(PROF_OBJS)
	$(HOSTCC) $(CFLAGS) $(filter %.c %.o,$^) -o $@

$(BUILD)/san/test_%: tests/test_%.c $(HELPERS) $(SAN_OBJS)
	$(HOSTCC) $(CFLAGS) $(SAN) $^ -o $@

# $(1): directory of the test binaries
define run_tests
	$(1)/test_unit
	$(1)/test_crc32c $(SEED)
	$(1)/test_csum $(SEED)
	$(1)/test_files
	$(1)/test_faults
	$(1)/test_runs
	$(1)/test_grow $(SEED)
	$(1)/test_fsmodel $(SEED) $(FS_OPS)
	$(1)/test_model $(SEED) $(OPS)
	$(1)/test_crash $(SEED) $(CRASH_OPS)
	$(1)/test_corrupt $(SEED) $(CASES)
	$(1)/test_enospc $(SEED) $(ROUNDS)
	$(1)/test_ioerr $(SEED) $(FAULT_RUNS)
	$(1)/test_repair $(SEED)
	$(1)/test_limits $(SEED)
	$(1)/test_full $(SEED)
	$(1)/test_golden $(GOLDEN)
	$(1)/test_wbuf
	$(1)/test_delayed $(SEED)
endef

# The same random tests on volumes made without data checksums.
define run_without_checksums
	SENFS_TEST_NO_CSUM=1 $(1)/test_fsmodel $(SEED) $(FS_OPS)
	SENFS_TEST_NO_CSUM=1 $(1)/test_crash $(SEED) $(CRASH_OPS)
	SENFS_TEST_NO_CSUM=1 $(1)/test_enospc $(SEED) $(ROUNDS)
	SENFS_TEST_NO_CSUM=1 $(1)/test_ioerr $(SEED) $(FAULT_RUNS)
endef

# ... and with the smallest node cache (64 nodes) and dirty cap (8 nodes) the library accepts.
define run_min_cache
	SENFS_TEST_MIN_CACHE=1 $(1)/test_fsmodel $(SEED) $(FS_OPS)
	SENFS_TEST_MIN_CACHE=1 $(1)/test_model $(SEED) $(OPS)
	SENFS_TEST_MIN_CACHE=1 $(1)/test_crash $(SEED) $(CRASH_OPS)
	SENFS_TEST_MIN_CACHE=1 $(1)/test_enospc $(SEED) $(ROUNDS)
endef

# ... and with a device that takes one block per call (the other runs use the longest runs).
define run_single_blocks
	SENFS_TEST_MAX_BLOCKS=1 $(1)/test_fsmodel $(SEED) $(FS_OPS)
	SENFS_TEST_MAX_BLOCKS=1 $(1)/test_crash $(SEED) $(CRASH_OPS)
	SENFS_TEST_MAX_BLOCKS=1 $(1)/test_ioerr $(SEED) $(FAULT_RUNS)
endef

# ... and the tests that work with files again with a write buffer: one of the size a driver gives, one of a
# single slot of two blocks, and one with the smallest node cache.
define run_with_buffer
	SENFS_TEST_WBUF=524288 $(1)/test_files
	SENFS_TEST_WBUF=524288 $(1)/test_faults
	SENFS_TEST_WBUF=524288 $(1)/test_fsmodel $(SEED) $(FS_OPS)
	SENFS_TEST_WBUF=524288 $(1)/test_crash $(SEED) $(CRASH_OPS)
	SENFS_TEST_WBUF=524288 $(1)/test_corrupt $(SEED) $(CASES)
	SENFS_TEST_WBUF=524288 $(1)/test_enospc $(SEED) $(ROUNDS)
	SENFS_TEST_WBUF=524288 $(1)/test_ioerr $(SEED) $(FAULT_RUNS)
	SENFS_TEST_WBUF=524288 $(1)/test_repair $(SEED)
	SENFS_TEST_WBUF=524288 $(1)/test_full $(SEED)
	SENFS_TEST_WBUF=8192 $(1)/test_fsmodel $(SEED) $(FS_OPS)
	SENFS_TEST_WBUF=8192 $(1)/test_crash $(SEED) $(CRASH_OPS)
	SENFS_TEST_WBUF=8192 $(1)/test_enospc $(SEED) $(ROUNDS)
	SENFS_TEST_WBUF=8192 $(1)/test_ioerr $(SEED) $(FAULT_RUNS)
	SENFS_TEST_WBUF=131072 SENFS_TEST_MIN_CACHE=1 $(1)/test_fsmodel $(SEED) $(FS_OPS)
	SENFS_TEST_WBUF=131072 SENFS_TEST_MIN_CACHE=1 $(1)/test_crash $(SEED) $(CRASH_OPS)
	SENFS_TEST_WBUF=131072 SENFS_TEST_NO_CSUM=1 $(1)/test_crash $(SEED) $(CRASH_OPS)
endef

# On an ARM64 build machine also the library as a kernel builds it: both checksum versions behind the switch
# (every processor that runs this has the instructions, or the run stops with an illegal instruction). An
# x86-64 build machine needs no second build: its plain build already holds both.
ifneq ($(filter arm64 aarch64,$(shell uname -m)),)
SWITCH_TEST := $(BUILD)/switch/test_crc32c
endif

$(BUILD)/switch/test_crc32c: tests/test_crc32c.c $(HELPERS) $(LIB_SRCS) $(LIB_HDRS)
	@mkdir -p $(dir $@)
	$(HOSTCC) $(CFLAGS) -march=armv8-a+nocrc $(filter %.c,$(filter-out tests/test_crc32c.c,$^)) tests/test_crc32c.c -o $@

test: all freestanding test-tool $(SWITCH_TEST)
	$(if $(SWITCH_TEST),$(SWITCH_TEST) $(SEED))
	$(call run_tests,$(BUILD))
	$(call run_tests,$(BUILD)/san)
	$(call run_without_checksums,$(BUILD))
	$(call run_min_cache,$(BUILD))
	$(call run_single_blocks,$(BUILD))
	$(call run_with_buffer,$(BUILD))
	$(call run_with_buffer,$(BUILD)/san)
	@echo "senfs: all tests passed"

# Rewrites the golden image. Only for a new format version: an existing golden file must never change.
golden: $(BUILD)/test_golden
	$(BUILD)/test_golden --generate $(GOLDEN)

# The library compiled freestanding, and the list of what it imports (freestanding/check.sh).
freestanding:
	sh tests/freestanding/check.sh $(HOSTCC) $(BUILD)/free $(LIB_SRCS)

# Not a test: prints what data checksums cost (docs/senfs-design.md section 10).
$(BUILD)/measure: tests/measure.c $(HELPERS) $(LIB_OBJS)
	$(HOSTCC) $(CFLAGS) $^ -o $@

measure: $(BUILD)/measure
	$(BUILD)/measure

# Not a test: what small appends cost in device commands.
$(BUILD)/bench_write: tests/bench_write.c $(HELPERS) $(LIB_OBJS)
	$(HOSTCC) $(CFLAGS) $^ -o $@

bench-write: $(BUILD)/bench_write
	$(BUILD)/bench_write

clean:
	rm -rf $(BUILD)

.PHONY: all tool test test-tool golden measure bench-write freestanding clean

# Keep the object files between runs.
.SECONDARY:
