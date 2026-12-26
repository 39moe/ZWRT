/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nnp_container.c — libnnp Phase-0 Zero-Write Container, TLV & Base Image Verifier
 *
 * Strictly < 512B stack frame per function (-Wframe-larger-than=512).
 */
#include "nnp_format.h"

#ifdef __KERNEL__
#include <linux/string.h>
#else
#include <string.h>
#endif

static uint16_t nnp_read_le16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t nnp_read_le32(const uint8_t *p)
{
	return (uint32_t)p[0] |
	       ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

static uint64_t nnp_read_le64(const uint8_t *p)
{
	return (uint64_t)nnp_read_le32(p) |
	       ((uint64_t)nnp_read_le32(p + 4) << 32);
}

static uint32_t nnp_read_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) |
	       ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) |
	       (uint32_t)p[3];
}

static void nnp_write_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

uint32_t nnp_leg_crc32_ieee(const uint8_t *data, size_t len)
{
	uint32_t crc = 0xffffffffU;
	size_t i;
	unsigned int b;

	for (i = 0; i < len; i++) {
		crc ^= (uint32_t)data[i];
		for (b = 0; b < 8U; b++) {
			uint32_t mask = (uint32_t)(-(int32_t)(crc & 1U));
			crc = (crc >> 1) ^ (0xedb88320U & mask);
		}
	}
	return ~crc;
}

uint32_t nnp_leg_crc32_be59_words(const uint64_t *words, size_t count)
{
	uint32_t crc = 0xffffffffU;
	size_t i;
	unsigned int j, b;

	for (i = 0; i < count; i++) {
		uint64_t w = words[i] & PPU_VALID_WORD_MASK;
		for (j = 0; j < 8U; j++) {
			uint8_t byte = (uint8_t)((w >> (56U - j * 8U)) & 0xffU);
			crc ^= (uint32_t)byte;
			for (b = 0; b < 8U; b++) {
				uint32_t mask = (uint32_t)(-(int32_t)(crc & 1U));
				crc = (crc >> 1) ^ (0xedb88320U & mask);
			}
		}
	}
	return ~crc;
}

void nnp_leg_synthesize_tail80(uint64_t out_tail[NNP_LEG_TAIL80_SLOTS])
{
	uint64_t k, d;

	for (k = 0; k < 32ULL; k++)
		out_tail[k] = 0x0098000018000007ULL + (k << 44) + (k << 20);
	for (k = 0; k < 32ULL; k++)
		out_tail[32ULL + k] = 0x02fa000800000007ULL + (k << 44) + (k << 36);
	out_tail[64] = 0x0094000000000001ULL;
	out_tail[65] = 0x0088000000000000ULL;
	for (d = 0; d < 14ULL; d++)
		out_tail[66ULL + d] = PPU_INST_IDLE + (d << 5);
}

static uint64_t nnp_tail80_word_at(unsigned int idx)
{
	uint64_t k;

	if (idx < 32U) {
		k = (uint64_t)idx;
		return 0x0098000018000007ULL + (k << 44) + (k << 20);
	}
	if (idx < 64U) {
		k = (uint64_t)(idx - 32U);
		return 0x02fa000800000007ULL + (k << 44) + (k << 36);
	}
	if (idx == 64U)
		return 0x0094000000000001ULL;
	if (idx == 65U)
		return 0x0088000000000000ULL;
	return PPU_INST_IDLE + ((uint64_t)(idx - 66U) << 5);
}

static const uint32_t nnp_sha256_k[64] = {
	0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U,
	0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
	0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U,
	0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
	0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
	0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
	0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
	0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
	0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U,
	0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
	0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U,
	0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
	0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U,
	0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
	0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
	0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U
};

static inline uint32_t nnp_rotr32(uint32_t x, unsigned int n)
{
	return (x >> n) | (x << (32U - n));
}

static void nnp_sha256_block(uint32_t state[8], const uint8_t block[64])
{
	uint32_t w[16];
	uint32_t a, b, c, d, e, f, g, h;
	unsigned int i;

	for (i = 0; i < 16U; i++)
		w[i] = nnp_read_be32(block + i * 4U);

	a = state[0];
	b = state[1];
	c = state[2];
	d = state[3];
	e = state[4];
	f = state[5];
	g = state[6];
	h = state[7];

	for (i = 0; i < 64U; i++) {
		uint32_t wi, s0, s1, ch, maj, t1, t2;

		if (i < 16U) {
			wi = w[i];
		} else {
			uint32_t w15 = w[(i - 15U) & 15U];
			uint32_t w2  = w[(i - 2U) & 15U];
			uint32_t g0  = nnp_rotr32(w15, 7U) ^ nnp_rotr32(w15, 18U) ^ (w15 >> 3U);
			uint32_t g1  = nnp_rotr32(w2, 17U) ^ nnp_rotr32(w2, 19U) ^ (w2 >> 10U);
			wi = w[i & 15U] + g0 + w[(i - 7U) & 15U] + g1;
			w[i & 15U] = wi;
		}

		s1 = nnp_rotr32(e, 6U) ^ nnp_rotr32(e, 11U) ^ nnp_rotr32(e, 25U);
		ch = (e & f) ^ ((~e) & g);
		t1 = h + s1 + ch + nnp_sha256_k[i] + wi;
		s0 = nnp_rotr32(a, 2U) ^ nnp_rotr32(a, 13U) ^ nnp_rotr32(a, 22U);
		maj = (a & b) ^ (a & c) ^ (b & c);
		t2 = s0 + maj;

		h = g;
		g = f;
		f = e;
		e = d + t1;
		d = c;
		c = b;
		b = a;
		a = t1 + t2;
	}

	state[0] += a;
	state[1] += b;
	state[2] += c;
	state[3] += d;
	state[4] += e;
	state[5] += f;
	state[6] += g;
	state[7] += h;
}

