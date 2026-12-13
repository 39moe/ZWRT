/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * quic_initial.c - QUIC v1/v2 Initial packet decoder (prototype)
 *
 * Reference:
 *   RFC 9001 5.1/5.2/5.3/5.4 (initial secrets, AEAD, header protection)
 *   RFC 9001 Appendix A (test vectors)
 *   RFC 9000 17.2 (long header), 19.6 (CRYPTO frame), 8.1 (>=1200 B datagram)
 *   RFC 9369 3.1/3.2/3.3 + Appendix A (QUIC v2)
 *   RFC 8446 7.1 (HKDF-Expand-Label), 4.1.2 (ClientHello)
 *
 * Crypto: libcrypto (OpenSSL 3.x) EVP_Q_mac("HMAC","SHA256"),
 *         EVP AES-128-ECB (header protection), EVP AES-128-GCM (payload).
 *
 * All code paths are bounded and tolerate arbitrary/garbage input; decryption
 * failures are expected for non-QUIC UDP/443 traffic and are not errors.
 */
#include "quic_initial.h"

#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/params.h>
#include <string.h>

/* ------------------------------------------------------------------ utils */

/*
 * Per-thread crypto handles.  Fetching an EVP_MAC/EVP_CIPHER implementation or
 * allocating an EVP_CIPHER_CTX costs more than the actual crypto for small
 * messages on OpenSSL 3.x, so the daemon keeps one set per worker thread and
 * resets/re-inits it for every packet (measured ~2x faster, see report).
 */
static _Thread_local EVP_MAC_CTX *qi_mac_ctx;
static _Thread_local EVP_CIPHER_CTX *qi_ecb_ctx;
static _Thread_local EVP_CIPHER_CTX *qi_gcm_ctx;

static int qi_mac_ready(void)
{
	if (!qi_mac_ctx) {
		EVP_MAC *mac = EVP_MAC_fetch(NULL, "HMAC", NULL);

		if (!mac)
			return -1;
		qi_mac_ctx = EVP_MAC_CTX_new(mac);
		EVP_MAC_free(mac);
		if (!qi_mac_ctx)
			return -1;
	}
	return 0;
}

/* One-shot HMAC-SHA256 on the per-thread MAC context. */
static int qi_hmac(const uint8_t *key, size_t key_len, const uint8_t *data,
		   size_t data_len, uint8_t out[32])
{
	static const char digest[] = "SHA256";
	OSSL_PARAM params[2];
	size_t out_len = 0;

	if (qi_mac_ready() != 0)
		return QI_ERR_DECRYPT;
	params[0] = OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST,
						     (char *)digest, 0);
	params[1] = OSSL_PARAM_construct_end();
	if (EVP_MAC_init(qi_mac_ctx, key, key_len, params) != 1)
		return QI_ERR_DECRYPT;
	if (EVP_MAC_update(qi_mac_ctx, data, data_len) != 1)
		return QI_ERR_DECRYPT;
	if (EVP_MAC_final(qi_mac_ctx, out, &out_len, 32) != 1 || out_len != 32)
		return QI_ERR_DECRYPT;
	return QI_OK;
}

static uint16_t qi_be16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t qi_be24(const uint8_t *p)
{
	return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
}

static uint32_t qi_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | p[3];
}

/* QUIC variable-length integer (RFC 9000 16). */
static int qi_varint(const uint8_t *p, size_t len, size_t *off, uint64_t *val)
{
	size_t o = *off;
	uint8_t b;
	size_t n, i;
	uint64_t v;

	if (o >= len)
		return QI_ERR_PARSE;
	b = p[o];
	n = (size_t)1 << (b >> 6);
	if (o + n > len)
		return QI_ERR_PARSE;
	v = b & 0x3f;
	for (i = 1; i < n; i++)
		v = (v << 8) | p[o + i];
	*off = o + n;
	*val = v;
	return QI_OK;
}

