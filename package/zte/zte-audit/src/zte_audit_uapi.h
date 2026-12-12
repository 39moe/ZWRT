/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
/*
 * zte_audit_uapi.h - userspace copy of the SQM/NPU audit uapi (ABI v4)
 *
 * Reference: CONTRACT-P1.md section 1 (contract v1) + P2-1 address extension.
 * Actual kernel copy: include/uapi/linux/zte_npu_ctl.h block appended by
 * target/linux/zte/patches-7.3/741-net-zx279133-ctl-sqm-audit-ioctl.patch.
 * The definitions below mirror that block token for token (same macro values,
 * enum values, field order and packed layout); CI is expected to diff the two
 * blocks and find no semantic difference.  Only the include guard, the
 * includes and the compile time size check are userspace specific.
 */
#ifndef _ZTE_AUDIT_UAPI_H
#define _ZTE_AUDIT_UAPI_H

#include <linux/ioctl.h>
#include <linux/types.h>

/* SQM per-flow audit ring (CONTRACT-P1 1; ioctl 0x0c..0x0e) */
#define ZTE_SQM_AUDIT_RING_MAX          4096U
#define ZTE_SQM_AUDIT_REC_SIZE          176U
#define ZTE_SQM_AUDIT_BATCH_MAX         64U
/*
 * Audit ABI version reported through struct zte_sqm_audit_info.abi_version:
 *  1 = v1 layout (143 B record, __be32 saddr/daddr, 144 B slot)
 *  2 = v2 layout (167 B record, 16 B saddr/daddr union for IPv4+IPv6,
 *                 176 B slot, 4096 * 176 = 704 KiB lazy ring)
 *  3 = v2 record/GET + P2-c QUIC Initial payload sampler (1462 B samples,
 *                 256-slot lazy ring, ZTE_SQM_AUDIT_GET_SAMPLE 0x0f)
 *  4 = current: 175 B record (+ref_seq@167, +pkts@171) for the flow-end
 *                 UPDATE records added by the hardened W32 teardown hook;
 *                 176 B slot, GET 11212 B, action 3 = UPDATE with
 *                 ref_seq = original seq, ts_ns reused as total bytes,
 *                 pkts = total packets, domain empty.
 * Userspace built against another layout gets -ENOTTY from the affected
 * ioctls; call INFO first and require abi_version == 4.
 */
#define ZTE_SQM_AUDIT_ABI_VERSION       4U

/* P2-c QUIC Initial payload sampler (ABI v3): 256 lazy slots x 1462 B */
#define ZTE_SQM_AUDIT_SAMPLE_MAX        1400U   /* payload bytes per sample */
#define ZTE_SQM_AUDIT_SAMPLE_SLOTS      256U
#define ZTE_SQM_AUDIT_SAMPLE_BATCH      8U      /* inline batch in GET_SAMPLE */

/* struct zte_sqm_audit_cfg.enable_mask */
#define ZTE_SQM_AUDIT_EN                (1U << 0)    /* master enable */
#define ZTE_SQM_AUDIT_EN_HTTP           (1U << 1)
#define ZTE_SQM_AUDIT_EN_TLS            (1U << 2)
#define ZTE_SQM_AUDIT_EN_DNS            (1U << 3)
#define ZTE_SQM_AUDIT_EN_QUIC_META      (1U << 4)
#define ZTE_SQM_AUDIT_EN_QUIC_SNI       (1U << 5)    /* P2-c payload sampler */
#define ZTE_SQM_AUDIT_MASK_ALL          0x3fU

/* struct zte_sqm_audit_rec.flags */
#define ZTE_SQM_AUDIT_F_HW_OFFLOAD      (1U << 0)
#define ZTE_SQM_AUDIT_F_IPV6_MAPPED     (1U << 1)
#define ZTE_SQM_AUDIT_F_DNS_DEDUPE      (1U << 2)

enum zte_sqm_audit_proto {
	ZTE_SQM_AUDIT_TCP = 6,
	ZTE_SQM_AUDIT_UDP = 17,
	ZTE_SQM_AUDIT_ICMP = 1,
};

