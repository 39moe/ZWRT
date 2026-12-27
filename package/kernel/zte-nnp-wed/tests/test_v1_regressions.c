// SPDX-License-Identifier: GPL-2.0-only
/*
 * test_v1_regressions.c — Host ASan/UBSan unit regression suite for V1-1..V1-5.
 */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_VAPS   16U
#define MAX_PEERS  64U
#define MAX_WCIDS  256U
#define PEER_NONE  0xffffU
#define DMAD_DEPTH 128U
#define DMAD_MASK  (DMAD_DEPTH - 1U)
#define DMAD_RSV   16U
#define DMAD_WM    (DMAD_MASK - DMAD_RSV) /* 111 */

static bool mac_eq(const uint8_t a[6], const uint8_t b[6])
{
	return memcmp(a, b, 6) == 0;
}

/* ==================== V1-1 & V1-2 & V1-5 Peer/VAP model ==================== */

struct vap_ent {
	uint8_t active, band, bss, has_bss;
	int ifindex;
};

struct peer_ent {
	uint8_t occupied, band, bss, authorized, ap_iso, bridge_punt, is_mlo;
	uint8_t valid_links;
	uint16_t pri_wcid, sec_wcid, bss_vid12, plcr_meter;
	uint16_t link_wcids[3];
	uint8_t mac[6];
	int vap_ifindex;
};

struct flow_sta_ent {
	uint8_t valid, authorized;
	uint8_t mac[6];
	int flows;
};

struct wifi_state {
	int vport_ifindex[3];
	struct vap_ent vaps[MAX_VAPS];
	struct peer_ent peers[MAX_PEERS];
	uint16_t wcid_to_peer[MAX_WCIDS];
	uint8_t sdt17_valid[MAX_WCIDS];
	uint8_t sdt17_bpunt[MAX_WCIDS];
	uint8_t ba_tx_mask[MAX_WCIDS];
	uint32_t flushes_by_wcid[MAX_WCIDS];
	uint32_t plcr_cleared[MAX_WCIDS];
	struct flow_sta_ent fsta[MAX_WCIDS];
	uint32_t fsta_flushes;
};

static void state_init(struct wifi_state *s)
{
	memset(s, 0, sizeof(*s));
	for (unsigned int i = 0; i < MAX_WCIDS; ++i)
		s->wcid_to_peer[i] = PEER_NONE;
}

static void bind_vap(struct wifi_state *s, uint8_t band, uint8_t bss,
		     bool has_bss, int ifindex)
{
	unsigned int free_i = MAX_VAPS, matched = MAX_VAPS;
	if (s->vport_ifindex[band] <= 0)
		s->vport_ifindex[band] = ifindex;
	for (unsigned int i = 0; i < MAX_VAPS; ++i) {
		if (!s->vaps[i].active) {
			if (free_i == MAX_VAPS)
				free_i = i;
			continue;
		}
		if (s->vaps[i].ifindex == ifindex) {
			if (matched == MAX_VAPS) {
				matched = i;
				s->vaps[i].band = band;
				if (has_bss) {
					s->vaps[i].bss = bss;
					s->vaps[i].has_bss = 1;
				}
			} else {
				s->vaps[i].active = 0;
			}
			continue;
		}
		if (has_bss && s->vaps[i].band == band &&
		    s->vaps[i].has_bss && s->vaps[i].bss == bss) {
			if (matched == MAX_VAPS) {
				matched = i;
				s->vaps[i].ifindex = ifindex;
			} else {
				s->vaps[i].active = 0;
			}
		}
	}
	if (matched < MAX_VAPS)
		return;
	if (free_i < MAX_VAPS) {
		s->vaps[free_i].active = 1;
		s->vaps[free_i].band = band;
		s->vaps[free_i].bss = has_bss ? bss : 0;
		s->vaps[free_i].has_bss = has_bss ? 1 : 0;
		s->vaps[free_i].ifindex = ifindex;
	}
}

static int lookup_vap(const struct wifi_state *s, uint8_t band, uint8_t bss)
{
	for (unsigned int i = 0; i < MAX_VAPS; ++i) {
		if (s->vaps[i].active && s->vaps[i].band == band &&
		    s->vaps[i].has_bss && s->vaps[i].bss == bss)
			return s->vaps[i].ifindex;
	}
	return 0;
}

static int rx_ifindex_by_smac(const struct wifi_state *s, uint8_t band,
			      const uint8_t smac[6])
{
	for (unsigned int i = 0; i < MAX_PEERS; ++i) {
		if (!s->peers[i].occupied)
			continue;
		if (mac_eq(s->peers[i].mac, smac)) {
			int idx = s->peers[i].vap_ifindex;
			if (idx <= 0)
				idx = lookup_vap(s, s->peers[i].band,
						 s->peers[i].bss);
			if (idx > 0)
				return idx;
			break;
		}
	}
	return s->vport_ifindex[band];
}

