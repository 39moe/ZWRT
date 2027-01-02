/* SPDX-License-Identifier: GPL-2.0-only */
/* zmesh_rpc.c — Unix Domain Socket JSON-RPC 2.0 handlers for zmeshd */
#include "zmeshd_internal.h"


static const char *backhaul_name(zmesh_backhaul_tier_t b)
{
	switch (b) {
	case ZMESH_LINK_WIRED:      return "ethernet";
	case ZMESH_LINK_WIFI_4ADDR: return "wifi_4addr";
	case ZMESH_LINK_WIFI_MTK_IE:return "wifi_ie";
	case ZMESH_LINK_L2TUN:      return "l2tun";
	case ZMESH_LINK_80211S:     return "80211s";
	default:                    return "ethernet";
	}
}

/* Clients that still fit; false when some had to be left out */
ZMESH_NOINLINE
static bool append_node_clients_json(const struct zmesh_remote_sta *clients,
				     uint8_t cnt, uint64_t now_ms, char *out,
				     size_t out_sz, size_t *pos_io)
{
	size_t pos = *pos_io;
	uint8_t c;

	for (c = 0U; c < cnt && c < ZMESH_MAX_REMOTE_CLIENTS; ++c) {
		const struct zmesh_client_ir *ci = &clients[c].info;
		char smac[18], sbss[18], cip[64], chost[128], ctype[24];
		char cband[24], cvap[32], cport[32], cphy[32];
		char extra[96] = "";
		uint8_t data = clients[c].metric_caps;
		int sig = ci->signal_dbm;
		int n;

		/* The 1905 polls are seconds apart, a module polls as it likes */
		if ((clients[c].source_mask & (ZMESH_CLI_SRC_OEM_WIFI | ZMESH_CLI_SRC_OEM_WIRED)) == 0U &&
		    now_ms > clients[c].signal_ms + ZMESH_SIGNAL_STALE_MS)
			sig = 0;
		if ((data & (ZMESH_STA_GEN_MASK | ZMESH_STA_RRM | ZMESH_STA_BTM)) != 0U &&
		    clients[c].metrics_ms && now_ms >= clients[c].metrics_ms &&
		    now_ms - clients[c].metrics_ms <= ZMESH_SIGNAL_STALE_MS &&
		    strcmp(ci->conn_type, "wired") != 0)
			(void)snprintf(extra, sizeof(extra),
				       ",\"wifi_gen\":%u,\"kv_11k\":%s,\"kv_11v\":%s,\"kv_11r\":%s",
				       (unsigned)(data & ZMESH_STA_GEN_MASK),
				       (data & ZMESH_STA_RRM) ? "true" : "false",
				       (data & ZMESH_STA_BTM) ? "true" : "false",
				       (data & ZMESH_STA_FT) ? "true" : "false");
		zmesh_format_mac(ci->mac, smac);
		zmesh_format_mac(ci->bssid, sbss);
		zmesh_json_escape(cip, sizeof(cip), ci->ip);
		zmesh_json_escape(chost, sizeof(chost), ci->hostname);
		zmesh_json_escape(ctype, sizeof(ctype),
				  ci->conn_type[0] ? ci->conn_type : "wifi");
		zmesh_json_escape(cband, sizeof(cband), ci->band);
		zmesh_json_escape(cvap, sizeof(cvap), ci->vap_role);
		zmesh_json_escape(cport, sizeof(cport), ci->port_label);
		zmesh_json_escape(cphy, sizeof(cphy), ci->phy_mode);
		n = snprintf(out + pos, out_sz - pos,
			     "%s{\"mac\":\"%s\",\"bssid\":\"%s\",\"ip\":\"%s\","
			     "\"hostname\":\"%s\",\"conn_type\":\"%s\",\"band\":\"%s\","
			     "\"vap_role\":\"%s\",\"port_label\":\"%s\",\"phy_mode\":\"%s\","
			     "\"signal\":%d,\"tx_mbps\":%u,\"rx_mbps\":%u,"
			     "\"online_sec\":%u,\"roam_count\":%u%s}",
			     (c > 0U) ? "," : "", smac, sbss, cip,
			     chost, ctype, cband, cvap, cport, cphy,
			     sig, (unsigned)ci->tx_mbps,
			     (unsigned)ci->rx_mbps, (unsigned)ci->online_sec,
			     (unsigned)ci->roam_count, extra);
		if (n < 0 || pos + 8U >= out_sz || (size_t)n >= out_sz - pos - 8U) {
			out[pos] = '\0';
			break;
		}
		pos += (size_t)n;
	}
	*pos_io = pos;
	return c == cnt;
}

/* rd->power_level as the modules fill it; stock ZTE slaves report per cent */
static bool power_level_is(const char *s, uint8_t level)
{
	static const char *const name[3][2] = {
		{ "high", "100" }, { "middle", "60" }, { "low", "20" }
	};

	return level >= 1U && level <= 3U && (strcmp(s, name[level - 1U][0]) == 0 ||
					      strcmp(s, name[level - 1U][1]) == 0);
}

/*
 * What became of the settings made for a radio: "" none, "applied" the node
 * has them configured, "rejected" it refused some, "pending" not there yet or
 * held back by the node (ZMESH_RCFG_WAIT).
 * renew: of a node that fetches them with its M2, else NULL.
 */
static const char *radio_cfg_state(const struct zmesh_node_renew *renew,
				   const struct zmesh_radio_cfg_ir *rc,
				   const struct zmesh_radio_ir *rd)
{
	bool same;

	if (!rc || rc->set == 0U)
		return "";
	if (!rd->cfg_known)
		return "pending";
	same = ((rc->set & ZMESH_SET_CHANNEL) == 0U || rc->channel == rd->cfg_channel) &&
	       ((rc->set & ZMESH_SET_HTMODE) == 0U || strcmp(rc->htmode, rd->cfg_htmode) == 0) &&
	       ((rc->set & ZMESH_SET_DISABLED) == 0U || rd->disabled == rc->disabled);
	if ((rc->set & ZMESH_SET_TXPOWER) != 0U)
		same = same && rc->txpower_dbm == rd->cfg_txpower;
	else if ((rc->set & ZMESH_SET_POWER_LEVEL) != 0U)
		same = same && (rd->power_level[0] ? power_level_is(rd->power_level, rc->power_level) :
				(rc->power_level == 1U) == (rd->cfg_txpower == 0));
	if (same)
		return "applied";
	return (!renew || renew->bands == ZMESH_RENEW_BANDS) && rd->cfg_err != ZMESH_RCFG_OK &&
	       rd->cfg_err != ZMESH_RCFG_WAIT ? "rejected" : "pending";
}

/* A number, or null when it is not known */
static const char *json_num(char out[8], int v, bool known)
{
	if (known || v != 0)
		(void)snprintf(out, 8U, "%d", v);
	else
		(void)snprintf(out, 8U, "null");
	return out;
}

ZMESH_NOINLINE
static bool append_radio_json(struct zmeshd_state *st, size_t idx, uint8_t r,
			      char *out, size_t out_sz, size_t *pos_io)
{
	static const char *const err_name[] = {
		"", "channel", "mode", "backhaul", "write", "noradio", "caps"
	};
	const struct zmesh_radio_ir *rd = &st->nodes[idx].radios[r];
	const char *sub = rd->band == 2U ? "6g" : rd->band == 0U ? "2g" :
			  rd->subband ? "5gh" : "5g";
	const uint16_t v = st->nodes[idx].online ? rd->valid : 0U;
	char ruid_s[18], bssid_s[18], essid[72], eht[24], epwr[32], etxlbl[32];
	char ch[8], bw[8], txp[8], util[8], sta[8], ht[28];
	struct zmesh_node_rcfg eff;
	const char *cst;
	size_t pos = *pos_io;
	unsigned int k, g, w, cnt;
	int n;

#define RADIO_PUT(...) do { \
	n = pos + 8U < out_sz ? snprintf(out + pos, out_sz - pos, __VA_ARGS__) : -1; \
	if (n < 0 || (size_t)n >= out_sz - pos - 8U) \
		return false; \
	pos += (size_t)n; \
} while (0)
	zmesh_format_mac(rd->ruid, ruid_s);
	zmesh_format_mac(rd->bssid, bssid_s);
	zmesh_json_escape(essid, sizeof(essid), rd->ssid);
	zmesh_json_escape(eht, sizeof(eht), rd->htmode);
	zmesh_json_escape(epwr, sizeof(epwr), rd->power_level);
	zmesh_json_escape(etxlbl, sizeof(etxlbl), rd->txpower_label);
	(void)snprintf(ht, sizeof(ht), eht[0] ? "\"%s\"" : "null", eht);
	RADIO_PUT("%s{\"ruid\":\"%s\",\"bssid\":\"%s\",\"band\":\"%s\",\"subband\":\"%s\","
		  "\"live\":%s,\"up\":%s,"
		  "\"channel\":%s,\"bw_mhz\":%s,\"htmode\":%s,"
		  "\"txpower\":%s,\"power_level\":\"%s\","
		  "\"txpower_label\":\"%s\",\"chan_util_pct\":%s,"
		  "\"sta_count\":%s,\"disabled\":%s,\"ssid\":\"%s\"",
		  r > 0U ? "," : "", ruid_s, bssid_s, band_name(rd->band), sub,
		  v != 0U ? "true" : "false",
		  ((v & ZMESH_RV_STATE) != 0U ? rd->up : !rd->disabled) ? "true" : "false",
		  json_num(ch, rd->channel, (v & ZMESH_RV_CHANNEL) != 0U),
		  json_num(bw, rd->bw_mhz, (v & ZMESH_RV_BW) != 0U), ht,
		  json_num(txp, rd->txpower, (v & ZMESH_RV_TXPOWER) != 0U), epwr, etxlbl,
		  json_num(util, rd->chan_util_pct, (v & ZMESH_RV_UTIL) != 0U),
		  json_num(sta, rd->sta_count, (v & ZMESH_RV_STA) != 0U),
		  rd->disabled ? "true" : "false", essid);
	if (rd->cfg_known)
		RADIO_PUT(",\"cfg_channel\":%u,\"cfg_htmode\":\"%s\",\"cfg_txpower\":%d",
			  (unsigned)rd->cfg_channel, rd->cfg_htmode, (int)rd->cfg_txpower);
	if (strcmp(st->nodes[idx].proto_id, "zmesh_ext") == 0 &&
	    (st->node_ext[idx].caps & ZMESH_EXT_CAP_RADIO_CFG) != 0U) {
		rcfg_effective(st, st->nodes[idx].al_mac, &eff);
		cst = radio_cfg_state(&st->node_renew[idx],
				      rcfg_band(&eff, rd->band, rd->subband), rd);
	} else {
		cst = radio_cfg_state(NULL, rcfg_band(rcfg_find(st->node_rcfg, st->node_rcfg_count,
								st->nodes[idx].al_mac),
						      rd->band, rd->subband), rd);
	}
	RADIO_PUT(",\"cfg_state\":\"%s\",\"cfg_error\":\"%s\"", cst,
		  rd->cfg_err < sizeof(err_name) / sizeof(err_name[0]) &&
		  strcmp(cst, rd->cfg_err == ZMESH_RCFG_WAIT ? "pending" : "rejected") == 0 ?
		  err_name[rd->cfg_err] : "");
	if (rd->chans != 0U) {
		RADIO_PUT(",\"supported_channels\":[\"auto\"");
		for (k = 1U; k < 234U; ++k) {
			int b = zmesh_chan_bit(rd->band, (uint8_t)k);

			if (b >= 0 && ((rd->chans >> b) & 1U) != 0U)
				RADIO_PUT(",\"%u\"", k);
		}
		RADIO_PUT("]");
	}
	if (rd->modes != 0U) {
		RADIO_PUT(",\"supported_htmodes\":[");
		for (g = 0U, cnt = 0U; g < 4U; ++g) {
			for (w = 0U; w < 5U; ++w) {
				if ((rd->modes & ZMESH_MODE_BIT(g, w)) == 0U)
					continue;
				zmesh_htmode_format(ht, (uint8_t)g, (uint16_t)(20U << w));
				RADIO_PUT("%s\"%s\"", cnt++ ? "," : "", ht);
			}
		}
		RADIO_PUT("]");
	}
	RADIO_PUT("}");
#undef RADIO_PUT
	*pos_io = pos;
	return true;
}

/* Upper limit for a node without its clients, to keep room for the later ones */
static size_t node_json_max(const struct zmesh_node_ir *nd)
{
	return 1536U + nd->port_count * 256U + nd->radio_count * 1024U;
}

