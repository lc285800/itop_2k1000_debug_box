CC ?= cc
CFLAGS ?= -O2 -g
CFLAGS += -std=c99 -Wall -Wextra -Wformat=2
OUTPUT ?= build/debug-box

.PHONY: all
all: $(OUTPUT)

$(OUTPUT): server.c can.c can.h can_diag.c can_diag.h Makefile
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ server.c can.c can_diag.c $(LDLIBS)
