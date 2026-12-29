/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * ZWRT Unified NNP NPU Control Plane UAPI (`/dev/nnp`)
 *
 * Dual kernel/userspace header providing the 15 NNP control IOCTLs
 * (`NNP_IOC_*`, magic `'V'`, 0x01..0x0f).
 */
#ifndef _NNP_UAPI_H
#define _NNP_UAPI_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/ioctl.h>
#else
#include <linux/types.h>
#include <sys/ioctl.h>
#endif

#include <linux/zte_flow_audit.h>

#define NNP_DEV_PATH		"/dev/nnp"
#define NNP_UAPI_VERSION		2U
#define NNP_IOC_MAGIC		'V'

#define NNP_MAX_CLIENTS		32U
#define NNP_MAX_FLOWS_BATCH	4096U
#define ZTE_NPU_QOS_MAX_SHAPERS		64U
#define ZTE_NPU_QOS_MAX_SCHEDS		8U
#define ZTE_NPU_WAN_MAX_PORTS		8U

#define ZTE_NPU_SQM_MAX_WL_BATCH	512U
#define ZTE_NPU_SQM_MAX_APPHIT_BATCH	64U
#define ZTE_NPU_SQM_MAX_FCAP_BATCH	1024U
#define ZTE_NPU_SQM_MAX_CLIENT_BATCH	256U
#define ZTE_NPU_SQM_MAX_PORT_BATCH	512U
#define ZTE_NPU_SQM_MAX_MAC_BATCH	256U
#define ZTE_NPU_SQM_MAC_TOP_APPS	24U
#define ZTE_NPU_SQM_MAC_SLOTS_48	48U
#define ZTE_NPU_SQM_MAX_MPOL_BATCH	64U
#define ZTE_NPU_SQM_RULE_APPS_MAX	8U
#define ZTE_NPU_SQM_MAX_AUDIT_BATCH	64U
#define ZTE_NPU_SQM_MAX_CMD_BYTES	65536U

/* =========================================================================
 * 0x01 / 0x02: Per-Client Hardware Policer (`SDT 26` PLCR)
 * ========================================================================= */
struct zte_npu_client_entry {
	__u8  mac[6];
	__u8  slot;
	__u8  programmed;
	__s32 error;
	__u32 burst_bytes;
	__u64 upload_bps;
	__u64 download_bps;
};

struct zte_npu_clients_resp {
	__u32 version;
	__u32 count;
	__u32 capacity;
	__u32 experimental_enabled;
	struct zte_npu_client_entry entries[NNP_MAX_CLIENTS];
};

struct zte_npu_client_req {
	__u8  mac[6];
	__u16 reserved;
	__u32 burst_bytes;
	__u32 reserved2;
	__u64 upload_bps;
	__u64 download_bps;
};

/* =========================================================================
 * 0x03: Active Hardware Flow Table Dump (ZCAM5120)
 * ========================================================================= */
#define ZTE_NPU_FLOW_F_UPSTREAM		(1U << 0)
#define ZTE_NPU_FLOW_F_LAN_ROUTED	(1U << 1)
#define ZTE_NPU_FLOW_F_IN_DDR		(1U << 2)
#define ZTE_NPU_FLOW_F_HAS_STAT		(1U << 3)
#define ZTE_NPU_FLOW_F_POLICE_SET	(1U << 4)
#define ZTE_NPU_FLOW_F_STAT_SHARED	(1U << 5)

struct zte_npu_flow_record {
	__u8  key[16];
	__u32 flags;
	__u16 queue;
	__u16 meter_bucket;
	__u64 packets;
	__u64 bytes;
};

struct zte_npu_flows_req {
	__u32 version;
	__u32 max_records;
	__u32 count;
	__u32 total_zcam;
	__u32 total_ddr;
	__u32 reserved;
	__u64 records_ptr;
};

/* =========================================================================
 * 0x04 / 0x05 / 0x0d: QoS Shapers, Schedulers, Flags & Telemetry
 * ========================================================================= */