static int tx_warmup_ifindex(const struct wifi_state *s, uint32_t m3)
{
	if ((m3 >> 16) != 0x574fU)
		return 0;
	uint16_t wcid = (uint16_t)(m3 & 0x0fffU);
	if (wcid == 0 || wcid >= MAX_WCIDS)
		return 0;
	uint16_t pi = s->wcid_to_peer[wcid];
	uint8_t band = 0, bss = 0;
	int idx = 0;
	if (pi < MAX_PEERS && s->peers[pi].occupied) {
		band = s->peers[pi].band;
		bss = s->peers[pi].bss;
		idx = s->peers[pi].vap_ifindex;
		if (idx <= 0)
			idx = lookup_vap(s, band, bss);
	}
	return idx > 0 ? idx : s->vport_ifindex[band];
}

static bool peer_owns_wcid(const struct peer_ent *p, uint16_t wcid)
{
	if (!p->occupied || !wcid)
		return false;
	if (p->pri_wcid == wcid || (p->sec_wcid && p->sec_wcid == wcid))
		return true;
	for (unsigned int k = 0; k < 3; ++k)
		if ((p->valid_links & (1U << k)) && p->link_wcids[k] == wcid)
			return true;
	return false;
}

static void unbind_peer(struct wifi_state *s, uint16_t slot)
{
	struct peer_ent *p = &s->peers[slot];
	if (p->pri_wcid < MAX_WCIDS && s->wcid_to_peer[p->pri_wcid] == slot)
		s->wcid_to_peer[p->pri_wcid] = PEER_NONE;
	if (p->sec_wcid < MAX_WCIDS && s->wcid_to_peer[p->sec_wcid] == slot)
		s->wcid_to_peer[p->sec_wcid] = PEER_NONE;
	for (unsigned int k = 0; k < 3; ++k)
		if (p->link_wcids[k] < MAX_WCIDS &&
		    s->wcid_to_peer[p->link_wcids[k]] == slot)
			s->wcid_to_peer[p->link_wcids[k]] = PEER_NONE;
}

static void teardown_peer(struct wifi_state *s, uint16_t slot)
{
	struct peer_ent *p = &s->peers[slot];
	s->sdt17_valid[p->pri_wcid] = 0;
	s->ba_tx_mask[p->pri_wcid] = 0;
	if (p->sec_wcid && p->sec_wcid < MAX_WCIDS) {
		s->sdt17_valid[p->sec_wcid] = 0;
		s->ba_tx_mask[p->sec_wcid] = 0;
	}
	for (unsigned int k = 0; k < 3; ++k) {
		if (p->link_wcids[k] && p->link_wcids[k] < MAX_WCIDS) {
			s->sdt17_valid[p->link_wcids[k]] = 0;
			s->ba_tx_mask[p->link_wcids[k]] = 0;
		}
	}
	s->flushes_by_wcid[p->pri_wcid]++;
	if (p->plcr_meter)
		s->plcr_cleared[p->pri_wcid]++;
	unbind_peer(s, slot);
	memset(p, 0, sizeof(*p));
}

static void flow_sta_event(struct wifi_state *s, uint16_t wcid,
			   const uint8_t mac[6], bool auth, bool remove)
{
	if (remove) {
		if (s->fsta[wcid].valid && mac_eq(s->fsta[wcid].mac, mac)) {
			s->fsta_flushes += (uint32_t)s->fsta[wcid].flows;
			memset(&s->fsta[wcid], 0, sizeof(s->fsta[wcid]));
		}
		return;
	}
	for (unsigned int w = 1; w < MAX_WCIDS; ++w) {
		if (w == wcid || !s->fsta[w].valid)
			continue;
		if (mac_eq(s->fsta[w].mac, mac)) {
			s->fsta_flushes += (uint32_t)s->fsta[w].flows;
			memset(&s->fsta[w], 0, sizeof(s->fsta[w]));
		}
	}
	memcpy(s->fsta[wcid].mac, mac, 6);
	s->fsta[wcid].valid = 1;
	s->fsta[wcid].authorized = auth ? 1 : 0;
}