void nnp_sha256_compute(const uint8_t *data, size_t len, uint8_t out_digest[32])
{
	struct nnp_sha256_ctx ctx;
	size_t idx = 0U;
	size_t rem = len;
	unsigned int i;

	ctx.state[0] = 0x6a09e667U;
	ctx.state[1] = 0xbb67ae85U;
	ctx.state[2] = 0x3c6ef372U;
	ctx.state[3] = 0xa54ff53aU;
	ctx.state[4] = 0x510e527fU;
	ctx.state[5] = 0x9b05688cU;
	ctx.state[6] = 0x1f83d9abU;
	ctx.state[7] = 0x5be0cd19U;
	ctx.bitcount = (uint64_t)len * 8ULL;

	while (rem >= 64U) {
		nnp_sha256_block(ctx.state, data + idx);
		idx += 64U;
		rem -= 64U;
	}

	memset(ctx.buf, 0, sizeof(ctx.buf));
	if (rem > 0U)
		memcpy(ctx.buf, data + idx, rem);
	ctx.buf[rem] = 0x80U;

	if (rem >= 56U) {
		nnp_sha256_block(ctx.state, ctx.buf);
		memset(ctx.buf, 0, sizeof(ctx.buf));
	}

	nnp_write_be32(ctx.buf + 56U, (uint32_t)(ctx.bitcount >> 32));
	nnp_write_be32(ctx.buf + 60U, (uint32_t)(ctx.bitcount & 0xffffffffULL));
	nnp_sha256_block(ctx.state, ctx.buf);

	for (i = 0; i < 8U; i++)
		nnp_write_be32(out_digest + i * 4U, ctx.state[i]);
}

int nnp_check_caps_collision(uint64_t active_caps_mask,
			     uint64_t base_builtin_caps_mask,
			     uint64_t mod_requires_caps_mask,
			     uint64_t mod_conflicts_caps_mask)
{
	uint64_t req_anchors = mod_requires_caps_mask & NNP_CAP_ANCHOR_KNOWN_MASK;
	uint64_t combined_caps = base_builtin_caps_mask | active_caps_mask;

	if ((mod_requires_caps_mask & mod_conflicts_caps_mask) != 0ULL)
		return -EINVAL;

	if ((combined_caps & mod_conflicts_caps_mask) != 0ULL)
		return -EEXIST;

	/* Anchor/infra capabilities MUST come directly from base_builtin_caps_mask */
	if ((base_builtin_caps_mask & req_anchors) != req_anchors)
		return -EOPNOTSUPP;

	/* Feature capabilities may come from base OR active loaded .nnp modules */
	if ((combined_caps & mod_requires_caps_mask) != mod_requires_caps_mask)
		return -EOPNOTSUPP;

	return 0;
}

