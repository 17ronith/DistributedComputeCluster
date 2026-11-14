ROOT := ..
include $(ROOT)/config.mk
 
SRCS := $(wildcard *.c)
OBJS := $(SRCS:.c=.o)
 
.PHONY: all clean
all: $(BIN)/scheduler
 
$(BIN)/scheduler: $(OBJS) $(LIBCOMMON)
	@mkdir -p $(BIN)
	$(CC) $(LDFLAGS) $^ -o $@ $(LDLIBS)
 
%.o: %.c scheduler.h $(wildcard $(ROOT)/common/*.h)
	$(CC) $(CFLAGS) -c $< -o $@
 
clean:
	rm -f *.o
 