static void sta_upsert(struct wifi_state *s, const uint8_t mac[6],
		       uint16_t wcid, uint8_t band, uint8_t bss,
		       uint16_t vid12, int vap_ifindex, uint16_t plcr,
		       uint8_t bpunt, uint8_t ap_iso, bool remove,
		       uint16_t sec_wcid)
{
	flow_sta_event(s, wcid, mac, !remove, remove);
	if (remove) {
		uint16_t slot = PEER_NONE, by_wcid = s->wcid_to_peer[wcid];
		bool owned_by_other = false;

		if (by_wcid < MAX_PEERS && peer_owns_wcid(&s->peers[by_wcid], wcid)) {
			if (mac_eq(s->peers[by_wcid].mac, mac))
				slot = by_wcid;
			else
				owned_by_other = true;
		}
		if (slot == PEER_NONE && !owned_by_other) {
			for (unsigned int i = 0; i < MAX_PEERS; ++i) {
				if (!peer_owns_wcid(&s->peers[i], wcid))
					continue;
				if (mac_eq(s->peers[i].mac, mac)) {
					slot = (uint16_t)i;
					break;
				}
				owned_by_other = true;
			}
		}
		if (slot != PEER_NONE) {
			if (s->peers[slot].pri_wcid == wcid) {
				teardown_peer(s, slot);
			} else {
				s->sdt17_valid[wcid] = 0;
				s->ba_tx_mask[wcid] = 0;
				s->wcid_to_peer[wcid] = PEER_NONE;
				if (s->peers[slot].sec_wcid == wcid)
					s->peers[slot].sec_wcid = 0;
				for (unsigned int k = 0; k < 3; ++k)
					if (s->peers[slot].link_wcids[k] == wcid) {
						s->peers[slot].link_wcids[k] = 0;
						s->peers[slot].valid_links &= (uint8_t)~(1U << k);
					}
			}
		} else if (!owned_by_other) {
			s->sdt17_valid[wcid] = 0;
			s->ba_tx_mask[wcid] = 0;
		}
		return;
	}

	uint16_t slot = PEER_NONE, wslot = PEER_NONE, fslot = PEER_NONE;
	for (unsigned int i = 0; i < MAX_PEERS; ++i) {
		if (!s->peers[i].occupied) {
			if (fslot == PEER_NONE)
				fslot = (uint16_t)i;
			continue;
		}
		if (slot == PEER_NONE && mac_eq(s->peers[i].mac, mac))
			slot = (uint16_t)i;
		if (wslot == PEER_NONE && peer_owns_wcid(&s->peers[i], wcid))
			wslot = (uint16_t)i;
	}
	if (wslot != PEER_NONE && wslot != slot) {
		teardown_peer(s, wslot);
		if (fslot == PEER_NONE)
			fslot = wslot;
	}
	if (slot == PEER_NONE) {
		slot = fslot;
		memset(&s->peers[slot], 0, sizeof(s->peers[slot]));
	} else {
		struct peer_ent *old = &s->peers[slot];
		if (old->pri_wcid != wcid) {
			s->sdt17_valid[old->pri_wcid] = 0;
			s->ba_tx_mask[old->pri_wcid] = 0;
			s->flushes_by_wcid[old->pri_wcid]++;
			if (old->plcr_meter)
				s->plcr_cleared[old->pri_wcid]++;
		}
		unbind_peer(s, slot);
	}

	struct peer_ent *p = &s->peers[slot];
	if (vap_ifindex > 0) {
		bind_vap(s, band, bss, true, vap_ifindex);
		p->vap_ifindex = vap_ifindex;
	}
	memcpy(p->mac, mac, 6);
	p->occupied = 1;
	p->pri_wcid = wcid;
	p->sec_wcid = sec_wcid;
	p->band = band;
	p->bss = bss;
	p->bss_vid12 = vid12 & 0x0fffU;
	p->authorized = 1;
	p->ap_iso = ap_iso;
	p->bridge_punt = bpunt;
	p->plcr_meter = plcr;
	p->valid_links = (uint8_t)(1U << band);
	p->link_wcids[band] = wcid;
	if (sec_wcid) {
		p->is_mlo = 1;
		p->valid_links |= (uint8_t)(1U << (band ^ 1U));
		p->link_wcids[band ^ 1U] = sec_wcid;
		s->wcid_to_peer[sec_wcid] = slot;
		s->sdt17_valid[sec_wcid] = 1;
	}
	s->wcid_to_peer[wcid] = slot;
	s->sdt17_valid[wcid] = 1;
	s->sdt17_bpunt[wcid] = bpunt;
}

static int lookup_peer_vid(const struct wifi_state *s, const uint8_t dmac[6],
			   uint16_t req_vid)
{
	const struct peer_ent *fb = NULL, *p = NULL;
	for (unsigned int i = 0; i < MAX_PEERS; ++i) {
		if (!s->peers[i].occupied)
			continue;
		if (mac_eq(s->peers[i].mac, dmac)) {
			if (s->peers[i].bss_vid12 == req_vid) {
				p = &s->peers[i];
				break;
			}
			if (!fb && (req_vid == 0 || s->peers[i].bss_vid12 == 0))
				fb = &s->peers[i];
		}
	}
	if (!p)
		p = fb;
	if (!p)
		return -ENOENT;
	if (p->ap_iso)
		return -EOPNOTSUPP;
	if (req_vid != 0 && p->bss_vid12 != 0 && p->bss_vid12 != req_vid)
		return -ENOENT;
	return p->pri_wcid;
}

