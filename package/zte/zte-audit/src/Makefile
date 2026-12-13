# SPDX-License-Identifier: GPL-2.0-only
#
# zte-auditd - ZWRT network behaviour audit daemon (P1)
#
# The package Makefile passes the OpenWrt target toolchain, TARGET_CFLAGS,
# TARGET_CPPFLAGS and TARGET_LDFLAGS.  No libcrypto dependency for P1 (QUIC
# payload decryption is enabled for the QUIC v1/v2 Initial decoder).

CC ?= gcc
CFLAGS ?= -O2

override CFLAGS += -std=c11 -D_GNU_SOURCE -pthread \
	-fno-omit-frame-pointer -ffunction-sections -fdata-sections \
	-Wall -Wextra
override LDFLAGS += -Wl,--gc-sections

# Production image: no built-in self test (audit_selftest.c is ~4 kLOC and
# roughly doubles the binary).  Field/host test builds pass
# ZTE_AUDIT_SELFTEST=1 to link it and enable "zte-auditd --selftest".
SRCS := audit_core.c audit_rpc.c audit_sqm.c \
	quic_initial.c quic_assoc.c audit_persist.c zte_auditd.c
ifeq ($(ZTE_AUDIT_SELFTEST),1)
SRCS += audit_selftest.c
override CFLAGS += -DZTE_AUDIT_SELFTEST
endif
OBJS := $(SRCS:.c=.o)
HDRS := audit_core.h audit_rpc.h audit_selftest.h audit_sqm.h \
	quic_initial.h quic_assoc.h quic_kat.h audit_persist.h zte_audit_uapi.h
# libjson-c: read-only parsing of "sqm-npu-ctl mac-snap|status" JSON (task-32)
# libcrypto: QUIC Initial SNI decryption (P2-c, report 16)
LDLIBS := -lubus -lubox -lblobmsg_json -ljson-c -luci -lcrypto

all: zte-auditd

zte-auditd: $(OBJS) $(HDRS)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS) -pthread

%.o: %.c $(HDRS)
	$(CC) $(CFLAGS) $(CPPFLAGS) -c -o $@ $<

clean:
	rm -f $(OBJS) zte-auditd

.PHONY: all clean
