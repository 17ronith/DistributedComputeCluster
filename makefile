SUBDIRS := common $(filter-out common,$(patsubst %/,%,$(dir $(wildcard */Makefile */makefile))))

.PHONY: all clean test $(SUBDIRS)

all: $(SUBDIRS)

$(SUBDIRS):
	$(MAKE) -C $@

# Each directory is built after common
$(filter-out common,$(SUBDIRS)): common

test: all
	@if [ -f tests/Makefile ]; then $(MAKE) -C tests test; else echo "no tests yet"; fi

clean:
	@for d in $(SUBDIRS); do $(MAKE) -C $$d clean; done
	rm -rf bin