enum zte_sqm_audit_engine {
	ZTE_SQM_AUDIT_ENG_NONE = 0,
	ZTE_SQM_AUDIT_ENG_HTTP = 1,
	ZTE_SQM_AUDIT_ENG_TLS = 2,
	ZTE_SQM_AUDIT_ENG_DNS = 3,
	ZTE_SQM_AUDIT_ENG_QUIC_META = 4,
	ZTE_SQM_AUDIT_ENG_UNKNOWN = 0xff,
};

enum zte_sqm_audit_action {
	ZTE_SQM_AUDIT_ACT_FORWARD = 0,
	ZTE_SQM_AUDIT_ACT_AUDIT = 1,
	ZTE_SQM_AUDIT_ACT_DROP = 2,
	ZTE_SQM_AUDIT_ACT_UPDATE = 3,	/* flow-end totals record (ABI v4) */
};

/*
 * IPv4/IPv6 address, network byte order.  For family==4 only .v4 is valid (the
 * remaining bytes are zero); for family==6 all 16 .v6 bytes are the raw
 * struct in6_addr image (network order).
 */
union zte_sqm_audit_addr {
	__be32 v4;
	__u8 v6[16];
};

struct zte_sqm_audit_rec {
	__u64 seq;              /* monotonic, unique inside the ring */
	__u64 ts_ns;            /* CLOCK_MONOTONIC, boot based */
	union zte_sqm_audit_addr saddr;  /* terminal (LAN side) */
	union zte_sqm_audit_addr daddr;  /* peer (WAN side) */
	__be16 sport, dport;
	__u8 proto;             /* enum zte_sqm_audit_proto */
	__u8 family;            /* 4 or 6, selects the union member */
	__u8 mac[6];            /* LAN side terminal MAC */
	__u8 flags;             /* bit0=hw_offload, bit1=ipv6_mapped,
							 * bit2=dns_dedupe_suppressed */
	__u8 engine;            /* enum zte_sqm_audit_engine */
	__u8 action;            /* enum zte_sqm_audit_action */
	__u16 domain_len;
	__u16 app_id;           /* OAF app_id (0 = unknown) */
	__u16 group_id;         /* POL2 group (0 = unknown, reserved for P2) */
	__u16 vlan;
	char domain[96];        /* SNI / Host / DNS QNAME, NUL, lower case */
	/*
	 * ABI v4 flow-end UPDATE records (action == ZTE_SQM_AUDIT_ACT_UPDATE):
	 *  - ref_seq : seq of the original record of this flow
	 *  - ts_ns   : reused as the flow total bytes (u64)
	 *  - pkts    : the flow total packets
	 *  - domain_len == 0 / domain all zero; tuple/mac/engine unchanged.
	 * Regular records carry 0/0 here.
	 */
	__u32 ref_seq;          /* 0 for regular records */
	__u32 pkts;             /* 0 for regular records */
} __attribute__((packed));

struct zte_sqm_audit_info {
	__u32 abi_version;      /* ZTE_SQM_AUDIT_ABI_VERSION of the kernel */
	__u32 ring_size;
	__u32 head_seq;
	__u32 min_seq;
	__u32 dropped;
	__u32 sample_slots;     /* 0 = QUIC sampler not allocated/enabled */
	__u32 sample_size;      /* sizeof(struct zte_sqm_audit_sample) */
};

struct zte_sqm_audit_get {
	__u32 since_seq;
	__u32 max_count;
	__u32 out_count;
	struct zte_sqm_audit_rec recs[ZTE_SQM_AUDIT_BATCH_MAX];
};

struct zte_sqm_audit_cfg {
	__u32 enable_mask;      /* bit0=enable,1=http,2=tls,3=dns,4=quic_meta,
				 * bit5=quic_sni (P2-c payload sampler) */
	__u32 sample_len;       /* 64..1400 (kept for compatibility) */
	__u32 quic_pkts;        /* 1..4, default 2: UDP/443 packets sampled */
	__u32 reserved;
};

/*
 * P2-c QUIC Initial payload sample (ABI v3).  For UDP/443 flows the kernel
 * copies the payload of the first cfg.quic_pkts (1..4, default 2) slowpath
 * packets so userspace can reassemble the QUIC CRYPTO stream (a PQ
 * ClientHello spans 2 Initial packets) and decrypt the Initial with libcrypto
 * to recover the SNI.
 *  - seq      : sample ring cursor (monotonic, unique)
 *  - rec_seq  : associated zte_sqm_audit_rec.seq (engine=QUIC_META)
 *  - payload_len 0 is valid (packet without payload, keeps flow ordering)
 */