static void qi_hex(const uint8_t *p, size_t n, char *out, size_t outsz)
{
	static const char h[] = "0123456789abcdef";
	size_t i;

	if (!outsz)
		return;
	if (n * 2 + 1 > outsz)
		n = (outsz - 1) / 2;
	for (i = 0; i < n; i++) {
		out[2 * i] = h[p[i] >> 4];
		out[2 * i + 1] = h[p[i] & 0xf];
	}
	out[2 * n] = '\0';
}

const char *qi_status_str(int status)
{
	switch (status) {
	case QI_OK: return "ok";
	case QI_ERR_PARSE: return "parse-error";
	case QI_ERR_VERSION: return "unsupported-version";
	case QI_ERR_NOT_INITIAL: return "not-initial";
	case QI_ERR_TRUNCATED: return "truncated";
	case QI_ERR_DECRYPT: return "aead-fail";
	case QI_ERR_ARG: return "bad-arg";
	case QI_ERR_TOOMANY: return "too-many-packets";
	default: return "unknown";
	}
}

/* ------------------------------------------------------------------- HKDF */

/* RFC 5869 HKDF-Extract with SHA-256. */
static int qi_hkdf_extract(const uint8_t *salt, size_t salt_len,
			   const uint8_t *ikm, size_t ikm_len, uint8_t out[32])
{
	return qi_hmac(salt, salt_len, ikm, ikm_len, out);
}

/* RFC 5869 HKDF-Expand with SHA-256 (output <= 32 bytes needs one block). */
static int qi_hkdf_expand(const uint8_t prk[32], const uint8_t *info,
			  size_t info_len, uint8_t *out, size_t out_len)
{
	uint8_t t[32];
	size_t t_len = 0, done = 0;
	uint8_t ctr = 1;
	int rc;

	while (done < out_len) {
		uint8_t buf[32 + 64 + 1];
		size_t blen = 0;
		size_t chunk = out_len - done;

		if (chunk > 32)
			chunk = 32;
		if (info_len + 1 > sizeof(buf) - t_len)
			return QI_ERR_ARG;
		if (t_len)
			memcpy(buf, t, t_len);
		if (info_len)
			memcpy(buf + t_len, info, info_len);
		blen = t_len + info_len;
		buf[blen++] = ctr;
		rc = qi_hmac(prk, 32, buf, blen, t);
		if (rc != QI_OK)
			return rc;
		t_len = 32;
		memcpy(out + done, t, chunk);
		done += chunk;
		ctr++;
	}
	rc = QI_OK;
	return rc;
}

/* RFC 8446 7.1: HKDF-Expand-Label(secret, label, context, length). */
static int qi_expand_label(const uint8_t secret[32], const char *label,
			   const uint8_t *ctx, size_t ctx_len,
			   uint8_t *out, size_t out_len)
{
	uint8_t info[2 + 1 + 255 + 1];
	size_t label_len = strlen(label);
	size_t full_len, n = 0;

	if (label_len > 249 || ctx_len > 255 || out_len > 255)
		return QI_ERR_ARG;
	info[n++] = (uint8_t)(out_len >> 8);
	info[n++] = (uint8_t)(out_len & 0xff);
	full_len = 6 + label_len;	/* "tls13 " + label */
	info[n++] = (uint8_t)full_len;
	memcpy(info + n, "tls13 ", 6);
	n += 6;
	memcpy(info + n, label, label_len);
	n += label_len;
	info[n++] = (uint8_t)ctx_len;
	if (ctx_len) {
		memcpy(info + n, ctx, ctx_len);
		n += ctx_len;
	}
	return qi_hkdf_expand(secret, info, n, out, out_len);
}

/* Salt/label tables: RFC 9001 5.2 + RFC 9369 3.3.1/3.3.2. */
struct qi_vspec {
	uint32_t version;
	uint8_t initial_type;
	uint8_t salt[20];
	const char *key_label;
	const char *iv_label;
	const char *hp_label;
};