int nnp_verify_insn_word_chip(uint64_t word, uint16_t chip_id)
{
	uint16_t top16;

	/* FG-003: top 5 bits [63:59] physically non-existent */
	if ((word & ~PPU_VALID_WORD_MASK) != 0ULL)
		return -EINVAL;

	top16 = (uint16_t)((word >> 48) & 0xffffU);

	/* FG-019: 0x0080 TRAP permanently banned */
	if ((top16 & 0xfff8U) == 0x0080U)
		return -EPERM;

	/* FG-034 & FG-102: 0x0533 fused ERAM lookup check */
	if (top16 == 0x0018U && (word & 0x0fffULL) == 0x0533ULL) {
		uint8_t hi_byte40 = (uint8_t)((word >> 40) & 0xffU);

		if (chip_id == PPU_CHIP_ZX279132 ||
		    chip_id == PPU_CHIP_DUAL_133_132)
			return -EOPNOTSUPP;
		if (hi_byte40 != 0x06U)
			return -EPERM;
	}

	/*
	 * FG-098, FG-109 & FG-W3-002:
	 * In 0x0400 Store, mid16 is at bits[31:16], boff at bits[14:5], low5 at bits[4:0].
	 * - Meta stores (low5 & 0x10): mid16 MUST be 0, and MUST NEVER overlap meta+12..15!
	 * - Packet stores: mid16 >= 2 is permanently banned (mid16=2 aliases L2+0 DMAC!).
	 */
	if (top16 == 0x0400U) {
		uint16_t mid16 = (uint16_t)((word >> 16) & 0xffffU);
		uint16_t boff = (uint16_t)((word >> 5) & 0x3ffU);
		uint8_t low5 = (uint8_t)(word & 0x1fU);

		if ((low5 & 0x10U) != 0U) {
			uint16_t wbytes = (low5 == 0x1fU) ? 8U :
					  (uint16_t)((low5 & 3U) + 1U);
			if (mid16 != 0U || (boff < 16U && (boff + wbytes) > 12U))
				return -EPERM;
		} else if (mid16 >= 2U) {
			return -EPERM;
		}
	}

	/* FG-101, FG-108 & FG-W2-004: 0x0700 Load forbidden address spaces */
	if ((top16 & 0xff00U) == 0x0700U) {
		uint16_t addr16 = (uint16_t)((word >> 16) & 0xffffU);
		uint16_t space = addr16 & 0xf800U;

		if (space == 0x2000U || space == 0x3800U ||
		    (addr16 & 1U) != 0U ||
		    (space == 0x3000U && (addr16 & 0x07feU) != 0U))
			return -EPERM;
	}

	/* FG-033 & R2->1-003 (P1-003): ZX279132 lacks SE bank2 SPR[48..51] */
	if (chip_id == PPU_CHIP_ZX279132 || chip_id == PPU_CHIP_DUAL_133_132) {
		if (top16 == 0x0018U) {
			uint16_t low12 = (uint16_t)(word & 0x0fffU);
			if (low12 == 0x0002U || low12 == 0x0004U) {
				uint8_t b25 = (uint8_t)((word >> 25) & 1U);
				uint8_t off = (uint8_t)((word >> 22) & 7U);
				uint8_t rb = (uint8_t)(32U + 16U * b25 + 2U * off);
				uint8_t span = (low12 == 0x0004U) ? 8U : 4U;
				if (rb <= 51U && (uint16_t)(rb + span) > 48U)
					return -EOPNOTSUPP;
			}
		} else if ((top16 >= 0x0200U && top16 <= 0x02bfU) ||
			   top16 == 0x0400U ||
			   ((word >> 51) == (0x0500U >> 3)) ||
			   (top16 >= 0x0540U && top16 <= 0x057fU) ||
			   (top16 >= 0x0600U && top16 <= 0x06bfU)) {
			uint8_t src = (uint8_t)((word >> 35) & 0x3fU);
			if (src >= 48U && src <= 51U)
				return -EOPNOTSUPP;
			if ((top16 == 0x0400U && (word & 7ULL) == 7ULL) ||
			    (top16 >= 0x0540U && top16 <= 0x057fU &&
			     (word & 0x1fULL) == 7ULL)) {
				uint8_t e = (uint8_t)(src & ~1U);
				uint8_t o = (uint8_t)(src | 1U);
				if ((e >= 48U && e <= 51U) ||
				    (o >= 48U && o <= 51U))
					return -EOPNOTSUPP;
			}
			if (top16 >= 0x0600U && top16 <= 0x067fU) {
				uint8_t sb = (uint8_t)((word >> 24) & 0x3fU);
				if (sb >= 48U && sb <= 51U)
					return -EOPNOTSUPP;
			} else if (top16 >= 0x0680U && top16 <= 0x06bfU) {
				uint16_t i_hi = (uint16_t)((word >> 19) & 0x7ffU);
				uint16_t i_lo = (uint16_t)((word >> 5) & 0x1fU);
				uint8_t rhs = (uint8_t)(((i_hi << 5) | i_lo) >> 10);
				if (rhs >= 48U && rhs <= 51U)
					return -EOPNOTSUPP;
			}
		}
	}

	return 0;
}

int nnp_verify_insn_word(uint64_t word)
{
	return nnp_verify_insn_word_chip(word, PPU_CHIP_ZX279133);
}

int nnp_verify_sdt_storage(uint8_t storage_type, uint8_t key_bytes,
			   uint8_t row_bytes, uint32_t depth_or_buckets)
{
	/* FG-106: Type 2 SE-DDR permanently banned on silicon */
	if (storage_type == NNP_LEG_STORAGE_BANNED_SE_DDR)
		return -EOPNOTSUPP;

	if (storage_type == NNP_LEG_STORAGE_SMMU0_ERAM) {
		/* FG-105 & FG-111: ERAM ceiling is 16B (128b), key=4B, depth 1..16384 */
		if (row_bytes > 16U)
			return -EOPNOTSUPP;
		if (key_bytes != 4U ||
		    (row_bytes != 4U && row_bytes != 8U && row_bytes != 16U) ||
		    depth_or_buckets == 0U || depth_or_buckets > 16384U)
			return -EINVAL;
		return 0;
	}

	if (storage_type == NNP_LEG_STORAGE_ZCAM_HASH) {
		/*
		 * FG-107 & FG-W3-011: Physical ZCAM cell max width is 64B (width=3 -> 16<<2),
		 * and cell[cell_bytes - 1] is reserved for the mandatory 1B HW valid|width|tid tag!
		 * Therefore 1 + key_bytes + row_bytes <= 64 is an absolute silicon invariant.
		 */
		if ((key_bytes != 4U && key_bytes != 8U && key_bytes != 12U &&
		     key_bytes != 16U && key_bytes != 32U && key_bytes != 48U) ||
		    (row_bytes != 16U && row_bytes != 32U) ||
		    (1U + (uint32_t)key_bytes + (uint32_t)row_bytes) > 64U ||
		    depth_or_buckets == 0U ||
		    depth_or_buckets > 1024U ||
		    (depth_or_buckets & (depth_or_buckets - 1U)) != 0U)
			return -EINVAL;
		return 0;
	}

	return -EOPNOTSUPP;
}

