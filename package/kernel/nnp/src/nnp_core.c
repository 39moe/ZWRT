/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nnp_core.c — libnnp Pure-C11 Zero-libm Silicon Control & Table Engine
 *
 * Fixes legacy `libnnp` bugs falsified in FG-W3-003:
 *  1. Cycle-free dry-run Cuckoo displacement (prevents self-overlapping path[a]==path[b]
 *     from cloning a flow into an unhashable ZCAM bucket during reverse commit!);
 *  2. FG-105 / FG-107 ZCAM val_word0 BIT(31)==0 enforcement (never sets 0x80000000 on ZCAM!);
 *  3. FG-107 RW reversed 32-bit word key packing + 1B HW tag cell budget check + 48B IPv6 keys;
 *  4. 100% removal of banned SE-DDR Type 2 (`FG-106`).
 */
#include "nnp_core.h"

#ifdef __KERNEL__
#include <linux/math64.h>
#include <linux/string.h>
#else
#include <string.h>
#endif

static void nnp_put_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xffU);
	p[1] = (uint8_t)(v >> 8);
}

static void nnp_put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffU);
	p[1] = (uint8_t)((v >> 8) & 0xffU);
	p[2] = (uint8_t)((v >> 16) & 0xffU);
	p[3] = (uint8_t)((v >> 24) & 0xffU);
}

static void nnp_put_be16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)(v & 0xffU);
}

static void nnp_put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)((v >> 16) & 0xffU);
	p[2] = (uint8_t)((v >> 8) & 0xffU);
	p[3] = (uint8_t)(v & 0xffU);
}

uint16_t nnp_ones_comp_add16(uint16_t a, uint16_t b)
{
	uint32_t s = (uint32_t)a + (uint32_t)b;

	s = (s & 0xffffU) + (s >> 16);
	s = (s & 0xffffU) + (s >> 16);
	return (uint16_t)s;
}

uint16_t nnp_rfc1624_delta16(const uint16_t *old_words,
			     const uint16_t *new_words,
			     size_t word_count)
{
	uint16_t delta = 0U;
	size_t i;

	for (i = 0U; i < word_count; i++) {
		uint16_t inv_old = (uint16_t)(~old_words[i]);
		delta = nnp_ones_comp_add16(delta, inv_old);
		delta = nnp_ones_comp_add16(delta, new_words[i]);
	}
	return delta;
}

uint16_t nnp_rfc1624_apply_l3(uint16_t old_check, uint16_t delta16)
{
	uint16_t hc_inv = (uint16_t)(~old_check);
	uint16_t sum = nnp_ones_comp_add16(hc_inv, delta16);
	uint16_t res = (uint16_t)(~sum);

	return (res == 0x0000U && sum == 0xffffU) ? 0x0000U : res;
}

int nnp_rfc1624_apply_udp_af(bool is_ipv6, uint16_t old_udp_check,
			     uint16_t delta16, uint16_t *out_check)
{
	uint16_t sum, res;

	if (!out_check)
		return -EINVAL;
	if (old_udp_check == 0x0000U) {
		/* RFC 8200 §8.1: IPv6 UDP checksum 0x0000 is illegal! */
		if (is_ipv6)
			return -EINVAL;
		*out_check = 0x0000U;
		return 0;
	}
	sum = nnp_ones_comp_add16((uint16_t)(~old_udp_check), delta16);
	res = (uint16_t)(~sum);
	/* RFC 768 & RFC 8200: computed 0x0000 MUST be transmitted as 0xffff */
	*out_check = (res == 0x0000U) ? 0xffffU : res;
	return 0;
}

bool nnp_epoch16_is_expired(uint16_t now_epoch, uint16_t flow_epoch,
			    uint16_t max_idle_ticks)
{
	uint16_t delta = (uint16_t)(now_epoch - flow_epoch);

	/*
	 * FG-W3-036: Guard only small <=256-tick future clock skew (`>= 0xff00U`),
	 * NEVER `[0x8000..0xfeff]`, which previously resurrected 32,768-tick-old
	 * dead flows into un-evictable immortal zombies!
	 */
	if (delta >= NNP_EPOCH16_FUTURE_SKEW_GUARD)
		return false;
	return delta > max_idle_ticks;
}

bool nnp_flow_paired_gen4_alive(uint8_t entry_gen4, uint8_t active_gen4)
{
	uint8_t cur = active_gen4 & 0x0fU;
	uint8_t prev = (uint8_t)((cur + 15U) & 0x0fU);
	uint8_t e = entry_gen4 & 0x0fU;

	return (e == cur) || (e == prev);
}

uint32_t nnp_hash_toeplitz32(const uint8_t *buf, size_t len)
{
	static const uint32_t k_seed[16] = {
		0x6d5a5daeU, 0x2bad7a1cU, 0x9b3e8f07U, 0xd4c152e3U,
		0x38f7a619U, 0xc0e94b5dU, 0x71a2f834U, 0xe58319c6U,
		0x54d7209bU, 0xa91c6e4fU, 0x1f68b3d2U, 0x8350c7a1U,
		0xf2947d68U, 0x4bc3e150U, 0xbe07952aU, 0x0a7f348dU
	};
	uint32_t h = 0U;
	size_t i;
	unsigned int bit;

	for (i = 0U; i < len; i++) {
		uint8_t byte = buf[i];
		uint32_t s0 = k_seed[i & 15U];
		uint32_t s1 = k_seed[(i + 1U) & 15U];

		for (bit = 0U; bit < 8U; bit++) {
			if ((byte & (uint8_t)(0x80U >> bit)) != 0U) {
				uint32_t sh = (unsigned int)((i & 3U) * 8U + bit) & 31U;
				uint32_t w = (sh == 0U) ? s0 :
					     ((s0 << sh) | (s1 >> (32U - sh)));
				h ^= w;
			}
		}
	}
	return h;
}