ZMESH_NOINLINE
static size_t format_nodes_json(struct zmeshd_state *st, char *out, size_t out_sz)
{
	size_t pos = 0U, i, rest = 0U;
	int n;

	if (!st || !out || out_sz < 16U)
		return 0U;
	for (i = 0U; i < st->node_count; ++i)
		rest += node_json_max(&st->nodes[i]);
	n = snprintf(out, out_sz, "{\"count\":%zu,\"nodes\":[", st->node_count);
	if (n < 0 || (size_t)n >= out_sz - 4U)
		return 0U;
	pos = (size_t)n;

	for (i = 0U; i < st->node_count; ++i) {
		const struct zmesh_node_ir *nd = &st->nodes[i];
		size_t node_start = pos;
		bool trunc = false;
		char mac[18], ename[96], evend[64], emod[96], eproto[64], eprof[96];
		char efw[64], ehw[48], eip[64], elay[48], etxst[32], esn[64];
		uint8_t p, r;

		zmesh_format_mac(nd->al_mac, mac);
		zmesh_json_escape(ename, sizeof(ename), nd->name);
		zmesh_json_escape(evend, sizeof(evend), nd->vendor);
		zmesh_json_escape(emod, sizeof(emod), nd->model);
		zmesh_json_escape(esn, sizeof(esn), nd->serial_number);
		zmesh_json_escape(eproto, sizeof(eproto), nd->proto_id);
		zmesh_json_escape(eprof, sizeof(eprof), nd->profile_id);
		zmesh_json_escape(efw, sizeof(efw), nd->fw_ver);
		zmesh_json_escape(ehw, sizeof(ehw), nd->hw_ver);
		char ebhport[32];
		zmesh_json_escape(eip, sizeof(eip), nd->mgmt_ip);
		zmesh_json_escape(elay, sizeof(elay), nd->eth_layout);
		zmesh_json_escape(etxst, sizeof(etxst), nd->tx_status);
		zmesh_json_escape(ebhport, sizeof(ebhport), nd->backhaul_port);

		n = snprintf(out + pos, out_sz - pos,
			     "%s{\"node_id\":\"%s\",\"al_mac\":\"%s\",\"name\":\"%s\","
			     "\"vendor\":\"%s\",\"model\":\"%s\",\"serial_number\":\"%s\",\"gpon_sn\":\"%s\",\"proto_id\":\"%s\","
			     "\"profile_id\":\"%s\",\"ip\":\"%s\",\"fw_ver\":\"%s\","
			     "\"hw_ver\":\"%s\",\"eth_layout\":\"%s\",\"role\":\"%s\","
			     "\"backhaul_type\":\"%s\",\"backhaul_port\":\"%s\",\"hops\":%u,\"link_rssi_dbm\":%d,"
			     "\"link_tx_mbps\":%u,\"link_rx_mbps\":%u,\"light_state\":%d,"
			     "\"encrypted_ready\":%s,\"need_re_pair\":%s,\"tx_status\":\"%s\","
			     "\"ssh_managed\":%s,\"online\":%s,\"rx_packets\":%u,"
			     "\"last_seen_ms\":%llu,"
			     "\"capabilities\":{\"led\":%s,\"locate\":%s,\"reboot\":%s,"
			     "\"radio_cfg\":%s,\"radio_override\":%s,\"upgrade\":%s,"
			     "\"firmware_upgrade\":%s,\"ports\":%s,\"steer\":%s,\"kick\":%s,"
			     "\"block\":%s},"
			     "\"ports\":[",
			     (i > 0U) ? "," : "", mac, mac, ename,
			     evend, emod, esn, esn, eproto,
			     eprof, eip, efw,
			     ehw, elay, zmesh_role_name(nd->role),
			     backhaul_name(nd->backhaul), ebhport,
			     (unsigned)(nd->hops ? nd->hops : 1U),
			     (int)nd->link_rssi_dbm,
			     (unsigned)nd->link_tx_mbps, (unsigned)nd->link_rx_mbps,
			     (int)nd->light_state,
			     nd->encrypted_ready ? "true" : "false",
			     nd->need_re_pair ? "true" : "false",
			     etxst,
			     nd->ssh_managed ? "true" : "false",
			     nd->online ? "true" : "false",
			     (unsigned)nd->rx_packets,
			     (unsigned long long)nd->last_seen_ms,
			     (nd->caps_mask & ZMESH_CAP_LED) ? "true" : "false",
			     (nd->caps_mask & ZMESH_CAP_LOCATE) ? "true" : "false",
			     (nd->caps_mask & ZMESH_CAP_REBOOT) ? "true" : "false",
			     (nd->caps_mask & ZMESH_CAP_RADIO_OVERRIDE) ? "true" : "false",
			     (nd->caps_mask & ZMESH_CAP_RADIO_OVERRIDE) ? "true" : "false",
			     (nd->caps_mask & ZMESH_CAP_UPGRADE) ? "true" : "false",
			     (nd->caps_mask & ZMESH_CAP_UPGRADE) ? "true" : "false",
			     (nd->caps_mask & ZMESH_CAP_PORTS) ? "true" : "false",
			     (nd->caps_mask & ZMESH_CAP_STEER) ? "true" : "false",
			     (nd->caps_mask & ZMESH_CAP_KICK) ? "true" : "false",
			     node_blocks_clients(st, i) ? "true" : "false");
		if (n < 0 || (size_t)n >= out_sz - pos - 8U) {
			pos = node_start;
			out[pos] = '\0';
			break;
		}
		pos += (size_t)n;

		for (p = 0U; p < nd->port_count && p < ZMESH_MAX_PORTS; ++p) {
			const struct zmesh_port_ir *pt = &nd->ports[p];
			char eif[32], elbl[32], erole[24], edup[16];
			zmesh_json_escape(eif, sizeof(eif), pt->ifname);
			zmesh_json_escape(elbl, sizeof(elbl), pt->label);
			zmesh_json_escape(erole, sizeof(erole), pt->role);
			zmesh_json_escape(edup, sizeof(edup), pt->duplex);
			n = snprintf(out + pos, out_sz - pos,
				     "%s{\"slot\":%u,\"ifname\":\"%s\",\"label\":\"%s\","
				     "\"role\":\"%s\",\"up\":%s,\"is_uplink\":%s,"
				     "\"speed_mbps\":%u,\"max_speed_mbps\":%u,\"duplex\":\"%s\"}",
				     (p > 0U) ? "," : "", (unsigned)pt->slot, eif, elbl,
				     erole, pt->up ? "true" : "false",
				     pt->is_uplink ? "true" : "false",
				     (unsigned)pt->speed_mbps, (unsigned)pt->max_speed_mbps, edup);
			if (n < 0 || (size_t)n >= out_sz - pos - 8U) {
				trunc = true;
				break;
			}
			pos += (size_t)n;
		}
		if (trunc) {
			pos = node_start;
			out[pos] = '\0';
			break;
		}

		n = snprintf(out + pos, out_sz - pos, "],\"radios\":[");
		if (n < 0 || (size_t)n >= out_sz - pos - 8U) {
			pos = node_start;
			out[pos] = '\0';
			break;
		}
		pos += (size_t)n;

		for (r = 0U; r < nd->radio_count && r < ZMESH_MAX_RADIOS; ++r) {
			if (!append_radio_json(st, i, r, out, out_sz, &pos)) {
				trunc = true;
				break;
			}
		}
		if (trunc) {
			pos = node_start;
			out[pos] = '\0';
			break;
		}

		n = snprintf(out + pos, out_sz - pos, "],\"clients\":[");
		if (n < 0 || (size_t)n >= out_sz - pos - 8U) {
			pos = node_start;
			out[pos] = '\0';
			break;
		}
		pos += (size_t)n;

		rest -= node_json_max(nd);
		trunc = !append_node_clients_json(st->node_clients[i],
						  nd->online ? st->node_client_cnt[i] : 0U,
						  zmesh_mono_ms(), out,
						  out_sz > pos + rest + 64U ? out_sz - rest - 64U : pos,
						  &pos);
		n = snprintf(out + pos, out_sz - pos, "]%s}",
			     trunc ? ",\"clients_truncated\":true" : "");
		if (n < 0 || (size_t)n >= out_sz - pos - 4U) {
			pos = node_start;
			out[pos] = '\0';
			break;
		}
		pos += (size_t)n;
	}
	if (pos + 3U <= out_sz) {
		memcpy(out + pos, "]}", 3U);
		pos += 2U;
	}
	return pos;
}

static zmesh_action_kind_t parse_action_kind(const char *act)
{
	if (!act)
		return ZMESH_ACT_NONE;
	if (strcmp(act, "led_on") == 0)        return ZMESH_ACT_LED_ON;
	if (strcmp(act, "led_off") == 0)       return ZMESH_ACT_LED_OFF;
	if (strcmp(act, "reboot") == 0)        return ZMESH_ACT_REBOOT;
	if (strcmp(act, "locate") == 0)        return ZMESH_ACT_LOCATE;
	if (strcmp(act, "txpower") == 0)       return ZMESH_ACT_TXPOWER;
	if (strcmp(act, "radio_cfg") == 0)     return ZMESH_ACT_RADIO_CFG;
	if (strcmp(act, "wireless_sync") == 0) return ZMESH_ACT_WIRELESS_SYNC;
	if (strcmp(act, "kick") == 0)          return ZMESH_ACT_KICK;
	if (strcmp(act, "block") == 0)         return ZMESH_ACT_BLOCK;
	if (strcmp(act, "unblock") == 0)       return ZMESH_ACT_UNBLOCK;
	if (strcmp(act, "steer") == 0)         return ZMESH_ACT_STEER;
	return ZMESH_ACT_NONE;
}

static const char *err_to_str(zmesh_err_t rc)
{
	switch (rc) {
	case ZMESH_OK:              return "";
	case ZMESH_ERR_UNSUPPORTED: return "unsupported";
	case ZMESH_ERR_INVAL:       return "invalid argument";
	case ZMESH_ERR_NOENT:       return "not found";
	case ZMESH_ERR_AUTH:        return "not authenticated";
	case ZMESH_ERR_IO:          return "io error";
	case ZMESH_ERR_NOSPC:       return "no space";
	case ZMESH_ERR_CHANNEL:     return "channel not supported";
	case ZMESH_ERR_MODE:        return "mode not supported";
	case ZMESH_ERR_NOT_READY:   return "radio capabilities not known yet";
	default:                    return "action failed";
	}
}

/*
 * role=auto: nothing resolves it to controller or agent. The 1905 registrar
 * parts (Search and WSC M1 answers, topology and telemetry polling) only run
 * on role=controller, so such a unit sends no Renew either: agents would pin
 * it as their controller and send M1s nobody answers.
 */

static unsigned phy_mode_to_gen(const char *phy)
{
	if (!phy || !phy[0])
		return 0U;
	if (strcmp(phy, "11be") == 0)
		return 7U;
	if (strcmp(phy, "11ax") == 0)
		return 6U;
	if (strcmp(phy, "11ac") == 0)
		return 5U;
	if (strcmp(phy, "11n") == 0)
		return 4U;
	return 0U;
}

ZMESH_NOINLINE
static void append_local_hapd_json(const struct zmeshd_local_hapd *lh,
				   char *out, size_t out_sz, size_t *pos_io)
{
	size_t pos = *pos_io;
	size_t i, emitted = 0U;
	int n;

	if (!lh || !out || pos + 64U >= out_sz)
		return;
	n = snprintf(out + pos, out_sz - pos, ",\"local_hapd\":{\"radios\":[");
	if (n < 0 || (size_t)n >= out_sz - pos - 32U)
		return;
	pos += (size_t)n;

	for (i = 0U; i < lh->radio_count && i < ZMESHD_LOCAL_MAX_VAPS; ++i) {
		const struct zmeshd_hapd_vap *v = &lh->vaps[i];
		const struct zmesh_radio_ir *r = &lh->radios[i];
		char eif[32], epar[48], bss_s[18], essid[72], eht[24];
		int util;

		if (!v->active || !r->present || r->disabled)
			continue;
		zmesh_json_escape(eif, sizeof(eif), v->ifname);
		zmesh_json_escape(epar, sizeof(epar), v->parent_dev);
		zmesh_format_mac(r->bssid, bss_s);
		zmesh_json_escape(essid, sizeof(essid), r->ssid);
		zmesh_json_escape(eht, sizeof(eht), r->htmode);
		util = ((r->valid & ZMESH_RV_UTIL) != 0U) ? (int)r->chan_util_pct : -1;
		n = snprintf(out + pos, out_sz - pos,
			     "%s{\"ifname\":\"%s\",\"parent\":\"%s\",\"bssid\":\"%s\","
			     "\"ssid\":\"%s\",\"band\":%u,\"channel\":%u,\"bw_mhz\":%u,"
			     "\"htmode\":\"%s\",\"txpower\":%d,\"chan_util_pct\":%d,\"sta_count\":%u}",
			     emitted ? "," : "", eif, epar, bss_s, essid,
			     (unsigned)r->band, (unsigned)r->channel, (unsigned)r->bw_mhz,
			     eht, (int)r->txpower, util, (unsigned)r->sta_count);
		if (n < 0 || pos + 32U >= out_sz || (size_t)n >= out_sz - pos - 32U)
			break;
		pos += (size_t)n;
		emitted++;
	}

	n = snprintf(out + pos, out_sz - pos, "],\"clients\":[");
	if (n < 0 || (size_t)n >= out_sz - pos - 16U)
		return;
	pos += (size_t)n;

	emitted = 0U;
	for (i = 0U; i < lh->client_count && i < ZMESHD_LOCAL_MAX_STAS; ++i) {
		const struct zmesh_client_ir *ci = &lh->clients[i];
		const char *ifn = "", *r_ssid = "";
		char smac[18], sbss[18], eif[32], essid[72], cband[24], cphy[24];
		size_t ri;

		for (ri = 0U; ri < lh->radio_count && ri < ZMESHD_LOCAL_MAX_VAPS; ++ri) {
			if (lh->vaps[ri].active && lh->radios[ri].present &&
			    memcmp(lh->radios[ri].bssid, ci->bssid, 6U) == 0) {
				ifn = lh->vaps[ri].ifname;
				r_ssid = lh->radios[ri].ssid;
				break;
			}
		}
		zmesh_format_mac(ci->mac, smac);
		zmesh_format_mac(ci->bssid, sbss);
		zmesh_json_escape(eif, sizeof(eif), ifn);
		zmesh_json_escape(essid, sizeof(essid), r_ssid);
		zmesh_json_escape(cband, sizeof(cband), ci->band);
		zmesh_json_escape(cphy, sizeof(cphy), ci->phy_mode);
		n = snprintf(out + pos, out_sz - pos,
			     "%s{\"mac\":\"%s\",\"bssid\":\"%s\",\"ifname\":\"%s\","
			     "\"ssid\":\"%s\",\"band\":\"%s\",\"phy_mode\":\"%s\","
			     "\"wifi_gen\":%u,\"signal\":%d,\"tx_mbps\":%u,\"rx_mbps\":%u,"
			     "\"online_sec\":%u,\"kv_11k\":%s,\"kv_11v\":%s,\"kv_11r\":%s}",
			     emitted ? "," : "", smac, sbss, eif, essid, cband, cphy,
			     phy_mode_to_gen(ci->phy_mode), (int)ci->signal_dbm,
			     (unsigned)ci->tx_mbps, (unsigned)ci->rx_mbps,
			     (unsigned)ci->online_sec,
			     ci->rrm_capable ? "true" : "false",
			     ci->btm_capable ? "true" : "false",
			     ci->ft_capable ? "true" : "false");
		if (n < 0 || pos + 16U >= out_sz || (size_t)n >= out_sz - pos - 16U)
			break;
		pos += (size_t)n;
		emitted++;
	}

	if (pos + 4U < out_sz) {
		out[pos++] = ']';
		out[pos++] = '}';
		out[pos] = '\0';
		*pos_io = pos;
	}
}

