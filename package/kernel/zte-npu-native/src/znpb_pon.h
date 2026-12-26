/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * znpb_pon.h — Native NPU (`zte-npu-native.ko`) Integrated ZX279133 / ZX279132
 * `pon0` (`hw_port=6`) Optical WAN Subdriver, 6-Mode SerDes & XGMAC/GPON/EPON
 * MAC Engine, O1-O5 PLOAM & Dual-MSK Auto-Lock, `/dev/zte-pon` UAPI v2 Character
 * Device (`ZTE_PON_IOC_*` `0x01..0x0b`), Dual-Auto OMCI TX & AXI-Safe Teardown.
 */
#ifndef __ZNPB_PON_H__
#define __ZNPB_PON_H__

#include <linux/atomic.h>
#include <linux/gpio/consumer.h>
#include <linux/ktime.h>
#include <linux/miscdevice.h>
#include <linux/poll.h>
#include <linux/rwsem.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include "zte_pon_uapi.h"

#include "znpb_drv.h"

/* Physical MMIO windows for ZX279133 / ZX279132 PON subsystem */
#define ZNPB_PON_TOPCRM_PHYS		0x10e10000ULL
#define ZNPB_PON_TOPCRM_SIZE		0x00001000ULL
#define ZNPB_PON_PINCTRL_PHYS		0x10e20000ULL
#define ZNPB_PON_PINCTRL_SIZE		0x00000100ULL
#define ZNPB_PON_SERDES_PHYS		0x16000000ULL
#define ZNPB_PON_SERDES_SIZE		0x00010000ULL
#define ZNPB_PON_SERDES_PLL132_PHYS	0x16010000ULL
#define ZNPB_PON_SERDES_PLL132_SIZE	0x00010000ULL
#define ZNPB_PON_MAC_PHYS		0x17000000ULL
#define ZNPB_PON_MAC_SIZE		0x00300000ULL

/* PON_TOP / XGMAC / GPON / PON_LP register offsets (within `pon_base`) */
#define ZNPB_PON_TOP_MAC_MODE		0x000018U
#define ZNPB_PON_TOP_GPON_RAM_INIT	0x00001cU
#define ZNPB_PON_TOP_MUX20		0x000020U
#define ZNPB_PON_TOP_CLK_GATE24		0x000024U
#define ZNPB_PON_TOP_INT_STATUS		0x000040U
#define ZNPB_PON_TOP_INT_MASK		0x000044U
#define ZNPB_PON_TOP_MUX68		0x000068U
#define ZNPB_PON_TOP_MUX6C		0x00006cU
#define ZNPB_PON_GPON_TX_CTRL		0x098000U
#define ZNPB_PON_LP_CTRL		0x280000U
#define ZNPB_PON_LP_INT_MASK		0x280054U

#define ZNPB_PON_OMCI_RING_DEPTH	64U
#define ZNPB_PON_MAX_TCONTS		32U
#define ZNPB_PON_MAX_GEMS		128U
#define ZNPB_PON_ECHO_BUCKETS		32U
#define ZNPB_PON_ECHO_WAYS		2U

struct znpb_pon_echo_slot {
	u8 smac[ETH_ALEN];
	u16 vid;
	u32 digest32;
	unsigned long expire_jiffies;
	bool valid;
};

struct znpb_pon_serdes_desc {
	u8 mode;
	bool is_zx279132;
	bool is_epon_pll;
	u8 mac_mode;
	u32 pll_cfg0;
	u32 pll_cfg1;
	const char *seq_name;
	const u32 *profile;
};

struct znpb_pon_omci_msg {
	u16 len;
	u8  kind; /* NNP_PON_RX_CTRL_ITU_OMCI / NNP_PON_RX_CTRL_EPON_OAM */
	u8  mic_ok;
	u32 raw_w1;
	u8  data[NNP_PON_OMCI_BUF_CAP];
};

struct znpb_pon_tcont_cfg {
	bool valid;
	u16  alloc_id;
};

struct znpb_pon_gem_cfg {
	bool valid;
	bool downstream_en;
	bool upstream_en;
	bool encrypted;
	u8   tcont_idx;
	u8   prio_qid;
	u16  gem_port_id;
};

struct znpb_pon_ctx {
	struct znpb_priv *core;
	struct platform_device *pdev;
	struct device *dev;
	struct net_device *ndev;
	struct miscdevice miscdev;
	bool misc_registered;