#define ZTE_NPU_QOS_F_SQM_ENABLED		(1U << 0)
#define ZTE_NPU_QOS_F_POLICE_ENABLED		(1U << 1)
#define ZTE_NPU_QOS_F_MAC_LIMIT_ENABLED		(1U << 2)
#define ZTE_NPU_QOS_F_NAT66_ENABLED		(1U << 3)
#define ZTE_NPU_QOS_F_4IN6_PPPOE_ENABLED	(1U << 4)
#define ZTE_NPU_QOS_F_QUEUE_SPLIT		(1U << 5)
#define ZTE_NPU_QOS_F_ALL_MASK			(ZTE_NPU_QOS_F_SQM_ENABLED | \
						 ZTE_NPU_QOS_F_POLICE_ENABLED | \
						 ZTE_NPU_QOS_F_MAC_LIMIT_ENABLED | \
						 ZTE_NPU_QOS_F_NAT66_ENABLED | \
						 ZTE_NPU_QOS_F_4IN6_PPPOE_ENABLED | \
						 ZTE_NPU_QOS_F_QUEUE_SPLIT)

struct zte_npu_qos_shaper_entry {
	char  ifname[16];
	__u8  port;
	__u8  queue;
	__u8  applied;
	__u8  uncertain;
	__u8  bdp_red;
	__u8  reserved[3];
	__u32 rate_kbps;
	__u32 nominal_kbps;
	__u32 fill_time;
	__u32 fill;
	__u32 cap_raw;
	__u64 owner;
	__u64 clock_hz;
};

struct zte_npu_qos_sched_entry {
	char  ifname[16];
	__u8  port;
	__u8  strict_queue;
	__u8  applied;
	__u8  uncertain;
	__u32 reserved;
	__u64 owner;
	__u32 weights[8];
};

struct zte_npu_qos_status {
	__u32 version;
	__u32 flags;
	__u32 seddr_mb;
	__u32 plcr_buckets;
	__u32 shaper_count;
	__u32 sched_count;
	struct zte_npu_qos_shaper_entry shapers[ZTE_NPU_QOS_MAX_SHAPERS];
	struct zte_npu_qos_sched_entry  scheds[ZTE_NPU_QOS_MAX_SCHEDS];
};

#define ZTE_NPU_QOS_OP_SET_SHAPER	1U
#define ZTE_NPU_QOS_OP_CLEAR_SHAPER	2U
#define ZTE_NPU_QOS_OP_SET_SCHED	3U
#define ZTE_NPU_QOS_OP_CLEAR_SCHED	4U
#define ZTE_NPU_QOS_OP_SET_FLAGS	5U
#define ZTE_NPU_QOS_OP_WAN_DL_PIPE_SET	6U
#define ZTE_NPU_QOS_OP_SECSCH_SET	7U

#define ZTE_NPU_QOS_PIPE_F_ENABLE	(1U << 0)
#define ZTE_NPU_QOS_PIPE_F_ECN		(1U << 1)

struct zte_npu_qos_op_req {
	__u32 version;
	__u32 op;
	char  ifname[16];
	__u8  queue;
	__u8  strict_queue;
	__u8  strict_mask;
	__u8  pipe_flags;
	__u32 rate_kbps;
	__u32 cap_raw;
	__u32 flags_mask;
	__u32 flags_val;
	__u32 cir_kbps;
	__u32 weights[8];
};

#define ZTE_NPU_QOS_TELEM_F_HW_READY	(1U << 0)
#define ZTE_NPU_QOS_TELEM_F_RED_VALID	(1U << 1)

struct zte_npu_qos_telemetry {
	__u32 version;
	__u32 flags;
	__u64 mono_ns;
	__u64 ul_tx_bytes;
	__u64 dl_tx_bytes;
	__u32 usch_red_qlen_max;
	__u32 ssch_red_qlen_max;
	__u32 usch_red_qlen_sum;
	__u32 ssch_red_qlen_sum;
	__u32 plcr_active_buckets;
	__u32 plcr_max_buckets;
	__u64 rx_sqm_port_hints;
	__u16 usch_q_blocks[8];
	__u16 ssch_q_blocks[8];
};

/* =========================================================================
 * 0x06: WAN Port Synchronization
 * ========================================================================= */