ZMESH_NOINLINE
static void rpc_handle_status(struct zmeshd_state *st, char *resp, size_t resp_sz)
{
	char al_mac_s[18], essid[72];
	size_t i, online_cnt = 0U;
	bool ext_avail = zmeshd_ir_has_capability(&st->ir, ZMESH_MOD_CAP_ZMESH_EXT);
	uint64_t now_ms = zmesh_mono_ms();
	uint64_t up_ms = now_ms - st->boot_ms;
	unsigned pair_rem = (st->pair_until_ms > now_ms) ?
		(unsigned)((st->pair_until_ms - now_ms) / 1000ULL) : 0U;

	zmesh_format_mac(st->net.local_mac, al_mac_s);
	for (i = 0U; i < st->node_count; ++i) {
		if (st->nodes[i].online)
			online_cnt++;
	}
	zmesh_json_escape(essid, sizeof(essid), st->intent.ssid);
	{
		int hn = snprintf(resp, resp_sz,
				  "{\"jsonrpc\":\"2.0\",\"result\":{"
				  "\"version\":\"%s\",\"role\":\"%s\",\"bridge\":\"%.31s\","
				  "\"al_mac\":\"%s\",\"l2_active\":%s,\"udp_active\":%s,"
				  "\"uptime_ms\":%llu,\"nodes_total\":%zu,\"nodes_online\":%zu,"
				  "\"modules_loaded\":%zu,\"profiles_loaded\":%zu,"
				  "\"zmesh_ext_loaded\":%s,\"zmesh_agent_status\":\"wip\","
				  "\"pair_mode\":\"%s\",\"pair_remaining\":%u,"
				  "\"ssid\":\"%s\",\"roam_events\":%llu,"
				  "\"roam_stats\":{\"total\":%llu,\"hooks_executed\":%llu,"
				  "\"reactive_migrations\":%llu,\"npu_roam_flushes\":%llu,"
				  "\"fdb_flushes\":%llu,\"rarp_sent\":%llu,"
				  "\"last_mac\":\"%s\",\"last_ts_ms\":%llu},"
				  "\"rx_frames\":%llu,\"tx_frames\":%llu,"
				  "\"wsc_handshakes\":%llu,\"rpc_count\":%llu",
				  ZMESH_VERSION_STR, zmesh_role_name(st->role), st->bridge,
				  al_mac_s,
				  st->net.l2_active ? "true" : "false",
				  st->net.udp_active ? "true" : "false",
				  (unsigned long long)up_ms, st->node_count, online_cnt,
				  st->ir.module_count, st->ir.profile_count,
				  ext_avail ? "true" : "false",
				  pair_rem > 0U ? "wps" : "idle", pair_rem,
				  essid, (unsigned long long)st->roam_events,
				  (unsigned long long)st->roam_events,
				  (unsigned long long)st->roam_hooks_ran,
				  (unsigned long long)st->dp.reactive_migrations,
				  (unsigned long long)st->dp.npu_roam_flushes,
				  (unsigned long long)st->dp.fdb_flushes,
				  (unsigned long long)st->dp.rarp_sent,
				  st->last_roam_mac,
				  (unsigned long long)st->last_roam_ms,
				  (unsigned long long)st->net.rx_frames,
				  (unsigned long long)st->net.tx_frames,
				  (unsigned long long)st->wsc_handshakes,
				  (unsigned long long)st->rpc_count);
		if (hn > 0 && (size_t)hn + 4U < resp_sz) {
			size_t pos = (size_t)hn;

			append_local_hapd_json(&st->local_hapd, resp, resp_sz, &pos);
			if (pos + 4U < resp_sz) {
				resp[pos++] = '}';
				resp[pos++] = '}';
				resp[pos++] = '\n';
				resp[pos] = '\0';
			}
		}
	}
}

ZMESH_NOINLINE
static void rpc_handle_reload(struct zmeshd_state *st, char *resp, size_t resp_sz)
{
	bool ok = load_json_config(st, st->conf_path);
	int loaded_mods = zmeshd_ir_scan_module_dir(&st->ir, st->mod_dir);
	int loaded_profs = zmeshd_ir_scan_profile_dir(&st->ir, st->profile_dir);
	const char *m11r;

#ifndef ZMESH_NO_WSC
	renew_profile_loaded(st);
#endif
	zmeshd_reconcile_ft_state(st, zmesh_mono_ms());
	m11r = roam_11r_mode_str(st->roam_cfg.roam_11r_mode);

	(void)snprintf(resp, resp_sz,
		       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":%s,\"roam_11r\":\"%s\","
		       "\"effective_11r\":%s,\"ft_block_reason\":\"%s\","
		       "\"roam_hysteresis\":%d,\"roam_auto_steer\":%s,\"fast_roam_offload\":%s,"
		       "\"new_modules\":%d,\"new_profiles\":%d}}\n",
		       ok ? "true" : "false", m11r,
		       st->effective_11r ? "true" : "false", st->ft_block_reason,
		       (int)st->roam_cfg.roam_hysteresis,
		       st->roam_cfg.roam_auto_steer ? "true" : "false",
		       st->roam_cfg.fast_roam_offload ? "true" : "false",
		       loaded_mods, loaded_profs);
}

/*
 * May Wi-Fi names and keys be pushed to this node? Not while the user has
 * unbound it, and a 1905 agent only once the WSC gate admits it, the same as
 * for its M1. tplink_tpds, owrt_ubus and aimesh nodes are adopted on their own.
 */
ZMESHD_FUNC bool node_may_get_profile(struct zmeshd_state *st, const struct zmesh_node_ir *nd)
{
	if (host_is_node_unbound(st, nd->al_mac))
		return false;
	if (strcmp(nd->proto_id, "tplink_tpds") == 0 ||
	    strcmp(nd->proto_id, "owrt_ubus") == 0 ||
	    strcmp(nd->proto_id, "aimesh") == 0 ||
	    strcmp(nd->proto_id, "zml2") == 0)
		return true;
#ifndef ZMESH_NO_WSC
	return host_peer_admitted(st, nd->al_mac);
#else
	return true;
#endif
}

/* Would this node fetch new settings with an M1 when it gets a Renew? */
static bool node_fetches_m2(const struct zmeshd_state *st, size_t idx)
{
#ifndef ZMESH_NO_WSC
	return strcmp(st->nodes[idx].proto_id, "zmesh_ext") == 0 &&
	       (st->node_ext[idx].caps & ZMESH_EXT_CAP_WSC_M1M2) != 0U;
#else
	(void)st;
	(void)idx;
	return false;
#endif
}

/* Ask one node to fetch its settings again; renew_tick() repeats it */
ZMESHD_FUNC bool renew_one_node(struct zmeshd_state *st, size_t idx)
{
	struct zmesh_node_renew *r = &st->node_renew[idx];

	memset(r, 0, sizeof(*r));
	if (!st->nodes[idx].online || !profile_is_set(st))
		return false;
	/* The next one has to wait for the answer to this one */
	r->online = true;
	r->next_ms = zmesh_mono_ms() + ZMESH_RENEW_WAIT_MS;
	return send_autocfg_renew(st, st->nodes[idx].al_mac, ZMESH_RENEW_BANDS);
}

/* What of an intent an M2 without the radio settings does not carry, never 0 */
static uint32_t intent_policy(const struct zmesh_intent_ir *in)
{
	return (1U << 31) | ((uint32_t)in->mdid << 8) | (in->roam_11k ? 1U : 0U) |
	       (in->roam_11v ? 2U : 0U) | (in->roam_11r ? 4U : 0U);
}

static bool send_intent(struct zmeshd_state *st, const struct zmesh_node_ir *nd)
{
	return profile_is_set(st) &&
	       zmeshd_ir_lower_intent(&st->ir, nd, &st->intent, &st->rpc_tx) == ZMESH_OK &&
	       zmeshd_net_send_l2(&st->net, st->rpc_tx.dst_mac, st->rpc_tx.ethertype,
				  st->rpc_tx.buf, st->rpc_tx.len) == ZMESH_OK;
}

ZMESH_NOINLINE
static void rpc_handle_sync(struct zmeshd_state *st, const char *req, char *resp, size_t resp_sz)
{
	char ssid[33] = "", psk[65] = "", enc[32] = "";
	char ssid5[33] = "", psk5[65] = "", enc5[32] = "";
	bool sc = true;
	struct zmesh_mod_host_api host;
	struct zmesh_action_ir sync_act;
	size_t i, sent = 0U, skipped = 0U, failed = 0U, queued = 0U, renew = 0U;
	char mac[24] = "";
	uint8_t only[6];
	int one = -1;

	/* With al_mac only that node is brought up to date */
	if (json_get_str(req, "al_mac", mac, sizeof(mac)) && mac[0]) {
		const char *err = "node not found";

		if (zmesh_parse_mac(mac, only))
			one = find_node_idx(st, only);
		if (one >= 0)
			err = !node_may_get_profile(st, &st->nodes[one]) ? "node is not admitted" :
			      !st->nodes[one].online && !node_fetches_m2(st, (size_t)one) ?
			      "node offline" : "";
		if (err[0]) {
			(void)snprintf(resp, resp_sz,
				       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":false,"
				       "\"error\":\"%s\"}}\n", err);
			return;
		}
	}

	if (json_get_str(req, "ssid", ssid, sizeof(ssid)) && ssid[0])
		(void)snprintf(st->intent.ssid, sizeof(st->intent.ssid), "%s", ssid);
	if (json_get_str(req, "passphrase", psk, sizeof(psk)))
		(void)snprintf(st->intent.passphrase, sizeof(st->intent.passphrase), "%s", psk);
	if (json_get_str(req, "encryption", enc, sizeof(enc)) && enc[0])
		st->intent.akm_mask = parse_encryption_akm(enc);
	if (json_get_bool(req, "smart_connect", &sc)) {
		st->roam_cfg.smart_connect = sc;
		st->intent.split_band = !sc;
	}
	if (json_get_str(req, "ssid_5g", ssid5, sizeof(ssid5)))
		(void)snprintf(st->intent.ssid_5g, sizeof(st->intent.ssid_5g), "%s", ssid5);
	if (json_get_str(req, "passphrase_5g", psk5, sizeof(psk5)))
		(void)snprintf(st->intent.passphrase_5g, sizeof(st->intent.passphrase_5g), "%s", psk5);
	if (json_get_str(req, "encryption_5g", enc5, sizeof(enc5)))
		st->intent.akm_mask_5g = enc5[0] ? parse_encryption_akm(enc5) : 0U;
	zmeshd_reconcile_ft_state(st, zmesh_mono_ms());
	st->intent.tx_id++;
	st->sync_count++;

	build_host_api(st, &host);
	memset(&sync_act, 0, sizeof(sync_act));
	sync_act.kind = ZMESH_ACT_WIRELESS_SYNC;

#ifndef ZMESH_NO_WSC
	renew_profile_loaded(st);
#endif
	for (i = 0U; i < st->node_count; ++i) {
		struct zmesh_node_ir *nd = &st->nodes[i];
		bool node_sent = false;

		if (one >= 0 && i != (size_t)one)
			continue;
		if (one < 0 && !nd->online)
			continue;
		if (!node_may_get_profile(st, nd)) {
			skipped++;
			continue;
		}
		/*
		 * Such a node gets everything with its M2. An INTENT_DELTA has the
		 * key in clear text, and may be rolled back after 45 s: only for
		 * 11k/11v/11r that an agent without RADIO_CFG has not got yet.
		 */
		if (node_fetches_m2(st, i)) {
			const uint32_t pol = intent_policy(&st->intent);

			if (nd->online && st->node_ext[i].policy != pol &&
			    (st->node_ext[i].caps & (ZMESH_EXT_CAP_RADIO_CFG |
						     ZMESH_EXT_CAP_CONTROLLER_READY)) == 0U &&
			    send_intent(st, nd))
				st->node_ext[i].policy = pol;
			/* renew_tick() asks it when the multicast one gets lost */
			if (one < 0) {
				memset(&st->node_renew[i], 0, sizeof(st->node_renew[i]));
				renew++;
			} else if (renew_one_node(st, i))
				sent++;
			else
				queued++;
			continue;
		}
		if (zmeshd_ir_exec_action(&st->ir, &host, nd, &sync_act) == ZMESH_OK)
			node_sent = true;
		if (one >= 0 && node_is_wsc_agent(nd) && strcmp(nd->proto_id, "zmesh_ext") != 0) {
			if (renew_one_node(st, i))
				node_sent = true;
		} else if (send_intent(st, nd)) {
			node_sent = true;
		}
		if (node_sent)
			sent++;
		else
			failed++;
	}
	/* LuCI syncs also when it binds a node or changes the ACL */
	if (one < 0 && (sent > 0U || renew > 0U || skipped == 0U)) {
		if (broadcast_autocfg_renew(st))
			sent = sent + renew > 0U ? sent + renew : 1U;
		else
			queued += renew;
	}
	/* ok: taken over. Whether a node has it is in its cfg_state */
	(void)snprintf(resp, resp_sz,
		       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":true,\"tx_id\":%u,\"dispatched\":%zu,"
		       "\"queued\":%zu,\"failed\":%zu,\"not_admitted\":%zu}}\n",
		       (unsigned)st->intent.tx_id, sent, queued, failed, skipped);
}

struct rpc_adopt_scratch {
	char host_s[128];
	char prof[48];
	char proto[32];
	char user[32];
	char pass[65];
	char mac_s[24];
	char ehost[160];
	char eproto[64];
	char estate[224];
	char adopt_bin[192];
};

static struct rpc_adopt_scratch g_rpc_adopt;

static bool is_safe_adopt_host(const char *s)
{
	size_t i;

	if (!s || !s[0] || s[0] == '-')
		return false;
	for (i = 0U; s[i]; ++i) {
		unsigned char c = (unsigned char)s[i];
		if (i >= 120U)
			return false;
		if (!isalnum(c) && c != '.' && c != ':' && c != '-' && c != '_')
			return false;
	}
	return true;
}

/* SSH login names are passed to the adopt helper which hands them to ssh as
 * "user@host"; keep them to a conservative POSIX-safe subset and never allow
 * a leading '-' (option injection) or more than 31 chars. */
static bool is_safe_adopt_user(const char *s)
{
	size_t i;

	if (!s || !s[0] || s[0] == '-')
		return false;
	for (i = 0U; s[i]; ++i) {
		unsigned char c = (unsigned char)s[i];
		if (i >= 32U)
			return false;
		if (!isalnum(c) && c != '.' && c != '-' && c != '_')
			return false;
	}
	return true;
}