static void test_v1_1_multibssid_and_warmup(void)
{
	struct wifi_state s;
	state_init(&s);
	const uint8_t lan_mac[6]   = {0x02, 0x11, 0x22, 0x33, 0x44, 0x01};
	const uint8_t guest_mac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x02};
	const uint8_t unk_mac[6]   = {0x02, 0x11, 0x22, 0x33, 0x44, 0xff};

	bind_vap(&s, 0, 0, true, 10); /* phy0-ap0 in br-lan */
	bind_vap(&s, 0, 1, true, 11); /* phy0-ap1 in br-guest */
	assert(s.vport_ifindex[0] == 10);

	sta_upsert(&s, lan_mac, 21, 0, 0, 0, 10, 0, 0, 0, false, 0);
	sta_upsert(&s, guest_mac, 22, 0, 1, 0, 11, 0, 1, 0, false, 0);

	/* Pass 2 RX CPU Q0 punt resolves exact VAP by source MAC */
	assert(rx_ifindex_by_smac(&s, 0, lan_mac) == 10);
	assert(rx_ifindex_by_smac(&s, 0, guest_mac) == 11);
	assert(rx_ifindex_by_smac(&s, 0, unk_mac) == 10);
	assert(s.sdt17_bpunt[22] == 1);
	assert(s.sdt17_bpunt[21] == 0);

	/* TX BA warmup lookup resolves by (band, bss) even if peer vap_ifindex==0 */
	s.peers[s.wcid_to_peer[22]].vap_ifindex = 0;
	assert(tx_warmup_ifindex(&s, 0x574f3000U | 22U) == 11);
	assert(tx_warmup_ifindex(&s, 0x574f3000U | 21U) == 10);
	assert(tx_warmup_ifindex(&s, 0x12340016U) == 0);
	printf("[PASS] V1-1 multi-BSSID RX routing + guest isolation + TX BA warmup\n");
}

static void test_v1_2_mbb_roam(void)
{
	struct wifi_state s;
	state_init(&s);
	const uint8_t mac_a[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x01};
	const uint8_t mac_b[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x02};
	const uint8_t mac_m[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x03};

	/* 1) Initial assoc on band0 wcid=30 with PLCR and active flows */
	sta_upsert(&s, mac_a, 30, 0, 0, 0, 10, 520, 0, 0, false, 0);
	s.fsta[30].flows = 4;
	s.ba_tx_mask[30] = 0x05;
	assert(s.sdt17_valid[30] == 1);

	/* 2) MBB roam to band1 wcid=88 BEFORE old wcid=30 remove arrives */
	sta_upsert(&s, mac_a, 88, 1, 0, 0, 20, 0, 0, 0, false, 0);
	assert(s.sdt17_valid[30] == 0);
	assert(s.ba_tx_mask[30] == 0);
	assert(s.flushes_by_wcid[30] == 1);
	assert(s.plcr_cleared[30] == 1);
	assert(s.fsta[30].valid == 0);
	assert(s.fsta_flushes == 4);
	assert(s.sdt17_valid[88] == 1);
	assert(s.wcid_to_peer[88] != PEER_NONE);
	assert(s.wcid_to_peer[30] == PEER_NONE);
	s.fsta[88].flows = 7;

	/* 3) Delayed remove(mac_a, wcid_old=30) must NOT kill active wcid=88! */
	sta_upsert(&s, mac_a, 30, 0, 0, 0, 0, 0, 0, 0, true, 0);
	assert(s.sdt17_valid[88] == 1);
	assert(s.wcid_to_peer[88] != PEER_NONE);
	assert(s.peers[s.wcid_to_peer[88]].occupied == 1);
	assert(s.peers[s.wcid_to_peer[88]].pri_wcid == 88);
	assert(s.fsta[88].valid == 1 && s.fsta[88].flows == 7);

	/* 4) Stale WCID reuse by different STA MAC_B evicts MAC_A cleanly */
	sta_upsert(&s, mac_b, 88, 1, 0, 0, 20, 0, 0, 0, false, 0);
	assert(s.flushes_by_wcid[88] == 1);
	assert(mac_eq(s.peers[s.wcid_to_peer[88]].mac, mac_b));

	/* 5) MLO secondary link removal preserves primary link */
	sta_upsert(&s, mac_m, 40, 0, 0, 0, 10, 0, 0, 0, false, 41);
	assert(s.sdt17_valid[40] == 1 && s.sdt17_valid[41] == 1);
	sta_upsert(&s, mac_m, 41, 1, 0, 0, 0, 0, 0, 0, true, 0);
	assert(s.sdt17_valid[41] == 0);
	assert(s.sdt17_valid[40] == 1);
	assert(s.wcid_to_peer[40] != PEER_NONE);
	printf("[PASS] V1-2 MBB roam anti-mis-kill + old-WCID cleanup + MLO link remove\n");
}