	void __iomem *pon_base;
	void __iomem *serdes_base;
	void __iomem *serdes_pll_base;
	void __iomem *topcrm_base;
	void __iomem *pinctrl_base;
	bool topcrm_mux_inited;

	struct gpio_desc *txp_gpio;
	struct gpio_desc *opsd_gpio;
	int pon_irq;
	u32 gpon_serdes_a0;
	bool has_gpon_serdes_a0;
	bool keep_txp_gpio_mux;
	bool defer_tx_until_configured;
	bool orig_top_saved;
	bool mac_initialized;
	bool stopping;
	u32 orig_pon_top_20;
	u32 orig_pon_top_68;
	u32 orig_pon_top_6c;
	const char *serdes_seq_tag;

	/* UAPI `/dev/zte-pon` master lock & state-change sequence counter */
	atomic_t master_open;
	u32 state_seq;
	u8  omci_tx_mode;      /* 5 = dual_auto (default), 0 = idm_q0, 3 = lp_oem */
	u8  omci_ik_mode;      /* enum zte_pon_ik_mode */
	u8  active_tx_path;    /* 0 = probing, 1 = idm_native, 2 = lp_oem */
	u8  loid_auth_status;  /* 0xff = unset */
	bool service_ready;
	bool omci_mic_verified;
	bool epon_fec_rx_en;
	bool epon_fec_tx_en;
	bool epon_churning_active;
	u8   epon_churning_key_idx;
	u32  epon_churning_keys_set;

	/* Config mutex (serializes mode switch, PLOAM poll & UAPI ioctls) */
	struct mutex cfg_lock;
	struct delayed_work poll_work;
	unsigned long next_o5_wd_jiffies;
	u32 o5_last_5949c;
	bool o5_5949c_primed;
	u32 o5_stall_recoveries;
	u32 ploam_rx_cnt;
	u32 ploam_tx_cnt;
	u32 sn_burst_tx_cnt;
	u32 omci_rx_cnt;
	u32 omci_tx_cnt;
	u32 omci_fifo_recoveries;
	u32 deactivate_cnt;
	u32 disable_sn_cnt;
	u64 irq_cnt;

	/* Fast datapath spinlock (`ndo_start_xmit` / NAPI) */
	spinlock_t lock;
	spinlock_t lp_fifo_lock;
	u8  pon_mode;
	u8  onu_state;
	u16 onu_id;
	u16 omcc_gem_id;
	u8  default_tcont;
	u8  default_qid;
	u16 default_data_gem;
	u32 active_data_meta4;
	u16 last_tx_vid;
	u32 last_tx_meta4;
	bool data_tx_enabled;
	bool untagged_bridge_pass;
	bool tx_laser_enabled;
	bool emergency_stop;
	u32  hw_eqd;

	char sn_str[20];
	char loid_str[28];
	char loid_pwd[16];
	char regid_str[76];
	u8   sn8[8];
	u8   regid36[36];
	u8   pon_tag8[8];
	struct nnp_pon_vlan_cfg vlan_cfg;

	/* Active UAPI datapath flows (`ZTE_PON_IOC_SET_DATAPATH`) */
	u16 flow_count;
	struct zte_pon_flow uapi_flows[ZTE_PON_MAX_FLOWS];

	/* 32-entry RX/TX OMCI diagnostic capture ring (`ZTE_PON_IOC_GET_OMCI_CAP`) */
	spinlock_t cap_lock;
	u32 cap_total;
	u32 cap_head;
	u32 cap_count;
	struct zte_pon_omci_cap_entry cap_ring[ZTE_PON_OMCI_CAP_RING_SIZE];

	/* Heap-resident PLOAM FSM, OMCI Sec Ctx & TX scratch (<512B stack!) */
	struct nnp_pon_ploam_fsm ploam_fsm;
	struct nnp_pon_ploam_out ploam_out;
	struct nnp_pon_omci_sec_ctx omci_sec;
	u8 omci_tx_wire[NNP_PON_OMCI_BUF_CAP];
	u8 omci_rx_pdu[NNP_PON_OMCI_BUF_CAP];

	struct znpb_pon_tcont_cfg tconts[ZNPB_PON_MAX_TCONTS];
	struct znpb_pon_gem_cfg   gems[ZNPB_PON_MAX_GEMS];