ZMESH_NOINLINE
static void rpc_handle_nodes_adopt(struct zmeshd_state *st, const char *req,
				   char *resp, size_t resp_sz)
{
	struct rpc_adopt_scratch *sc = &g_rpc_adopt;
	int port_iv = 0;
	bool has_l3 = zmeshd_ir_has_capability(&st->ir, ZMESH_MOD_CAP_AGENTLESS_L3);
	bool has_ext = zmeshd_ir_has_capability(&st->ir, ZMESH_MOD_CAP_ZMESH_EXT);

	memset(sc, 0, sizeof(*sc));
	(void)json_get_str(req, "host", sc->host_s, sizeof(sc->host_s));
	(void)json_get_str(req, "profile", sc->prof, sizeof(sc->prof));
	(void)json_get_str(req, "proto", sc->proto, sizeof(sc->proto));
	(void)json_get_str(req, "username", sc->user, sizeof(sc->user));
	(void)json_get_str(req, "password", sc->pass, sizeof(sc->pass));
	(void)json_get_str(req, "al_mac", sc->mac_s, sizeof(sc->mac_s));
	(void)json_get_int(req, "port", &port_iv);

	if (!is_safe_adopt_host(sc->host_s)) {
		zmesh_wipe_secret(sc, sizeof(*sc));
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32602,\"message\":\"invalid or missing host\"}}\n");
		return;
	}

	if (sc->user[0] && !is_safe_adopt_user(sc->user)) {
		zmesh_wipe_secret(sc, sizeof(*sc));
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32602,\"message\":\"invalid username\"}}\n");
		return;
	}

	if (has_l3 && strcmp(sc->proto, "zmesh_ext") != 0) {
		uint8_t adopt_mac[6];
		const char *chosen_proto = sc->proto[0] ? sc->proto : NULL;
		struct zmesh_node_ir *nd;
		char fmt_mac[18];
		int ex_idx;
		size_t mi;

		if (!chosen_proto) {
			for (mi = 0U; mi < st->ir.module_count; ++mi) {
				const struct zmesh_mod_desc *d = st->ir.modules[mi].desc;
				if (st->ir.modules[mi].enabled && d &&
				    (d->caps & ZMESH_MOD_CAP_AGENTLESS_L3) != 0U) {
					chosen_proto = d->id;
					break;
				}
			}
		}
		if (!chosen_proto || !zmeshd_ir_find_module(&st->ir, chosen_proto)) {
			zmesh_wipe_secret(sc, sizeof(*sc));
			(void)snprintf(resp, resp_sz,
				       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32001,\"message\":\"requested agentless protocol module not loaded\"}}\n");
			return;
		}

		ex_idx = find_node_idx_by_host(st, sc->host_s);
		if (sc->mac_s[0] && zmesh_parse_mac(sc->mac_s, adopt_mac)) {
			/* Caller-specified AL-MAC */
		} else if (ex_idx >= 0) {
			memcpy(adopt_mac, st->nodes[ex_idx].al_mac, 6U);
		} else {
			uint8_t hdig[ZMESH_HASH256_BYTES];
			zmesh_hash256_oneshot(sc->host_s, strlen(sc->host_s), hdig);
			adopt_mac[0] = 0x02U;
			adopt_mac[1] = 0x5AU;
			adopt_mac[2] = 0x4FU;
			adopt_mac[3] = hdig[0];
			adopt_mac[4] = hdig[1];
			adopt_mac[5] = hdig[2];
		}

		clear_node_unbound(st, adopt_mac);
		set_node_cred(st, adopt_mac, sc->host_s,
			      (port_iv > 0 && port_iv <= 65535) ? (uint16_t)port_iv : 80U,
			      sc->user[0] ? sc->user : st->default_user,
			      sc->pass[0] ? sc->pass : st->default_pass);

		nd = host_find_or_add_node(st, adopt_mac, chosen_proto);
		if (!nd) {
			zmesh_wipe_secret(sc, sizeof(*sc));
			(void)snprintf(resp, resp_sz,
				       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32000,\"message\":\"node table full\"}}\n");
			return;
		}
		(void)snprintf(nd->proto_id, sizeof(nd->proto_id), "%.31s", chosen_proto);
		(void)snprintf(nd->mgmt_ip, sizeof(nd->mgmt_ip), "%.45s", sc->host_s);
		if (sc->prof[0])
			(void)snprintf(nd->profile_id, sizeof(nd->profile_id), "%.47s", sc->prof);
		nd->need_re_pair = false;
		(void)snprintf(nd->tx_status, sizeof(nd->tx_status), "adopting");

		(st->build_host_api_fn ? st->build_host_api_fn : build_host_api)(st, &st->poll_host_api);
		memset(&st->ac_act_scratch, 0, sizeof(st->ac_act_scratch));
		st->ac_act_scratch.kind = ZMESH_ACT_ADOPT;
		(void)zmeshd_ir_exec_action(&st->ir, &st->poll_host_api, nd, &st->ac_act_scratch);

		zmesh_format_mac(nd->al_mac, fmt_mac);
		zmesh_json_escape(sc->ehost, sizeof(sc->ehost), sc->host_s);
		zmesh_json_escape(sc->eproto, sizeof(sc->eproto), nd->proto_id);
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":true,\"status\":\"adopting\","
			       "\"al_mac\":\"%s\",\"host\":\"%s\",\"proto_id\":\"%s\"}}\n",
			       fmt_mac, sc->ehost, sc->eproto);
		zmesh_wipe_secret(sc, sizeof(*sc));
		return;
	}

	if (!has_ext) {
		zmesh_wipe_secret(sc, sizeof(*sc));
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32001,"
			       "\"message\":\"no agentless L3 or zmesh_ext module loaded\"}}\n");
		return;
	}

	/* M5-T2: Closed-loop non-blocking SSH onboarding via zmesh-ssh-adopt.sh */
	{
		const char *env_bin = getenv("ZMESH_SSH_ADOPT_BIN");
		uint8_t opt_mac[6];
		char port_s[12], fmt_mac[18] = "";
		const char *eff_user = sc->user[0] ? sc->user :
				       (st->default_user[0] ? st->default_user : "root");
		const char *eff_prof = sc->prof[0] ? sc->prof : "auto";
		const char *eff_run = st->run_dir[0] ? st->run_dir : "/var/run/zmesh";
		pid_t pid;

		if (env_bin && env_bin[0]) {
			(void)snprintf(sc->adopt_bin, sizeof(sc->adopt_bin), "%s", env_bin);
		} else if (access("/usr/libexec/zmesh/ssh-adopt.sh", X_OK) == 0) {
			(void)snprintf(sc->adopt_bin, sizeof(sc->adopt_bin),
				       "/usr/libexec/zmesh/ssh-adopt.sh");
		} else {
			(void)snprintf(sc->adopt_bin, sizeof(sc->adopt_bin),
				       "./files/zmesh-ssh-adopt.sh");
		}
		if (access(sc->adopt_bin, X_OK) != 0) {
			zmesh_wipe_secret(sc, sizeof(*sc));
			(void)snprintf(resp, resp_sz,
				       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32004,"
				       "\"message\":\"ssh-adopt.sh helper not installed\"}}\n");
			return;
		}

		if (sc->mac_s[0] && zmesh_parse_mac(sc->mac_s, opt_mac)) {
			clear_node_unbound(st, opt_mac);
			zmesh_format_mac(opt_mac, fmt_mac);
		}
		st->pair_until_ms = zmesh_mono_ms() + 120000ULL;
		(void)snprintf(port_s, sizeof(port_s), "%d",
			       (port_iv > 0 && port_iv <= 65535) ? port_iv : 22);

		pid = fork();
		if (pid < 0) {
			zmesh_wipe_secret(sc, sizeof(*sc));
			(void)snprintf(resp, resp_sz,
				       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32000,\"message\":\"fork failed\"}}\n");
			return;
		}
		if (pid == 0) {
			pid_t gpid;
			int dn;
			(void)setsid();
			gpid = fork();
			if (gpid < 0)
				_exit(127);
			if (gpid > 0)
				_exit(0);
			dn = open("/dev/null", O_RDWR);
			if (dn >= 0) {
				(void)dup2(dn, STDIN_FILENO);
				(void)dup2(dn, STDOUT_FILENO);
				(void)dup2(dn, STDERR_FILENO);
				if (dn > 2)
					(void)close(dn);
			}
			if (sc->pass[0])
				(void)setenv("ZMESH_ADOPT_SSH_PASS", sc->pass, 1);
			else if (st->default_pass[0])
				(void)setenv("ZMESH_ADOPT_SSH_PASS", st->default_pass, 1);
			{
				char *av[9];
				av[0] = sc->adopt_bin;
				av[1] = sc->host_s;
				av[2] = port_s;
				av[3] = (char *)eff_user;
				av[4] = fmt_mac;
				av[5] = st->bridge[0] ? st->bridge : "br-lan";
				av[6] = (char *)eff_prof;
				av[7] = (char *)eff_run;
				av[8] = NULL;
				execv(sc->adopt_bin, av);
			}
			_exit(127);
		}
		{
			int st_wait = 0;
			while (waitpid(pid, &st_wait, 0) < 0 && errno == EINTR)
				;
		}

		(void)snprintf(sc->estate, sizeof(sc->estate), "%.140s/adopt-%.64s.json",
			       eff_run, sc->host_s);
		zmesh_json_escape(sc->ehost, sizeof(sc->ehost), sc->host_s);
		zmesh_json_escape(sc->eproto, sizeof(sc->eproto), eff_prof);
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":true,\"status\":\"deploying\","
			       "\"host\":\"%s\",\"profile\":\"%s\",\"proto_id\":\"zmesh_ext\","
			       "\"state_file\":\"%s\"}}\n",
			       sc->ehost, sc->eproto, sc->estate);
		zmesh_wipe_secret(sc, sizeof(*sc));
	}
}

ZMESH_NOINLINE
static void rpc_handle_roam_trigger(struct zmeshd_state *st, const char *req,
				    char *resp, size_t resp_sz)
{
	static const uint8_t prefs[3] = { 0xFFU, 0xC8U, 0x96U };
	char sta[24] = "", bssid[24] = "", mode_s[16] = "", esta[48];
	struct zmesh_roam_req_ir rreq;
	uint8_t src_slot = 0U, src_band = 1U, dst_owner_al[6] = { 0 };
	bool force_hard = false;
	const char *dst_ssid;
	size_t ccnt, ci;
	int tmr_iv = 0, hooks, channel;
	uint64_t now_ms = zmesh_mono_ms();
	zmesh_err_t rc;

	if (!json_get_str(req, "sta_mac", sta, sizeof(sta)) ||
	    memset(&rreq, 0, sizeof(rreq)) == NULL ||
	    !zmesh_parse_mac(sta, rreq.sta_mac) ||
	    zmesh_mac_is_zero(rreq.sta_mac)) {
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32602,\"message\":\"invalid sta_mac\"}}\n");
		return;
	}
	zmesh_json_escape(esta, sizeof(esta), sta);

	if ((!json_get_str(req, "dst_bssid", bssid, sizeof(bssid)) &&
	     !json_get_str(req, "target_bssid", bssid, sizeof(bssid))) ||
	    !zmesh_parse_mac(bssid, rreq.dst_bssid) ||
	    !is_valid_wireless_steer_target(st, rreq.dst_bssid)) {
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":false,\"sta_mac\":\"%s\","
			       "\"error\":\"invalid_target_bssid\",\"frames_sent\":0}}\n", esta);
		return;
	}

	/* FG-ZRM-06 / M4-R1: Locate unique owning AP; NEVER blind-broadcast across cluster! */
	if (!zmeshd_locate_sta_owner(st, rreq.sta_mac, &src_slot, rreq.src_bssid, &src_band)) {
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":false,\"sta_mac\":\"%s\","
			       "\"error\":\"sta_not_associated\",\"frames_sent\":0}}\n", esta);
		return;
	}

	if (json_get_str(req, "mode", mode_s, sizeof(mode_s)) && strcasecmp(mode_s, "hard") == 0)
		force_hard = true;
	else if (json_get_bool(req, "force", &force_hard) && force_hard)
		;
	else
		force_hard = st->roam_cfg.roam_force;

	rreq.steer_flags = force_hard ? ZMESH_STEER_F_HARD : ZMESH_STEER_F_SOFT;
	if (json_get_int(req, "disassoc_timer", &tmr_iv) && tmr_iv >= 0 && tmr_iv <= 65535)
		rreq.disassoc_timer = (uint16_t)tmr_iv;
	else
		rreq.disassoc_timer = force_hard ? 100U : 0U;

	channel = bssid_channel(st, rreq.dst_bssid, NULL);
	if (channel < 0) {
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":false,\"sta_mac\":\"%s\","
			       "\"error\":\"target_unavailable\",\"frames_sent\":0}}\n", esta);
		return;
	}
	rreq.dst_channel = (uint8_t)channel;
	dst_ssid = st->intent.ssid;
	ccnt = zmeshd_collect_roam_cand_pool(st);
	for (ci = 0U; ci < ccnt; ++ci) {
		const struct zmesh_roam_cand_bss *cb = &st->roam.cand_pool[ci];
		if (memcmp(cb->bssid, rreq.dst_bssid, 6U) == 0) {
			rreq.dst_channel = cb->channel;
			rreq.dst_op_class = cb->op_class;
			memcpy(dst_owner_al, cb->owner_al, 6U);
			dst_ssid = cb->ssid;
			if (zmesh_build_11k_nr_body(cb->bssid, cb->band, cb->channel,
						    cb->bw_mhz, cb->is_he,
						    zmeshd_candidate_ft(cb, st->effective_11r),
						    true, prefs[0], NULL, 0U,
						    rreq.cand_nr_hex[0],
						    sizeof(rreq.cand_nr_hex[0])) == 16U) {
				rreq.cand_count = 1U;
			}
			break;
		}
	}
	if (rreq.dst_channel == 0U) {
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":false,\"sta_mac\":\"%s\","
			       "\"error\":\"target_channel_unknown\",\"frames_sent\":0}}\n", esta);
		return;
	}
	if (rreq.dst_op_class == 0U)
		rreq.dst_op_class = zmesh_calc_global_opclass(
			(rreq.dst_channel <= 14U) ? 0U : 1U, rreq.dst_channel, 80U);
	if (rreq.cand_count == 0U) {
		if (zmesh_build_11k_nr_body(rreq.dst_bssid,
					    (rreq.dst_channel <= 14U) ? 0U : 1U,
					    rreq.dst_channel, 80U, true, false,
					    true, prefs[0], NULL, 0U,
					    rreq.cand_nr_hex[0],
					    sizeof(rreq.cand_nr_hex[0])) == 16U)
			rreq.cand_count = 1U;
	}
	for (ci = 0U; ci < ccnt && rreq.cand_count < ZMESH_MAX_BTM_CANDS; ++ci) {
		const struct zmesh_roam_cand_bss *cb = &st->roam.cand_pool[ci];
		if (memcmp(cb->bssid, rreq.dst_bssid, 6U) == 0 ||
		    memcmp(cb->bssid, rreq.src_bssid, 6U) == 0)
			continue;
		if (cb->band < 1U)
			continue;
		if (dst_ssid[0] && strcmp(cb->ssid, dst_ssid) != 0)
			continue;
		if (zmesh_build_11k_nr_body(cb->bssid, cb->band, cb->channel,
					    cb->bw_mhz, cb->is_he,
					    zmeshd_candidate_ft(cb, st->effective_11r),
					    true, prefs[rreq.cand_count], NULL, 0U,
					    rreq.cand_nr_hex[rreq.cand_count],
					    sizeof(rreq.cand_nr_hex[0])) == 16U) {
			rreq.cand_count++;
		}
	}

	rc = zmeshd_dispatch_unicast_steer(st, src_slot, src_band, dst_owner_al, &rreq, now_ms);
	if (rc != ZMESH_OK) {
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":false,\"sta_mac\":\"%s\","
			       "\"error\":\"%s\",\"frames_sent\":0}}\n",
			       esta, err_to_str(rc));
		return;
	}

	st->roam_events++;
	hooks = run_roam_hooks(st, sta, bssid, "", "");
	st->roam_hooks_ran += (uint64_t)(hooks > 0 ? hooks : 0);
	(void)snprintf(st->last_roam_mac, sizeof(st->last_roam_mac), "%.17s", sta);
	st->last_roam_ms = now_ms;
	(void)snprintf(resp, resp_sz,
		       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":true,\"sta_mac\":\"%s\","
		       "\"src_slot\":%u,\"mode\":\"%s\",\"frames_sent\":1,\"hooks_executed\":%d}}\n",
		       esta, (unsigned)src_slot, force_hard ? "hard" : "soft", hooks);
}