static const struct qi_vspec qi_versions[] = {
	{
		QI_VERSION_V1, 0,
		{ 0x38, 0x76, 0x2c, 0xf7, 0xf5, 0x59, 0x34, 0xb3, 0x4d, 0x17,
		  0x9a, 0xe6, 0xa4, 0xc8, 0x0c, 0xad, 0xcc, 0xbb, 0x7f, 0x0a },
		"quic key", "quic iv", "quic hp",
	},
	{
		QI_VERSION_V2, 1,
		{ 0x0d, 0xed, 0xe3, 0xde, 0xf7, 0x00, 0xa6, 0xdb, 0x81, 0x93,
		  0x81, 0xbe, 0x6e, 0x26, 0x9d, 0xcb, 0xf9, 0xbd, 0x2e, 0xd9 },
		"quicv2 key", "quicv2 iv", "quicv2 hp",
	},
};

static const struct qi_vspec *qi_spec(uint32_t version)
{
	size_t i;

	for (i = 0; i < sizeof(qi_versions) / sizeof(qi_versions[0]); i++)
		if (qi_versions[i].version == version)
			return &qi_versions[i];
	return NULL;
}

int qi_derive_initial_keys(uint32_t version, const uint8_t *dcid,
			   size_t dcid_len, struct qi_keys *out)
{
	const struct qi_vspec *vs = qi_spec(version);
	uint8_t init[32], csec[32];
	int rc;

	if (!vs || !out || (dcid_len && !dcid) || dcid_len > QI_MAX_CID)
		return QI_ERR_ARG;
	rc = qi_hkdf_extract(vs->salt, sizeof(vs->salt), dcid, dcid_len, init);
	if (rc != QI_OK)
		return rc;
	rc = qi_expand_label(init, "client in", NULL, 0, csec, 32);
	if (rc != QI_OK)
		return rc;
	rc = qi_expand_label(csec, vs->key_label, NULL, 0, out->key, 16);
	if (rc != QI_OK)
		return rc;
	rc = qi_expand_label(csec, vs->iv_label, NULL, 0, out->iv, 12);
	if (rc != QI_OK)
		return rc;
	return qi_expand_label(csec, vs->hp_label, NULL, 0, out->hp, 16);
}

/* ------------------------------------------------------------- crypto ops */

static int qi_aes_ecb(const uint8_t key[16], const uint8_t in[16],
		      uint8_t out[16])
{
	int n = 0;

	if (!qi_ecb_ctx) {
		qi_ecb_ctx = EVP_CIPHER_CTX_new();
		if (!qi_ecb_ctx)
			return QI_ERR_ARG;
	}
	EVP_CIPHER_CTX_reset(qi_ecb_ctx);
	if (EVP_EncryptInit_ex(qi_ecb_ctx, EVP_aes_128_ecb(), NULL, key,
			       NULL) != 1)
		return QI_ERR_DECRYPT;
	EVP_CIPHER_CTX_set_padding(qi_ecb_ctx, 0);
	if (EVP_EncryptUpdate(qi_ecb_ctx, out, &n, in, 16) != 1 || n != 16)
		return QI_ERR_DECRYPT;
	return QI_OK;
}

static int qi_aes_gcm_decrypt(const uint8_t key[16], const uint8_t iv[12],
			      const uint8_t *aad, size_t aad_len,
			      const uint8_t *ct, size_t ct_len,
			      const uint8_t tag[16], uint8_t *pt)
{
	int n = 0, f = 0;

	if (!qi_gcm_ctx) {
		qi_gcm_ctx = EVP_CIPHER_CTX_new();
		if (!qi_gcm_ctx)
			return QI_ERR_ARG;
	}
	EVP_CIPHER_CTX_reset(qi_gcm_ctx);
	if (EVP_DecryptInit_ex(qi_gcm_ctx, EVP_aes_128_gcm(), NULL, NULL,
			       NULL) != 1)
		return QI_ERR_DECRYPT;
	if (EVP_CIPHER_CTX_ctrl(qi_gcm_ctx, EVP_CTRL_GCM_SET_IVLEN, 12,
				NULL) != 1)
		return QI_ERR_DECRYPT;
	if (EVP_DecryptInit_ex(qi_gcm_ctx, NULL, NULL, key, iv) != 1)
		return QI_ERR_DECRYPT;
	if (aad_len &&
	    EVP_DecryptUpdate(qi_gcm_ctx, NULL, &n, aad, (int)aad_len) != 1)
		return QI_ERR_DECRYPT;
	if (ct_len &&
	    EVP_DecryptUpdate(qi_gcm_ctx, pt, &n, ct, (int)ct_len) != 1)
		return QI_ERR_DECRYPT;
	f = (int)ct_len;
	if (EVP_CIPHER_CTX_ctrl(qi_gcm_ctx, EVP_CTRL_GCM_SET_TAG, 16,
				(void *)tag) != 1)
		return QI_ERR_DECRYPT;
	if (EVP_DecryptFinal_ex(qi_gcm_ctx, pt + f, &n) != 1)
		return QI_ERR_DECRYPT;
	return QI_OK;
}