int nnp_verify_pkg_header(const uint8_t *buf, size_t file_len,
			  uint16_t expected_chip_id,
			  struct ppu_pkg_header *out_hdr)
{
	uint8_t hdr_zero_crc[80];
	uint8_t calc_sha256[32];
	uint32_t magic_le, calc_crc;
	struct ppu_pkg_header h;

	if (!buf || !out_hdr || file_len < sizeof(struct ppu_pkg_header))
		return -EINVAL;

	magic_le = nnp_read_le32(buf + 0x00U);
	if (magic_le != PPU_MAGIC_NNP_LE)
		return -ENOEXEC;

	memcpy(h.magic, buf, 4U);
	h.format_ver          = nnp_read_le16(buf + 0x04U);
	h.chip_id             = nnp_read_le16(buf + 0x06U);
	h.pkg_kind            = buf[0x08U];
	h.slot_pool_id        = buf[0x09U];
	h.flags               = nnp_read_le16(buf + 0x0aU);
	h.entry_pc            = nnp_read_le16(buf + 0x0cU);
	h.slot_count          = nnp_read_le16(buf + 0x0eU);
	h.tlv_count           = nnp_read_le16(buf + 0x10U);
	h.reserved16          = nnp_read_le16(buf + 0x12U);
	h.payload_byte_len    = nnp_read_le32(buf + 0x14U);
	h.header_crc32        = nnp_read_le32(buf + 0x18U);
	h.reserved32          = nnp_read_le32(buf + 0x1cU);
	h.requires_caps_mask  = nnp_read_le64(buf + 0x20U);
	h.conflicts_caps_mask = nnp_read_le64(buf + 0x28U);
	memcpy(h.payload_sha256, buf + 0x30U, 32U);

	if (h.format_ver != NNP_FORMAT_VERSION || h.pkg_kind != PPU_PKG_KIND_NNP)
		return -ENOEXEC;

	if ((h.payload_byte_len & 7U) != 0U ||
	    (80ULL + (uint64_t)h.payload_byte_len) != (uint64_t)file_len)
		return -EINVAL;

	if (h.chip_id != PPU_CHIP_ZX279133 &&
	    h.chip_id != PPU_CHIP_ZX279132 &&
	    h.chip_id != PPU_CHIP_DUAL_133_132)
		return -ENOEXEC;
	if (expected_chip_id != 0U &&
	    h.chip_id != PPU_CHIP_DUAL_133_132 &&
	    h.chip_id != expected_chip_id)
		return -EXDEV;

	if (h.slot_pool_id != NNP_POOL_OFFLOAD_MAIN &&
	    h.slot_pool_id != NNP_POOL_OFFLOAD_LOW &&
	    h.slot_pool_id != NNP_POOL_SANDBOX)
		return -EINVAL;
	if (h.reserved16 != 0U || h.reserved32 != 0U)
		return -EINVAL;
	if ((h.flags & ~PPU_PKG_FLAGS_KNOWN_MASK) != 0U)
		return -EINVAL;
	if (h.entry_pc != PPU_ENTRY_PC_MULTI_HOOK && (h.entry_pc & 3U) != 0U)
		return -EINVAL;
	if (h.slot_count == 0U || (h.slot_count & 3U) != 0U)
		return -EINVAL;
	if (h.tlv_count == 0U || h.tlv_count > PPU_MAX_TLV_COUNT)
		return -EINVAL;
	if ((h.requires_caps_mask & h.conflicts_caps_mask) != 0ULL)
		return -EINVAL;

	memcpy(hdr_zero_crc, buf, 80U);
	memset(hdr_zero_crc + 0x18U, 0, 4U);
	calc_crc = nnp_leg_crc32_ieee(hdr_zero_crc, 80U);
	if (calc_crc != h.header_crc32)
		return -EBADMSG;

	nnp_sha256_compute(buf + 80U, (size_t)h.payload_byte_len, calc_sha256);
	if (memcmp(calc_sha256, h.payload_sha256, 32U) != 0)
		return -EBADMSG;

	*out_hdr = h;
	return 0;
}