ZMESH_NOINLINE
static void format_roam_status_json(struct zmeshd_state *st, char *out, size_t out_sz)
{
	size_t off = 0U, ccnt, i, tracked = 0U;
	uint16_t mdid;
	uint8_t r;
	char ereason[96], mac1[18], mac2[18], mac3[18], mac4[18], mac5[18];

	if (!st || !out || out_sz < 256U)
		return;
	zmeshd_reconcile_ft_state(st, zmesh_mono_ms());
	mdid = zmeshd_ft_mdid(st);
	zmesh_json_escape(ereason, sizeof(ereason), st->ft_block_reason);
	for (i = 0U; i < ZMESH_STA_CACHE_SLOTS; ++i) {
		if (st->roam.sta_cache[i].used)
			tracked++;
	}

	off += (size_t)snprintf(
		out + off, out_sz - off,
		"{\"effective_11r\":%s,\"roam_11r_mode\":\"%s\",\"mdid\":\"%04x\","
		"\"has_hetero_nodes\":%s,\"ft_block_reason\":\"%s\",\"ft_transitions\":%llu,"
		"\"roam_11k\":%s,\"roam_11v\":%s,\"band_steering\":%s,"
		"\"roam_auto_steer\":%s,\"roam_hysteresis\":%d,"
		"\"roam_rssi_2g\":%d,\"roam_rssi_5g\":%d,\"fast_roam_offload\":%s,"
		"\"local_radios\":[",
		st->effective_11r ? "true" : "false",
		roam_11r_mode_str(st->roam_cfg.roam_11r_mode),
		(unsigned)mdid,
		st->has_hetero_11r ? "true" : "false",
		ereason,
		(unsigned long long)st->ft_transitions,
		st->roam_cfg.roam_11k ? "true" : "false",
		st->roam_cfg.roam_11v ? "true" : "false",
		st->roam_cfg.band_steering ? "true" : "false",
		st->roam_cfg.roam_auto_steer ? "true" : "false",
		(int)st->roam_cfg.roam_hysteresis,
		(int)st->roam_cfg.roam_rssi_2g,
		(int)st->roam_cfg.roam_rssi_5g,
		st->roam_cfg.fast_roam_offload ? "true" : "false");

	{
		bool first = true;
		for (r = 0U; r < ZMESHD_LOCAL_MAX_VAPS && off + 256U < out_sz; ++r) {
			const struct zmesh_radio_ir *rad = &st->local_hapd.radios[r];
			char essid[68];
			if (!rad->present || rad->disabled)
				continue;
			zmesh_format_mac(rad->bssid, mac1);
			zmesh_json_escape(essid, sizeof(essid), effective_radio_ssid(st, rad));
			off += (size_t)snprintf(
				out + off, out_sz - off,
				"%s{\"ifname\":\"%s\",\"bssid\":\"%s\",\"ssid\":\"%s\","
				"\"band\":%u,\"channel\":%u,\"bw_mhz\":%u,"
				"\"chan_util_pct\":%u,\"nr_hash\":%u}",
				first ? "" : ",", rad->ifname, mac1, essid,
				(unsigned)rad->band, (unsigned)rad->channel,
				(unsigned)rad->bw_mhz, (unsigned)rad->chan_util_pct,
				(unsigned)rad->nr_hash);
			first = false;
		}
	}

	off += (size_t)snprintf(out + off, out_sz - off, "],\"nr_candidates\":[");
	ccnt = zmeshd_collect_roam_cand_pool(st);
	for (i = 0U; i < ccnt && off + 320U < out_sz; ++i) {
		const struct zmesh_roam_cand_bss *cb = &st->roam.cand_pool[i];
		char essid[68], nr26[28] = "", btm32[34] = "";
		zmesh_format_mac(cb->owner_al, mac1);
		zmesh_format_mac(cb->bssid, mac2);
		zmesh_json_escape(essid, sizeof(essid), cb->ssid);
		(void)zmesh_build_11k_nr_body(cb->bssid, cb->band, cb->channel, cb->bw_mhz,
					      cb->is_he, zmeshd_candidate_ft(cb, st->effective_11r),
					      false, 0U, NULL, 0U, nr26, sizeof(nr26));
		(void)zmesh_build_11k_nr_body(cb->bssid, cb->band, cb->channel, cb->bw_mhz,
					      cb->is_he, zmeshd_candidate_ft(cb, st->effective_11r),
					      true, 0xFFU, NULL, 0U, btm32, sizeof(btm32));
		off += (size_t)snprintf(
			out + off, out_sz - off,
			"%s{\"slot\":%u,\"owner_al\":\"%s\",\"proto_id\":\"%s\","
			"\"bssid\":\"%s\",\"ssid\":\"%s\",\"band\":%u,\"channel\":%u,"
			"\"op_class\":%u,\"has_11r\":%s,\"nr_hex26\":\"%s\",\"btm_hex32\":\"%s\"}",
			(i == 0U) ? "" : ",", (unsigned)cb->slot, mac1, cb->proto_id,
			mac2, essid, (unsigned)cb->band, (unsigned)cb->channel,
			(unsigned)cb->op_class, cb->has_11r ? "true" : "false",
			nr26, btm32);
	}

	off += (size_t)snprintf(
		out + off, out_sz - off,
		"],\"datapath\":{\"reactive_migrations\":%llu,\"roam_events\":%llu,"
		"\"npu_available\":%s,\"npu_roam_flushes\":%llu,"
		"\"npu_flushed_fdb\":%llu,\"npu_flushed_flows\":%llu,"
		"\"fdb_flushes\":%llu,\"rarp_sent\":%llu,\"idem_suppressed\":%llu},"
		"\"steering\":{\"soft_btm_sent\":%llu,\"hard_btm_sent\":%llu,"
		"\"btm_accepted\":%llu,\"btm_rejected\":%llu,"
		"\"nr_sync_pushes\":%llu,\"telemetry_queries_sent\":%llu,"
		"\"tracked_stas\":%zu,\"invalid_rssi_dropped\":%llu,"
		"\"unknown_bssid_dropped\":%llu},"
		"\"recent_events\":[",
		(unsigned long long)st->dp.reactive_migrations,
		(unsigned long long)st->roam_events,
		(st->dp.npu_fd >= 0 || st->dp.ecm_available || st->dp.npu_hook != NULL) ? "true" : "false",
		(unsigned long long)st->dp.npu_roam_flushes,
		(unsigned long long)st->dp.npu_flushed_fdb,
		(unsigned long long)st->dp.npu_flushed_flows,
		(unsigned long long)st->dp.fdb_flushes,
		(unsigned long long)st->dp.rarp_sent,
		(unsigned long long)st->dp.idem_suppressed,
		(unsigned long long)st->roam.soft_btm_sent,
		(unsigned long long)st->roam.hard_btm_sent,
		(unsigned long long)st->roam.btm_accepted,
		(unsigned long long)st->roam.btm_rejected,
		(unsigned long long)st->nr_sync_pushes,
		(unsigned long long)st->roam.telemetry_queries_sent,
		tracked,
		(unsigned long long)st->roam.invalid_rssi_dropped,
		(unsigned long long)st->roam.unknown_bssid_dropped);

	{
		uint8_t k, cnt = st->roam.trace_count;
		bool first = true;
		if (cnt > ZMESH_ROAM_TRACE_RING_SZ)
			cnt = ZMESH_ROAM_TRACE_RING_SZ;
		for (k = 0U; k < cnt && off + 280U < out_sz; ++k) {
			uint8_t idx = (uint8_t)((st->roam.trace_head + ZMESH_ROAM_TRACE_RING_SZ - 1U - k) %
						ZMESH_ROAM_TRACE_RING_SZ);
			const struct zmesh_roam_trace_item *ev = &st->roam.recent_events[idx];
			zmesh_format_mac(ev->sta_mac, mac1);
			zmesh_format_mac(ev->src_al, mac2);
			zmesh_format_mac(ev->src_bssid, mac3);
			zmesh_format_mac(ev->dst_al, mac4);
			zmesh_format_mac(ev->dst_bssid, mac5);
			off += (size_t)snprintf(
				out + off, out_sz - off,
				"%s{\"ts_ms\":%llu,\"action\":\"%s\",\"sta_mac\":\"%s\","
				"\"src_al\":\"%s\",\"src_bssid\":\"%s\","
				"\"dst_al\":\"%s\",\"dst_bssid\":\"%s\",\"rssi_dbm\":%d}",
				first ? "" : ",",
				(unsigned long long)ev->ts_ms, ev->action,
				mac1, mac2, mac3, mac4, mac5, (int)ev->rssi_dbm);
			first = false;
		}
	}
	(void)snprintf(out + off, out_sz - off, "]}");
}

ZMESH_NOINLINE
static void rpc_handle_pair(struct zmeshd_state *st, const char *req, char *resp, size_t resp_sz)
{
	char act[16] = "start";
	uint64_t now_ms = zmesh_mono_ms();

	(void)json_get_str(req, "action", act, sizeof(act));
	if (strcmp(act, "stop") == 0) {
		st->pair_until_ms = 0ULL;
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":true,\"pair_mode\":\"idle\",\"pair_remaining\":0}}\n");
	} else {
		struct zmesh_mod_host_api hapi;
		size_t i;

		st->pair_until_ms = now_ms + 120000ULL;
		send_periodic_discovery(st);
		for (i = 0U; i < st->node_count; ++i)
			send_topo_query_to(st, st->nodes[i].al_mac);
		build_host_api(st, &hapi);
		zmeshd_ir_dispatch_tick(&st->ir, &hapi, st->nodes, st->node_count);
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":true,\"pair_mode\":\"wps\",\"pair_remaining\":120}}\n");
	}
}

/*
 * Radio settings for a zmesh-agent that takes them with its M2: keep them and
 * have the node fetch them, now or when it is back. With "replace" the keys
 * given are all settings of the band, else the others stay as they were.
 */
ZMESH_NOINLINE
static const char *node_store_radio_cfg(struct zmeshd_state *st, size_t idx,
					const struct zmesh_action_ir *act, bool replace)
{
	const uint8_t *al = st->nodes[idx].al_mac;
	const struct zmesh_radio_cfg_ir *old;
	struct zmesh_radio_cfg_ir rc, m;
	const char *err;
	zmesh_err_t e;
	uint8_t i;

	if (!node_may_get_profile(st, &st->nodes[idx]))
		return "node is not admitted";
	err = radio_keys_to_cfg(act, &rc);
	if (err[0])
		return err;
	old = rcfg_band(rcfg_find(st->node_rcfg, st->node_rcfg_count, al),
			act->band, act->subband);
	if (!replace && old) {
		m = *old;
		m.set &= (uint8_t)~act->set;
		/* Both say how strong it sends */
		if ((act->set & (ZMESH_SET_TXPOWER | ZMESH_SET_POWER_LEVEL)) != 0U)
			m.set &= (uint8_t)~(ZMESH_SET_TXPOWER | ZMESH_SET_POWER_LEVEL);
		if ((m.set & ZMESH_SET_CHANNEL) != 0U)
			rc.channel = m.channel;
		if ((m.set & ZMESH_SET_HTMODE) != 0U)
			memcpy(rc.htmode, m.htmode, sizeof(rc.htmode));
		if ((m.set & ZMESH_SET_TXPOWER) != 0U)
			rc.txpower_dbm = m.txpower_dbm;
		if ((m.set & ZMESH_SET_POWER_LEVEL) != 0U)
			rc.power_level = m.power_level;
		if ((m.set & ZMESH_SET_DISABLED) != 0U)
			rc.disabled = m.disabled;
		rc.set |= m.set;
	}
	for (i = 0U; i < st->nodes[idx].radio_count && i < ZMESH_MAX_RADIOS; ++i) {
		const struct zmesh_radio_ir *rd = &st->nodes[idx].radios[i];

		if (rd->band != rc.band || rd->subband != rc.subband)
			continue;
		/* What is not set here only the node knows. Without its tables it holds them */
		e = zmesh_radio_cfg_check(rd, rc.set, (rc.set & ZMESH_SET_CHANNEL) != 0U ? rc.channel : 0U,
					  (rc.set & ZMESH_SET_HTMODE) != 0U ? rc.htmode : "");
		if (e != ZMESH_OK && e != ZMESH_ERR_NOT_READY)
			return err_to_str(e);
	}
	if (!rcfg_put(st->node_rcfg, &st->node_rcfg_count, al, &rc))
		return "too many settings";
	(void)renew_one_node(st, idx);
	return "";
}

static bool unbind_node_by_mac(struct zmeshd_state *st, const uint8_t mac[6])
{
	static const struct zmesh_radio_cfg_ir none[ZMESH_MAX_RADIO_CFG] = {
		{ .band = 0U }, { .band = 1U }, { .band = 1U, .subband = 1U }, { .band = 2U }
	};
	size_t i, b;
	bool found = false;

	for (i = 0U; i < st->node_count; ++i) {
		if (memcmp(st->nodes[i].al_mac, mac, 6U) == 0) {
			found = true;
			memset(&st->ac_act_scratch, 0, sizeof(st->ac_act_scratch));
			st->ac_act_scratch.kind = ZMESH_ACT_UNBIND;
			(st->build_host_api_fn ? st->build_host_api_fn : build_host_api)(st, &st->poll_host_api);
			(void)zmeshd_ir_exec_action(&st->ir, &st->poll_host_api, &st->nodes[i], &st->ac_act_scratch);
			wipe_node_cred(st, mac, st->nodes[i].mgmt_ip);
			node_slot_remove(st, i);
			break;
		}
	}
	if (st->mgmt) {
		struct zmesh_node_shadow *sh = zmesh_mgmt_get_shadow(st->mgmt, mac, false);
		if (sh) { memset(sh, 0, sizeof(*sh)); found = true; }
		if (st->mgmt->active) {
			struct zmesh_ac_store *ac = st->mgmt->active;
			for (i = 0U; i < ac->node_cfg_count; ++i) {
				if (memcmp(ac->node_cfgs[i].al_mac, mac, 6U) == 0) {
					if (i + 1U < ac->node_cfg_count)
						memmove(&ac->node_cfgs[i], &ac->node_cfgs[i + 1U],
							(size_t)(ac->node_cfg_count - i - 1U) * sizeof(ac->node_cfgs[0]));
					ac->node_cfg_count--;
					found = true;
					break;
				}
			}
		}
	}
	mark_node_unbound(st, mac);
#ifndef ZMESH_NO_WSC
	enrolled_remove(st, mac);
#endif
	for (b = 0U; b < ZMESH_MAX_RADIO_CFG; ++b)
		(void)rcfg_put(st->node_rcfg, &st->node_rcfg_count, mac, &none[b]);
	st->boot_had_hetero = false;
	zmeshd_reconcile_ft_state(st, zmesh_mono_ms());
	return found;
}

static bool parse_sha256_hex(const char *hex, uint8_t out[32])
{
	size_t i;

	if (!hex || strlen(hex) != 64U)
		return false;
	for (i = 0U; i < 32U; ++i) {
		int hi = (hex[i * 2U] >= '0' && hex[i * 2U] <= '9') ? (hex[i * 2U] - '0') :
			 (hex[i * 2U] >= 'a' && hex[i * 2U] <= 'f') ? (10 + hex[i * 2U] - 'a') :
			 (hex[i * 2U] >= 'A' && hex[i * 2U] <= 'F') ? (10 + hex[i * 2U] - 'A') : -1;
		int lo = (hex[i * 2U + 1U] >= '0' && hex[i * 2U + 1U] <= '9') ? (hex[i * 2U + 1U] - '0') :
			 (hex[i * 2U + 1U] >= 'a' && hex[i * 2U + 1U] <= 'f') ? (10 + hex[i * 2U + 1U] - 'a') :
			 (hex[i * 2U + 1U] >= 'A' && hex[i * 2U + 1U] <= 'F') ? (10 + hex[i * 2U + 1U] - 'A') : -1;
		if (hi < 0 || lo < 0)
			return false;
		out[i] = (uint8_t)((hi << 4) | lo);
	}
	return true;
}