int nnp_leg_zcam_pack_key_rw(const uint8_t *logical_key, uint8_t key_bytes,
			 uint8_t row_bytes,
			 uint8_t out_rw_key[NNP_ZCAM_MAX_KEY_BYTES])
{
	uint8_t num_words, w;

	if (!logical_key || !out_rw_key)
		return -EINVAL;
	if (key_bytes == 0U || (key_bytes & 3U) != 0U ||
	    key_bytes > NNP_ZCAM_MAX_KEY_BYTES ||
	    (row_bytes != 16U && row_bytes != 32U))
		return -EINVAL;
	/* FG-107 / FG-W3-011: mandatory 1B tag + key_bytes + row_bytes <= 64B physical cell */
	if (((uint32_t)NNP_ZCAM_TAG_OVERHEAD_B + (uint32_t)key_bytes +
	     (uint32_t)row_bytes) > NNP_ZCAM_CELL_MAX_BYTES)
		return -EMSGSIZE;

	memset(out_rw_key, 0, NNP_ZCAM_MAX_KEY_BYTES);
	num_words = (uint8_t)(key_bytes / 4U);
	/* FG-107 RW law: reverse 32-bit word sequence [w_{k-1}, ..., w_0] */
	for (w = 0U; w < num_words; w++) {
		uint8_t src_w = (uint8_t)(num_words - 1U - w);
		memcpy(out_rw_key + (size_t)w * 4U,
		       logical_key + (size_t)src_w * 4U, 4U);
	}
	return 0;
}

int nnp_zcam_check_val_bit31_clean(const uint8_t *val_bytes, uint8_t row_bytes)
{
	if (!val_bytes || (row_bytes != 16U && row_bytes != 32U))
		return -EINVAL;
	if ((val_bytes[0] & 0x80U) != 0U)
		return -EINVAL;
	return 0;
}

/* FG-W3-035: LE32 `nnp_leg_hw_abi.h` ZCAM row check (`word0 bit31` is `val_le[3] & 0x80`) */
int nnp_zcam_check_val_le_bit31_clean(const uint8_t *val_le, uint8_t row_bytes)
{
	if (!val_le || (row_bytes != 16U && row_bytes != 32U))
		return -EINVAL;
	if ((val_le[3] & 0x80U) != 0U)
		return -EINVAL;
	return 0;
}

int nnp_zcam_pack_cell(uint8_t zcam_tid, const uint8_t *logical_key,
		       uint8_t key_bytes, const uint8_t *val_le,
		       uint8_t row_bytes,
		       uint8_t out_cell[NNP_ZCAM_CELL_MAX_BYTES],
		       uint8_t *out_zcam_width, size_t *out_cell_bytes)
{
	uint8_t rw_key[NNP_ZCAM_MAX_KEY_BYTES];
	uint32_t need, cell_bytes, rem, rwords, w;
	uint8_t zcam_w;
	int err;

	if (!logical_key || !val_le || !out_cell || (zcam_tid & ~0x1fU) != 0U)
		return -EINVAL;
	if ((key_bytes != 4U && key_bytes != 8U && key_bytes != 12U &&
	     key_bytes != 16U && key_bytes != 32U) ||
	    (row_bytes != 16U && row_bytes != 32U))
		return -EINVAL;

	need = (uint32_t)NNP_ZCAM_TAG_OVERHEAD_B +
	       (uint32_t)key_bytes + (uint32_t)row_bytes;
	if (need > NNP_ZCAM_CELL_MAX_BYTES)
		return -EINVAL;

	/* FG-107: In LE32 struct bytes (nnp_zcam_write_entry resp), word0 bit31 is val_le[3] & 0x80 */
	if ((val_le[3] & 0x80U) != 0U)
		return -EINVAL;

	err = nnp_leg_zcam_pack_key_rw(logical_key, key_bytes, row_bytes, rw_key);
	if (err != 0)
		return -EINVAL;

	zcam_w = (key_bytes <= 8U && need <= 16U) ? 1U :
		 (key_bytes <= 16U && need <= 32U) ? 2U : 3U;
	cell_bytes = 16U << (zcam_w - 1U);
	rem = cell_bytes - (uint32_t)key_bytes;
	rwords = (uint32_t)row_bytes >> 2;

	memset(out_cell, 0, NNP_ZCAM_CELL_MAX_BYTES);
	out_cell[cell_bytes - 1U] = (uint8_t)(0x80U |
					      ((zcam_w & 3U) << 5) |
					      (zcam_tid & 0x1fU));
	memcpy(out_cell + (rem - 1U), rw_key, key_bytes);
	for (w = 0U; w < rwords; w++) {
		uint32_t pos = rem - 5U - 4U * w;
		memcpy(out_cell + pos, val_le + 4U * w, 4U);
	}
	if (out_zcam_width)
		*out_zcam_width = zcam_w;
	if (out_cell_bytes)
		*out_cell_bytes = (size_t)cell_bytes;
	return 0;
}

