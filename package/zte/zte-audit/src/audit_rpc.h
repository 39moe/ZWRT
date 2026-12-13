/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * audit_rpc.h - ubus/blobmsg argument parsing and replay helpers
 *
 * This layer depends on libubox (blobmsg) but not on libubus, so the exact
 * parsing/validation logic used by the ubus methods can be unit tested on a
 * build host with the package self-test build option.
 *
 * Methods (contract CONTRACT-P1.md section 3):
 *   status      - no arguments
 *   list        - {"since_seq":u32,"offset":u32,"limit":u32<=200,
 *                  "filter":{"q","mac","ip","app","group","engine","from","to"}}
 *   devices     - no arguments
 *   export      - same as list (offset/limit ignored)
 *   clear       - no arguments
 *   rename      - {"mac":"aa:bb:cc:dd:ee:ff","name":"..."}
 *   config_get  - no arguments
 *   config_set  - any subset of the /etc/config/zte-audit options
 */
#ifndef ZTE_AUDIT_RPC_H
#define ZTE_AUDIT_RPC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <libubox/blobmsg.h>

#include "audit_core.h"

/* Bits for zam_rpc_parse_config()'s *changed. */
#define ZAM_CFG_KEY_ENABLED		(1u << 0)
#define ZAM_CFG_KEY_SAMPLE_LEN		(1u << 1)
#define ZAM_CFG_KEY_POLL_MS		(1u << 2)
#define ZAM_CFG_KEY_RING_SIZE		(1u << 3)
#define ZAM_CFG_KEY_MASK_MAC		(1u << 4)
#define ZAM_CFG_KEY_MASK_IP		(1u << 5)
#define ZAM_CFG_KEY_DNS_DEDUPE_SEC	(1u << 6)
#define ZAM_CFG_KEY_HTTP		(1u << 7)
#define ZAM_CFG_KEY_TLS			(1u << 8)
#define ZAM_CFG_KEY_DNS			(1u << 9)
#define ZAM_CFG_KEY_QUIC_META		(1u << 10)
#define ZAM_CFG_KEY_QUIC		(1u << 11)	/* Initial SNI decrypt */
#define ZAM_CFG_KEY_PERSIST		(1u << 12)
#define ZAM_CFG_KEY_RETAIN_DAYS		(1u << 13)
#define ZAM_CFG_KEY_MAX_MB		(1u << 14)
#define ZAM_CFG_KEY_ENGINE_MASK		(ZAM_CFG_KEY_ENABLED | ZAM_CFG_KEY_HTTP | \
					 ZAM_CFG_KEY_TLS | ZAM_CFG_KEY_DNS | \
					 ZAM_CFG_KEY_QUIC_META | \
					 ZAM_CFG_KEY_QUIC | \
					 ZAM_CFG_KEY_SAMPLE_LEN)

/* Parse a list/export request.  Returns 0 on success, -1 on invalid input. */
int zam_rpc_parse_query(struct blob_attr *msg, bool for_export,
			struct zam_query *q);

/* Parse a rank request: {"limit":N} (default 10, clamped 1..50) plus optional
 * "from"/"to" YYYY-MM-DD bounds.  Both bounds must be present together and
 * from <= to; invalid dates/ranges return -1.  Empty strings = no range. */
int zam_rpc_parse_rank(struct blob_attr *msg, uint32_t *limit, char *from,
		       size_t from_len, char *to, size_t to_len);

/*
 * Apply a config_set payload on top of *cfg (which is first copied to a
 * temporary, so on error *cfg is left untouched).  *changed receives the
 * ZAM_CFG_KEY_* bits of every option present in the payload.
 */
int zam_rpc_parse_config(struct blob_attr *msg, struct zam_cfg *cfg,
			 uint32_t *changed);

/* Parse {"mac":..,"name":..}; name is truncated to name_len - 1 bytes. */
int zam_rpc_parse_rename(struct blob_attr *msg, uint8_t mac[6], char *name,
			 size_t name_len);

/* Parse one textual MAC address ("aa:bb:cc:dd:ee:ff"). */
int zam_rpc_parse_mac(const char *str, uint8_t mac[6]);

/* Convert a JSON object text into typed blobmsg attributes inside b. */
bool zam_rpc_blob_from_json(struct blob_buf *b, const char *json);

/* Validate that text is a JSON object libubox can consume. */
bool zam_rpc_validate_json(const char *json);

#endif /* ZTE_AUDIT_RPC_H */