ZMESH_NOINLINE
static bool rpc_send_fw_upgrade(struct zmeshd_state *st, const struct zmesh_node_ir *nd,
				const uint8_t mac[6], const char *mac_s,
				const char *req, const char **err_out)
{
	char url[200] = "", sha_s[80] = "";
	uint8_t sha[32];
	int sz_i = 0;
	bool keep_cfg = true;
	struct zmesh_cmdu_writer uw;
	size_t ulen = 0U;
	zmesh_err_t urc;

	if (strcmp(nd->proto_id, "zmesh_ext") != 0) {
		*err_out = "unsupported";
		return false;
	}
	if (!json_get_str(req, "fw_url", url, sizeof(url)) ||
	    !json_get_str(req, "fw_sha256", sha_s, sizeof(sha_s)) ||
	    !json_get_int(req, "fw_size", &sz_i) ||
	    sz_i < 65536 || sz_i > 100663296 ||
	    !parse_sha256_hex(sha_s, sha) ||
	    strncmp(url, "http://", 7U) != 0 ||
	    strlen(url) > 191U) {
		*err_out = "invalid upgrade parameters";
		return false;
	}
	(void)json_get_bool(req, "fw_keep_cfg", &keep_cfg);
	zmesh_cmdu_init(&uw, st->tx_frag_buf, sizeof(st->tx_frag_buf),
			ZMESH_CMDU_VENDOR_SPECIFIC, ++st->mid_seq,
			ZMESH_1905_FLAG_LAST_FRAG);
	if (zmesh_ext_put_fw_upgrade(&uw, keep_cfg ? 1U : 0U,
				     (uint32_t)sz_i, sha, url, 0U) != ZMESH_OK ||
	    zmesh_cmdu_finish(&uw, &ulen) != ZMESH_OK) {
		*err_out = "build upgrade frame failed";
		return false;
	}
	urc = zmeshd_net_send_l2(&st->net, mac, ZMESH_ETH_P_1905,
				 st->tx_frag_buf, ulen);
	*err_out = err_to_str(urc);
	if (urc == ZMESH_OK) {
		fprintf(stderr, "zmeshd: FW_UPGRADE sent to %s size=%d keep=%d url=%s\n",
			mac_s, sz_i, keep_cfg ? 1 : 0, url);
		return true;
	}
	return false;
}

ZMESH_NOINLINE
static void rpc_handle_node_action(struct zmeshd_state *st, const char *req,
				   char *resp, size_t resp_sz)
{
	char mac_s[24] = "", act[24] = "", emac[48], eact[48], eerr[64];
	const char *err_str = "";
	uint8_t mac[6];
	size_t i;
	bool found = false, ok = false, queued = false, online = false;

	if (!json_get_str(req, "al_mac", mac_s, sizeof(mac_s)) ||
	    !json_get_str(req, "action", act, sizeof(act)) ||
	    !zmesh_parse_mac(mac_s, mac)) {
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32602,\"message\":\"invalid al_mac or action\"}}\n");
		return;
	}
	for (i = 0U; i < st->node_count; ++i) {
		if (memcmp(st->nodes[i].al_mac, mac, 6U) == 0) {
			found = true;
			if (strcmp(act, "unbind") == 0) {
				(void)unbind_node_by_mac(st, mac);
				ok = true;
			} else if (strcmp(act, "query") == 0) {
				send_topo_query_to(st, mac);
				ok = true;
			} else if (strcmp(act, "upgrade") == 0) {
				ok = rpc_send_fw_upgrade(st, &st->nodes[i], mac, mac_s,
							 req, &err_str);
			} else {
				zmesh_action_kind_t kind = parse_action_kind(act);
				if (kind == ZMESH_ACT_NONE) {
					err_str = "unknown action";
				} else if (kind == ZMESH_ACT_WIRELESS_SYNC &&
					   !node_may_get_profile(st, &st->nodes[i])) {
					err_str = "node is not admitted";
				} else {
					const bool radio = kind == ZMESH_ACT_TXPOWER ||
							   kind == ZMESH_ACT_RADIO_CFG;
					const bool is_ext =
						strcmp(st->nodes[i].proto_id, "zmesh_ext") == 0;
					struct zmesh_action_ir act_ir;
					struct zmesh_mod_host_api host;
					char sbuf[32] = "";
					int iv = 0;
					bool bv = false;
					zmesh_err_t rc;

					memset(&act_ir, 0, sizeof(act_ir));
					online = st->nodes[i].online;
					(void)json_get_bool(req, "replace", &bv);
					if (radio) {
						err_str = parse_radio_keys(req, &act_ir);
						if (err_str[0])
							break;
						if (is_ext && (st->node_ext[i].caps &
							       ZMESH_EXT_CAP_RADIO_CFG) != 0U) {
							err_str = node_store_radio_cfg(st, i, &act_ir, bv);
							ok = queued = err_str[0] == '\0';
							break;
						}
						if (is_ext || bv) {
							err_str = "unsupported";
							break;
						}
#ifndef ZMESH_NO_WSC
					} else if ((kind == ZMESH_ACT_BLOCK ||
						    kind == ZMESH_ACT_UNBLOCK) &&
						   (is_ext || node_block_by_1905(st, i))) {
						err_str = node_block_client(st, i, req, kind == ZMESH_ACT_BLOCK,
									    &queued);
						ok = err_str[0] == '\0';
						break;
#endif
					} else {
						act_ir.band = 1U;
						if (json_get_str(req, "band", sbuf, sizeof(sbuf)) &&
						    !parse_band_str(sbuf, &act_ir.band,
								    &act_ir.subband)) {
							err_str = "missing or unknown band";
							break;
						}
						if (json_get_int(req, "channel", &iv) &&
						    iv >= 0 && iv <= 255)
							act_ir.channel = (uint8_t)iv;
					}
					act_ir.kind = kind;
					if (!online && (radio || kind == ZMESH_ACT_REBOOT ||
							kind == ZMESH_ACT_KICK ||
							kind == ZMESH_ACT_STEER)) {
						err_str = "node offline";
						break;
					}
					if (json_get_str(req, "sta_mac", sbuf, sizeof(sbuf)))
						(void)zmesh_parse_mac(sbuf, act_ir.sta_mac);
					if (json_get_str(req, "src_bssid", sbuf, sizeof(sbuf)))
						(void)zmesh_parse_mac(sbuf, act_ir.src_bssid);
					if (json_get_str(req, "target_bssid", sbuf, sizeof(sbuf)) ||
					    json_get_str(req, "dst_bssid", sbuf, sizeof(sbuf)))
						(void)zmesh_parse_mac(sbuf, act_ir.target_bssid);
					if (json_get_int(req, "disassoc_timer", &iv) &&
					    iv >= 0 && iv <= 65535)
						act_ir.disassoc_timer = (uint16_t)iv;
					if (kind == ZMESH_ACT_STEER && act_ir.steer_flags == 0U)
						act_ir.steer_flags = st->roam_cfg.roam_force ?
							ZMESH_STEER_F_HARD : ZMESH_STEER_F_SOFT;
					if (kind == ZMESH_ACT_STEER) {
						int target_band;
						int channel = bssid_channel(st, act_ir.target_bssid,
									    &target_band);

						if (channel < 0) {
							err_str = "target_unavailable";
							break;
						}
						if (act_ir.channel == 0U)
							act_ir.channel = (uint8_t)channel;
						if (target_band >= 0 &&
						    !zmesh_is_valid_primary_channel((uint8_t)target_band,
										    act_ir.channel)) {
							err_str = "target_channel_unknown";
							break;
						}
					}

					build_host_api(st, &host);
					rc = zmeshd_ir_exec_action(&st->ir, &host,
								   &st->nodes[i], &act_ir);
					if (rc == ZMESH_ERR_UNSUPPORTED &&
					    kind == ZMESH_ACT_STEER && act_ir.channel == 0U)
						rc = ZMESH_ERR_INVAL;
					if (rc == ZMESH_ERR_UNSUPPORTED &&
					    kind == ZMESH_ACT_STEER) {
						struct zmesh_roam_req_ir rreq;
						memset(&rreq, 0, sizeof(rreq));
						memcpy(rreq.sta_mac, act_ir.sta_mac, 6U);
						resolve_verified_node_src_bssid(
							&st->nodes[i], act_ir.src_bssid,
							act_ir.band, rreq.src_bssid);
						memcpy(rreq.dst_bssid, act_ir.target_bssid, 6U);
						rreq.dst_channel = act_ir.channel;
						rreq.disassoc_timer = act_ir.disassoc_timer;
						rreq.steer_flags = act_ir.steer_flags;
						if (zmeshd_ir_lower_roam(&st->ir, &st->nodes[i],
									 &rreq, &st->rpc_tx) == ZMESH_OK) {
							rc = zmeshd_net_send_l2(&st->net, st->rpc_tx.dst_mac,
										st->rpc_tx.ethertype,
										st->rpc_tx.buf, st->rpc_tx.len);
						}
					}
					ok = (rc == ZMESH_OK);
					err_str = err_to_str(rc);
				}
			}
			break;
		}
	}
	if (!found)
		err_str = "node not found";
	zmesh_json_escape(emac, sizeof(emac), mac_s);
	zmesh_json_escape(eact, sizeof(eact), act);
	zmesh_json_escape(eerr, sizeof(eerr), err_str);
	(void)snprintf(resp, resp_sz,
		       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":%s,\"al_mac\":\"%s\","
		       "\"action\":\"%s\",\"error\":\"%s\"%s}}\n",
		       ok ? "true" : "false", emac, eact, eerr,
		       !queued ? "" : online ? ",\"queued\":true,\"online\":true" :
		       ",\"queued\":true,\"online\":false");
}

ZMESH_NOINLINE
static void rpc_handle_inject_frame(struct zmeshd_state *st, const char *req,
				    char *resp, size_t resp_sz)
{
	char src_s[24] = "", et_s[16] = "", esum[192];
	uint8_t src[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
	uint16_t ethertype = ZMESH_ETH_P_1905;
	int et_iv = 0;
	size_t rlen;
	zmesh_err_t rc;

	if (!json_get_str(req, "hex", st->rpc_hex_buf, sizeof(st->rpc_hex_buf))) {
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32602,\"message\":\"missing hex\"}}\n");
		return;
	}
	if (json_get_str(req, "src_mac", src_s, sizeof(src_s)))
		(void)zmesh_parse_mac(src_s, src);
	if (json_get_str(req, "ethertype", et_s, sizeof(et_s)) && et_s[0]) {
		unsigned long v = strtoul(et_s, NULL, 0);
		if (v > 0UL && v <= 65535UL)
			ethertype = (uint16_t)v;
	} else if (json_get_int(req, "ethertype", &et_iv) && et_iv > 0 && et_iv <= 65535) {
		ethertype = (uint16_t)et_iv;
	}
	rlen = decode_hex(st->rpc_hex_buf, st->rx_pkt_buf, 1536U);
	if (rlen < ZMESH_1905_HDR_LEN) {
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32602,\"message\":\"invalid frame hex\"}}\n");
		return;
	}
	memset(&st->rx_ev, 0, sizeof(st->rx_ev));
	rc = process_rx_cmdu(st, src, st->net.local_mac, ethertype,
			     st->rx_pkt_buf, rlen, NULL);
	zmesh_json_escape(esum, sizeof(esum), st->rx_ev.summary);
	(void)snprintf(resp, resp_sz,
		       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":%s,\"proto\":\"%s\",\"summary\":\"%s\"}}\n",
		       (rc == ZMESH_OK) ? "true" : "false", st->rx_ev.source_proto, esum);
}

/*
 * zmesh.mod.call: {"method":"zmesh.mod.call","module":"<id>","params":{..}}.
 * The module gets the whole request and answers the "result" value.
 */
ZMESH_NOINLINE
static void rpc_handle_mod_call(struct zmeshd_state *st, const char *req,
				char *resp, size_t resp_sz)
{
	struct zmesh_mod_host_api host;
	char mod[48];
	size_t bsz;
	char *body;
	int n;

	if (!json_get_str(req, "module", mod, sizeof(mod)) || !mod[0]) {
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32602,\"message\":\"missing module\"}}\n");
		return;
	}
	if (resp_sz < 128U)
		return;
	bsz = resp_sz - 64U;
	body = (char *)malloc(bsz);
	if (!body) {
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32000,\"message\":\"oom\"}}\n");
		return;
	}
	build_host_api(st, &host);
	n = zmeshd_ir_mod_call(&st->ir, &host, mod, req, strlen(req), body, bsz);
	if (n < 0 || !body[0]) {
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":%d,\"message\":\"%s\"}}\n",
			       n == ZMESH_ERR_NOENT ? -32601 : -32000,
			       n == ZMESH_ERR_NOENT ? "no such module" :
			       n == ZMESH_ERR_UNSUPPORTED ? "module has no RPC" : "module call failed");
	} else {
		(void)snprintf(resp, resp_sz, "{\"jsonrpc\":\"2.0\",\"result\":%s}\n", body);
	}
	free(body);
}

/* ======================================================================
 * v3.1 M5 Enterprise AC JSON-RPC 2.0 Handlers (zmesh_jbuf truncation-safe)
 * ====================================================================== */

static struct zmesh_jbuf     g_rpc_jb;
static struct zmesh_rrm_plan g_rpc_rrm_plan;

static void rpc_jbuf_finalize(struct zmesh_jbuf *jb, char *resp, size_t resp_sz)
{
	if (!resp || resp_sz == 0U)
		return;
	if (!zmesh_jbuf_finish(jb)) {
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32005,\"message\":\"serialization failed\"}}\n");
		return;
	}
	if (jb->len + 1U < resp_sz) {
		resp[jb->len++] = '\n';
		resp[jb->len] = '\0';
	}
}

static void rpc_emit_dom_array(struct zmesh_jbuf *jb,
			       const struct zmesh_dom_shadow doms[ZMESH_DOM_COUNT])
{
	unsigned int d;

	if (!zmesh_jbuf_key_arr_open(jb, "domains")) { zmesh_jbuf_arr_close(jb); return; }
	for (d = 0U; d < (unsigned int)ZMESH_DOM_COUNT; ++d) {
		const struct zmesh_dom_shadow *ds = &doms[d];
		if (!zmesh_jbuf_obj_open(jb)) { zmesh_jbuf_obj_close(jb); break; }
		zmesh_jbuf_kv_str(jb, "domain", zmesh_dom_name((zmesh_reconcile_dom_t)d));
		zmesh_jbuf_kv_str(jb, "state", zmesh_sync_state_name(ds->state));
		zmesh_jbuf_kv_u32(jb, "desired_hash", ds->desired_hash);
		zmesh_jbuf_kv_u32(jb, "pushed_hash", ds->pushed_hash);
		zmesh_jbuf_kv_u32(jb, "retry_count", ds->retry_count); zmesh_jbuf_kv_str(jb, "detail", ds->detail);
		zmesh_jbuf_obj_close(jb);
	}
	zmesh_jbuf_arr_close(jb);
}

