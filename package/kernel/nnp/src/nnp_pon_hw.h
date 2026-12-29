/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nnp_pon_hw.h — Native NPU (`nnp.ko`) Integrated ZX279133 / ZX279132
 * `pon0` (`hw_port=6`) Optical WAN Subdriver, 6-Mode SerDes & XGMAC/GPON/EPON
 * MAC Engine, O1-O5 PLOAM & Dual-MSK Auto-Lock, `/dev/zte-pon` UAPI v2 Character
 * Device (`ZTE_PON_IOC_*` `0x01..0x0b`), Dual-Auto OMCI TX & AXI-Safe Teardown.
 */
#ifndef __NNP_PON_HW_H__
#define __NNP_PON_HW_H__

#include <linux/atomic.h>
#include <linux/bitmap.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/ktime.h>
#include <linux/miscdevice.h>
#include <linux/poll.h>
#include <linux/rwsem.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include "zte_pon_uapi.h"

#include "nnp_drv.h"

/* Physical MMIO windows for ZX279133 / ZX279132 PON subsystem */
#define NNP_PON_TOPCRM_PHYS		0x10e10000ULL
#define NNP_PON_TOPCRM_SIZE		0x00001000ULL
#define NNP_PON_PINCTRL_PHYS		0x10e20000ULL
#define NNP_PON_PINCTRL_SIZE		0x00000100ULL
#define NNP_PON_SERDES_PHYS		0x16000000ULL
#define NNP_PON_SERDES_SIZE		0x00010000ULL
#define NNP_PON_SERDES_PLL132_PHYS	0x16010000ULL
#define NNP_PON_SERDES_PLL132_SIZE	0x00010000ULL
#define NNP_PON_MAC_PHYS		0x17000000ULL
#define NNP_PON_MAC_SIZE		0x00300000ULL

/* PON_TOP / XGMAC / GPON / PON_LP register offsets (within `pon_base`) */
#define NNP_PON_TOP_MAC_MODE		0x000018U
#define NNP_PON_TOP_GPON_RAM_INIT	0x00001cU
#define NNP_PON_TOP_MUX20		0x000020U
#define NNP_PON_TOP_CLK_GATE24		0x000024U
#define NNP_PON_TOP_INT_STATUS		0x000040U
#define NNP_PON_TOP_INT_MASK		0x000044U
#define NNP_PON_TOP_MUX68		0x000068U
#define NNP_PON_TOP_MUX6C		0x00006cU
#define NNP_PON_GPON_TX_CTRL		0x098000U
#define NNP_PON_LP_CTRL		0x280000U
#define NNP_PON_LP_INT_MASK		0x280054U

#define NNP_PON_OMCI_RING_DEPTH	64U
#define NNP_PON_MAX_TCONTS		32U
#define NNP_PON_MAX_GEMS		128U
#define NNP_PON_ECHO_BUCKETS		32U
#define NNP_PON_ECHO_WAYS		2U

struct nnp_pon_echo_slot {
	u8 smac[ETH_ALEN];
	u16 vid;
	u32 digest32;
	unsigned long expire_jiffies;
	bool valid;
};

struct nnp_pon_serdes_desc {
	u8 mode;
	bool is_zx279132;
	bool is_epon_pll;
	u8 mac_mode;
	u32 pll_cfg0;
	u32 pll_cfg1;
	const char *seq_name;
	const u32 *profile;
};

struct nnp_pon_omci_msg {
	u16 len;
	u8  kind; /* NNP_PON_RX_CTRL_ITU_OMCI / NNP_PON_RX_CTRL_EPON_OAM */
	u8  mic_ok;
	u32 raw_w1;
	u8  data[NNP_PON_OMCI_BUF_CAP];
};

struct nnp_pon_tcont_cfg {
	bool valid;
	u16  alloc_id;
};

struct nnp_pon_gem_cfg {
	bool valid;
	bool downstream_en;
	bool upstream_en;
	bool encrypted;
	u8   tcont_idx;
	u8   prio_qid;
	u16  gem_port_id;
};

struct nnp_pon_ctx {
	struct nnp_priv *core;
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
	struct gpio_desc *gpon_txp_gpio;
	struct gpio_desc *gpon_mux_gpio;
	struct gpio_desc *gpon_los_mux_gpio;
	struct gpio_desc *xgpon_apd_gpio;
	struct device_node *pri_i2c_np;
	struct device_node *gpon_i2c_np;
	struct i2c_adapter *pri_i2c_adap;
	struct i2c_adapter *gpon_i2c_adap;
	unsigned long xgpon_apd_los_since;
	u32 xgpon_apd_orig_mux;
	int pon_irq;
	u32 gpon_serdes_a0;
	bool has_gpon_serdes_a0;
	bool keep_txp_gpio_mux;
	bool defer_tx_until_configured;
	bool has_xgpon_apd_prop;
	bool xgpon_apd_high;
	bool xgpon_apd_dark_logged;
	bool has_aux_gpon_bob;
	bool aux_bob_epon;
	bool gpon_ben_polarity_high;
	bool aux_gpon_tx_synced;
	bool aux_bob_reg6e_valid;
	u8 aux_bob_reg6e;
	bool tx_power_configured;
	u8 tx_power_mode;
	bool disabled;
	bool configured_by_uapi;
	bool orig_top_saved;
	bool mac_initialized;
	bool stopping;
	u32 orig_pon_top_20;
	u32 orig_pon_top_68;
	u32 orig_pon_top_6c;
	const char *serdes_seq_tag;

