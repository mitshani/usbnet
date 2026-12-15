CC ?= gcc
CFLAGS ?= -O3 -Wall -Wextra -Werror

all: usbnet-host

usbnet-host: usbnet_host.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f usbnet-host

.PHONY: all clean
