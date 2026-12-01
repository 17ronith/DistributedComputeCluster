# Tests Makefile for the OSN distributed compute cluster project
# Works with both: make -C tests AND make -f tests/Makefile from project root

# Detect invocation method:
# - make -C tests: runs inside tests/, so ../config.mk exists
# - make -f tests/Makefile from project root: runs in project root, so it doesn't

# If ../config.mk exists we were run as "make -C tests". Checking for the
# file works even when the folder path has spaces in it; notdir doesn't.
ifneq ($(wildcard ../config.mk),)
    # make -C tests: we're inside tests/
    ROOT := ..
else
    # make -f tests/Makefile from project root: we're in project root
    ROOT := .
endif

include $(ROOT)/config.mk

# Test program names
TEST_NAMES := hello chatty sleeper segv fpe exit3 ignore_term infinite_loop leak writer_home timeout_test ckpt_counter lru_a lru_b lru_c

# Output directory: bin/tests/ relative to project root
BIN := $(ROOT)/bin

# Default target: build all test programs AND exec_driver
all: $(BIN)/tests $(addprefix $(BIN)/tests/,$(TEST_NAMES)) $(BIN)/exec_driver

# Create bin/tests directory
$(BIN)/tests:
	@mkdir -p $(BIN)/tests

# Build rules for each test program
# When make -C tests: source files are in current dir (tests/)
# When make -f tests/Makefile from project root: source files are in tests/
ifeq ($(ROOT),..)
    SRC_PREFIX :=
else
    SRC_PREFIX := tests/
endif

$(BIN)/tests/hello: $(SRC_PREFIX)hello.c $(LIBCOMMON)
	$(CC) $(CFLAGS) -o $@ $(SRC_PREFIX)hello.c $(LIBCOMMON) $(LDFLAGS)

$(BIN)/tests/chatty: $(SRC_PREFIX)chatty.c $(LIBCOMMON)
	$(CC) $(CFLAGS) -o $@ $(SRC_PREFIX)chatty.c $(LIBCOMMON) $(LDFLAGS)

$(BIN)/tests/sleeper: $(SRC_PREFIX)sleeper.c $(LIBCOMMON)
	$(CC) $(CFLAGS) -o $@ $(SRC_PREFIX)sleeper.c $(LIBCOMMON) $(LDFLAGS)

$(BIN)/tests/segv: $(SRC_PREFIX)segv.c $(LIBCOMMON)
	$(CC) $(CFLAGS) -o $@ $(SRC_PREFIX)segv.c $(LIBCOMMON) $(LDFLAGS)

$(BIN)/tests/fpe: $(SRC_PREFIX)fpe.c $(LIBCOMMON)
	$(CC) $(CFLAGS) -o $@ $(SRC_PREFIX)fpe.c $(LIBCOMMON) $(LDFLAGS)

$(BIN)/tests/exit3: $(SRC_PREFIX)exit3.c $(LIBCOMMON)
	$(CC) $(CFLAGS) -o $@ $(SRC_PREFIX)exit3.c $(LIBCOMMON) $(LDFLAGS)

$(BIN)/tests/ignore_term: $(SRC_PREFIX)ignore_term.c $(LIBCOMMON)
	$(CC) $(CFLAGS) -o $@ $(SRC_PREFIX)ignore_term.c $(LIBCOMMON) $(LDFLAGS)

$(BIN)/tests/infinite_loop: $(SRC_PREFIX)infinite_loop.c $(LIBCOMMON)
	$(CC) $(CFLAGS) -o $@ $(SRC_PREFIX)infinite_loop.c $(LIBCOMMON) $(LDFLAGS)

$(BIN)/tests/leak: $(SRC_PREFIX)leak.c $(LIBCOMMON)
	$(CC) $(CFLAGS) -o $@ $(SRC_PREFIX)leak.c $(LIBCOMMON) $(LDFLAGS)

$(BIN)/tests/writer_home: $(SRC_PREFIX)writer_home.c $(LIBCOMMON)
	$(CC) $(CFLAGS) -o $@ $(SRC_PREFIX)writer_home.c $(LIBCOMMON) $(LDFLAGS)

$(BIN)/tests/timeout_test: $(SRC_PREFIX)timeout_test.c $(LIBCOMMON)
	$(CC) $(CFLAGS) -o $@ $(SRC_PREFIX)timeout_test.c $(LIBCOMMON) $(LDFLAGS)

$(BIN)/tests/ckpt_counter: $(SRC_PREFIX)ckpt_counter.c $(LIBCOMMON)
	$(CC) $(CFLAGS) -o $@ $(SRC_PREFIX)ckpt_counter.c $(LIBCOMMON) $(LDFLAGS)

$(BIN)/tests/lru_a: $(SRC_PREFIX)lru_a.c $(LIBCOMMON)
	$(CC) $(CFLAGS) -o $@ $(SRC_PREFIX)lru_a.c $(LIBCOMMON) $(LDFLAGS)

$(BIN)/tests/lru_b: $(SRC_PREFIX)lru_b.c $(LIBCOMMON)
	$(CC) $(CFLAGS) -o $@ $(SRC_PREFIX)lru_b.c $(LIBCOMMON) $(LDFLAGS)

$(BIN)/tests/lru_c: $(SRC_PREFIX)lru_c.c $(LIBCOMMON)
	$(CC) $(CFLAGS) -o $@ $(SRC_PREFIX)lru_c.c $(LIBCOMMON) $(LDFLAGS)

# Build exec_driver from ../worker/exec_driver.c + EXEC_SRCS from ../worker/exec.mk
-include ../worker/exec.mk

EXEC_DRIVER_SRCS := $(addprefix ../worker/,$(EXEC_SRCS))

$(BIN)/exec_driver: ../worker/exec_driver.c $(EXEC_DRIVER_SRCS) $(LIBCOMMON)
	$(CC) $(CFLAGS) -o $@ ../worker/exec_driver.c $(EXEC_DRIVER_SRCS) $(LIBCOMMON) $(LDFLAGS)

# Clean target: remove all built test binaries
clean:
	rm -f $(addprefix $(BIN)/tests/,$(TEST_NAMES))
	rm -f $(BIN)/exec_driver

# Run all suites in one shell so the make target has one child to wait for.
test:
	@set -e; \
	  sh exec_checks.sh; \
	  sh client_checks.sh; \
	  python3 mock_client_checks.py

.PHONY: all clean test