#define ZTE_NPU_WAN_OP_GET		0U
#define ZTE_NPU_WAN_OP_SYNC		1U
#define ZTE_NPU_WAN_OP_SET_ONE		2U

struct zte_npu_wan_ports_req {
	__u32 version;
	__u32 op;
	__u32 count;
	__u32 active_count;
	__u32 wan_enable;
	__u32 has_pon_port;
	char  ifnames[ZTE_NPU_WAN_MAX_PORTS][16];
	char  active_ifnames[ZTE_NPU_WAN_MAX_PORTS][16];
};

/* =========================================================================
 * 0x07 / 0x08 / 0x09: Netfilter L7 SQM Snapshot & Control Bridge
 * ========================================================================= */
struct zte_npu_sqm_wl_entry {
	__u8  family;
	__u8  prefixlen;
	__u16 pad;
	__u8  addr[16];
};

struct zte_npu_sqm_app_hit {
	__u8  kind;
	__u8  queue;
	__u16 app_id;
	__u32 hits;
	char  name[64];
};

struct zte_npu_sqm_flow_cap_entry {
	__u32 id;
	__u32 flows;
	__u32 ttl_s;
	__u8  scope;
	__u8  family;
	__u8  proto;
	__u8  has_peer;
	__u16 lport;
	__u16 pport;
	__u8  cat_id;
	__u8  pad0;
	__u16 app_id;
	__u8  mac[6];
	__u16 pad1;
	__u8  lan_addr[16];
	__u8  peer_addr[16];
	__u64 up_kbps;
	__u64 down_kbps;
};

struct zte_npu_sqm_client_entry {
	__u8  family;
	__u8  active;
	__u8  reason;
	__u8  pad;
	__u16 fanout;
	__u16 pad2;
	__u32 bt_hits;
	__u32 ttl_s;
	__u8  addr[16];
};

struct zte_npu_sqm_port_entry {
	__u8  family;
	__u8  source;
	__u16 port;
	__u32 hits;
	__u32 ttl_s;
	__u32 pad;
	__u8  addr[16];
};

struct zte_npu_sqm_qstat {
	__s32 flows;
	__u32 pad;
	__u64 pkts;
	__u64 bytes;
};

struct zte_npu_sqm_snap_req {
	__u32 version;
	__u8  enabled;
	__u8  sensitivity;
	__u8  ds_bt_mode;
	__u8  ds_bt_active;
	__u8  trust_dscp;
	__u8  wash_dscp_up;
	__u8  wash_dscp_down;
	__u8  hi_prio_level;
	__u32 obs_pkts;
	__u32 fanout_thresh;
	__u32 port_ttl;
	__u32 p2p_ttl;
	__u32 udp_game_max_pps;
	__u32 ack_demote_ratio;
	__u32 domain_rules;
	__u32 sig_rules;
	__s32 active_probes;
	__u32 whitelist_count;
	__u32 learned_ports;
	__u32 active_p2p_clients;
	__u32 policy_gen;
	__u32 flow_caps;
	__u32 cap_buckets;
	__u32 cap_buckets_max;
	__u32 seddr_mb;
	__u32 probes_max;
	__u32 custom_rules;
	__u64 ds_bt_rate_kbps;
	__u64 ds_bulk_rate_kbps;
	__u64 elephant_mb;
	__u64 port_hw_hits;
	char  wan_dev[16];
	__u64 counters[16];
	struct zte_npu_sqm_qstat queues[8];

	__u32 max_whitelist;
	__u32 out_whitelist;
	__u64 whitelist_ptr;

	__u32 max_app_hits;
	__u32 out_app_hits;
	__u64 app_hits_ptr;

	__u32 max_flow_caps;
	__u32 out_flow_caps;
	__u64 flow_caps_ptr;

	__u32 max_clients;
	__u32 out_clients;
	__u64 clients_ptr;

	__u32 max_ports;
	__u32 out_ports;
	__u64 ports_ptr;
};

struct zte_npu_sqm_cmd_req {
	__u32 version;
	__u32 flags;
	__u32 len;
	__u32 reserved;
	__u64 buf_ptr;
};

struct zte_npu_sqm_mac_app {
	__u8  cat_id;
	__u8  queue;
	__u16 app_id;
	__u32 hits;
	__u32 active_sec;
	__u32 pad;
	__u64 bytes;
};

