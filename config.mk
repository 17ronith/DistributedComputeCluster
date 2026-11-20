CC      ?= cc
CFLAGS  := -std=gnu11 -Wall -Wextra -g -O1 -pthread -I$(ROOT)/common
LDFLAGS := -pthread
LDLIBS  :=

ifeq ($(SAN),1)
CFLAGS  += -fsanitize=address,undefined -fno-omit-frame-pointer
LDFLAGS += -fsanitize=address,undefined
endif

BIN       := $(ROOT)/bin
LIBCOMMON := $(ROOT)/common/libcommon.a