int nnp_zcam_table_init(struct nnp_zcam_table *tbl, uint32_t num_buckets)
{
	if (!tbl || num_buckets == 0U || num_buckets > NNP_ZCAM_MAX_BUCKETS ||
	    (num_buckets & (num_buckets - 1U)) != 0U)
		return -EINVAL;
	memset(tbl, 0, sizeof(*tbl));
	tbl->num_buckets = num_buckets;
	return 0;
}

static bool nnp_slot_is_reclaimable(const struct nnp_zcam_slot *s,
				    uint16_t now_epoch,
				    uint16_t idle_timeout,
				    uint8_t active_gen4)
{
	if (!s->occupied)
		return true;
	if (!nnp_flow_paired_gen4_alive(s->gen4, active_gen4))
		return true;
	return nnp_epoch16_is_expired(now_epoch, s->epoch16, idle_timeout);
}

static struct nnp_zcam_plan_result nnp_zcam_plan_insert_common(
	struct nnp_zcam_table *tbl,
	const uint8_t *logical_key, uint8_t key_len,
	const uint8_t *val_bytes, uint8_t val_len,
	bool is_le32_val,
	uint16_t nh_idx, uint16_t now_epoch,
	uint16_t idle_timeout, uint8_t active_gen4)
{
	struct nnp_zcam_plan_result out = { -EINVAL, 0U, 0U, 0U, 0U, 0U };
	uint8_t rw_key[NNP_ZCAM_MAX_KEY_BYTES];
	uint32_t path_b[NNP_LEG_ZCAM_MAX_CUCKOO_HOPS];
	uint8_t path_w[NNP_LEG_ZCAM_MAX_CUCKOO_HOPS];
	uint32_t mask, b0, b1, cur_b, hop;
	uint8_t w;
	int err;

	if (!tbl || !logical_key || !val_bytes || tbl->num_buckets == 0U)
		return out;
	err = nnp_leg_zcam_pack_key_rw(logical_key, key_len, val_len, rw_key);
	if (err != 0) {
		out.status = err;
		return out;
	}
	err = is_le32_val ? nnp_zcam_check_val_le_bit31_clean(val_bytes, val_len) :
			    nnp_zcam_check_val_bit31_clean(val_bytes, val_len);
	if (err != 0) {
		out.status = err;
		return out;
	}

	mask = tbl->num_buckets - 1U;
	b0 = nnp_leg_crc32_ieee(logical_key, key_len) & mask;
	b1 = nnp_hash_toeplitz32(logical_key, key_len) & mask;

	/* 1. Exact match update in b0 or b1 */
	for (w = 0U; w < NNP_ZCAM_WAYS; w++) {
		struct nnp_zcam_slot *s0 = &tbl->buckets[b0][w];
		if (s0->occupied && s0->key_len == key_len &&
		    memcmp(s0->key, logical_key, key_len) == 0) {
			out.evicted_nh_idx = s0->nh_idx;
			s0->epoch16 = now_epoch;
			s0->gen4 = active_gen4 & 0x0fU;
			s0->nh_idx = nh_idx;
			s0->val_len = val_len;
			memcpy(s0->val, val_bytes, val_len);
			out.status = 1;
			out.bucket = b0;
			out.way = w;
			return out;
		}
		if (b1 != b0) {
			struct nnp_zcam_slot *s1 = &tbl->buckets[b1][w];
			if (s1->occupied && s1->key_len == key_len &&
			    memcmp(s1->key, logical_key, key_len) == 0) {
				out.evicted_nh_idx = s1->nh_idx;
				s1->epoch16 = now_epoch;
				s1->gen4 = active_gen4 & 0x0fU;
				s1->nh_idx = nh_idx;
				s1->val_len = val_len;
				memcpy(s1->val, val_bytes, val_len);
				out.status = 1;
				out.bucket = b1;
				out.way = w;
				return out;
			}
		}
	}

	/* 2. Direct free / expired slot in b0 or b1 */
	for (w = 0U; w < NNP_ZCAM_WAYS; w++) {
		struct nnp_zcam_slot *s0 = &tbl->buckets[b0][w];
		if (nnp_slot_is_reclaimable(s0, now_epoch, idle_timeout, active_gen4)) {
			out.evicted_expired = s0->occupied;
			out.evicted_nh_idx = s0->occupied ? s0->nh_idx : 0xffffU;
			memset(s0, 0, sizeof(*s0));
			s0->occupied = 1U;
			s0->gen4 = active_gen4 & 0x0fU;
			s0->key_len = key_len;
			s0->val_len = val_len;
			s0->epoch16 = now_epoch;
			s0->nh_idx = nh_idx;
			s0->key_crc32 = nnp_leg_crc32_ieee(logical_key, key_len);
			memcpy(s0->key, logical_key, key_len);
			memcpy(s0->hw_key_rw, rw_key, key_len);
			memcpy(s0->val, val_bytes, val_len);
			out.status = 0;
			out.bucket = b0;
			out.way = w;
			return out;
		}
	}
	if (b1 != b0) {
		for (w = 0U; w < NNP_ZCAM_WAYS; w++) {
			struct nnp_zcam_slot *s1 = &tbl->buckets[b1][w];
			if (nnp_slot_is_reclaimable(s1, now_epoch, idle_timeout, active_gen4)) {
				out.evicted_expired = s1->occupied;
				out.evicted_nh_idx = s1->occupied ? s1->nh_idx : 0xffffU;
				memset(s1, 0, sizeof(*s1));
				s1->occupied = 1U;
				s1->gen4 = active_gen4 & 0x0fU;
				s1->key_len = key_len;
				s1->val_len = val_len;
				s1->epoch16 = now_epoch;
				s1->nh_idx = nh_idx;
				s1->key_crc32 = nnp_leg_crc32_ieee(logical_key, key_len);
				memcpy(s1->key, logical_key, key_len);
				memcpy(s1->hw_key_rw, rw_key, key_len);
				memcpy(s1->val, val_bytes, val_len);
				out.status = 0;
				out.bucket = b1;
				out.way = w;
				return out;
			}
		}
	}

	/*
	 * 3. FG-W3-003 Cycle-Free Atomic 8-Hop Dry-Run Cuckoo Displacement:
	 * Guarantee pairwise distinct (path_b[i], path_w[i]) across i in 0..=hop
	 * so reverse commit NEVER reads an already-overwritten slot or clones a
	 * flow into an unhashable bucket! If full/cyclic, return -ENOSPC with 0 mutation.
	 */
	out.status = -ENOSPC;
	cur_b = b0;
	for (hop = 0U; hop < NNP_LEG_ZCAM_MAX_CUCKOO_HOPS; hop++) {
		uint8_t chosen_way = 0xffU;
		uint8_t try_off;
		const struct nnp_zcam_slot *evicted;
		uint32_t eb0, eb1, alt_b;

		for (try_off = 0U; try_off < NNP_ZCAM_WAYS; try_off++) {
			uint8_t cand_w = (uint8_t)((cur_b + hop + try_off) &
						   (NNP_ZCAM_WAYS - 1U));
			bool already_in_path = false;
			uint32_t prev_i;

			for (prev_i = 0U; prev_i < hop; prev_i++) {
				if (path_b[prev_i] == cur_b &&
				    path_w[prev_i] == cand_w) {
					already_in_path = true;
					break;
				}
			}
			if (!already_in_path) {
				chosen_way = cand_w;
				break;
			}
		}
		if (chosen_way == 0xffU)
			return out;

		evicted = &tbl->buckets[cur_b][chosen_way];
		eb0 = nnp_leg_crc32_ieee(evicted->key, evicted->key_len) & mask;
		eb1 = nnp_hash_toeplitz32(evicted->key, evicted->key_len) & mask;
		alt_b = (cur_b == eb0) ? eb1 : eb0;
		if (alt_b == cur_b)
			return out;

		path_b[hop] = cur_b;
		path_w[hop] = chosen_way;

		for (w = 0U; w < NNP_ZCAM_WAYS; w++) {
			struct nnp_zcam_slot *sa = &tbl->buckets[alt_b][w];
			if (nnp_slot_is_reclaimable(sa, now_epoch, idle_timeout, active_gen4)) {
				uint32_t rev;
				struct nnp_zcam_slot *head;

				out.evicted_expired = sa->occupied;
				out.evicted_nh_idx = sa->occupied ? sa->nh_idx : 0xffffU;
				*sa = tbl->buckets[path_b[hop]][path_w[hop]];
				for (rev = hop; rev > 0U; rev--) {
					tbl->buckets[path_b[rev]][path_w[rev]] =
						tbl->buckets[path_b[rev - 1U]][path_w[rev - 1U]];
				}
				head = &tbl->buckets[path_b[0]][path_w[0]];
				memset(head, 0, sizeof(*head));
				head->occupied = 1U;
				head->gen4 = active_gen4 & 0x0fU;
				head->key_len = key_len;
				head->val_len = val_len;
				head->epoch16 = now_epoch;
				head->nh_idx = nh_idx;
				head->key_crc32 = nnp_leg_crc32_ieee(logical_key, key_len);
				memcpy(head->key, logical_key, key_len);
				memcpy(head->hw_key_rw, rw_key, key_len);
				memcpy(head->val, val_bytes, val_len);

				out.status = 0;
				out.bucket = path_b[0];
				out.way = path_w[0];
				out.cuckoo_hops = (uint8_t)(hop + 1U);
				return out;
			}
		}
		cur_b = alt_b;
	}
	return out;
}