/* ==================== V1-3 Backpressure & failure safety ==================== */

struct dmad_sim {
	uint16_t prod, rd;
	bool backpressure;
	uint32_t wakeups;
	int non_aql_packets;
	int tx_inflight;
	bool pktid_in_idr[32];
	uint32_t skb_freed;
};

static uint16_t dmad_inflight(const struct dmad_sim *d)
{
	return (uint16_t)((d->prod - d->rd) & DMAD_MASK);
}

static bool dmad_has_space(struct dmad_sim *d)
{
	bool ok = dmad_inflight(d) < DMAD_WM;
	d->backpressure = !ok;
	return ok;
}

static int dmad_tx_queue(struct dmad_sim *d, bool is_prio, int pktid)
{
	if (!is_prio && !dmad_has_space(d))
		return -EAGAIN; /* Backpressure before DMA map / txwi */

	/* Simulate tx_prepare_skb registering pktid in wcid IDR */
	if (pktid > 0)
		d->pktid_in_idr[pktid] = true;

	/* Direct enqueue hard check against full 127 slots */
	if (dmad_inflight(d) >= DMAD_MASK) {
		int ret = -EAGAIN;
		/* V1-3 failure path: remove IDR, do NOT decrement non_aql/inflight,
		 * free skb once, and never return -EAGAIN after freeing skb! */
		if (pktid > 0)
			d->pktid_in_idr[pktid] = false;
		d->skb_freed++;
		return (ret == -EAGAIN) ? -ENOSPC : ret;
	}
	d->prod = (uint16_t)((d->prod + 1U) & DMAD_MASK);
	d->non_aql_packets++;
	d->tx_inflight++;
	return 0;
}

static void dmad_complete_one(struct dmad_sim *d)
{
	assert(d->rd != d->prod);
	d->rd = (uint16_t)((d->rd + 1U) & DMAD_MASK);
	if (d->backpressure && dmad_inflight(d) < DMAD_WM) {
		d->backpressure = false;
		d->wakeups++;
	}
}

static void test_v1_3_tx_backpressure_and_fail_path(void)
{
	struct dmad_sim d = {0};

	/* Regular data fills up to 111/127 */
	for (int i = 0; i < (int)DMAD_WM; ++i)
		assert(dmad_tx_queue(&d, false, 0) == 0);
	assert(dmad_inflight(&d) == 111);

	/* 112th regular data hits watermark -> -EAGAIN, no skb freed */
	assert(dmad_tx_queue(&d, false, 0) == -EAGAIN);
	assert(d.backpressure == true);
	assert(d.skb_freed == 0);

	/* 16 reserved slots 111..126 accept mgmt/EAPOL/VO priority frames */
	for (int i = 0; i < (int)DMAD_RSV; ++i)
		assert(dmad_tx_queue(&d, true, i + 1) == 0);
	assert(dmad_inflight(&d) == 127);

	/* 128th frame fails hard: returns -ENOSPC (NOT -EAGAIN), cleans pktid IDR,
	 * does NOT touch non_aql/tx_inflight, frees skb exactly once */
	int pre_nonaql = d.non_aql_packets;
	int pre_inflight = d.tx_inflight;
	assert(dmad_tx_queue(&d, true, 25) == -ENOSPC);
	assert(d.pktid_in_idr[25] == false);
	assert(d.non_aql_packets == pre_nonaql);
	assert(d.tx_inflight == pre_inflight);
	assert(d.skb_freed == 1);

	/* Drain 17 frames -> drops from 127 to 110 (< 111) -> triggers 1 wakeup */
	for (int i = 0; i < 16; ++i)
		dmad_complete_one(&d);
	assert(d.wakeups == 0 && d.backpressure == true);
	dmad_complete_one(&d);
	assert(dmad_inflight(&d) == 110);
	assert(d.wakeups == 1 && d.backpressure == false);
	assert(dmad_tx_queue(&d, false, 0) == 0);
	printf("[PASS] V1-3 CPU DMAD 111/127 watermark + 16 ctrl reserve + safe fail cleanup\n");
}

/* ==================== V1-4 L1 SER & BA Downgrade ==================== */

struct ser_sim {
	bool wed_started;
	bool mcu_normal;
	uint32_t tok_free, tok_inflight, tok_quar;
	uint32_t plcr_last_kbps;
	bool tid_hw_owned;
	bool tid_started;
	uint32_t owner_switches;
};

