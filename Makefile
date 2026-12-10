CC ?= cc
CFLAGS ?= -O2 -g
CFLAGS += -std=c99 -Wall -Wextra -Wformat=2
OUTPUT ?= build/debug-box

.PHONY: all
all: $(OUTPUT)

$(OUTPUT): server.c can.c can.h can_diag.c can_diag.h serial.c serial.h net.c net.h box_status.c box_status.h wifi.c wifi.h Makefile
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(LDFLAGS) -pthread -o $@ server.c can.c can_diag.c serial.c net.c box_status.c wifi.c $(LDLIBS)
