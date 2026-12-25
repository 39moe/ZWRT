# SPDX-License-Identifier: GPL-2.0-only
CC ?= gcc
LD_CC ?= $(CC)
CFLAGS ?= -O2

override CFLAGS += -std=gnu11 -Wall -Wextra -ffunction-sections -fdata-sections
override LDFLAGS += -Wl,--gc-sections

all: zte-ip6-mtu

zte-ip6-mtu: zte_ip6_mtu.o
	$(LD_CC) $(LDFLAGS) -o $@ $^

%.o: %.c
	$(CC) $(CFLAGS) $(CPPFLAGS) -c -o $@ $<

clean:
	rm -f *.o zte-ip6-mtu

.PHONY: all clean
