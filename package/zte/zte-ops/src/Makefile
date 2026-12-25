# SPDX-License-Identifier: GPL-2.0-only
CC ?= gcc
LD_CC ?= $(CC)
CFLAGS ?= -O2

override CFLAGS += -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Werror -ffunction-sections -fdata-sections
override LDFLAGS += -Wl,--gc-sections

OPS_OBJS := \
	ops_main.o \
	ops_flow.o \
	ops_usage.o \
	ops_fiber.o \
	ops_bundle.o \
	ops_policy.o

all: zte-ops

zte-ops: $(OPS_OBJS)
	$(LD_CC) $(LDFLAGS) -o $@ $(OPS_OBJS) -lztecore -lubus -lubox -lm

%.o: %.c ops_common.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -c -o $@ $<

clean:
	rm -f *.o zte-ops

.PHONY: all clean