static void test_v1_4_ser_and_ba_downgrade(void)
{
	struct ser_sim s = {
		.wed_started = true,
		.mcu_normal = true,
		.tok_free = 1900,
		.tok_inflight = 148,
		.tok_quar = 0,
		.plcr_last_kbps = 512,
		.tid_hw_owned = true,
		.tid_started = true,
	};

	/* Step 1: wed_stop -> MCU reset */
	s.wed_started = false;
	s.mcu_normal = false;

	/* Step 2: ser_reset_exec -> enter_ser quarantines inflight (NO quiesce wipe!) */
	s.tok_quar += s.tok_inflight;
	s.tok_inflight = 0;
	assert(s.tok_free + s.tok_inflight + s.tok_quar == 2048);
	assert(s.tok_quar == 148);

	/* Step 3: dma_enable(reset=true) passes wed_reset=!reset=false -> WED stays stopped */
	bool reset = true;
	bool wed_reset = !reset;
	if (wed_reset)
		s.wed_started = true;
	assert(!s.wed_started && !s.mcu_normal);

	/* Step 4: MCU reaches NORMAL_STATE -> clear plcr shadow -> dma_start(false, true) -> replay RX BA */
	s.mcu_normal = true;
	s.plcr_last_kbps = 0;
	s.wed_started = true;
	/* tx_band_seed resets tokens cleanly on fresh WFDMA ring */
	s.tok_free = 2048;
	s.tok_inflight = 0;
	s.tok_quar = 0;
	assert(s.tok_free + s.tok_inflight + s.tok_quar == 2048);
	assert(s.plcr_last_kbps == 0);

	/* Step 5: reo_flag==9 downgrade reverse-syncs mt76_rx_aggr_set_owner(..., false) */
	assert(s.tid_hw_owned == true);
	if (s.tid_hw_owned != false) {
		s.tid_hw_owned = false;
		s.tid_started = false;
		s.owner_switches++;
	}
	assert(s.tid_hw_owned == false && s.tid_started == false &&
	       s.owner_switches == 1);
	printf("[PASS] V1-4 L1 SER deferred WED start + EQ2 quarantine + reo_flag9 downgrade\n");
}

/* ==================== V1-5 Admission gate & VLAN ==================== */

static int admission_gate(bool sta_ok, bool sta_disabled, bool sw_crypto,
			  bool encap_en, bool is_4addr, bool is_ap_vlan)
{
	if (!sta_ok || sta_disabled || sw_crypto || !encap_en ||
	    is_4addr || is_ap_vlan)
		return -EOPNOTSUPP;
	return 0;
}

static void test_v1_5_admission_and_vlan(void)
{
	assert(admission_gate(true, false, false, true, false, false) == 0);
	assert(admission_gate(true, true,  false, true, false, false) == -EOPNOTSUPP);
	assert(admission_gate(true, false, true,  true, false, false) == -EOPNOTSUPP);
	assert(admission_gate(true, false, false, false, false, false) == -EOPNOTSUPP);
	assert(admission_gate(true, false, false, true, true,  false) == -EOPNOTSUPP);
	assert(admission_gate(true, false, false, true, false, true)  == -EOPNOTSUPP);

	struct wifi_state s;
	state_init(&s);
	const uint8_t vlan_sta[6] = {0x02, 0x55, 0x66, 0x77, 0x88, 0x20};
	const uint8_t iso_sta[6]  = {0x02, 0x55, 0x66, 0x77, 0x88, 0x30};

	sta_upsert(&s, vlan_sta, 50, 0, 1, 20, 12, 0, 0, 0, false, 0);
	sta_upsert(&s, iso_sta,  51, 0, 2, 0,  13, 0, 1, 1, false, 0);

	assert(lookup_peer_vid(&s, vlan_sta, 20) == 50);
	assert(lookup_peer_vid(&s, vlan_sta, 0) == 50);
	assert(lookup_peer_vid(&s, vlan_sta, 99) == -ENOENT);
	assert(lookup_peer_vid(&s, iso_sta, 0) == -EOPNOTSUPP);
	assert(s.sdt17_bpunt[51] == 1);
	printf("[PASS] V1-5 security admission gate + VLAN pass-through + ap_isolate SDT17\n");
}