static void rpc_emit_device_entry(struct zmesh_jbuf *jb,
				  const struct zmeshd_state *st,
				  const struct zmesh_ac_store *ac,
				  const uint8_t al_mac[6],
				  const struct zmesh_node_ir *nd,
				  const struct zmesh_node_desired *des)
{
	static const struct zmesh_dom_shadow k_zero_doms[ZMESH_DOM_COUNT];
	const struct zmesh_node_shadow *sh = NULL;
	const struct zmesh_ap_group *grp = NULL;
	char mac_s[18];
	size_t k;

	if (!zmesh_jbuf_obj_open(jb)) { zmesh_jbuf_obj_close(jb); return; }
	zmesh_format_mac(al_mac, mac_s);
	if (st->mgmt) {
		for (k = 0U; k < ZMESH_AC_MAX_NODES; ++k) {
			if (st->mgmt->shadows[k].used &&
			    memcmp(st->mgmt->shadows[k].al_mac, al_mac, 6U) == 0) {
				sh = &st->mgmt->shadows[k];
				break;
			}
		}
	}
	if (ac)
		grp = zmesh_mgmt_group_for_node(ac, al_mac);

	zmesh_jbuf_kv_str(jb, "al_mac", mac_s);
	zmesh_jbuf_kv_str(jb, "name",
			  (des && des->alias[0]) ? des->alias :
			  (nd && nd->name[0]) ? nd->name : "");
	zmesh_jbuf_kv_bool(jb, "online", nd ? nd->online : false);
	zmesh_jbuf_kv_bool(jb, "pre_provisioned", des != NULL);
	zmesh_jbuf_kv_str(jb, "proto_id", nd ? nd->proto_id : "pre_provisioned");
	zmesh_jbuf_kv_str(jb, "model", nd ? nd->model : "");
	zmesh_jbuf_kv_str(jb, "mgmt_ip", nd ? nd->mgmt_ip : "");
	zmesh_jbuf_kv_str(jb, "group_id",
			  (des && des->group_id[0]) ? des->group_id :
			  grp ? grp->id : (ac ? ac->default_group : "default"));
	zmesh_jbuf_kv_u32(jb, "backhaul", nd ? (uint32_t)nd->backhaul : 0U);
	zmesh_jbuf_kv_u32(jb, "caps_mask", nd ? (uint32_t)nd->caps_mask : 0U);
	zmesh_jbuf_kv_u32(jb, "up_limit_kbps", des ? des->up_limit_kbps : 0U);
	zmesh_jbuf_kv_u32(jb, "down_limit_kbps", des ? des->down_limit_kbps : 0U);
	zmesh_jbuf_kv_str(jb, "poe_pse_node", des ? des->poe_pse_target : "");
	zmesh_jbuf_kv_u32(jb, "poe_port", des ? (uint32_t)des->poe_port_idx : 0U);
	zmesh_jbuf_kv_bool(jb, "poe_watchdog", des ? des->poe_watchdog_en : false);
	zmesh_jbuf_kv_u32(jb, "poe_resets_24h", sh ? (uint32_t)sh->poe_resets_24h : 0U);

	if (zmesh_jbuf_key_arr_open(jb, "radios") && nd) {
		for (k = 0U; k < nd->radio_count && k < ZMESH_MAX_RADIOS; ++k) {
			const struct zmesh_radio_ir *r = &nd->radios[k];
			if (!zmesh_jbuf_obj_open(jb)) { zmesh_jbuf_obj_close(jb); break; }
			zmesh_jbuf_kv_u32(jb, "band", r->band); zmesh_jbuf_kv_u32(jb, "subband", r->subband);
			zmesh_jbuf_kv_u32(jb, "channel", r->channel); zmesh_jbuf_kv_u32(jb, "bw_mhz", r->bw_mhz);
			zmesh_jbuf_kv_i32(jb, "txpower", r->txpower); zmesh_jbuf_kv_u32(jb, "chan_util_pct", r->chan_util_pct);
			zmesh_jbuf_kv_u32(jb, "sta_count", r->sta_count); zmesh_jbuf_kv_bool(jb, "disabled", r->disabled);
			zmesh_jbuf_obj_close(jb);
		}
	}
	zmesh_jbuf_arr_close(jb);

	if (zmesh_jbuf_key_arr_open(jb, "ports") && nd) {
		for (k = 0U; k < nd->port_count && k < ZMESH_MAX_PORTS; ++k) {
			const struct zmesh_port_ir *p = &nd->ports[k];
			if (!zmesh_jbuf_obj_open(jb)) { zmesh_jbuf_obj_close(jb); break; }
			zmesh_jbuf_kv_u32(jb, "slot", p->slot); zmesh_jbuf_kv_str(jb, "ifname", p->ifname);
			zmesh_jbuf_kv_str(jb, "role", p->role); zmesh_jbuf_kv_bool(jb, "up", p->up);
			zmesh_jbuf_kv_bool(jb, "is_uplink", p->is_uplink); zmesh_jbuf_kv_u32(jb, "speed_mbps", p->speed_mbps);
			zmesh_jbuf_obj_close(jb);
		}
	}
	zmesh_jbuf_arr_close(jb);

	rpc_emit_dom_array(jb, sh ? sh->dom : k_zero_doms);
	zmesh_jbuf_obj_close(jb);
}

static void rpc_emit_wids_array(struct zmesh_jbuf *jb,
				const struct zmesh_mgmt_ctx *mgmt,
				const char *key)
{
	size_t i;

	if (!(key ? zmesh_jbuf_key_arr_open(jb, key) : zmesh_jbuf_arr_open(jb))) { zmesh_jbuf_arr_close(jb); return; }
	if (mgmt) {
		for (i = 0U; i < ZMESH_AC_MAX_WIDS_ALERTS; ++i) {
			const struct zmesh_wids_alert *a = &mgmt->wids_alerts[i];
			char rmac[18], dmac[18];
			if (a->consecutive_hits == 0U)
				continue;
			if (!zmesh_jbuf_obj_open(jb)) { zmesh_jbuf_obj_close(jb); break; }
			zmesh_format_mac(a->rogue_bssid, rmac);
			zmesh_format_mac(a->detector_al, dmac);
			zmesh_jbuf_kv_str(jb, "rogue_bssid", rmac); zmesh_jbuf_kv_str(jb, "detector_al", dmac);
			zmesh_jbuf_kv_str(jb, "spoofed_ssid", a->spoofed_ssid); zmesh_jbuf_kv_u32(jb, "channel", a->channel);
			zmesh_jbuf_kv_i32(jb, "rssi_dbm", a->rssi_dbm);
			zmesh_jbuf_kv_u32(jb, "consecutive_hits", a->consecutive_hits);
			zmesh_jbuf_kv_bool(jb, "active", a->active); zmesh_jbuf_kv_bool(jb, "acknowledged", a->acknowledged);
			zmesh_jbuf_kv_u64(jb, "last_seen_ms", a->last_seen_ms);
			zmesh_jbuf_obj_close(jb);
		}
	}
	zmesh_jbuf_arr_close(jb);
}

ZMESH_NOINLINE
static void rpc_handle_ac_overview(struct zmeshd_state *st, char *resp, size_t resp_sz)
{
	struct zmesh_jbuf *jb = &g_rpc_jb;
	const struct zmesh_ac_store *ac = (st->mgmt && st->mgmt->active) ? st->mgmt->active : NULL;
	static const struct zmesh_dom_shadow k_zero_doms[ZMESH_DOM_COUNT];
	uint32_t online_cnt = 0U, active_wids = 0U;
	char mdid_s[8];
	size_t i, j;

	for (i = 0U; i < st->node_count; ++i) {
		if (st->nodes[i].online)
			online_cnt++;
	}
	if (st->mgmt) {
		for (i = 0U; i < ZMESH_AC_MAX_WIDS_ALERTS; ++i) {
			if (st->mgmt->wids_alerts[i].active &&
			    !st->mgmt->wids_alerts[i].acknowledged)
				active_wids++;
		}
	}
	(void)snprintf(mdid_s, sizeof(mdid_s), "%04x",
		       (unsigned)(ac ? ac->base_mdid : st->intent.mdid));

	{
		size_t full_cap = resp_sz > 1U ? resp_sz - 1U : resp_sz;
		zmesh_jbuf_init(jb, resp, full_cap > 32U ? full_cap - 32U : full_cap);
	}
	zmesh_jbuf_obj_open(jb);
	zmesh_jbuf_kv_str(jb, "jsonrpc", "2.0");
	if (zmesh_jbuf_key_obj_open(jb, "result")) {
		zmesh_jbuf_kv_u32(jb, "generation", ac ? ac->generation : 0U);
		zmesh_jbuf_kv_str(jb, "bridge", ac ? ac->bridge : st->bridge);
		zmesh_jbuf_kv_u32(jb, "mgmt_vlan", ac ? ac->mgmt_vlan : 1U);
		zmesh_jbuf_kv_str(jb, "base_mdid", mdid_s);
		zmesh_jbuf_kv_str(jb, "default_group", ac ? ac->default_group : "default");
		zmesh_jbuf_kv_bool(jb, "wifi5_compat", ac ? ac->wifi5_compat : false);
		zmesh_jbuf_kv_bool(jb, "wids_passive_enable",
				   ac ? ac->guard.wids_passive_enable : true);
		zmesh_jbuf_kv_u32(jb, "acl_mode", ac ? ac->guard.acl_mode : 0U);
		zmesh_jbuf_kv_u32(jb, "acl_count", ac ? ac->guard.acl_count : 0U);
		zmesh_jbuf_kv_u32(jb, "online_nodes", online_cnt);
		zmesh_jbuf_kv_u32(jb, "pre_provisioned_nodes", ac ? ac->node_cfg_count : 0U);
		zmesh_jbuf_kv_u32(jb, "active_wids_alerts", active_wids);

		if (zmesh_jbuf_key_arr_open(jb, "profiles") && ac) {
			for (i = 0U; i < ac->profile_count; ++i) {
				const struct zmesh_wlan_profile *p = &ac->profiles[i];
				char pmd[8];
				if (!zmesh_jbuf_obj_open(jb)) { zmesh_jbuf_obj_close(jb); break; }
				(void)snprintf(pmd, sizeof(pmd), "%04x", (unsigned)p->derived_mdid);
				zmesh_jbuf_kv_str(jb, "id", p->id); zmesh_jbuf_kv_bool(jb, "enabled", p->enabled);
				zmesh_jbuf_kv_str(jb, "ssid", p->ssid); zmesh_jbuf_kv_u32(jb, "akm_mask", p->akm_mask);
				zmesh_jbuf_kv_u32(jb, "vlan_id", p->vlan_id); zmesh_jbuf_kv_u32(jb, "band_mask", p->band_mask);
				zmesh_jbuf_kv_bool(jb, "hidden", p->hidden); zmesh_jbuf_kv_bool(jb, "l2_isolate", p->l2_isolate);
				zmesh_jbuf_kv_bool(jb, "roam_11k", p->roam_11k); zmesh_jbuf_kv_bool(jb, "roam_11v", p->roam_11v);
				zmesh_jbuf_kv_u32(jb, "roam_11r_mode", p->roam_11r_mode); zmesh_jbuf_kv_str(jb, "derived_mdid", pmd);
				zmesh_jbuf_kv_u32(jb, "up_limit_kbps", p->up_limit_kbps); zmesh_jbuf_kv_u32(jb, "down_limit_kbps", p->down_limit_kbps);
				zmesh_jbuf_kv_bool(jb, "auto_subnet", p->auto_subnet); zmesh_jbuf_kv_str(jb, "subnet_cidr", p->subnet_cidr);
				zmesh_jbuf_obj_close(jb);
			}
		}
		zmesh_jbuf_arr_close(jb);

		if (zmesh_jbuf_key_arr_open(jb, "groups") && ac) {
			for (i = 0U; i < ac->group_count; ++i) {
				const struct zmesh_ap_group *g = &ac->groups[i];
				if (!zmesh_jbuf_obj_open(jb)) { zmesh_jbuf_obj_close(jb); break; }
				zmesh_jbuf_kv_str(jb, "id", g->id); zmesh_jbuf_kv_str(jb, "name", g->name);
				zmesh_jbuf_kv_u32(jb, "profile_count", g->profile_count);
				zmesh_jbuf_kv_bool(jb, "balance_enable", g->balance_enable);
				zmesh_jbuf_kv_u32(jb, "soft_max_sta", g->soft_max_sta);
				zmesh_jbuf_kv_u32(jb, "chan_util_limit", g->chan_util_limit);
				zmesh_jbuf_obj_close(jb);
			}
		}
		zmesh_jbuf_arr_close(jb);

		rpc_emit_dom_array(jb, st->mgmt ? st->mgmt->local_dom : k_zero_doms);

		if (zmesh_jbuf_key_arr_open(jb, "devices")) {
			for (i = 0U; i < st->node_count; ++i) {
				const struct zmesh_node_desired *des = ac ?
					zmesh_mgmt_find_desired(ac, st->nodes[i].al_mac) : NULL;
				rpc_emit_device_entry(jb, st, ac, st->nodes[i].al_mac, &st->nodes[i], des);
			}
			if (ac) {
				for (i = 0U; i < ac->node_cfg_count; ++i) {
					bool seen = false;
					if (!ac->node_cfgs[i].configured) continue;
					for (j = 0U; j < st->node_count; ++j) {
						if (memcmp(st->nodes[j].al_mac, ac->node_cfgs[i].al_mac, 6U) == 0) {
							seen = true; break;
						}
					}
					if (!seen)
						rpc_emit_device_entry(jb, st, ac, ac->node_cfgs[i].al_mac, NULL, &ac->node_cfgs[i]);
				}
			}
		}
		zmesh_jbuf_arr_close(jb);

		rpc_emit_wids_array(jb, st->mgmt, "wids_alerts");
		jb->cap = resp_sz > 1U ? resp_sz - 1U : resp_sz;
		zmesh_jbuf_kv_bool(jb, "truncated", jb->truncated);
	}
	zmesh_jbuf_obj_close(jb);
	zmesh_jbuf_obj_close(jb);
	rpc_jbuf_finalize(jb, resp, resp_sz);
}