/* -------------------------------------------------------------- packet IO */

struct qi_hdr {
	uint32_t version;
	const struct qi_vspec *vs;
	uint8_t type;
	uint8_t dcid_len;
	uint8_t dcid[QI_MAX_CID];
	uint8_t scid_len;
	uint8_t scid[QI_MAX_CID];
	size_t pn_off;
	uint64_t pkt_len;
};

static int qi_parse_long_header(const uint8_t *pkt, size_t len,
				struct qi_hdr *h)
{
	size_t off = 5;
	uint64_t token_len, pkt_len;

	if (!pkt || len < 7 || !(pkt[0] & 0x80))
		return QI_ERR_PARSE;
	h->version = qi_be32(pkt + 1);
	h->vs = qi_spec(h->version);
	if (!h->vs)
		return QI_ERR_VERSION;
	h->type = (uint8_t)((pkt[0] >> 4) & 0x03);
	if (h->type != h->vs->initial_type)
		return QI_ERR_NOT_INITIAL;
	h->dcid_len = pkt[off++];
	if (h->dcid_len > QI_MAX_CID || off + h->dcid_len > len)
		return QI_ERR_PARSE;
	memcpy(h->dcid, pkt + off, h->dcid_len);
	off += h->dcid_len;
	if (off >= len)
		return QI_ERR_PARSE;
	h->scid_len = pkt[off++];
	if (h->scid_len > QI_MAX_CID || off + h->scid_len > len)
		return QI_ERR_PARSE;
	memcpy(h->scid, pkt + off, h->scid_len);
	off += h->scid_len;
	if (qi_varint(pkt, len, &off, &token_len) != QI_OK)
		return QI_ERR_PARSE;
	if (token_len > len || off + token_len > len)
		return QI_ERR_PARSE;
	off += (size_t)token_len;
	if (qi_varint(pkt, len, &off, &pkt_len) != QI_OK)
		return QI_ERR_PARSE;
	h->pn_off = off;
	h->pkt_len = pkt_len;
	if (pkt_len < 20 || h->pn_off + pkt_len > len)
		return QI_ERR_TRUNCATED;
	return QI_OK;
}