struct zte_npu_sqm_mac_rec {
	__u8  mac[6];
	__u8  policy_state;
	__u8  is_p2p;
	__u32 ipv4_be;
	__u32 idle_sec;
	__u64 rx_bytes;
	__u64 tx_bytes;
	__u64 rx_pkts;
	__u64 tx_pkts;
	__u64 slot_bytes[ZTE_NPU_SQM_MAC_SLOTS_48];
	struct zte_npu_sqm_mac_app apps[ZTE_NPU_SQM_MAC_TOP_APPS];
};

struct zte_npu_sqm_mac_rule_rec {
	__u8  mac[6];
	__u8  action;
	__u8  days_mask;
	__u16 start_min;
	__u16 end_min;
	__u8  active_now;
	__u8  flags;
	__u16 cat_mask;
	__u16 app_ids[ZTE_NPU_SQM_RULE_APPS_MAX];
	__u32 quota_min;
	__u32 quota_mb;
	__u32 used_sec;
	__u32 used_mb;
	__u64 up_kbps;
	__u64 down_kbps;
};

struct zte_npu_sqm_audit_rec {
	__u32 age_sec;
	__u8  mac[6];
	__u8  event;
	__u8  cat_id;
	__u16 app_id;
	__u16 action_val;
	__u64 bytes_or_lim;
};

struct zte_npu_sqm_mac_snap_req {
	__u32 version;
	__s32 tz_offset_min;
	__u16 cur_slot;
	__u16 cur_wday;
	__u32 cur_min_of_day;
	__u32 max_macs;
	__u32 out_macs;
	__u64 macs_ptr;
	__u32 max_rules;
	__u32 out_rules;
	__u64 rules_ptr;
	__u32 max_audits;
	__u32 out_audits;
	__u64 audits_ptr;
};

/* =========================================================================
 * 0x0a: Tunnel / `SDT 16` `tun_dport` Control (608 B ABI-aligned)
 * ========================================================================= */
#define ZTE_NPU_TUN_OP_GET		0U
#define ZTE_NPU_TUN_OP_SET_CMD		1U
#define ZTE_NPU_TUN_CMD_MAX		512U

struct zte_npu_tun_op_req {
	__u32 version;
	__u32 op;
	__u32 flags;
	__u32 reserved0;
	__u8  enabled;
	__u8  active;
	__u8  auto_discover;
	__u8  route_fib;
	__u8  ppu_armed;
	__u8  rss_isolated;
	__u8  esp_rss_active;
	__u8  dev_count;
	__u64 rx_xmit_packets;
	__u64 rx_xmit_bytes;
	__u64 rx_csum_valid;
	__u64 rx_route_hits;
	__u64 rx_bypass_hits;
	__u64 rx_ring_drops;
	__u64 rx_fallbacks;
	__u64 rx_esp_hash_packets;
	__u32 cmd_len;
	__u32 reserved;
	char  cmd[ZTE_NPU_TUN_CMD_MAX];
};

/* =========================================================================
 * 0x0b: Mesh / FTTR Roam Fast Flush
 * ========================================================================= */
#define ZTE_NPU_MESH_ROAM_F_ALL_BACKHAUL	(1U << 0)

struct zte_npu_mesh_roam_req {
	__u8  sta_mac[6];
	__u16 vid;
	__u32 new_ifindex;
	__u32 flags;
	__u32 flushed_fdb;
	__u32 flushed_flows;
};

/* =========================================================================
 * 0x0e: NNP Native Hardware & Firmware Information
 * ========================================================================= */
#define NNP_HOOK_COUNT		3U

/* `nnp_info.reserved` binary-compatible 16-bit DDR tier/paging telemetry */
#define NNP_INFO_RSVD_DDR_TIER_MASK	0x0003U
#define NNP_INFO_RSVD_DDR_CHUNKS_SHIFT	2U
#define NNP_INFO_RSVD_DDR_CHUNKS_MASK	0x007fU
#define NNP_INFO_RSVD_DDR_EN		(1U << 15)