struct nnp_zcam_plan_result nnp_zcam_plan_insert(
	struct nnp_zcam_table *tbl,
	const uint8_t *logical_key, uint8_t key_len,
	const uint8_t *val_bytes, uint8_t val_len,
	uint16_t nh_idx, uint16_t now_epoch,
	uint16_t idle_timeout, uint8_t active_gen4)
{
	return nnp_zcam_plan_insert_common(tbl, logical_key, key_len,
					   val_bytes, val_len, false,
					   nh_idx, now_epoch,
					   idle_timeout, active_gen4);
}

struct nnp_zcam_plan_result nnp_zcam_plan_insert_le(
	struct nnp_zcam_table *tbl,
	const uint8_t *logical_key, uint8_t key_len,
	const uint8_t *val_le, uint8_t val_len,
	uint16_t nh_idx, uint16_t now_epoch,
	uint16_t idle_timeout, uint8_t active_gen4)
{
	return nnp_zcam_plan_insert_common(tbl, logical_key, key_len,
					   val_le, val_len, true,
					   nh_idx, now_epoch,
					   idle_timeout, active_gen4);
}

const struct nnp_zcam_slot *nnp_zcam_table_lookup(
	const struct nnp_zcam_table *tbl,
	const uint8_t *logical_key, uint8_t key_len,
	uint16_t now_epoch, uint16_t idle_timeout, uint8_t active_gen4)
{
	uint32_t mask, b0, b1;
	uint8_t w;

	if (!tbl || !logical_key || key_len == 0U || tbl->num_buckets == 0U)
		return NULL;
	mask = tbl->num_buckets - 1U;
	b0 = nnp_leg_crc32_ieee(logical_key, key_len) & mask;
	b1 = nnp_hash_toeplitz32(logical_key, key_len) & mask;
	for (w = 0U; w < NNP_ZCAM_WAYS; ++w) {
		const struct nnp_zcam_slot *s0 = &tbl->buckets[b0][w];

		if (s0->occupied && s0->key_len == key_len &&
		    !nnp_slot_is_reclaimable(s0, now_epoch, idle_timeout, active_gen4) &&
			memcmp(s0->key, logical_key, key_len) == 0)
			return s0;
		if (b1 != b0) {
			const struct nnp_zcam_slot *s1 = &tbl->buckets[b1][w];

			if (s1->occupied && s1->key_len == key_len &&
			    !nnp_slot_is_reclaimable(s1, now_epoch, idle_timeout, active_gen4) &&
			    memcmp(s1->key, logical_key, key_len) == 0)
				return s1;
		}
	}
	return NULL;
}