static int qi_parse_frames(struct qi_pkt *p)
{
	size_t off = 0;

	p->nsegs = 0;
	while (off < p->plain_len) {
		uint64_t t;

		if (qi_varint(p->plain, p->plain_len, &off, &t) != QI_OK)
			return QI_ERR_PARSE;
		switch (t) {
		case 0x00:	/* PADDING */
		case 0x01:	/* PING */
			continue;
		case 0x02:	/* ACK */
		case 0x03: {	/* ACK with ECN counts */
			uint64_t v, ranges, i;

			if (qi_varint(p->plain, p->plain_len, &off, &v) ||
			    qi_varint(p->plain, p->plain_len, &off, &v) ||
			    qi_varint(p->plain, p->plain_len, &off, &ranges) ||
			    qi_varint(p->plain, p->plain_len, &off, &v))
				return QI_ERR_PARSE;
			for (i = 0; i < ranges; i++) {
				if (qi_varint(p->plain, p->plain_len, &off, &v) ||
				    qi_varint(p->plain, p->plain_len, &off, &v))
					return QI_ERR_PARSE;
			}
			if (t == 0x03)
				for (i = 0; i < 3; i++)
					if (qi_varint(p->plain, p->plain_len,
						      &off, &v))
						return QI_ERR_PARSE;
			continue;
		}
		case 0x06: {	/* CRYPTO */
			uint64_t coff, clen;

			if (qi_varint(p->plain, p->plain_len, &off, &coff) ||
			    qi_varint(p->plain, p->plain_len, &off, &clen))
				return QI_ERR_PARSE;
			if (clen > p->plain_len || off + clen > p->plain_len)
				return QI_ERR_PARSE;
			if (p->nsegs >= QI_MAX_SEGS)
				return QI_ERR_TOOMANY;
			p->segs[p->nsegs].offset = (uint32_t)coff;
			p->segs[p->nsegs].len = (uint32_t)clen;
			p->segs[p->nsegs].data = p->plain + off;
			p->nsegs++;
			off += (size_t)clen;
			continue;
		}
		case 0x1c:	/* CONNECTION_CLOSE (transport) */
		case 0x1d:	/* CONNECTION_CLOSE (application) */
			return QI_OK;
		default:	/* not allowed in Initial: stop parsing */
			return QI_OK;
		}
	}
	return QI_OK;
}

int qi_decrypt_initial_with_keys(const uint8_t *pkt, size_t len,
				 const struct qi_keys *keys,
				 struct qi_keys *derived_out,
				 uint8_t *scratch, size_t scratch_len,
				 struct qi_pkt *out)
{
	struct qi_hdr h;
	struct qi_keys local;
	uint8_t hdr[QI_PKT_MAX];
	uint8_t mask[16], nonce[12], first;
	size_t pn_len, ct_off, ct_len, pt_len;
	uint64_t pn = 0;
	int rc;

	if (!pkt || !scratch || !out || scratch_len < 64)
		return QI_ERR_ARG;
	memset(out, 0, sizeof(*out));
	rc = qi_parse_long_header(pkt, len, &h);
	if (rc != QI_OK)
		return rc;
	if (!keys) {
		rc = qi_derive_initial_keys(h.version, h.dcid, h.dcid_len,
					    &local);
		if (rc != QI_OK)
			return rc;
		keys = &local;
		if (derived_out)
			*derived_out = local;
	}
	/* Header protection sample: pn_offset+4 .. +20 (RFC 9001 5.4.2). */
	if (h.pn_off + 20 > len || h.pn_off + 20 > h.pn_off + h.pkt_len)
		return QI_ERR_TRUNCATED;
	rc = qi_aes_ecb(keys->hp, pkt + h.pn_off + 4, mask);
	if (rc != QI_OK)
		return rc;
	first = (uint8_t)(pkt[0] ^ (mask[0] & 0x0f));
	pn_len = (size_t)(first & 0x03) + 1;
	if (h.pn_off + pn_len > h.pn_off + h.pkt_len ||
	    h.pn_off + pn_len > len)
		return QI_ERR_PARSE;
	/* AAD is the header with the unprotected first byte and packet number. */
	if (h.pn_off + pn_len > sizeof(hdr))
		return QI_ERR_PARSE;
	memcpy(hdr, pkt, h.pn_off + pn_len);
	hdr[0] = first;
	{
		size_t i;

		for (i = 0; i < pn_len; i++)
			hdr[h.pn_off + i] ^= mask[1 + i];
		for (i = 0; i < pn_len; i++)
			pn = (pn << 8) | hdr[h.pn_off + i];
	}
	ct_off = h.pn_off + pn_len;
	ct_len = (size_t)h.pkt_len - pn_len;
	if (ct_len < 16)
		return QI_ERR_TRUNCATED;
	pt_len = ct_len - 16;
	if (pt_len > scratch_len)
		return QI_ERR_ARG;
	memcpy(nonce, keys->iv, sizeof(nonce));
	{
		size_t i;

		for (i = 0; i < 8; i++)
			nonce[4 + i] ^= (uint8_t)((pn >> (8 * (7 - i))) & 0xff);
	}
	rc = qi_aes_gcm_decrypt(keys->key, nonce, hdr, h.pn_off + pn_len,
				pkt + ct_off, pt_len, pkt + ct_off + pt_len,
				scratch);
	if (rc != QI_OK)
		return rc;
	out->version = h.version;
	out->pn = pn;
	out->dcid_len = h.dcid_len;
	out->scid_len = h.scid_len;
	memcpy(out->dcid, h.dcid, h.dcid_len);
	memcpy(out->scid, h.scid, h.scid_len);
	out->plain = scratch;
	out->plain_len = pt_len;
	return qi_parse_frames(out);
}