	/* GPON (ITU-T G.984.3) runtime state, preamble & AES port bitmap */
	u16 gpon_omcc_port;
	u16 omci_configured_onu_id;
	u8 gpon_guard_bits;
	u8 gpon_t1_bits;
	u8 gpon_t2_bits;
	u8 gpon_t3_pat;
	u8 gpon_t3_sync_bytes;
	u8 gpon_t3_oper_bytes;
	u8 gpon_delim_len;
	u32 gpon_delim;
	u8 gpon_key_index;
	u8 gpon_aes_key[16];
	DECLARE_BITMAP(gpon_aes_ports, 4096);

	/* UAPI `/dev/zte-pon` master lock & state-change sequence counter */
	atomic_t master_open;
	u32 state_seq;
	u8  omci_tx_mode;      /* 5 = dual_auto (default), 0 = idm_q0, 3 = lp_oem */
	u8  omci_ik_mode;      /* enum zte_pon_ik_mode */
	u8  active_tx_path;    /* 0 = probing, 1 = idm_native, 2 = lp_gem, 3 = lp_flag */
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

	struct nnp_pon_tcont_cfg tconts[NNP_PON_MAX_TCONTS];
	struct nnp_pon_gem_cfg   gems[NNP_PON_MAX_GEMS];

	/* Pre-runt OMCI / OAM RX FIFO */
	spinlock_t omci_rx_lock;
	wait_queue_head_t omci_wq;
	struct nnp_pon_omci_msg *omci_ring;
	u16 omci_head;
	u16 omci_tail;
	u16 omci_count;
	u64 omci_rx_dropped;

	/* Bridge broadcast echo filter (#504 CP-DRV-02) */
	spinlock_t echo_lock;
	struct nnp_pon_echo_slot echo_ring[NNP_PON_ECHO_BUCKETS][NNP_PON_ECHO_WAYS];
	u8 echo_repl[NNP_PON_ECHO_BUCKETS];
	u64 echo_drops;
};

/* nnp_pon_serdes.c */
const struct nnp_pon_serdes_desc *
nnp_pon_serdes_lookup(bool is_zx279132, u8 *mode_inout);
void nnp_pon_serdes_isolate(struct nnp_pon_ctx *pon);
void nnp_pon_serdes_unlock(struct nnp_pon_ctx *pon);
int nnp_pon_serdes_apply(struct nnp_pon_ctx *pon,
			  const struct nnp_pon_serdes_desc *desc,
			  bool keep_profile, bool force);

/* nnp_pon_uapi.c */
int nnp_pon_resolve_offload_uplink(struct nnp_priv *priv, u16 outer_tci,
				    u16 *out_qid9, u16 *out_gem_id);
int nnp_pon_uapi_register(struct nnp_pon_ctx *pon);
void nnp_pon_uapi_unregister(struct nnp_pon_ctx *pon);
void nnp_pon_uapi_notify_state(struct nnp_pon_ctx *pon);
void nnp_pon_uapi_record_cap(struct nnp_pon_ctx *pon, const u8 *pdu,
			      u16 len, u8 dir, bool mic_ok);

/* nnp_pon_hw.c */
int nnp_pon_driver_register(void);
void nnp_pon_driver_unregister(void);
int nnp_pon_populate_child(struct nnp_priv *priv);
void nnp_pon_depopulate_child(struct nnp_priv *priv);
void nnp_pon_quiesce(struct nnp_pon_ctx *pon);

bool nnp_pon_param_disable_tx(void);
int nnp_pon_param_initial_mode(void);

bool nnp_pon_serdes_hw_ready(const struct nnp_pon_ctx *pon);
bool nnp_pon_los_detected(struct nnp_pon_ctx *pon);
void nnp_pon_sync_carrier(struct nnp_pon_ctx *pon);
void nnp_pon_read_ugem_tx_cnt(struct nnp_pon_ctx *pon, u32 *out_pkts);
void nnp_pon_gpon_set_tx_enable(struct nnp_pon_ctx *pon, bool enable);
void nnp_pon_release_xgpon_apd(struct nnp_pon_ctx *pon);
void nnp_pon_set_tx_power(struct nnp_pon_ctx *pon, bool enable);
void nnp_pon_stop_laser(struct nnp_pon_ctx *pon);
void nnp_pon_hw_apply_credentials(struct nnp_pon_ctx *pon);
void nnp_pon_hw_finish_datapath(struct nnp_pon_ctx *pon, u16 primary_gem,
				 bool have_primary);
int nnp_pon_hw_apply_mode(struct nnp_pon_ctx *pon, u8 mode, bool force);
int nnp_pon_provision_tcont(struct nnp_pon_ctx *pon, u8 tcont_idx,
			     u16 alloc_id, bool enable);
int nnp_pon_provision_gem(struct nnp_pon_ctx *pon, u16 gem_id,
			   u8 tcont_idx, u8 prio_qid,
			   bool ds_en, bool us_en, bool aes_en);
void nnp_pon_clear_stale_data_hw(struct nnp_pon_ctx *pon);
void nnp_pon_record_bcast_tx(struct nnp_priv *priv,
			      const struct sk_buff *skb);
bool nnp_pon_should_drop_bcast_echo(struct nnp_priv *priv,
				     const struct sk_buff *skb);

void nnp_pon_rx_ctrl_ingest(struct nnp_priv *priv,
			     const struct nnp_pon_rx_ctrl_info *info,
			     const u8 *payload, u32 raw_w1);
bool nnp_pon_select_tx_meta4(struct nnp_priv *priv, struct sk_buff *skb,
			      u32 *out_meta4);
int nnp_pon_tx_vlan_fixup(struct nnp_priv *priv, struct sk_buff **pskb);
int nnp_pon_rx_vlan_fixup(struct nnp_priv *priv, struct sk_buff *skb);

#endif /* __NNP_PON_HW_H__ */