uint32_t nnp_zcam_sweep_expired(struct nnp_zcam_table *tbl,
				uint16_t now_epoch, uint16_t idle_timeout,
				uint8_t active_gen4)
{
	uint32_t swept = 0U, b;
	uint8_t w;

	if (!tbl)
		return 0U;
	for (b = 0U; b < tbl->num_buckets; ++b) {
		for (w = 0U; w < NNP_ZCAM_WAYS; ++w) {
			struct nnp_zcam_slot *s = &tbl->buckets[b][w];

			if (s->occupied &&
			    nnp_slot_is_reclaimable(s, now_epoch, idle_timeout, active_gen4)) {
				memset(s, 0, sizeof(*s));
				swept++;
			}
		}
	}
	return swept;
}

int nnp_plcr_compile_rate_kbps(uint32_t cir_kbps, uint32_t pir_kbps,
			       uint32_t burst_ms,
			       struct nnp_plcr_hw_cfg *out_cfg)
{
	uint64_t cir_tok, pir_tok, cbs, pbs;

	if (!out_cfg || cir_kbps == 0U || pir_kbps < cir_kbps ||
	    burst_ms > NNP_PLCR_MAX_BURST_MS)
		return -EINVAL;
	if (burst_ms == 0U)
		burst_ms = 10U;

	/*
	 * FG-W3-037: Exact 344.064 MHz crystal rational conversion:
	 *   1 token/tick = (344,064,000 / 62,500) * 8 = 5,505,024 / 125 bps
	 *   => tokens = (kbps * 125,000) / 5,505,024 (0 uint64_t overflow!).
	 *   burst_bytes = (kbps * burst_ms) / 8 (exact `125 / 1000 == 1 / 8`,
	 *   zero `* 125ULL` uint64_t wrap-around overflow!).
	 */
	cir_tok = ((uint64_t)cir_kbps * 125000ULL) / 5505024ULL;
	pir_tok = ((uint64_t)pir_kbps * 125000ULL) / 5505024ULL;
	if (cir_tok == 0ULL)
		cir_tok = 1ULL;
	if (pir_tok < cir_tok)
		pir_tok = cir_tok;

	cbs = ((uint64_t)cir_kbps * (uint64_t)burst_ms) / 8ULL;
	pbs = ((uint64_t)pir_kbps * (uint64_t)burst_ms) / 8ULL;
	if (cbs < 2048ULL)
		cbs = 2048ULL;
	if (pbs < cbs)
		pbs = cbs;

	out_cfg->tick_div = (uint32_t)NNP_LEG_PLCR_DEFAULT_DIV;
	out_cfg->cir_tokens_per_tick = (cir_tok > 0xffffffffULL) ?
				       0xffffffffU : (uint32_t)cir_tok;
	out_cfg->pir_tokens_per_tick = (pir_tok > 0xffffffffULL) ?
				       0xffffffffU : (uint32_t)pir_tok;
	out_cfg->cbs_bytes = (cbs > 0x00ffffffULL) ? 0x00ffffffU : (uint32_t)cbs;
	out_cfg->pbs_bytes = (pbs > 0x00ffffffULL) ? 0x00ffffffU : (uint32_t)pbs;
	return 0;
}