int qi_decrypt_initial(const uint8_t *pkt, size_t len,
		       uint8_t *scratch, size_t scratch_len,
		       struct qi_pkt *out)
{
	return qi_decrypt_initial_with_keys(pkt, len, NULL, NULL, scratch,
					    scratch_len, out);
}

/* -------------------------------------------------------- ClientHello */

static void qi_copy_lower(char *dst, size_t dstsz, const uint8_t *src,
			  size_t n)
{
	size_t i;

	if (!dstsz)
		return;
	if (n > dstsz - 1)
		n = dstsz - 1;
	for (i = 0; i < n; i++) {
		uint8_t c = src[i];

		if (c >= 'A' && c <= 'Z')
			c = (uint8_t)(c + ('a' - 'A'));
		dst[i] = (char)c;
	}
	dst[n] = '\0';
}

static void qi_parse_sni(const uint8_t *ed, size_t ed_len, struct qi_ch *ch)
{
	size_t q, list_len;

	if (ed_len < 2)
		return;
	list_len = qi_be16(ed);
	q = 2;
	if (list_len < ed_len - 2)
		ed_len = 2 + list_len;
	while (q + 3 <= ed_len) {
		uint8_t nt = ed[q];
		size_t nl = qi_be16(ed + q + 1);

		if (q + 3 + nl > ed_len)
			break;
		if (nt == 0) {
			qi_copy_lower(ch->sni, sizeof(ch->sni), ed + q + 3, nl);
			return;
		}
		q += 3 + nl;
	}
}

static void qi_parse_alpn(const uint8_t *ed, size_t ed_len, struct qi_ch *ch)
{
	size_t q = 2;

	while (q < ed_len) {
		size_t l = ed[q];

		q++;
		if (q + l > ed_len)
			break;
		if (!ch->alpn[0]) {
			size_t n = l < QI_MAX_ALPN - 1 ? l : QI_MAX_ALPN - 1;

			memcpy(ch->alpn, ed + q, n);
			ch->alpn[n] = '\0';
		}
		q += l;
	}
}

int qi_parse_client_hello(const uint8_t *data, size_t len, struct qi_ch *ch)
{
	size_t off = 0;

	if (!ch)
		return QI_ERR_ARG;
	memset(ch, 0, sizeof(*ch));
	if (!data || len < 4)
		return QI_ERR_PARSE;
	while (off + 4 <= len) {
		uint8_t type = data[off];
		size_t mlen = qi_be24(data + off + 1);
		size_t avail = len - off - 4;
		size_t body_len = mlen < avail ? mlen : avail;
		const uint8_t *body = data + off + 4;
		size_t p, end;

		ch->partial = mlen > avail ? 1 : 0;
		off += 4 + mlen;
		if (type != 0x01)
			continue;
		ch->has_ch = 1;
		if (body_len < 2 + 32 + 1)
			return QI_OK;
		ch->tls_version = qi_be16(body);
		p = 2 + 32;
		p += 1 + body[p];
		if (p + 2 > body_len)
			return QI_OK;
		p += 2 + qi_be16(body + p);
		if (p + 1 > body_len)
			return QI_OK;
		p += 1 + body[p];
		if (p + 2 > body_len)
			return QI_OK;
		end = p + 2 + qi_be16(body + p);
		if (end > body_len)
			end = body_len;
		p += 2;
		while (p + 4 <= end) {
			uint16_t et = qi_be16(body + p);
			uint16_t el = qi_be16(body + p + 2);
			const uint8_t *ed = body + p + 4;

			p += 4;
			if (p + el > end)
				break;
			ch->extensions++;
			if (et == 0x0000)
				qi_parse_sni(ed, el, ch);
			else if (et == 0x0010)
				qi_parse_alpn(ed, el, ch);
			else if (et == 0xfe0d)
				ch->ech = 1;
			p += el;
		}
		return QI_OK;
	}
	return ch->has_ch ? QI_OK : QI_ERR_PARSE;
}

