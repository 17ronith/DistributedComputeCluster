ROOT := ..
include $(ROOT)/config.mk

.PHONY: all clean
all: $(BIN)/mock_sched

$(BIN)/mock_sched: mock_sched.o $(LIBCOMMON)
	@mkdir -p $(BIN)
	$(CC) $(LDFLAGS) $^ -o $@ $(LDLIBS)

%.o: %.c $(wildcard $(ROOT)/common/*.h)
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f *.o