struct nnp_info {
	__u32 version;
	__u16 abi_major;
	__u16 abi_minor;
	__u16 chip_id;
	__u8  has_pon;
	__u8  fw_loaded;
	__u32 bmu_free;
	__u32 supported_feature_mask;
	__u32 active_flows;
	__u16 hook_pc[NNP_HOOK_COUNT];
	__u16 hook_ret_pc[NNP_HOOK_COUNT];
	__u16 ext_pool_start_pc;
	__u16 ext_pool_end_pc;
	__u16 ext_pool_free_slots;
	__u16 reserved;
};

/* =========================================================================
 * 0x0f: Controlled PPU Dynamic Extension Hook Management
 * ========================================================================= */
#define NNP_EXT_HOOK_OP_REGISTER		1U
#define NNP_EXT_HOOK_OP_UNREGISTER	2U
#define NNP_EXT_HOOK_OP_STATUS		3U
#define NNP_EXT_HOOK_OP_SELFTEST		4U

#define NNP_EXT_HOOK_NAME_LEN		32U
#define NNP_EXT_HOOK_MAX_WORDS		50U

struct nnp_ext_hook_req {
	__u32 version;
	__u32 op;
	__u32 hook_id;
	__u32 handle;
	__u16 slot_count;
	__u16 alloc_pc;
	__u16 alloc_slots;
	__u16 active_count;
	__u16 free_slots;
	__u16 reserved[3];
	char  name[NNP_EXT_HOOK_NAME_LEN];
	__u64 words[NNP_EXT_HOOK_MAX_WORDS];
};

/* =========================================================================
 * 15 Unified NNP Control IOCTLs (Magic 'V', 0x01..0x0f)
 * ========================================================================= */
#define NNP_IOC_GET_CLIENTS \
	_IOR(NNP_IOC_MAGIC, 0x01, struct zte_npu_clients_resp)
#define NNP_IOC_SET_CLIENT \
	_IOW(NNP_IOC_MAGIC, 0x02, struct zte_npu_client_req)
#define NNP_IOC_DUMP_FLOWS \
	_IOWR(NNP_IOC_MAGIC, 0x03, struct zte_npu_flows_req)
#define NNP_IOC_GET_QOS_STATUS \
	_IOR(NNP_IOC_MAGIC, 0x04, struct zte_npu_qos_status)
#define NNP_IOC_QOS_OP \
	_IOW(NNP_IOC_MAGIC, 0x05, struct zte_npu_qos_op_req)
#define NNP_IOC_SYNC_WAN_PORTS \
	_IOWR(NNP_IOC_MAGIC, 0x06, struct zte_npu_wan_ports_req)
#define NNP_IOC_SQM_SNAP \
	_IOWR(NNP_IOC_MAGIC, 0x07, struct zte_npu_sqm_snap_req)
#define NNP_IOC_SQM_CMD \
	_IOW(NNP_IOC_MAGIC, 0x08, struct zte_npu_sqm_cmd_req)
#define NNP_IOC_SQM_MAC_SNAP \
	_IOWR(NNP_IOC_MAGIC, 0x09, struct zte_npu_sqm_mac_snap_req)
#define NNP_IOC_TUN_OP \
	_IOWR(NNP_IOC_MAGIC, 0x0a, struct zte_npu_tun_op_req)
#define NNP_IOC_MESH_ROAM \
	_IOWR(NNP_IOC_MAGIC, 0x0b, struct zte_npu_mesh_roam_req)
#define NNP_IOC_AUDIT_OP \
	_IOWR(NNP_IOC_MAGIC, 0x0c, struct zte_npu_audit_op_req)
#define NNP_IOC_GET_QOS_TELEMETRY \
	_IOR(NNP_IOC_MAGIC, 0x0d, struct zte_npu_qos_telemetry)
#define NNP_IOC_GET_INFO \
	_IOR(NNP_IOC_MAGIC, 0x0e, struct nnp_info)