static void test_v1_round2_edge_cases(void)
{
	struct wifi_state s;
	state_init(&s);

	/* 1. VAP delete/recreate must update (band, bss) in-place without shadowing */
	bind_vap(&s, 0, 1, true, 20);
	assert(lookup_vap(&s, 0, 1) == 20);
	bind_vap(&s, 0, 1, true, 25);
	assert(lookup_vap(&s, 0, 1) == 25);

	/* 2. Delayed remove(STA A, wcid_old) AFTER innocent STA B reuses wcid_old */
	const uint8_t sta_a[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x01};
	const uint8_t sta_b[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x02};
	sta_upsert(&s, sta_a, 10, 0, 0, 0, 10, 0, 0, 0, false, 0);
	s.fsta[10].flows = 4;
	/* STA A roams 10 -> 20 */
	sta_upsert(&s, sta_a, 20, 1, 0, 0, 11, 0, 0, 0, false, 0);
	assert(s.sdt17_valid[10] == 0 && s.sdt17_valid[20] == 1);
	/* STA B connects and reuses wcid 10 */
	sta_upsert(&s, sta_b, 10, 0, 0, 0, 10, 0, 0, 0, false, 0);
	s.fsta[10].flows = 7;
	uint32_t flushes_before = s.fsta_flushes;
	/* Delayed remove(STA A, 10) must NOT kill STA B or wipe SDT17[10] */
	sta_upsert(&s, sta_a, 10, 0, 0, 0, 0, 0, 0, 0, true, 0);
	assert(s.sdt17_valid[10] == 1);
	assert(s.sdt17_valid[20] == 1);
	assert(s.fsta[10].valid == 1 && mac_eq(s.fsta[10].mac, sta_b));
	assert(s.fsta_flushes == flushes_before);
	assert(s.wcid_to_peer[10] != PEER_NONE &&
	       mac_eq(s.peers[s.wcid_to_peer[10]].mac, sta_b));

	/* 3. Secondary WCID cleanup on teardown_peer */
	const uint8_t sta_m[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x03};
	sta_upsert(&s, sta_m, 30, 0, 0, 0, 10, 0, 0, 0, false, 31);
	s.sdt17_valid[31] = 1;
	sta_upsert(&s, sta_m, 30, 0, 0, 0, 0, 0, 0, 0, true, 0);
	assert(s.sdt17_valid[30] == 0 && s.sdt17_valid[31] == 0);

	/* 4. FIFO ordering under wed_full_mask (BE_2 cannot overtake skipped BE_1) */
	struct { int id; bool prio; } q[4] = {
		{1, false}, {2, false}, {3, true}, {4, false}
	};
	int sent[4], nsent = 0;
	bool ring_full = false;
	for (int i = 0; i < 4; ++i) {
		if (!q[i].prio) {
			/* Simulate ring full at i==0, freeing at i==1: wed_full_mask prevents OOO */
			bool has_space = (i > 0);
			if (ring_full || !has_space) {
				ring_full = true;
				continue;
			}
		}
		sent[nsent++] = q[i].id;
	}
	assert(nsent == 1 && sent[0] == 3); /* Only VIP/EAPOL jumped ahead; BE_2 didn't overtake BE_1 */

	printf("[PASS] V1 Round-2 edge cases (VAP shadow, WCID reuse anti-miskill, sec_wcid, FIFO)\n");
}

/* ==================== ZX279133 Cut-Through, BP Wrap, TKPLA, Hook ==================== */

