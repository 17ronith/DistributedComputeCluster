ROOT := ..
include $(ROOT)/config.mk

NET_SRCS := $(wildcard main.c transfer.c cache.c ckpt_poll.c)

ifeq ($(EXEC),stub)
EXEC_SRCS := exec_stub.c
else
-include exec.mk
ifeq ($(strip $(EXEC_SRCS)),)
$(warning worker/exec.mk not found yet: using exec_stub.c)
EXEC_SRCS := exec_stub.c
endif
endif

OBJS := $(NET_SRCS:.c=.o) $(EXEC_SRCS:.c=.o)

.PHONY: all clean
all: $(if $(wildcard main.c),$(BIN)/worker,$(OBJS))

$(BIN)/worker: $(OBJS) $(LIBCOMMON)
	@mkdir -p $(BIN)
	$(CC) $(LDFLAGS) $^ -o $@ $(LDLIBS)

%.o: %.c exec.h transfer.h cache.h ckpt_poll.h $(wildcard $(ROOT)/common/*.h)
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f *.o