	/* Pre-runt OMCI / OAM RX FIFO */
	spinlock_t omci_rx_lock;
	wait_queue_head_t omci_wq;
	struct znpb_pon_omci_msg *omci_ring;
	u16 omci_head;
	u16 omci_tail;
	u16 omci_count;
	u64 omci_rx_dropped;

	/* Bridge broadcast echo filter (#504 CP-DRV-02) */
	spinlock_t echo_lock;
	struct znpb_pon_echo_slot echo_ring[ZNPB_PON_ECHO_BUCKETS][ZNPB_PON_ECHO_WAYS];
	u8 echo_repl[ZNPB_PON_ECHO_BUCKETS];
	u64 echo_drops;
};

/* znpb_pon_serdes.c */
const struct znpb_pon_serdes_desc *
znpb_pon_serdes_lookup(bool is_zx279132, u8 *mode_inout);
void znpb_pon_serdes_isolate(struct znpb_pon_ctx *pon);
void znpb_pon_serdes_unlock(struct znpb_pon_ctx *pon);
int znpb_pon_serdes_apply(struct znpb_pon_ctx *pon,
			  const struct znpb_pon_serdes_desc *desc,
			  bool keep_profile, bool force);

/* znpb_pon_uapi.c */
int znpb_pon_resolve_offload_uplink(struct znpb_priv *priv, u16 outer_tci,
				    u16 *out_qid9, u16 *out_gem_id);
int znpb_pon_uapi_register(struct znpb_pon_ctx *pon);
void znpb_pon_uapi_unregister(struct znpb_pon_ctx *pon);
void znpb_pon_uapi_notify_state(struct znpb_pon_ctx *pon);
void znpb_pon_uapi_record_cap(struct znpb_pon_ctx *pon, const u8 *pdu,
			      u16 len, u8 dir, bool mic_ok);

/* znpb_pon.c */
int znpb_pon_driver_register(void);
void znpb_pon_driver_unregister(void);
int znpb_pon_populate_child(struct znpb_priv *priv);
void znpb_pon_depopulate_child(struct znpb_priv *priv);
void znpb_pon_quiesce(struct znpb_pon_ctx *pon);

bool znpb_pon_serdes_hw_ready(const struct znpb_pon_ctx *pon);
bool znpb_pon_los_detected(struct znpb_pon_ctx *pon);
void znpb_pon_sync_carrier(struct znpb_pon_ctx *pon);
void znpb_pon_read_ugem_tx_cnt(struct znpb_pon_ctx *pon, u32 *out_pkts);
void znpb_pon_set_tx_power(struct znpb_pon_ctx *pon, bool enable);
void znpb_pon_hw_apply_credentials(struct znpb_pon_ctx *pon);
void znpb_pon_hw_finish_datapath(struct znpb_pon_ctx *pon, u16 primary_gem,
				 bool have_primary);
int znpb_pon_hw_apply_mode(struct znpb_pon_ctx *pon, u8 mode, bool force);
int znpb_pon_provision_tcont(struct znpb_pon_ctx *pon, u8 tcont_idx,
			     u16 alloc_id, bool enable);
int znpb_pon_provision_gem(struct znpb_pon_ctx *pon, u16 gem_id,
			   u8 tcont_idx, u8 prio_qid,
			   bool ds_en, bool us_en, bool aes_en);
void znpb_pon_clear_stale_data_hw(struct znpb_pon_ctx *pon);
void znpb_pon_record_bcast_tx(struct znpb_priv *priv,
			      const struct sk_buff *skb);
bool znpb_pon_should_drop_bcast_echo(struct znpb_priv *priv,
				     const struct sk_buff *skb);

void znpb_pon_rx_ctrl_ingest(struct znpb_priv *priv,
			     const struct nnp_pon_rx_ctrl_info *info,
			     const u8 *payload, u32 raw_w1);
bool znpb_pon_select_tx_meta4(struct znpb_priv *priv, struct sk_buff *skb,
			      u32 *out_meta4);
int znpb_pon_tx_vlan_fixup(struct znpb_priv *priv, struct sk_buff **pskb);
int znpb_pon_rx_vlan_fixup(struct znpb_priv *priv, struct sk_buff *skb);

#endif /* __ZNPB_PON_H__ */