struct zte_sqm_audit_sample {
	__u64 seq;              /* sample ring cursor */
	__u64 rec_seq;          /* matching zte_sqm_audit_rec.seq */
	__u32 ts_ns;            /* low 32 bits of ktime_get_ns() */
	__u16 sport, dport;     /* terminal -> peer, network order */
	__u8 proto;             /* 17 (UDP) */
	__u8 family;            /* 4 or 6 */
	__u8 saddr[16];         /* network order; family==4: v4 in first 4 B */
	__u8 daddr[16];
	__u16 payload_len;      /* 0..ZTE_SQM_AUDIT_SAMPLE_MAX */
	__u8 flags;             /* bit0=truncated (payload longer than sampled) */
	__u8 reserved;
	__u8 payload[ZTE_SQM_AUDIT_SAMPLE_MAX];
} __attribute__((packed));

struct zte_sqm_audit_sample_get {
	__u32 since_seq;        /* sample cursor: return seq >= since_seq */
	__u32 max_count;        /* clamp 1..ZTE_SQM_AUDIT_SAMPLE_BATCH */
	__u32 out_count;
	__u32 head_seq;         /* current sample ring head seq (low 32 bits) */
	__u32 dropped;          /* sample ring overwrite drops (cumulative) */
	__u32 reserved;
	struct zte_sqm_audit_sample samples[ZTE_SQM_AUDIT_SAMPLE_BATCH];
};

#define ZTE_SQM_AUDIT_INFO      _IOR('N', 0x0c, struct zte_sqm_audit_info)
#define ZTE_SQM_AUDIT_GET       _IOWR('N', 0x0d, struct zte_sqm_audit_get)
#define ZTE_SQM_AUDIT_SET       _IOW('N', 0x0e, struct zte_sqm_audit_cfg)
#define ZTE_SQM_AUDIT_GET_SAMPLE _IOWR('N', 0x0f, struct zte_sqm_audit_sample_get)

/*
 * Userspace only: ABI v3 keeps the v2 record (167 B packed, 176-byte kernel
 * slot stride) and adds the 1462-byte payload sample / 11720-byte batch.
 */
_Static_assert(sizeof(struct zte_sqm_audit_rec) == 175,
	       "zte_sqm_audit_rec must be the ABI v4 175-byte layout");
_Static_assert(sizeof(struct zte_sqm_audit_rec) <= ZTE_SQM_AUDIT_REC_SIZE,
	       "zte_sqm_audit_rec exceeds the audit uapi slot size");
_Static_assert(sizeof(struct zte_sqm_audit_info) == 28,
	       "zte_sqm_audit_info must be the ABI v3 28-byte layout");
_Static_assert(sizeof(struct zte_sqm_audit_cfg) == 16,
	       "zte_sqm_audit_cfg must be the ABI v3 16-byte layout");
_Static_assert(sizeof(struct zte_sqm_audit_sample) == 1462,
	       "zte_sqm_audit_sample must be the ABI v3 1462-byte layout");
_Static_assert(sizeof(struct zte_sqm_audit_sample_get) == 11720,
	       "zte_sqm_audit_sample_get must be the ABI v3 11720-byte layout");
_Static_assert(sizeof(struct zte_sqm_audit_get) == 11212,
	       "zte_sqm_audit_get must be the ABI v4 11212-byte layout");
_Static_assert(_IOC_SIZE(ZTE_SQM_AUDIT_INFO) == 28,
	       "ZTE_SQM_AUDIT_INFO ioctl size (ABI v3)");
_Static_assert(_IOC_SIZE(ZTE_SQM_AUDIT_GET) == 11212,
	       "ZTE_SQM_AUDIT_GET ioctl size (ABI v4)");
_Static_assert(_IOC_SIZE(ZTE_SQM_AUDIT_SET) == 16,
	       "ZTE_SQM_AUDIT_SET ioctl size (ABI v3)");
_Static_assert(_IOC_SIZE(ZTE_SQM_AUDIT_GET_SAMPLE) == 11720,
	       "ZTE_SQM_AUDIT_GET_SAMPLE ioctl size (ABI v3)");

#endif /* _ZTE_AUDIT_UAPI_H */