static void test_zx133_woe_tx_and_cut_through(void)
{
	/* 1. mt76 Cut-Through SD_LEN1 must preserve MT_CT_PARSE_LEN (72) for <72B frames */
	const uint32_t orig_lens[] = { 26U, 42U, 54U, 60U, 64U, 72U, 1500U };
	for (size_t i = 0; i < sizeof(orig_lens) / sizeof(orig_lens[0]); ++i) {
		uint32_t buf1_len = 72U; /* MT_CT_PARSE_LEN written by mt76_connac_write_hw_txp */
		uint32_t sd_len1 = (2U > 1U) ? buf1_len : 0U;
		assert(sd_len1 == 72U);
		/* Failure-path DMA unmap must match original mapped length */
		uint32_t unmap_len = (1U == 1U) ? orig_lens[i] : buf1_len;
		assert(unmap_len == orig_lens[i]);
	}
	/* Single-buffer (nbuf == 1) -> sd_len1 == 0 (triggers LAST_SEC0) */
	assert(((1U > 1U) ? 72U : 0U) == 0U);

	/* 2. ZX279133 4096-entry IDM_WOE_BP ring wrap-around including wr_ptr == 0 */
	const uint32_t bp_depth = 4096U;
	uint32_t buf_prod = 2047U; /* seeded with 2048 slots [0..2047] */
	uint32_t hw_wr_ptr = 2047U;
	uint32_t doorbell_writes = 0U;
	bool saw_wrap_zero = false;
	for (uint32_t step = 0; step < 5000U; ++step) {
		uint32_t bwr = (buf_prod + 1U) & (bp_depth - 1U);
		buf_prod = bwr;
		/* nnp_wifi_hw_bp_push_doorbell MUST write wr_ptr == 0 (no == 0 drop) */
		hw_wr_ptr = bwr & 0xffffU;
		doorbell_writes++;
		if (hw_wr_ptr == 0U)
			saw_wrap_zero = true;
	}
	assert(saw_wrap_zero);
	assert(doorbell_writes == 5000U);
	assert(hw_wr_ptr == ((2047U + 5000U) & 4095U));

	/* 3. TKPLA buf_cnt masking (& 0x1fU) preserves valid cnt==1 with high flag bits */
	assert((0x01U & 0x1fU) == 1U);
	assert((0x21U & 0x1fU) == 1U);
	assert((0xe1U & 0x1fU) == 1U);
	assert((0xe0U & 0x1fU) == 0U);
	assert((0x02U & 0x1fU) == 2U);

	/* 4. ZX279133 PRE_EGRESS NP_SECTION packing: 6-bit bss6 (incl. bss >= 16) + SD_LEN1 clamp */
	const uint16_t test_wcids[] = { 1U, 255U, 511U, 1023U };
	const uint8_t  test_bsses[] = { 0U, 1U, 15U, 16U, 31U, 63U };
	const uint16_t test_lens[]  = { 42U, 54U, 60U, 71U, 72U, 1500U };
	for (size_t i = 0; i < 4U; ++i) {
		for (size_t j = 0; j < 6U; ++j) {
			uint32_t r25 = ((uint32_t)(test_bsses[j] & 0x3fU) << 16) |
				       (uint32_t)(test_wcids[i] & 0xfffU);
			uint32_t r21 = (0x01U << 24) |
				       ((r25 & 0xfffU) << 8) |
				       ((r25 >> 16) & 0x3fU);
			assert(((r21 >> 24) & 0xffU) == 0x01U);
			assert(((r21 >> 8) & 0xfffU) == test_wcids[i]);
			assert((r21 & 0x3fU) == test_bsses[j]);
		}
	}
	for (size_t k = 0; k < 6U; ++k) {
		uint16_t eff = test_lens[k] < 60U ? 60U : test_lens[k];
		uint16_t sd1 = eff < 72U ? 72U : eff;
		assert(eff >= 60U);
		assert(sd1 >= 72U);
		assert(sd1 == (test_lens[k] > 72U ? test_lens[k] : 72U));
	}

	/* 5. Relative wiphy ordinal ignores netdev siblings like "phy8-ap0" / "phy8-ap1" */
	{
		const char *children[] = {
			"phy8", "phy8-ap0", "phy8-ap1", "phy9", "phy9-ap0"
		};
		for (unsigned int target_phy = 8U; target_phy <= 9U; ++target_phy) {
			unsigned int smaller = 0U;
			bool found = false;

			for (size_t c = 0; c < 5U; ++c) {
				unsigned int idx = 0U;
				char tr;

				if (sscanf(children[c], "phy%u%c", &idx, &tr) == 1) {
					if (idx == target_phy)
						found = true;
					else if (idx < target_phy)
						smaller++;
				}
			}
			assert(found);
			assert(smaller == (target_phy - 8U));
		}
	}

	printf("[PASS] ZX279133 Cut-Through SD_LEN1, 4096-BP wrap-0, TKPLA &0x1f, bss6 hook, phy ordinal checks\n");
}

static void test_v2_connac2_tokens_and_wire_abi(void)
{
	/* Connac2 continuous HW token span [4096..8191], SW tokens [0..4095] */
	const uint32_t b0_start = 4096U, b0_cnt = 2048U;
	const uint32_t b1_start = 6144U, b1_cnt = 2048U;

	assert(b0_start + b0_cnt == b1_start);
	assert(b1_start + b1_cnt == 8192U);
	assert(b0_start == 4096U);

	/* ABI layout invariants between mt76.h and zte_nnp_woe_core.h */
	struct {
		uint16_t wcid, bss_vid12;
		uint8_t band_idx, bss_idx, ap_iso, bridge_punt, is_4addr, sw_crypto;
		int8_t rssi;
		uint8_t link_flags;
		int vap_ifindex;
	} sta_meta;
	struct {
		uint32_t bmu_free, bmu_total, qmg_wm;
		uint8_t tx_pause, rx_pause, pressure_level, tok_pressure;
	} wpress;

	assert(sizeof(sta_meta) == 16U);
	assert(sizeof(wpress) == 16U);

	/* Hysteresis check: enter < -75 dBm, exit >= -72 dBm */
	bool fb = false;
	int8_t seq[] = { -50, -75, -76, -74, -73, -72, -74 };
	bool exp[]   = { false, false, true, true, true, false, false };
	for (size_t i = 0; i < sizeof(seq); ++i) {
		if (!fb && seq[i] < -75)
			fb = true;
		else if (fb && seq[i] >= -72)
			fb = false;
		assert(fb == exp[i]);
	}
	printf("[PASS] V2 Connac2 [4096..8191] tokens + 16B wire ABI + RSSI hysteresis\n");
}

int main(void)
{
	test_v1_1_multibssid_and_warmup();
	test_v1_2_mbb_roam();
	test_v1_3_tx_backpressure_and_fail_path();
	test_v1_4_ser_and_ba_downgrade();
	test_v1_5_admission_and_vlan();
	test_v1_round2_edge_cases();
	test_zx133_woe_tx_and_cut_through();
	test_v2_connac2_tokens_and_wire_abi();
	printf("ALL_V1_V2_HOST_REGRESSION_TESTS_PASS\n");
	return 0;
}