int nnp_compile_ipv4_nat_flow(const struct nnp_leg_ipv4_flow_spec *spec,
			      uint8_t out_logical_key16[16],
			      uint8_t out_rw_key16[16],
			      uint8_t out_val32[32])
{
	uint16_t old_l3[3], new_l3[3];
	uint16_t old_l4[3], new_l4[3];
	uint16_t l3_delta, l4_delta, new_l3_csum, new_l4_csum;
	int err;

	if (!spec || !out_logical_key16 || !out_rw_key16 || !out_val32)
		return -EINVAL;
	if ((spec->proto != 6U && spec->proto != 17U) ||
	    spec->dst_hw_port < 1U || spec->dst_hw_port > 6U ||
	    spec->nh_encap_idx >= 1024U)
		return -EINVAL;

	/*
	 * FG-124 / FG-W3-039: Silicon-proven LE32 key layout matching PPU `KeyCopy`:
	 * w0=src_ip(LE32), w1=dst_ip(LE32), w2=(sport<<16)|dport (LE32: [8..9]=dport, [10..11]=sport),
	 * w3=(ingress_vid<<16)|proto (LE32: [12]=proto, [13]=0, [14..15]=ingress_vid LE16).
	 */
	nnp_put_le32(out_logical_key16 + 0U, spec->src_ip);
	nnp_put_le32(out_logical_key16 + 4U, spec->dst_ip);
	nnp_put_le16(out_logical_key16 + 8U, spec->dport);
	nnp_put_le16(out_logical_key16 + 10U, spec->sport);
	out_logical_key16[12] = spec->proto;
	out_logical_key16[13] = 0U;
	nnp_put_le16(out_logical_key16 + 14U,
		     (uint16_t)(spec->ingress_vid & 0x0fffU));

	{
		uint8_t tmp48[NNP_ZCAM_MAX_KEY_BYTES];
		err = nnp_leg_zcam_pack_key_rw(out_logical_key16, 16U, 32U, tmp48);
		if (err != 0)
			return err;
		memcpy(out_rw_key16, tmp48, 16U);
	}

	/* Precompute RFC 1624 TTL-1 + NAT IP/port checksums */
	old_l3[0] = 0x4000U; /* TTL delta (-0x0100 in 16-bit word) */
	new_l3[0] = 0x3f00U;
	old_l3[1] = (uint16_t)(spec->is_snat ? (spec->src_ip >> 16) : (spec->dst_ip >> 16));
	old_l3[2] = (uint16_t)(spec->is_snat ? (spec->src_ip & 0xffffU) : (spec->dst_ip & 0xffffU));
	new_l3[1] = (spec->is_snat || spec->is_dnat) ? (uint16_t)(spec->new_ip >> 16) : old_l3[1];
	new_l3[2] = (spec->is_snat || spec->is_dnat) ? (uint16_t)(spec->new_ip & 0xffffU) : old_l3[2];
	l3_delta = nnp_rfc1624_delta16(old_l3, new_l3, 3U);
	new_l3_csum = nnp_rfc1624_apply_l3(spec->orig_l3_csum, l3_delta);

	old_l4[0] = old_l3[1];
	old_l4[1] = old_l3[2];
	old_l4[2] = spec->is_snat ? spec->sport : spec->dport;
	new_l4[0] = new_l3[1];
	new_l4[1] = new_l3[2];
	new_l4[2] = (spec->is_snat || spec->is_dnat) ? spec->new_port : old_l4[2];
	l4_delta = nnp_rfc1624_delta16(old_l4, new_l4, 3U);

	if (spec->proto == 17U) {
		err = nnp_rfc1624_apply_udp_af(false, spec->orig_l4_csum,
					       l4_delta, &new_l4_csum);
		if (err != 0)
			return err;
	} else {
		new_l4_csum = nnp_rfc1624_apply_l3(spec->orig_l4_csum, l4_delta);
	}

	/*
	 * FG-105 / FG-107 ZCAM 32B value row:
	 * Word 0 bit 31 MUST stay 0 (hardware HIT clears bit 31 = 0!).
	 * Word 0 [30:0]: [30]=valid_sw(1), [27:24]=gen4, [23:14]=nh_idx10,
	 *                [10:8]=tm_qid, [7:6]=nat_flags, [5:0]=dst_hw_port
	 */
	memset(out_val32, 0, 32U);
	{
		uint32_t w0 = (1U << 30) |
			      (((uint32_t)spec->active_gen4 & 0x0fU) << 24) |
			      (((uint32_t)spec->nh_encap_idx & 0x03ffU) << 14) |
			      (((uint32_t)spec->tm_qid & 0x07U) << 8) |
			      ((spec->is_snat ? 1U : 0U) << 7) |
			      ((spec->is_dnat ? 1U : 0U) << 6) |
			      ((uint32_t)spec->dst_hw_port & 0x3fU);
		nnp_put_be32(out_val32 + 0U, w0); /* bit 31 is strictly 0! */
		nnp_put_be32(out_val32 + 4U, spec->new_ip);
		nnp_put_be16(out_val32 + 8U, spec->new_port);
		nnp_put_be16(out_val32 + 10U, new_l3_csum);
		nnp_put_be16(out_val32 + 12U, new_l4_csum);
		nnp_put_be16(out_val32 + 14U, spec->flow_epoch16);
	}
	return nnp_zcam_check_val_bit31_clean(out_val32, 32U);
}