/* ------------------------------------------------------------- stream */

void qi_stream_init(struct qi_stream *s)
{
	if (s)
		memset(s, 0, sizeof(*s));
}

static void qi_stream_mark(struct qi_stream *s, uint32_t off, uint32_t len)
{
	uint32_t i;

	for (i = off; i < off + len; i++)
		s->valid[i >> 3] |= (uint8_t)(1u << (i & 7));
	if (off + len > s->max_off)
		s->max_off = off + len;
	while (s->contig < QI_MAX_CRYPTO &&
	       (s->valid[s->contig >> 3] & (1u << (s->contig & 7))))
		s->contig++;
}

int qi_stream_feed(struct qi_stream *s, const uint8_t *pkt, size_t len,
		   struct qi_ch *out)
{
	uint8_t scratch[QI_PKT_MAX];
	struct qi_pkt p;
	struct qi_ch ch;
	size_t i;
	int rc;

	if (!s || !pkt || !out)
		return QI_ERR_ARG;
	if (s->packets >= QI_MAX_PACKETS)
		return QI_ERR_TOOMANY;
	/* Server Stateless Retry: the client restarts the handshake with a new
	 * DCID and new Initial keys.  Detect the new long header before trying
	 * the cached keys and reset this flow instead of giving up. */
	if (s->have_keys) {
		struct qi_hdr h;

		if (qi_parse_long_header(pkt, len, &h) == QI_OK &&
		    (h.version != s->version ||
		     h.dcid_len != s->dcid_len ||
		     memcmp(h.dcid, s->dcid, h.dcid_len) != 0))
			qi_stream_init(s);
	}
	rc = qi_decrypt_initial_with_keys(pkt, len,
					  s->have_keys ? &s->keys : NULL,
					  s->have_keys ? NULL : &s->keys,
					  scratch, sizeof(scratch), &p);
	if (rc != QI_OK)
		return rc;
	s->have_keys = 1;
	if (s->packets == 0) {
		s->version = p.version;
		s->dcid_len = p.dcid_len;
		memcpy(s->dcid, p.dcid, p.dcid_len);
	} else if (s->version != p.version || s->dcid_len != p.dcid_len ||
		   memcmp(s->dcid, p.dcid, p.dcid_len)) {
		/* New DCID = new QUIC connection (Retry/restart): stop here. */
		return QI_ERR_PARSE;
	}
	s->packets++;
	for (i = 0; i < p.nsegs; i++) {
		const struct qi_crypto_seg *seg = &p.segs[i];

		if (seg->len == 0)
			continue;
		if (seg->offset >= QI_MAX_CRYPTO ||
		    seg->len > QI_MAX_CRYPTO - seg->offset)
			return QI_ERR_TOOMANY;
		memcpy(s->buf + seg->offset, seg->data, seg->len);
		qi_stream_mark(s, seg->offset, seg->len);
	}
	if (s->contig < 4)
		return 0;
	rc = qi_parse_client_hello(s->buf, s->contig, &ch);
	if (rc == QI_OK && ch.has_ch) {
		*out = ch;
		if (ch.sni[0])
			return 1;
		if (!ch.partial)
			return QI_ERR_PARSE;	/* complete CH without SNI */
		return 0;			/* SNI may come in a later packet */
	}
	return 0;
}

/* Exposed for the CLI/tests (not part of the public header). */
void qi_hex_dump(const uint8_t *p, size_t n, char *out, size_t outsz)
{
	qi_hex(p, n, out, outsz);
}