ZMESH_NOINLINE
static void rpc_handle_ac_reconcile(struct zmeshd_state *st, const char *req,
				    char *resp, size_t resp_sz)
{
	bool reload = false, force = false;
	char mac_s[24] = "";
	uint8_t filter_mac[6];
	bool has_filter = false;
	size_t i, d;

	(void)json_get_bool(req, "reload", &reload);
	(void)json_get_bool(req, "force", &force);
	if (json_get_str(req, "al_mac", mac_s, sizeof(mac_s)) && mac_s[0])
		has_filter = zmesh_parse_mac(mac_s, filter_mac);

	if (reload && st->mgmt) {
		const char *p = st->mgmt->ac_json_path[0] ?
				st->mgmt->ac_json_path : st->conf_path;
		if (p[0])
			(void)zmesh_mgmt_reload_file(st->mgmt, p);
	}
	if (force && st->mgmt) {
		if (!has_filter) {
			for (d = 0U; d < (size_t)ZMESH_DOM_COUNT; ++d) {
				st->mgmt->local_dom[d].pushed_hash = 0U;
				st->mgmt->local_dom[d].retry_count = 0U;
				st->mgmt->local_dom[d].next_retry_ms = 0ULL;
				if (st->mgmt->local_dom[d].state == ZMESH_SYNC_REJECTED)
					st->mgmt->local_dom[d].state = ZMESH_SYNC_PENDING;
			}
		}
		for (i = 0U; i < ZMESH_AC_MAX_NODES; ++i) {
			struct zmesh_node_shadow *sh = &st->mgmt->shadows[i];
			if (!sh->used)
				continue;
			if (has_filter && memcmp(sh->al_mac, filter_mac, 6U) != 0)
				continue;
			for (d = 0U; d < (size_t)ZMESH_DOM_COUNT; ++d) {
				sh->dom[d].pushed_hash = 0U;
				sh->dom[d].retry_count = 0U;
				sh->dom[d].next_retry_ms = 0ULL;
				if (sh->dom[d].state == ZMESH_SYNC_REJECTED)
					sh->dom[d].state = ZMESH_SYNC_PENDING;
			}
		}
	}
	zmesh_reconcile_tick(st, zmesh_mono_ms());
	(void)snprintf(resp, resp_sz,
		       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":true,\"generation\":%u}}\n",
		       (unsigned)((st->mgmt && st->mgmt->active) ?
				  st->mgmt->active->generation : 0U));
}

ZMESH_NOINLINE
static void rpc_handle_ac_rrm_plan(struct zmeshd_state *st, const char *req,
				   char *resp, size_t resp_sz)
{
	struct zmesh_jbuf *jb = &g_rpc_jb;
	struct zmesh_rrm_plan *pl = &g_rpc_rrm_plan;
	bool allow_dfs = false, apply = false;
	size_t applied = 0U, i;

	(void)json_get_bool(req, "allow_dfs", &allow_dfs);
	(void)json_get_bool(req, "apply", &apply);

	if (zmesh_rrm_compute_plan(st, allow_dfs, pl) != ZMESH_OK) {
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32000,\"message\":\"rrm compute failed\"}}\n");
		return;
	}
	if (apply) {
		applied = zmesh_rrm_apply_plan(st, pl);
		if (applied > 0U)
			zmesh_reconcile_tick(st, zmesh_mono_ms());
	}

	zmesh_jbuf_init(jb, resp, resp_sz > 1U ? resp_sz - 1U : resp_sz);
	zmesh_jbuf_obj_open(jb);
	zmesh_jbuf_kv_str(jb, "jsonrpc", "2.0");
	if (zmesh_jbuf_key_obj_open(jb, "result")) {
		zmesh_jbuf_kv_bool(jb, "ok", true); zmesh_jbuf_kv_bool(jb, "allow_dfs", allow_dfs);
		zmesh_jbuf_kv_bool(jb, "applied", apply); zmesh_jbuf_kv_u32(jb, "changed_count", pl->changed_count);
		zmesh_jbuf_kv_u32(jb, "applied_count", (uint32_t)applied);
		if (zmesh_jbuf_key_arr_open(jb, "items")) {
			for (i = 0U; i < pl->count; ++i) {
				const struct zmesh_rrm_plan_item *it = &pl->items[i];
				char mstr[18];
				if (!zmesh_jbuf_obj_open(jb)) { zmesh_jbuf_obj_close(jb); break; }
				zmesh_format_mac(it->al_mac, mstr);
				zmesh_jbuf_kv_u32(jb, "slot", it->slot); zmesh_jbuf_kv_str(jb, "al_mac", mstr);
				zmesh_jbuf_kv_u32(jb, "band", it->band); zmesh_jbuf_kv_u32(jb, "subband", it->subband);
				zmesh_jbuf_kv_u32(jb, "old_chan", it->old_chan); zmesh_jbuf_kv_u32(jb, "new_chan", it->new_chan);
				zmesh_jbuf_kv_bool(jb, "locked_backhaul", it->locked_backhaul);
				zmesh_jbuf_kv_str(jb, "reason", it->reason);
				zmesh_jbuf_obj_close(jb);
			}
		}
		zmesh_jbuf_arr_close(jb);
	}
	zmesh_jbuf_obj_close(jb);
	zmesh_jbuf_obj_close(jb);
	rpc_jbuf_finalize(jb, resp, resp_sz);
}

ZMESH_NOINLINE
static void rpc_handle_ac_poe_action(struct zmeshd_state *st, const char *req,
				     char *resp, size_t resp_sz)
{
	char act[24] = "cycle", target[48] = "", err[96] = "", eerr[128], etgt[64];
	int port_iv = 0;
	uint8_t ap_mac[6];
	zmesh_err_t rc;

	(void)json_get_str(req, "action", act, sizeof(act));
	if (!json_get_str(req, "pse_target", target, sizeof(target)) || !target[0]) {
		if (!json_get_str(req, "target", target, sizeof(target)) || !target[0])
			(void)json_get_str(req, "al_mac", target, sizeof(target));
	}
	(void)json_get_int(req, "port", &port_iv);

	/* If port==0 and target is a bound AP MAC, auto-resolve its PSE target & port */
	if (port_iv <= 0 && zmesh_parse_mac(target, ap_mac) &&
	    st->mgmt && st->mgmt->active) {
		const struct zmesh_node_desired *des =
			zmesh_mgmt_find_desired(st->mgmt->active, ap_mac);
		if (des && des->poe_pse_target[0] && des->poe_port_idx > 0U) {
			(void)snprintf(target, sizeof(target), "%s", des->poe_pse_target);
			port_iv = (int)des->poe_port_idx;
		}
	}

	rc = zmesh_poe_exec_port_action(st, target,
					(port_iv > 0 && port_iv <= 48) ? (uint8_t)port_iv : 0U,
					act, err, sizeof(err));
	if (rc != ZMESH_OK) {
		zmesh_json_escape(eerr, sizeof(eerr), err[0] ? err : "poe action failed");
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":%d,\"message\":\"%s\"}}\n",
			       (rc == ZMESH_ERR_INVAL) ? -32602 : -32003, eerr);
		return;
	}
	zmesh_json_escape(etgt, sizeof(etgt), target);
	(void)snprintf(resp, resp_sz,
		       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":true,\"action\":\"%s\","
		       "\"pse_target\":\"%s\",\"port\":%d}}\n",
		       act, etgt, port_iv);
}

ZMESH_NOINLINE
static void rpc_handle_ac_wids_list(struct zmeshd_state *st, const char *req,
				    char *resp, size_t resp_sz)
{
	struct zmesh_jbuf *jb = &g_rpc_jb;
	(void)req;

	zmesh_wids_sweep(st, zmesh_mono_ms());
	zmesh_jbuf_init(jb, resp, resp_sz > 1U ? resp_sz - 1U : resp_sz);
	zmesh_jbuf_obj_open(jb);
	zmesh_jbuf_kv_str(jb, "jsonrpc", "2.0");
	if (zmesh_jbuf_key_obj_open(jb, "result")) {
		zmesh_jbuf_kv_bool(jb, "ok", true);
		rpc_emit_wids_array(jb, st->mgmt, "alerts");
	}
	zmesh_jbuf_obj_close(jb);
	zmesh_jbuf_obj_close(jb);
	rpc_jbuf_finalize(jb, resp, resp_sz);
}

ZMESH_NOINLINE
static void rpc_handle_ac_wids_ack(struct zmeshd_state *st, const char *req,
				   char *resp, size_t resp_sz)
{
	char bssid_s[24] = "";
	bool ack_all = false;
	uint8_t mac[6];
	uint32_t acked = 0U;
	size_t i;

	(void)json_get_bool(req, "all", &ack_all);
	if (!json_get_str(req, "bssid", bssid_s, sizeof(bssid_s)) || !bssid_s[0])
		(void)json_get_str(req, "rogue_bssid", bssid_s, sizeof(bssid_s));

	if (ack_all && st->mgmt) {
		for (i = 0U; i < ZMESH_AC_MAX_WIDS_ALERTS; ++i) {
			if (st->mgmt->wids_alerts[i].consecutive_hits > 0U &&
			    !st->mgmt->wids_alerts[i].acknowledged) {
				st->mgmt->wids_alerts[i].acknowledged = true;
				acked++;
			}
		}
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":true,\"acknowledged\":%u}}\n",
			       (unsigned)acked);
		return;
	}
	if (!zmesh_parse_mac(bssid_s, mac)) {
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32602,\"message\":\"invalid bssid\"}}\n");
		return;
	}
	if (zmesh_wids_ack(st, mac))
		acked = 1U;
	(void)snprintf(resp, resp_sz,
		       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":%s,\"acknowledged\":%u}}\n",
		       acked > 0U ? "true" : "false", (unsigned)acked);
}

ZMESH_NOINLINE
static void rpc_handle_node_unbind(struct zmeshd_state *st, const char *req,
				   char *resp, size_t resp_sz)
{
	char mac_s[24] = "", emac[48];
	uint8_t mac[6];
	bool found;

	if (!json_get_str(req, "al_mac", mac_s, sizeof(mac_s)) ||
	    !zmesh_parse_mac(mac_s, mac) || zmesh_mac_is_zero(mac)) {
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32602,\"message\":\"invalid al_mac\"}}\n");
		return;
	}
	found = unbind_node_by_mac(st, mac);
	zmesh_json_escape(emac, sizeof(emac), mac_s);
	(void)snprintf(resp, resp_sz,
		       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":%s,\"unbound\":true,\"al_mac\":\"%s\"}}\n",
		       found ? "true" : "false", emac);
}

ZMESH_NOINLINE
ZMESHD_FUNC void handle_rpc(struct zmeshd_state *st, const char *req, char *resp, size_t resp_sz)
{
	char method[64] = "";

	st->rpc_count++;
	if (!json_get_str(req, "method", method, sizeof(method))) {
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32600,\"message\":\"missing method\"}}\n");
		return;
	}

	/*
	 * Management-only (Mesh off): the daemon serves its modules only. Mesh
	 * calls get -32002, so callers (LuCI, the WPS button) see Mesh as not
	 * running rather than an empty controller.
	 */
	if (st->mgmt_only && strcmp(method, "zmesh.mod.call") != 0 &&
	    strcmp(method, "zmesh.modules.list") != 0) {
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32002,"
			       "\"message\":\"management-only mode (Mesh off)\"}}\n");
		return;
	}

	if (strcmp(method, "zmesh.status") == 0 || strcmp(method, "zmesh.dashboard") == 0) {
		rpc_handle_status(st, resp, resp_sz);
		return;
	}
	if (strcmp(method, "zmesh.reload") == 0) {
		rpc_handle_reload(st, resp, resp_sz);
		return;
	}
	if (strcmp(method, "zmesh.modules.list") == 0) {
		size_t bsz = ZMESH_IPC_MAX_RESP - 64U;
		char *body = (char *)malloc(bsz);
		if (!body) {
			(void)snprintf(resp, resp_sz,
				       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32000,\"message\":\"oom\"}}\n");
			return;
		}
		(void)zmeshd_ir_dump_json(&st->ir, body, bsz);
		(void)snprintf(resp, resp_sz, "{\"jsonrpc\":\"2.0\",\"result\":%s}\n", body);
		free(body);
		return;
	}
	if (strcmp(method, "zmesh.modules.reload") == 0) {
		int loaded_mods = zmeshd_ir_scan_module_dir(&st->ir, st->mod_dir);
		int loaded_profs = zmeshd_ir_scan_profile_dir(&st->ir, st->profile_dir);
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"result\":{\"new_modules\":%d,\"new_profiles\":%d,"
			       "\"modules_total\":%zu,\"profiles_total\":%zu}}\n",
			       loaded_mods, loaded_profs, st->ir.module_count, st->ir.profile_count);
		return;
	}
	if (strcmp(method, "zmesh.nodes.list") == 0) {
		size_t bsz = ZMESH_IPC_MAX_RESP - 64U;
		char *body = (char *)malloc(bsz);
		if (!body) {
			(void)snprintf(resp, resp_sz,
				       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32000,\"message\":\"oom\"}}\n");
			return;
		}
		(void)format_nodes_json(st, body, bsz);
		(void)snprintf(resp, resp_sz, "{\"jsonrpc\":\"2.0\",\"result\":%s}\n", body);
		free(body);
		return;
	}
	if (strcmp(method, "zmesh.sync") == 0) {
		rpc_handle_sync(st, req, resp, resp_sz);
		return;
	}
	if (strcmp(method, "zmesh.nodes.adopt") == 0) {
		rpc_handle_nodes_adopt(st, req, resp, resp_sz);
		return;
	}
	if (strcmp(method, "zmesh.roam.trigger") == 0) {
		rpc_handle_roam_trigger(st, req, resp, resp_sz);
		return;
	}
	if (strcmp(method, "zmesh.roam.status") == 0) {
		size_t bsz = ZMESH_IPC_MAX_RESP - 64U;
		char *body = (char *)malloc(bsz);
		if (!body) {
			(void)snprintf(resp, resp_sz,
				       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32000,\"message\":\"oom\"}}\n");
			return;
		}
		format_roam_status_json(st, body, bsz);
		(void)snprintf(resp, resp_sz, "{\"jsonrpc\":\"2.0\",\"result\":%s}\n", body);
		free(body);
		return;
	}
	if (strcmp(method, "zmesh.pair") == 0) {
		rpc_handle_pair(st, req, resp, resp_sz);
		return;
	}
	if (strcmp(method, "zmesh.node.action") == 0) {
		rpc_handle_node_action(st, req, resp, resp_sz);
		return;
	}
	if (strcmp(method, "zmesh.debug.inject_frame") == 0) {
		rpc_handle_inject_frame(st, req, resp, resp_sz);
		return;
	}
	if (strcmp(method, "zmesh.mod.call") == 0) {
		rpc_handle_mod_call(st, req, resp, resp_sz);
		return;
	}
	if (strcmp(method, "zmesh.node.unbind") == 0) { rpc_handle_node_unbind(st, req, resp, resp_sz); return; }
	if (strcmp(method, "zmesh.ac.overview") == 0) { rpc_handle_ac_overview(st, resp, resp_sz); return; }
	if (strcmp(method, "zmesh.ac.reconcile") == 0) { rpc_handle_ac_reconcile(st, req, resp, resp_sz); return; }
	if (strcmp(method, "zmesh.ac.rrm_plan") == 0) { rpc_handle_ac_rrm_plan(st, req, resp, resp_sz); return; }
	if (strcmp(method, "zmesh.ac.poe_action") == 0) { rpc_handle_ac_poe_action(st, req, resp, resp_sz); return; }
	if (strcmp(method, "zmesh.ac.wids_list") == 0) { rpc_handle_ac_wids_list(st, req, resp, resp_sz); return; }
	if (strcmp(method, "zmesh.ac.wids_ack") == 0) { rpc_handle_ac_wids_ack(st, req, resp, resp_sz); return; }

	(void)snprintf(resp, resp_sz,
		       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32601,\"message\":\"unknown method\"}}\n");
}