/* Binary UAPI 0x0e (_IOWR 216B, distinct ioctl code 0xc0d84e0eU from _IOR GET_INFO) */
#define ZTE_NPU_TUN_V2_OP_APPLY_FULL	1U
#define ZTE_NPU_TUN_V2_OP_UPDATE_PORTS	2U
#define ZTE_NPU_TUN_V2_OP_DIRECT_BATCH	3U
#define ZTE_NPU_TUN_V2_OP_DIRECT_FLUSH	4U
#define ZTE_NPU_TUN_V2_OP_GET_STATS	5U
#define ZTE_NPU_TUN_V2_OP_DISABLE	6U

#define ZTE_NPU_TUN_V2_F_ENABLED	(1U << 0)
#define ZTE_NPU_TUN_V2_F_ROUTE_FIB	(1U << 1)
#define ZTE_NPU_TUN_V2_F_PPU_DPORT	(1U << 2)
#define ZTE_NPU_TUN_V2_F_DL_DIRECT	(1U << 3)

#define ZTE_NPU_TUN_V2_S_ACTIVE		(1U << 0)
#define ZTE_NPU_TUN_V2_S_PPU_TUN_ARMED	(1U << 1)
#define ZTE_NPU_TUN_V2_S_PPU_DPORT_ARMED (1U << 2)
#define ZTE_NPU_TUN_V2_S_DL_DIRECT_READY (1U << 3)
#define ZTE_NPU_TUN_V2_S_IS_ZX279132	(1U << 4)
#define ZTE_NPU_TUN_V2_PORT_BYTES	(4096U * 4U)

struct zte_npu_direct_ip_item {
	__u8  family;
	__u8  is_del;
	__u16 ttl_sec;
	__u8  addr[16];
};

struct zte_npu_tun_v2_req {
	__u32 version;
	__u32 op;
	__u32 flags;
	__u32 route_fwmark;
	char  tun_name[16];
	char  lan_name[16];
	__u32 fakeip4_net;
	__u8  fakeip4_plen;
	__u8  fakeip6_plen;
	__u16 lan_mac_count;
	__u64 fakeip6_hi;
	__u64 fakeip6_lo;
	__u32 bypass_v4_count;
	__u32 bypass_v6_count;
	__u32 lan_acl_v4_count;
	__u32 lan_acl_v6_count;
	__u32 direct_batch_count;
	__u32 port_bitmap_bytes;
	__u64 bypass_v4_ptr;
	__u64 bypass_v6_ptr;
	__u64 lan_acl_v4_ptr;
	__u64 lan_acl_v6_ptr;
	__u64 lan_macs_ptr;
	__u64 port_bitmap_ptr;
	__u64 direct_batch_ptr;
	__u32 status_flags;
	__u32 direct_ht_entries;
	__u64 rx_fakeip_hits;
	__u64 rx_route_hits;
	__u64 rx_dport_bypasses;
	__u64 rx_cn_acl_bypasses;
	__u64 rx_direct_ht_hits;
	__u64 tx_dl_direct_pkts;
	__u64 tx_dl_sqm_punts;
};

#define NNP_IOC_TUN_CFG_V2 \
	_IOWR(NNP_IOC_MAGIC, 0x0e, struct zte_npu_tun_v2_req)
#define NNP_IOC_EXT_HOOK_OP \
	_IOWR(NNP_IOC_MAGIC, 0x0f, struct nnp_ext_hook_req)

/* =========================================================================
 * 0x10 / 0x11: ABI 2.4 NAT46 (464XLAT/SIIT/MAP-T) & NAT64 (/96) Cross-AF UAPI
 * ========================================================================= */
#define NNP_XLATE_OP_UPSERT_PAIR		1U
#define NNP_XLATE_OP_UPSERT_46		2U
#define NNP_XLATE_OP_UPSERT_64		3U
#define NNP_XLATE_OP_DEL_PAIR		4U
#define NNP_XLATE_OP_FLUSH_ALL		5U
#define NNP_XLATE_OP_DUMP_PAIRS		6U
#define NNP_XLATE_OP_AGE_SWEEP_NOW	7U
#define NNP_XLATE_OP_SET_PORT_ENABLE	8U

#define NNP_XLATE_F_STATEFUL_NAT64	(1U << 0)
#define NNP_XLATE_F_CLEAR_DF_LE1280	(1U << 1)
#define NNP_XLATE_F_WIRETAP_MIRROR	(1U << 2)
#define NNP_XLATE_F_PORT_EN_46		(1U << 3)
#define NNP_XLATE_F_PORT_EN_64		(1U << 4)