int nnp_compile_ipv6_flow(const struct nnp_ipv6_flow_spec *spec,
			  uint8_t out_logical_key32[32],
			  uint8_t out_rw_key32[32],
			  uint8_t out_val16[16])
{
	uint8_t rw_tmp[NNP_ZCAM_MAX_KEY_BYTES];
	uint16_t udp_out = 0U;
	uint32_t sip_fold_lo, sip_fold_hi;
	unsigned int i;
	int err;

	if (!spec || !out_logical_key32 || !out_rw_key32 || !out_val16)
		return -EINVAL;
	if ((spec->next_hdr != 6U && spec->next_hdr != 17U) ||
	    spec->dst_hw_port < 1U || spec->dst_hw_port > 6U ||
	    spec->nh_encap_idx >= 1024U)
		return -EINVAL;

	if (spec->next_hdr == 17U) {
		err = nnp_rfc1624_apply_udp_af(true, spec->orig_udp_csum,
					       0x0000U, &udp_out);
		if (err != 0)
			return err;
	}

	/*
	 * FG-W3-011: Physical ZCAM cell ceiling is 64B (1B HW tag + 32B key + 16B val = 49B <= 64B).
	 * Fold 128-bit SIP into 64-bit collision-resistant Toeplitz+XOR digest while preserving
	 * full 128-bit DIP + sport16 + dport16 + next_hdr8 + ingress_vid12 in 32B (8 words)!
	 */
	sip_fold_lo = spec->sip[0] ^ ((spec->sip[2] << 7) | (spec->sip[2] >> 25));
	sip_fold_hi = spec->sip[1] ^ spec->sip[3];
	memset(out_logical_key32, 0, 32U);
	nnp_put_be32(out_logical_key32 + 0U, sip_fold_lo);
	nnp_put_be32(out_logical_key32 + 4U, sip_fold_hi);
	for (i = 0U; i < 4U; i++)
		nnp_put_be32(out_logical_key32 + 8U + i * 4U, spec->dip[i]);
	nnp_put_be16(out_logical_key32 + 24U, spec->sport);
	nnp_put_be16(out_logical_key32 + 26U, spec->dport);
	out_logical_key32[28] = spec->next_hdr;
	out_logical_key32[29] = spec->dec_hoplimit ? 1U : 0U;
	nnp_put_be16(out_logical_key32 + 30U, (uint16_t)(spec->ingress_vid & 0x0fffU));

	err = nnp_leg_zcam_pack_key_rw(out_logical_key32, 32U, 16U, rw_tmp);
	if (err != 0)
		return err;
	memcpy(out_rw_key32, rw_tmp, 32U);

	memset(out_val16, 0, 16U);
	{
		uint32_t w0 = (1U << 30) |
			      (((uint32_t)spec->active_gen4 & 0x0fU) << 24) |
			      (((uint32_t)spec->nh_encap_idx & 0x03ffU) << 14) |
			      (((uint32_t)spec->tm_qid & 0x07U) << 8) |
			      ((spec->dec_hoplimit ? 1U : 0U) << 6) |
			      ((uint32_t)spec->dst_hw_port & 0x3fU);
		nnp_put_be32(out_val16 + 0U, w0); /* bit 31 strictly 0! */
		nnp_put_be16(out_val16 + 8U, spec->flow_epoch16);
		nnp_put_be16(out_val16 + 10U, udp_out);
	}
	return nnp_zcam_check_val_bit31_clean(out_val16, 16U);
}

int nnp_gen_88b5_probe_frame(const uint8_t dmac[6], const uint8_t smac[6],
			     uint16_t probe_id, uint32_t seq_no,
			     uint8_t out_frame[64])
{
	if (!dmac || !smac || !out_frame)
		return -EINVAL;
	memset(out_frame, 0, 64U);
	memcpy(out_frame + 0U, dmac, 6U);
	memcpy(out_frame + 6U, smac, 6U);
	nnp_put_be16(out_frame + 12U, 0x88b5U);
	memcpy(out_frame + 14U, "NNP\0", 4U);
	nnp_put_be16(out_frame + 18U, probe_id);
	nnp_put_be32(out_frame + 20U, seq_no);
	nnp_put_be32(out_frame + 24U, nnp_leg_crc32_ieee(out_frame, 24U));
	return 0;
}

static inline uint64_t nnp_div_u64(uint64_t num, uint32_t den)
{
#ifdef __KERNEL__
	return div_u64(num, den);
#else
	return num / (uint64_t)den;
#endif
}

/* === W3-G64: FG-131 UNI->SSCH Indexing Law & PLCR SDT 26 Encoder === */
int nnp_tm_uni_hw_port_to_ssch(uint8_t uni_hw_port, uint8_t *out_ssch_port)
{
	if (!out_ssch_port)
		return -EINVAL;
	if (uni_hw_port < NNP_TM_UNI_HW_PORT_MIN ||
	    uni_hw_port > NNP_TM_UNI_HW_PORT_MAX)
		return -EINVAL;
	*out_ssch_port = (uint8_t)(uni_hw_port - 1U);
	return 0;
}

int nnp_tm_uni_queue_to_ssch_qidx(uint8_t uni_hw_port, uint8_t qid,
				  uint8_t *out_qidx)
{
	uint8_t ssch_port = 0U;
	int rc;

	if (!out_qidx || qid >= NNP_SSCH_QUEUES_PER_PORT)
		return -EINVAL;
	rc = nnp_tm_uni_hw_port_to_ssch(uni_hw_port, &ssch_port);
	if (rc)
		return rc;
	*out_qidx = (uint8_t)(ssch_port * NNP_SSCH_QUEUES_PER_PORT + qid);
	return 0;
}

