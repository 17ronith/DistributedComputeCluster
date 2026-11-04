ROOT := ..
include $(ROOT)/config.mk

SRCS := $(wildcard *.c)
OBJS := $(SRCS:.c=.o)

.PHONY: all clean
all: libcommon.a

libcommon.a: $(OBJS)
	$(AR) rcs $@ $^

%.o: %.c $(wildcard *.h)
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f *.o libcommon.a