struct nnp_xlate_nh {
	__u8  dst_port6;
	__u8  rewrite_mac;
	__u8  vlan_op;
	__u8  pppoe_push;
	__u16 outer_tci;
	__u16 inner_tci;
	__u16 pppoe_sid;
	__u8  pon_uplink;
	__u8  reserved0;
	__u16 pon_gem_id;
	__u16 pon_qid9;
	__u8  dmac[6];
	__u8  smac[6];
};

struct nnp_xlate_pair_dump_rec {
	__u16 pair_id;
	__u8  has_46;
	__u8  has_64;
	__u8  p96_mode2;
	__u8  is_stateful_nat64;
	__u8  proto;
	__u8  last_age_mask;
	__u8  v4_in_port6;
	__u8  v6_in_port6;
	__u16 nh_v6_idx9;
	__u16 nh_v4_idx9;
	__u16 age_idx_46;
	__u16 age_idx_64;
	__u16 k_fixed16;
	__u16 l4_delta_46;
	__u16 l4_delta_64;
	__u16 v4_sport;
	__u16 v4_dport;
	__u16 v6_sport;
	__u16 v6_dport;
	__u32 v4_sip;
	__u32 v4_dip;
	__u32 new_v4_sip;
	__u32 new_v4_dip;
	__u32 idle_ticks;
	__u32 keepalive_hits;
	__u32 local_v6[4];
	__u32 prefix96[3];
};

struct nnp_xlate_flow_op_req {
	__u32 version;
	__u32 op;
	__u32 flags;
	__u16 pair_id;
	__u8  proto;
	__u8  filter_sdt;
	__u8  v4_in_port6;
	__u8  v6_in_port6;
	__u8  tm_qid3;
	__u8  out_p96_mode2;
	__u16 v4_ingress_vid12;
	__u16 v6_ingress_vid12;
	__u16 v4_sport;
	__u16 v4_dport;
	__u16 v4_xlat_port;
	__u16 ip_id_seed16;
	__u16 v6_sport;
	__u16 v6_dport;
	__u16 v6_xlat_port;
	__u16 out_pair_id;
	__u32 v4_sip;
	__u32 v4_dip;
	__u32 new_v4_sip;
	__u32 new_v4_dip;
	__u32 local_v6[4];
	__u32 prefix96[3];
	__u32 v6_orig_sip[4];
	__u32 v6_orig_dip[4];
	struct nnp_xlate_nh nh_v6_egress;
	struct nnp_xlate_nh nh_v4_egress;
	__u32 timeout_ticks;
	__u32 max_records;
	__u32 out_count;
	__u32 active_pairs;
	__u32 out_keepalives;
	__u32 out_evictions;
	__u64 records_ptr;
};

struct nnp_xlate_stats_req {
	__u32 version;
	__u16 abi_minor;
	__u16 chip_id;
	__u8  active_profile_is_xlate;
	__u8  active_profile_is_mc;
	__u8  drain_keepalive_bitmap;
	__u8  reserved0;
	__u32 active_pairs;
	__u32 active_46_legs;
	__u32 active_64_legs;
	__u32 sdt10_active;
	__u32 sdt10_quota;
	__u32 sdt9_active;
	__u32 sdt9_quota;
	__u32 total_pair_installs;
	__u32 total_pair_deletes;
	__u32 rollback_on_sdt9_fail;
	__u32 age_sweeps;
	__u32 age_keepalives;
	__u32 aged_evictions;
	__u32 rejected_eopnotsupp;
	__u32 rejected_einval;
	__u32 timeout_ticks;
	__u32 sweep_period_ms;
	__u32 keepalive_bitmap[16];
};

#define NNP_IOC_XLATE_FLOW_OP \
	_IOWR(NNP_IOC_MAGIC, 0x10, struct nnp_xlate_flow_op_req)
#define NNP_IOC_XLATE_STATS \
	_IOWR(NNP_IOC_MAGIC, 0x11, struct nnp_xlate_stats_req)

#endif /* _NNP_UAPI_H */
