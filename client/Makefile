ROOT := ..
include $(ROOT)/config.mk

SRCS := $(wildcard *.c)
OBJS := $(SRCS:.c=.o)

.PHONY: all clean
all: $(BIN)/client

$(BIN)/client: $(OBJS) $(LIBCOMMON)
	@mkdir -p $(BIN)
	$(CC) $(LDFLAGS) $^ -o $@ $(LDLIBS)

%.o: %.c $(wildcard *.h) $(wildcard $(ROOT)/common/*.h)
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f *.o