static int nnp_verify_code_tlv(const uint8_t *body, uint32_t len,
			       uint16_t expected_slot_count,
			       uint16_t hdr_chip_id,
			       uint16_t expected_chip_id)
{
	uint16_t seg_count, r16, si;
	uint32_t total_words, words_off, sum_slots = 0U, prev_end_pc = 0U;

	if (len < 8U)
		return -EINVAL;
	seg_count = nnp_read_le16(body + 0U);
	r16 = nnp_read_le16(body + 2U);
	total_words = nnp_read_le32(body + 4U);
	if (r16 != 0U || seg_count == 0U || seg_count > 64U ||
	    total_words != (uint32_t)expected_slot_count)
		return -EINVAL;
	if ((8ULL + (uint64_t)seg_count * 24ULL +
	     (uint64_t)total_words * 8ULL) != (uint64_t)len)
		return -EINVAL;

	words_off = 8U + (uint32_t)seg_count * 24U;
	for (si = 0U; si < seg_count; si++) {
		const uint8_t *sd = body + 8U + (uint32_t)si * 24U;
		uint16_t seg_id = nnp_read_le16(sd + 0U);
		uint16_t tchip  = nnp_read_le16(sd + 2U);
		uint16_t bpc    = nnp_read_le16(sd + 4U);
		uint16_t wcnt   = nnp_read_le16(sd + 6U);
		uint32_t woff   = nnp_read_le32(sd + 8U);
		uint16_t eff_chip, wi;

		/*
		 * FG-W3-038a/b: Ban segment `target_chip` spoofing (`0x9133` segment
		 * inside `0x9132` / `0x91ff` package smuggling `0x0533` / `bank2`),
		 * ban unverified word-array holes (`woff != sum_slots`), and ban
		 * overlapping virtual segment PC ranges!
		 */
		if (tchip != PPU_CHIP_ZX279133 && tchip != PPU_CHIP_ZX279132 &&
		    tchip != PPU_CHIP_DUAL_133_132)
			return -ENOEXEC;
		if (hdr_chip_id == PPU_CHIP_DUAL_133_132 && tchip != PPU_CHIP_DUAL_133_132)
			return -EXDEV;
		if (hdr_chip_id != PPU_CHIP_DUAL_133_132 &&
		    tchip != PPU_CHIP_DUAL_133_132 && tchip != hdr_chip_id)
			return -EXDEV;
		if (expected_chip_id != 0U && tchip != PPU_CHIP_DUAL_133_132 &&
		    tchip != expected_chip_id)
			return -EXDEV;
		eff_chip = (hdr_chip_id == PPU_CHIP_DUAL_133_132) ?
			   PPU_CHIP_DUAL_133_132 :
			   (expected_chip_id ? expected_chip_id : hdr_chip_id);

		if (seg_id != si || (bpc & 3U) != 0U ||
		    wcnt == 0U || (wcnt & 3U) != 0U ||
		    woff != sum_slots ||
		    (si > 0U && (uint32_t)bpc < prev_end_pc) ||
		    ((uint64_t)woff + (uint64_t)wcnt) > (uint64_t)total_words)
			return -EINVAL;
		for (wi = 0U; wi < wcnt; wi++) {
			uint64_t w = nnp_read_le64(body + words_off +
						   (woff + wi) * 8U);
			int err = nnp_verify_insn_word_chip(w, eff_chip);
			if (err != 0)
				return err;
		}
		sum_slots += (uint32_t)wcnt;
		prev_end_pc = (uint32_t)bpc + (uint32_t)wcnt;
	}
	return (sum_slots == (uint32_t)expected_slot_count) ? 0 : -EINVAL;
}

static int nnp_verify_sdt_tlv(const uint8_t *body, uint32_t len)
{
	uint16_t cnt, r16, i;

	if (len < 40U)
		return -EINVAL;
	cnt = nnp_read_le16(body + 0U);
	r16 = nnp_read_le16(body + 2U);
	if (r16 != 0U || cnt > 128U ||
	    (40ULL + (uint64_t)cnt * 24ULL) != (uint64_t)len)
		return -EINVAL;

	for (i = 0U; i < cnt; i++) {
		const uint8_t *e = body + 40U + (uint32_t)i * 24U;
		uint8_t sdt_no = e[0];
		uint8_t stype  = e[1];
		uint8_t kbytes = e[2];
		uint8_t rbytes = e[3];
		uint32_t depth = nnp_read_le32(e + 4U);
		int err;

		if (sdt_no >= 128U)
			return -EINVAL;
		err = nnp_verify_sdt_storage(stype, kbytes, rbytes, depth);
		if (err != 0)
			return err;
	}
	return 0;
}

int nnp_parse_and_verify_pkg(const uint8_t *buf, size_t file_len,
			     uint16_t expected_chip_id,
			     struct nnp_parsed_pkg_view *out_view)
{
	size_t off = 80U;
	uint16_t parsed_tlvs = 0U;
	uint32_t seen_mask = 0U;
	int err;

	if (!out_view)
		return -EINVAL;
	memset(out_view, 0, sizeof(*out_view));

	err = nnp_verify_pkg_header(buf, file_len, expected_chip_id, &out_view->hdr);
	if (err != 0)
		return err;

