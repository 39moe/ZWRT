/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * quic_initial.h - reusable QUIC v1/v2 Initial -> TLS ClientHello -> SNI
 * decoder for the ZWRT network-behaviour audit daemon (P2 prototype).
 *
 * Scope: decrypt *client* Initial packets only.  QUIC Initial keys are
 * derived publicly from the version salt and the packet Destination
 * Connection ID (RFC 9001 5.2 / RFC 9369 3.3), therefore no connection state
 * and no secrets are needed.  The TLS ClientHello inside the CRYPTO frames is
 * parsed to extract the SNI (server_name extension) and ALPN.
 *
 * Dependencies: libcrypto (OpenSSL 1.1.1+/3.x) for HKDF-HMAC-SHA256,
 * AES-128-ECB (header protection) and AES-128-GCM (payload).
 *
 * Typical daemon usage, one struct qi_stream per new UDP/443 flow:
 *
 *     struct qi_stream st;
 *     struct qi_ch ch;
 *     qi_stream_init(&st);
 *     // for each sampled datagram of the flow (first 1..4):
 *     int rc = qi_stream_feed(&st, payload, payload_len, &ch);
 *     if (rc == 1) -> SNI available: audit record domain=ch.sni, engine=quic
 *     if (rc == 0) -> need one more Initial packet (large PQ/ECH ClientHello)
 *     if (rc < 0)  -> not QUIC / unsupported version / truncated: degrade
 *
 * Memory: sizeof(struct qi_stream) is ~9.3 KiB (8 KiB CRYPTO buffer + 1 KiB
 * valid bitmap).  It is only needed while the handshake is being observed and
 * should be pooled/LRU-limited by the caller (see report 13-quic-initial.md).
 */
#ifndef QUIC_INITIAL_H
#define QUIC_INITIAL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define QI_VERSION_V1 0x00000001u
#define QI_VERSION_V2 0x6B3343CFu

#define QI_MAX_CID      20
#define QI_MAX_SNI      256
#define QI_MAX_ALPN     64
#define QI_MAX_CRYPTO   8192
#define QI_MAX_SEGS     8
#define QI_MAX_PACKETS  8
#define QI_PKT_MAX      1600

/* One set of Initial packet-protection keys (RFC 9001 5.1). */
struct qi_keys {
	uint8_t key[16];	/* AES-128-GCM key       */
	uint8_t iv[12];		/* AEAD IV               */
	uint8_t hp[16];		/* AES-128-ECB HP key    */
};

/* Status codes. */
enum qi_status {
	QI_OK = 0,
	QI_ERR_PARSE = -1,	/* malformed long header            */
	QI_ERR_VERSION = -2,	/* not QUIC v1/v2                   */
	QI_ERR_NOT_INITIAL = -3,/* long header but not Initial type */
	QI_ERR_TRUNCATED = -4,	/* packet shorter than declared     */
	QI_ERR_DECRYPT = -5,	/* AES-GCM auth failed              */
	QI_ERR_ARG = -6,	/* bad caller argument              */
	QI_ERR_TOOMANY = -7,	/* too many packets/segments        */
};

const char *qi_status_str(int status);

/* HKDF-Extract + HKDF-Expand-Label client initial key derivation. */
int qi_derive_initial_keys(uint32_t version, const uint8_t *dcid,
			   size_t dcid_len, struct qi_keys *out);

/* One CRYPTO segment found in a decrypted Initial. */
struct qi_crypto_seg {
	uint32_t offset;
	uint32_t len;
	const uint8_t *data;
};

/* One decrypted Initial packet. */
struct qi_pkt {
	uint32_t version;
	uint64_t pn;
	uint8_t dcid_len;
	uint8_t scid_len;
	uint8_t dcid[QI_MAX_CID];
	uint8_t scid[QI_MAX_CID];
	uint8_t *plain;		/* decrypted frames, points into scratch */
	size_t plain_len;
	size_t nsegs;
	struct qi_crypto_seg segs[QI_MAX_SEGS];
};

/*
 * Decrypt one client Initial packet.
 *   scratch/scratch_len: caller buffer >= QI_PKT_MAX bytes (plaintext target).
 * Returns QI_OK and fills *out, or a negative qi_status.
 * Note: the packet must be complete (AEAD tag included); a truncated sample
 * cannot authenticate and returns QI_ERR_TRUNCATED/QI_ERR_DECRYPT.
 */
int qi_decrypt_initial(const uint8_t *pkt, size_t len,
		       uint8_t *scratch, size_t scratch_len,
		       struct qi_pkt *out);

/*
 * Same as qi_decrypt_initial() but reuses previously derived keys.  For a
 * flow whose ClientHello spans 2..4 Initial packets the keys are identical
 * (same DCID), so the daemon should derive once per flow and pass the cached
 * keys for the following packets (saves the HKDF cost, which dominates).
 */
int qi_decrypt_initial_with_keys(const uint8_t *pkt, size_t len,
				 const struct qi_keys *keys,
				 struct qi_keys *derived_out,
				 uint8_t *scratch, size_t scratch_len,
				 struct qi_pkt *out);

/* Parsed TLS ClientHello. Strings are NUL terminated and lower-cased for SNI. */
struct qi_ch {
	char sni[QI_MAX_SNI];
	char alpn[QI_MAX_ALPN];
	uint16_t tls_version;	/* legacy_version, e.g. 0x0303 */
	uint8_t has_ch;
	uint8_t partial;	/* handshake message was truncated in stream */
	uint8_t ech;		/* encrypted_client_hello (0xfe0d) present */
	uint8_t reserved;
	uint32_t extensions;	/* number of extensions visited */
};

/*
 * Parse the TLS handshake stream carried in QUIC CRYPTO frames (no TLS record
 * layer, RFC 9001 4.1.3).  Tolerates a truncated ClientHello: extensions are
 * visited while bytes are available, so SNI can be returned from the first
 * Initial even when a large PQ key_share precedes it only if it appears in the
 * available prefix.  Returns QI_OK if a ClientHello was found (check
 * ch->sni[0] and ch->partial), QI_ERR_PARSE otherwise.
 */
int qi_parse_client_hello(const uint8_t *data, size_t len, struct qi_ch *ch);

/* Per-flow CRYPTO reassembly + ClientHello/SNI state. */
struct qi_stream {
	uint8_t buf[QI_MAX_CRYPTO];
	uint8_t valid[QI_MAX_CRYPTO / 8];
	uint32_t contig;	/* bytes [0, contig) are present */
	uint32_t max_off;	/* highest offset+len observed */
	uint32_t packets;
	uint32_t version;
	uint8_t dcid_len;
	uint8_t dcid[QI_MAX_CID];
	struct qi_keys keys;	/* cached after the first packet */
	uint8_t have_keys;
};

void qi_stream_init(struct qi_stream *s);

/*
 * Feed one sampled UDP payload of the flow.
 * Returns:
 *    1  SNI found, *out filled (ch->partial tells whether the ClientHello was
 *       complete; SNI is valid either way)
 *    0  valid Initial accepted, need more packets for the ClientHello
 *   <0  not a decodable client Initial (stop feeding, degrade record)
 * The first accepted packet fixes the DCID; later packets with a different
 * DCID are rejected as QI_ERR_PARSE (Retry/connection restart).
 */
int qi_stream_feed(struct qi_stream *s, const uint8_t *pkt, size_t len,
		   struct qi_ch *out);

#ifdef __cplusplus
}
#endif

#endif /* QUIC_INITIAL_H */