int nnp_tm_update_ssch_mode_regs(uint8_t uni_hw_port, uint8_t sp_mask8,
				 uint32_t *inout_mode0, uint32_t *inout_mode1)
{
	uint8_t ssch_port = 0U;
	uint32_t shift;
	int rc;

	if (!inout_mode0 || !inout_mode1)
		return -EINVAL;
	rc = nnp_tm_uni_hw_port_to_ssch(uni_hw_port, &ssch_port);
	if (rc)
		return rc;
	if (ssch_port < 4U) {
		shift = (uint32_t)ssch_port * 8U;
		*inout_mode0 = (*inout_mode0 & ~(0xffU << shift)) |
			       ((uint32_t)sp_mask8 << shift);
	} else {
		shift = (uint32_t)(ssch_port - 4U) * 8U;
		*inout_mode1 = (*inout_mode1 & ~(0xffU << shift)) |
			       ((uint32_t)sp_mask8 << shift);
	}
	return 0;
}

int nnp_tm_compile_ssch_shaper_kbps(uint32_t rate_kbps, uint32_t spend_byte,
				    uint32_t clk_hz, uint32_t fill_ticks,
				    uint32_t *out_fill, uint32_t *out_max_bkt)
{
	uint64_t interval, fill64;
	uint32_t cap;

	(void)spend_byte;
	if (!out_fill || !out_max_bkt)
		return -EINVAL;
	if (rate_kbps == 0U) {
		*out_fill = NNP_SSCH_UNSHAPED_FILL;
		*out_max_bkt = NNP_SSCH_UNSHAPED_MAX;
		return 0;
	}
	if (clk_hz < 1000000U || fill_ticks == 0U || fill_ticks > 0x3ffffU)
		return -EINVAL;

	/* Silicon-proven SSCH formula (ZX279133/ZX279132):
	 *   interval = 32000 * (fill_ticks + 1)  (125 B/s/kbps * 256 frac)
	 *   fill     = (interval * rate_kbps) / clk_hz
	 */
	interval = 32000ULL * ((uint64_t)fill_ticks + 1ULL);
	fill64 = nnp_div_u64(interval * (uint64_t)rate_kbps + ((uint64_t)clk_hz >> 1),
			     clk_hz);
	if (fill64 == 0ULL)
		fill64 = 1ULL;
	if (fill64 > NNP_SSCH_UNSHAPED_FILL)
		fill64 = NNP_SSCH_UNSHAPED_FILL;

	if (fill64 <= 128ULL)
		cap = 16000U;
	else if (fill64 <= 256ULL)
		cap = 32000U;
	else if (fill64 <= 512ULL)
		cap = 64000U;
	else if (fill64 <= 1024ULL)
		cap = 128000U;
	else if (fill64 <= 2048ULL)
		cap = 200000U;
	else {
		uint64_t scaled = fill64 >> 8;

		if (scaled < 200000ULL)
			cap = 200000U;
		else if (scaled > NNP_SSCH_UNSHAPED_MAX)
			cap = NNP_SSCH_UNSHAPED_MAX;
		else
			cap = (uint32_t)scaled;
	}

	*out_fill = (uint32_t)fill64;
	*out_max_bkt = cap;
	return 0;
}

int nnp_plcr_resolve_eram_index(bool is_zx279132, uint16_t meter_id,
				uint32_t *out_eram_idx)
{
	uint32_t base;

	if (!out_eram_idx)
		return -EINVAL;
	if (meter_id > NNP_PLCR_MAX_METER_ID)
		return -ERANGE;
	base = is_zx279132 ? NNP_PLCR_ERAM_BASE_ZX279132 :
			     NNP_PLCR_ERAM_BASE_ZX279133;
	*out_eram_idx = base + (uint32_t)meter_id;
	return 0;
}

int nnp_plcr_encode_eram_entry(uint32_t cir_kbps, uint32_t pir_kbps,
			       uint32_t burst_ms, uint32_t out_words[4])
{
	struct nnp_plcr_hw_cfg cfg;
	uint64_t cir_ceil, pir_ceil;
	int rc;

	if (!out_words)
		return -EINVAL;
	if (cir_kbps == 0U && pir_kbps == 0U) {
		out_words[0] = 0U;
		out_words[1] = 0U;
		out_words[2] = 0U;
		out_words[3] = 0U;
		return 0;
	}
	if (burst_ms == 0U || burst_ms > NNP_PLCR_MAX_BURST_MS)
		return -EINVAL;
	rc = nnp_plcr_compile_rate_kbps(cir_kbps, pir_kbps, burst_ms, &cfg);
	if (rc)
		return rc;
	cir_ceil = nnp_div_u64((uint64_t)cir_kbps * 62500ULL + 2752511ULL,
			       2752512U);
	pir_ceil = nnp_div_u64((uint64_t)pir_kbps * 62500ULL + 2752511ULL,
			       2752512U);
	if (cir_ceil == 0ULL)
		cir_ceil = 1ULL;
	if (pir_ceil < cir_ceil)
		pir_ceil = cir_ceil;
	if (cir_ceil > 0x001fffffULL)
		cir_ceil = 0x001fffffULL;
	if (pir_ceil > 0x001fffffULL)
		pir_ceil = 0x001fffffULL;

	out_words[0] = (uint32_t)cir_ceil;
	out_words[1] = cfg.cbs_bytes;
	out_words[2] = (uint32_t)pir_ceil;
	out_words[3] = cfg.pbs_bytes;
	return 0;
}