	while (off < file_len) {
		uint16_t tlv_type, tlv_flags;
		uint32_t tlv_len, aligned_len, pad_i;
		const uint8_t *body;

		if (off + 8U > file_len)
			return -EINVAL;
		tlv_type = nnp_read_le16(buf + off);
		tlv_flags = nnp_read_le16(buf + off + 2U);
		tlv_len = nnp_read_le32(buf + off + 4U);
		if (tlv_len > (uint32_t)(file_len - off - 8U))
			return -EINVAL;
		aligned_len = (tlv_len + 7U) & ~7U;
		if (off + 8ULL + (uint64_t)aligned_len > (uint64_t)file_len)
			return -EINVAL;
		for (pad_i = tlv_len; pad_i < aligned_len; pad_i++) {
			if (buf[off + 8U + pad_i] != 0U)
				return -EINVAL;
		}
		body = buf + off + 8U;
		parsed_tlvs++;

		switch (tlv_type) {
		case PPU_TLV_CODE_SLOTS:
			if (seen_mask & (1U << 0))
				return -EINVAL;
			err = nnp_verify_code_tlv(body, tlv_len,
						  out_view->hdr.slot_count,
						  out_view->hdr.chip_id,
						  expected_chip_id);
			if (err != 0)
				return err;
			out_view->code_tlv_body = body;
			out_view->code_tlv_len = tlv_len;
			seen_mask |= (1U << 0);
			break;
		case NNP_TLV_BASE_BIND:
			if ((seen_mask & (1U << 1)) || tlv_len < 48U)
				return -EINVAL;
			if (nnp_read_le16(body + 42U) != 0U ||
			    nnp_read_le32(body + 44U) != 0U ||
			    (48ULL + (uint64_t)nnp_read_le16(body + 40U) * 16ULL) != tlv_len)
				return -EINVAL;
			out_view->bind_tlv_body = body;
			out_view->bind_tlv_len = tlv_len;
			seen_mask |= (1U << 1);
			break;
		case NNP_TLV_OFFLOAD_SLOTS: {
			uint16_t align_s;
			uint32_t rcnt;
			if ((seen_mask & (1U << 2)) || tlv_len < 16U)
				return -EINVAL;
			align_s = nnp_read_le16(body + 6U);
			rcnt = nnp_read_le32(body + 8U);
			if (align_s == 0U || (align_s & 3U) != 0U ||
			    nnp_read_le32(body + 12U) != 0U ||
			    (16ULL + (uint64_t)rcnt * 12ULL) != tlv_len)
				return -EINVAL;
			out_view->slots_tlv_body = body;
			out_view->slots_tlv_len = tlv_len;
			seen_mask |= (1U << 2);
			break;
		}
		case NNP_TLV_SDT_REQ:
			if (seen_mask & (1U << 3))
				return -EINVAL;
			err = nnp_verify_sdt_tlv(body, tlv_len);
			if (err != 0)
				return err;
			out_view->sdt_tlv_body = body;
			out_view->sdt_tlv_len = tlv_len;
			seen_mask |= (1U << 3);
			break;
		case NNP_TLV_TEARDOWN_SPEC:
			if ((seen_mask & (1U << 4)) || tlv_len != 16U)
				return -EINVAL;
			out_view->teardown.required_steps_mask = nnp_read_le32(body + 0U);
			out_view->teardown.drain_wait_us       = nnp_read_le32(body + 4U);
			out_view->teardown.max_drain_poll_us   = nnp_read_le32(body + 8U);
			out_view->teardown.reserved32          = nnp_read_le32(body + 12U);
			if (out_view->teardown.reserved32 != 0U ||
			    (out_view->teardown.required_steps_mask &
			     NNP_TEARDOWN_MANDATORY_MASK) != NNP_TEARDOWN_MANDATORY_MASK ||
			    out_view->teardown.drain_wait_us < 20U)
				return -EINVAL;
			seen_mask |= (1U << 4);
			break;
		case PPU_TLV_PORTABLE_IR_DIGEST:
			if ((seen_mask & (1U << 5)) || tlv_len != 32U)
				return -EINVAL;
			seen_mask |= (1U << 5);
			break;
		case PPU_TLV_META_INFO:
			if (seen_mask & (1U << 6))
				return -EINVAL;
			seen_mask |= (1U << 6);
			break;
		default:
			/* P1-SPEC-001 (CONTAINER-FORMAT-SPEC v1.1 §3.1 / FG-W1-003):
			 * Foreign .znp TLVs (0x01xx) smuggled inside .nnp -> -EINVAL;
			 * Unknown CRITICAL TLV -> -EOPNOTSUPP (-95).
			 */
			if ((tlv_type & 0xff00U) == 0x0100U)
				return -EINVAL;
			if ((tlv_flags & PPU_TLV_FLAG_CRITICAL) != 0U)
				return -EOPNOTSUPP;
			break;
		}
		off += 8U + (size_t)aligned_len;
	}

	if (parsed_tlvs != out_view->hdr.tlv_count ||
	    (seen_mask & 0x1fU) != 0x1fU)
		return -EINVAL;
	return 0;
}

static uint32_t nnp_crc32_manifest_zeroed(const uint8_t *part_c, size_t len)
{
	uint32_t crc = 0xffffffffU;
	size_t i;
	unsigned int b;

	for (i = 0; i < len; i++) {
		uint8_t byte = (i >= 0x30U && i < 0x34U) ? 0U : part_c[i];
		crc ^= (uint32_t)byte;
		for (b = 0; b < 8U; b++) {
			uint32_t mask = (uint32_t)(-(int32_t)(crc & 1U));
			crc = (crc >> 1) ^ (0xedb88320U & mask);
		}
	}
	return ~crc;
}

int nnp_parse_and_verify_base_image(const uint8_t *buf, size_t file_len,
				    uint16_t expected_chip_id,
				    struct nnp_parsed_base_view *out_base)
{
	size_t max_pc, part_a_len, part_b_len, part_c_off, part_c_len, pc;
	const uint8_t *pc_ptr;
	struct nnp_base_manifest_hdr m;
	uint16_t i;

	if (!buf || !out_base)
		return -EINVAL;
	if (expected_chip_id == PPU_CHIP_ZX279133) {
		max_pc = NNP_LEG_ZX279133_MAX_PC;
		part_b_len = 64U * 8U + 64U * 8U + 512U * 8U + 24U + 16U;
	} else if (expected_chip_id == PPU_CHIP_ZX279132) {
		max_pc = NNP_LEG_ZX279132_MAX_PC;
		part_b_len = 64U * 8U + 64U * 8U + 24U + 16U;
	} else {
		return -EINVAL;
	}
	part_a_len = max_pc * 8U;
	part_c_off = part_a_len + part_b_len;
	if (file_len < part_c_off + 80U)
		return -EINVAL;

	pc_ptr = buf + part_c_off;
	part_c_len = file_len - part_c_off;

	m.magic              = nnp_read_le32(pc_ptr + 0x00U);
	m.base_abi_major     = nnp_read_le16(pc_ptr + 0x04U);
	m.base_abi_minor     = nnp_read_le16(pc_ptr + 0x06U);
	m.chip_id            = nnp_read_le16(pc_ptr + 0x08U);
	m.max_pc             = nnp_read_le16(pc_ptr + 0x0aU);
	m.base_zone_start_pc = nnp_read_le16(pc_ptr + 0x0cU);
	m.base_zone_end_pc   = nnp_read_le16(pc_ptr + 0x0eU);
	m.offload_pool_start = nnp_read_le16(pc_ptr + 0x10U);
	m.offload_pool_end   = nnp_read_le16(pc_ptr + 0x12U);
	m.adapter_zone_start = nnp_read_le16(pc_ptr + 0x14U);
	m.tail80_zone_start  = nnp_read_le16(pc_ptr + 0x16U);
	m.base_sdt_count     = nnp_read_le16(pc_ptr + 0x18U);
	m.anchor_count       = nnp_read_le16(pc_ptr + 0x1aU);
	m.base_wcet_cycles   = nnp_read_le32(pc_ptr + 0x1cU);
	m.builtin_caps_mask  = nnp_read_le64(pc_ptr + 0x20U);
	m.manifest_byte_len  = nnp_read_le32(pc_ptr + 0x28U);
	m.iram_crc32         = nnp_read_le32(pc_ptr + 0x2cU);
	m.manifest_crc32     = nnp_read_le32(pc_ptr + 0x30U);
	m.reserved32         = nnp_read_le32(pc_ptr + 0x34U);
	memcpy(m.profile_prefix, pc_ptr + 0x38U, 24U);

	if (m.magic != NNP_BASE_MANIFEST_MAGIC)
		return -ENOEXEC;
	if (m.base_abi_major != NNP_BASE_ABI_MAJOR_V1)
		return -EPROTONOSUPPORT;
	if (m.chip_id != expected_chip_id)
		return -EXDEV;
	if (m.reserved32 != 0U || m.max_pc != (uint16_t)max_pc ||
	    m.base_zone_start_pc != 0U || m.base_zone_end_pc == 0U ||
	    (m.base_zone_end_pc & 3U) != 0U ||
	    m.offload_pool_start != m.base_zone_end_pc ||
	    m.offload_pool_end != m.adapter_zone_start ||
	    m.tail80_zone_start != (uint16_t)(max_pc - 80U) ||
	    m.adapter_zone_start != (uint16_t)(max_pc - 160U) ||
	    m.base_zone_end_pc > m.adapter_zone_start ||
	    m.base_sdt_count > 128U || m.anchor_count > 64U)
		return -EINVAL;
	if ((80ULL + (uint64_t)m.base_sdt_count * 24ULL +
	     (uint64_t)m.anchor_count * 24ULL) != (uint64_t)m.manifest_byte_len ||
	    (size_t)m.manifest_byte_len != part_c_len)
		return -EINVAL;
	if (m.profile_prefix[0] == '\0' || m.profile_prefix[23] != '\0')
		return -EINVAL;

	if (nnp_leg_crc32_ieee(buf, part_c_off) != m.iram_crc32)
		return -EBADMSG;
	if (nnp_crc32_manifest_zeroed(pc_ptr, part_c_len) != m.manifest_crc32)
		return -EBADMSG;

	/* Verify Part A: 59-bit words, IDLE offload pool, Silicon Adapter-80 (FG-W3-021), and exact Tail-80 */
	for (pc = 0U; pc < max_pc; pc++) {
		uint64_t w = nnp_read_le64(buf + pc * 8U);

		if ((w & ~PPU_VALID_WORD_MASK) != 0ULL)
			return -EINVAL;
		if (pc < (size_t)m.base_zone_end_pc) {
			int err = nnp_verify_insn_word_chip(w, expected_chip_id);
			if (err != 0)
				return err;
		} else if (pc < (size_t)m.adapter_zone_start) {
			if (w != PPU_INST_IDLE)
				return -EINVAL;
		} else if (pc < (size_t)m.tail80_zone_start) {
			int err = nnp_verify_insn_word_chip(w, expected_chip_id);

			if (err != 0)
				return err;
		} else {
			if (w != nnp_tail80_word_at((unsigned int)(pc - m.tail80_zone_start)))
				return -EBADMSG;
		}
	}

	/* Verify Part B SPA trailer tags, mem_id 62 zeroed, & armed Adapter-80 CPU-TX/UNI invariants (FG-W3-021) */
	for (i = 0U; i < 64U; i++) {
		if (nnp_read_le32(buf + part_a_len + (size_t)i * 8U) != NNP_LEG_SPA_TAG_DUP)
			return -EINVAL;
	}
	for (i = 0U; i < 64U; i++) {
		const uint8_t *pf = buf + part_a_len + 512U + (size_t)i * 8U;
		uint32_t pf_val = nnp_read_le32(pf + 4U);
		if (nnp_read_le32(pf) != NNP_LEG_SPA_TAG_PORT_FLOW)
			return -EINVAL;
		if (i == 62U && pf_val != 0U)
			return -EPERM;
		if (i == 15U && pf_val != 0U) {
			size_t ad0 = (size_t)m.adapter_zone_start;
			uint64_t ad7 = nnp_read_le64(buf + (ad0 + 7U) * 8U);
			uint64_t expected_fg141_br =
				(0x0108ULL << 48) |
				(((uint64_t)(ad0 + 67U)) << 15) | 0x0520ULL;
			bool cpu_tx_ok =
				(ad7 == PPU_INST_COMMIT_EOP) ||
				(ad7 == expected_fg141_br &&
				 nnp_read_le64(buf + (ad0 + 72U) * 8U) == PPU_INST_COMMIT_EOP &&
				 nnp_read_le64(buf + (ad0 + 79U) * 8U) == PPU_INST_COMMIT_EOP);

			if (nnp_read_le64(buf + ad0 * 8U) != 0x0701400018d80523ULL ||
			    !cpu_tx_ok ||
			    nnp_read_le64(buf + (ad0 + 50U) * 8U) != 0ULL)
				return -EBADMSG;
		}
	}

	/* Verify Part C Base SDT storage rules (FG-105..FG-111, FG-W3-038c) & anchors */
	for (i = 0U; i < m.base_sdt_count; i++) {
		const uint8_t *sd = pc_ptr + 80U + (size_t)i * 24U;
		uint32_t base_b = nnp_read_le32(sd + 4U);
		uint32_t depth = (sd[1] == NNP_LEG_STORAGE_ZCAM_HASH) ?
				 base_b : nnp_read_le32(sd + 8U);
		int err = nnp_verify_sdt_storage(sd[1], sd[2], sd[3], depth);
		if (err != 0)
			return err;
		if (sd[1] == NNP_LEG_STORAGE_SMMU0_ERAM) {
			uint32_t rpb = 16U / (uint32_t)sd[3];
			uint32_t blks = (depth + rpb - 1U) / rpb;
			uint32_t min_b = (expected_chip_id == PPU_CHIP_ZX279132) ?
					 4096U : 12288U;
			uint64_t end_b = (uint64_t)base_b + (uint64_t)blks;

			if (base_b < min_b || end_b > 32768ULL)
				return -ERANGE;
			if (expected_chip_id == PPU_CHIP_ZX279132 &&
			    base_b < 20480U && end_b > 12288ULL)
				return -ERANGE;
		}
	}
	for (i = 0U; i < m.anchor_count; i++) {
		const uint8_t *an = pc_ptr + 80U +
				    (size_t)m.base_sdt_count * 24U +
				    (size_t)i * 24U;
		uint16_t apc = nnp_read_le16(an + 2U);
		uint16_t rpc = nnp_read_le16(an + 4U);
		uint64_t dw  = nnp_read_le64(an + 8U);
		int err;

		if (apc >= m.base_zone_end_pc || rpc >= m.base_zone_end_pc)
			return -EINVAL;
		/* FG-W3-038c: Anchor `default_word` MUST match actual Part A IRAM slot! */
		if (nnp_read_le64(buf + (size_t)apc * 8U) != dw)
			return -EBADMSG;
		err = nnp_verify_insn_word_chip(dw, expected_chip_id);
		if (err != 0)
			return err;
	}

	out_base->manifest      = m;
	out_base->iram_le_bytes = buf;
	out_base->spa_bytes     = buf + part_a_len;
	out_base->spa_byte_len  = part_b_len;
	out_base->sdts_raw      = pc_ptr + 80U;
	out_base->anchors_raw   = pc_ptr + 80U + (size_t)m.base_sdt_count * 24U;
	return 0;
}
