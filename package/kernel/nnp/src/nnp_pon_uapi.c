// SPDX-License-Identifier: GPL-2.0-only
/*
 * nnp_pon_uapi.c — `/dev/zte-pon` UAPI v2 (`ZTE_PON_ABI_VERSION = 2`) Character
 * Device for 100% `zte-pond` / `zte-ponctl` Compatibility (`W3-G63`, `<512B` stack).
 *
 * Implements:
 *   - Exclusive `FMODE_WRITE` master lock (`CAP_NET_ADMIN`) + concurrent `O_RDONLY`
 *     observer handles (`zte-ponctl`)
 *   - `EPOLLPRI` O-state sequence edge notifications + `EPOLLIN`/`EPOLLOUT`
 *   - 44B / Extended (`10 + content_len`) ITU-T G.988 OMCI `read()`/`write()` with
 *     ME 332 `ZTE_PON_IK_AFTER_NEXT_TX` deferred `OMCI_IK` rollover
 *   - `dual_auto` self-verifying OMCI TX: IDM Queue 0 (`nnp_idm_q0_xmit_omci`)
 *     primary + `PON_LP` (`0x280000`) MMIO FIFO fallback
 *   - Full `ZTE_PON_IOC_*` `0x01 .. 0x0b` ioctl dispatch.
 */
#include <linux/capability.h>
#include <linux/compat.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/if_bridge.h>
#include <linux/uaccess.h>

#include "nnp_pon_hw.h"
#include "nnp_kmod.h"

static DECLARE_RWSEM(g_nnp_pon_rwsem);
static struct nnp_pon_ctx *g_nnp_pon;

struct nnp_pon_file_priv {
	u32  seen_state_seq;
	bool is_master;
};

void nnp_pon_uapi_notify_state(struct nnp_pon_ctx *pon)
{
	if (!pon)
		return;
	WRITE_ONCE(pon->state_seq, READ_ONCE(pon->state_seq) + 1U);
	wake_up_interruptible(&pon->omci_wq);
}

void nnp_pon_uapi_record_cap(struct nnp_pon_ctx *pon, const u8 *pdu,
			      u16 len, u8 dir, bool mic_ok)
{
	struct zte_pon_omci_cap_entry *ent;
	unsigned long flags;
	u16 cp_len;

	if (!pon || !pdu || !len)
		return;

	cp_len = min_t(u16, len, 64U);
	spin_lock_irqsave(&pon->cap_lock, flags);
	ent = &pon->cap_ring[pon->cap_head];
	memset(ent, 0, sizeof(*ent));
	ent->mono_ns = ktime_get_ns();
	ent->len = len;
	ent->dir = dir;
	ent->mic_ok = mic_ok ? 1U : 0U;
	memcpy(ent->pdu, pdu, cp_len);
	pon->cap_head = (pon->cap_head + 1U) % ZTE_PON_OMCI_CAP_RING_SIZE;
	if (pon->cap_count < ZTE_PON_OMCI_CAP_RING_SIZE)
		pon->cap_count++;
	pon->cap_total++;
	spin_unlock_irqrestore(&pon->cap_lock, flags);
}

static int nnp_pon_lp_send_omci(struct nnp_pon_ctx *pon,
				 const u8 *wire, size_t wire_len, u16 gem_id,
				 u8 lp_mode)
{
	void __iomem *lp = pon->pon_base + NNP_PON_LP_CTRL;
	size_t chunks = (wire_len + 15U) / 16U;
	size_t c;
	u32 prev_all, gem_field = 0U, tx_ctrl;
	u8 mode;
	int i;

	spin_lock_bh(&pon->lp_fifo_lock);
	if (!(readl(lp + 0x58U) & 0x01U)) {
		for (i = 0; i < 100; ++i) {
			if ((readl(lp + 0x98U) & 0xfffU) == 0xaaaU)
				break;
			udelay(2);
		}
		writel(0x00000001U, lp + 0x58U);
	}
	spin_unlock_bh(&pon->lp_fifo_lock);

	prev_all = readl(lp + 0x134U);
	for (c = 0; c < chunks; ++c) {
		u8 blk[16] = { 0 };
		size_t n = min_t(size_t, 16U, wire_len - c * 16U);

		memcpy(blk, wire + c * 16U, n);
		writel(get_unaligned_be32(&blk[0]), lp + 0x6cU);
		writel(get_unaligned_be32(&blk[4]), lp + 0x70U);
		writel(get_unaligned_be32(&blk[8]), lp + 0x74U);
		writel(get_unaligned_be32(&blk[12]), lp + 0x78U);
	}

	if (lp_mode == 3U)
		gem_field = ((u32)(gem_id & 0xffffU)) << 16;
	tx_ctrl = gem_field | BIT(16) | ((u32)wire_len & 0x7ffU);
	writel(tx_ctrl, lp + 0x7cU);
	for (i = 0; i < 600; ++i) {
		if (readl(lp + 0x134U) != prev_all)
			break;
		udelay(5);
	}

	mode = READ_ONCE(pon->omci_tx_mode);
	if ((mode != 2U && mode != 3U) || READ_ONCE(pon->service_ready)) {
		spin_lock_bh(&pon->lp_fifo_lock);
		for (i = 0; i < 100; ++i) {
			if ((readl(lp + 0x98U) & 0xfffU) == 0xaaaU)
				break;
			udelay(2);
		}
		writel(0x00000000U, lp + 0x58U);
		spin_unlock_bh(&pon->lp_fifo_lock);
	}
	return 0;
}

static int nnp_pon_tx_omci_pdu_locked(struct nnp_pon_ctx *pon,
				       const u8 *pdu, size_t pdu_len)
{
	void __iomem *lp = pon->pon_base + NNP_PON_LP_CTRL;
	unsigned long flags;
	size_t wire_len = 0U;
	u16 omcc_gem;
	u8 tx_mode, path;
	int err;

	if (READ_ONCE(pon->onu_state) != 5U ||
	    READ_ONCE(pon->onu_id) >= NNP_PON_ONU_ID_BROADCAST_XGS)
		return -ENETDOWN;

	spin_lock_irqsave(&pon->lock, flags);
	pon->omci_sec.pon_mode = pon->pon_mode;
	if (!pon->omci_sec.keys_valid && pon->ploam_fsm.keys_derived)
		(void)nnp_pon_omci_sec_install_ik(
			&pon->omci_sec, pon->ploam_fsm.pri_keys.omci_ik,
			NNP_PON_IK_IMMEDIATE);
	omcc_gem = (pon->pon_mode == NNP_PON_MODE_GPON) ?
		   (pon->omcc_gem_id & 0x0fffU) : (pon->onu_id & 0x03ffU);
	tx_mode = pon->omci_tx_mode;
	path = pon->active_tx_path;
	err = nnp_pon_omci_seal_tx_pdu(&pon->omci_sec, pdu, pdu_len,
				       pon->omci_tx_wire,
				       sizeof(pon->omci_tx_wire), &wire_len);
	spin_unlock_irqrestore(&pon->lock, flags);
	if (err)
		return err;

	if (tx_mode == 2U || tx_mode == 3U || path == 2U || path == 3U) {
		u8 lp_mode = (tx_mode == 2U || path == 3U) ? 2U : 3U;

		err = nnp_pon_lp_send_omci(pon, pon->omci_tx_wire,
					    wire_len, omcc_gem, lp_mode);
		if (!err)
			WRITE_ONCE(pon->active_tx_path,
				   (lp_mode == 2U) ? 3U : 2U);
	} else if (tx_mode == 0U || path == 1U ||
		   pon->pon_mode == NNP_PON_MODE_GPON) {
		if (readl(lp + 0x58U) & 0x01U)
			writel(0x00000000U, lp + 0x58U);
		err = nnp_idm_q0_xmit_omci(pon->core, pon->omci_tx_wire,
					    (u16)wire_len, omcc_gem, false);
		if (!err)
			WRITE_ONCE(pon->active_tx_path, 1U);
	} else {
		/* `dual_auto (5)`: probe IDM Queue 0 first, then PON_LP (OEM->flag) */
		u32 ugem_before = 0U, ugem_after = 0U;
		int i;

		if (readl(lp + 0x58U) & 0x01U)
			writel(0x00000000U, lp + 0x58U);
		nnp_pon_read_ugem_tx_cnt(pon, &ugem_before);
		err = nnp_idm_q0_xmit_omci(pon->core, pon->omci_tx_wire,
					    (u16)wire_len, omcc_gem, false);
		if (!err) {
			for (i = 0; i < 250; ++i) {
				nnp_pon_read_ugem_tx_cnt(pon, &ugem_after);
				if (ugem_after != ugem_before)
					break;
				udelay(10);
			}
		}
		if (!err && ugem_after != ugem_before) {
			WRITE_ONCE(pon->active_tx_path, 1U);
		} else {
			u32 lp_before = ugem_after, lp_after = ugem_after;

			err = nnp_pon_lp_send_omci(pon, pon->omci_tx_wire,
						    wire_len, omcc_gem, 3U);
			if (!err) {
				for (i = 0; i < 100; ++i) {
					nnp_pon_read_ugem_tx_cnt(pon, &lp_after);
					if (lp_after != lp_before)
						break;
					udelay(10);
				}
			}
			if (!err && lp_after != lp_before) {
				WRITE_ONCE(pon->active_tx_path, 2U);
			} else {
				err = nnp_pon_lp_send_omci(
					pon, pon->omci_tx_wire, wire_len,
					omcc_gem, 2U);
				if (!err)
					WRITE_ONCE(pon->active_tx_path, 3U);
			}
		}
	}

	if (!err) {
		pon->omci_tx_cnt++;
		nnp_pon_uapi_record_cap(pon, pdu, (u16)pdu_len, 2U, true);
	}
	return err;
}

static int nnp_pon_chr_open(struct inode *inode, struct file *file)
{
	struct nnp_pon_file_priv *fpriv;
	struct nnp_pon_ctx *pon;
	bool want_master = !!(file->f_mode & FMODE_WRITE);

	down_read(&g_nnp_pon_rwsem);
	pon = READ_ONCE(g_nnp_pon);
	if (!pon || READ_ONCE(pon->stopping)) {
		up_read(&g_nnp_pon_rwsem);
		return -ENODEV;
	}
	if (want_master) {
		if (!capable(CAP_NET_ADMIN)) {
			up_read(&g_nnp_pon_rwsem);
			return -EPERM;
		}
		if (atomic_cmpxchg(&pon->master_open, 0, 1) != 0) {
			up_read(&g_nnp_pon_rwsem);
			return -EBUSY;
		}
	}
	fpriv = kzalloc(sizeof(*fpriv), GFP_KERNEL);
	if (!fpriv) {
		if (want_master)
			atomic_set(&pon->master_open, 0);
		up_read(&g_nnp_pon_rwsem);
		return -ENOMEM;
	}
	fpriv->is_master = want_master;
	fpriv->seen_state_seq = READ_ONCE(pon->state_seq) - 1U;
	file->private_data = fpriv;
	up_read(&g_nnp_pon_rwsem);
	return stream_open(inode, file);
}

static int nnp_pon_chr_release(struct inode *inode, struct file *file)
{
	struct nnp_pon_file_priv *fpriv = file->private_data;
	struct nnp_pon_ctx *pon;

	if (!fpriv)
		return 0;
	if (fpriv->is_master) {
		down_read(&g_nnp_pon_rwsem);
		pon = READ_ONCE(g_nnp_pon);
		if (pon)
			atomic_set(&pon->master_open, 0);
		up_read(&g_nnp_pon_rwsem);
	}
	kfree(fpriv);
	return 0;
}

static bool nnp_pon_rx_pop(struct nnp_pon_ctx *pon, u8 *dst,
			    size_t max_len, ssize_t *out_len)
{
	struct nnp_pon_omci_msg *slot;
	unsigned long flags;

	spin_lock_irqsave(&pon->omci_rx_lock, flags);
	if (!pon->omci_count) {
		spin_unlock_irqrestore(&pon->omci_rx_lock, flags);
		return false;
	}
	slot = &pon->omci_ring[pon->omci_head];
	if (max_len < slot->len) {
		spin_unlock_irqrestore(&pon->omci_rx_lock, flags);
		*out_len = -EMSGSIZE;
		return true;
	}
	*out_len = (ssize_t)slot->len;
	memcpy(dst, slot->data, slot->len);
	pon->omci_head = (pon->omci_head + 1U) &
			 (NNP_PON_OMCI_RING_DEPTH - 1U);
	pon->omci_count--;
	spin_unlock_irqrestore(&pon->omci_rx_lock, flags);
	return true;
}

static bool nnp_pon_wait_cond(void)
{
	struct nnp_pon_ctx *pon = READ_ONCE(g_nnp_pon);

	if (!pon || READ_ONCE(pon->stopping))
		return true;
	return READ_ONCE(pon->omci_count) > 0U;
}

static ssize_t nnp_pon_chr_read(struct file *file, char __user *ubuf,
				 size_t count, loff_t *ppos)
{
	struct nnp_pon_file_priv *fpriv = file->private_data;
	ssize_t pdu_len = 0;
	u8 *kbuf;
	int ret;

	if (!fpriv || !fpriv->is_master)
		return -EPERM;
	if (!ubuf || count < NNP_PON_OMCI_BASE_PDU)
		return -EINVAL;

	kbuf = kmalloc(NNP_PON_OMCI_BUF_CAP, GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;

	for (;;) {
		struct nnp_pon_ctx *pon;
		bool got;

		down_read(&g_nnp_pon_rwsem);
		pon = READ_ONCE(g_nnp_pon);
		if (!pon || READ_ONCE(pon->stopping)) {
			up_read(&g_nnp_pon_rwsem);
			ret = 0;
			goto out;
		}
		got = nnp_pon_rx_pop(pon, kbuf, count, &pdu_len);
		up_read(&g_nnp_pon_rwsem);

		if (got) {
			if (pdu_len < 0) {
				ret = (int)pdu_len;
				goto out;
			}
			if (copy_to_user(ubuf, kbuf, (size_t)pdu_len)) {
				ret = -EFAULT;
				goto out;
			}
			ret = (int)pdu_len;
			goto out;
		}
		if (file->f_flags & O_NONBLOCK) {
			ret = -EAGAIN;
			goto out;
		}
		ret = wait_event_interruptible(pon->omci_wq,
					       nnp_pon_wait_cond());
		if (ret)
			goto out;
	}
out:
	kfree(kbuf);
	return ret;
}

static ssize_t nnp_pon_chr_write(struct file *file, const char __user *ubuf,
				  size_t count, loff_t *ppos)
{
	struct nnp_pon_file_priv *fpriv = file->private_data;
	struct nnp_pon_ctx *pon;
	u8 *kbuf;
	int ret;

	if (!fpriv || !fpriv->is_master)
		return -EPERM;
	if (!ubuf || count < NNP_PON_OMCI_MIN_PDU ||
	    count > ZTE_PON_OMCI_MAX_PDU)
		return -EINVAL;

	kbuf = memdup_user(ubuf, count);
	if (IS_ERR(kbuf))
		return PTR_ERR(kbuf);

	down_read(&g_nnp_pon_rwsem);
	pon = READ_ONCE(g_nnp_pon);
	if (!pon || READ_ONCE(pon->stopping)) {
		ret = -ENODEV;
	} else {
		mutex_lock(&pon->cfg_lock);
		if (nnp_pon_mode_is_epon(pon->pon_mode)) {
			if (count < 18U || count > 1518U ||
			    kbuf[12] != 0x88U || kbuf[13] != 0x09U) {
				ret = -EINVAL;
			} else {
				ret = nnp_idm_q0_xmit_epon_oam(
					pon->core, kbuf, (u16)count, 0U);
				if (!ret) {
					pon->omci_tx_cnt++;
					nnp_pon_uapi_record_cap(
						pon, kbuf, (u16)count,
						2U, true);
				}
			}
		} else {
			ret = nnp_pon_tx_omci_pdu_locked(pon, kbuf, count);
		}
		mutex_unlock(&pon->cfg_lock);
	}
	up_read(&g_nnp_pon_rwsem);

	kfree(kbuf);
	return ret < 0 ? ret : (ssize_t)count;
}

static __poll_t nnp_pon_chr_poll(struct file *file, poll_table *wait)
{
	struct nnp_pon_file_priv *fpriv = file->private_data;
	struct nnp_pon_ctx *pon;
	__poll_t mask = 0;

	down_read(&g_nnp_pon_rwsem);
	pon = READ_ONCE(g_nnp_pon);
	if (!pon || READ_ONCE(pon->stopping)) {
		up_read(&g_nnp_pon_rwsem);
		return EPOLLHUP | EPOLLERR;
	}
	poll_wait(file, &pon->omci_wq, wait);
	if (fpriv) {
		if (fpriv->is_master && READ_ONCE(pon->omci_count) > 0U)
			mask |= EPOLLIN | EPOLLRDNORM;
		if (READ_ONCE(pon->state_seq) != READ_ONCE(fpriv->seen_state_seq))
			mask |= EPOLLPRI;
	}
	if (READ_ONCE(pon->onu_state) == 5U ||
	    nnp_pon_mode_is_epon(READ_ONCE(pon->pon_mode)))
		mask |= EPOLLOUT | EPOLLWRNORM;
	up_read(&g_nnp_pon_rwsem);
	return mask;
}

static void nnp_pon_fill_info(struct nnp_pon_ctx *pon,
			       struct zte_pon_info *info)
{
	unsigned long flags;
	u32 pll_reg = 0U, rx_reg = 0U, ugem_pkts = 0U;
	bool los = nnp_pon_los_detected(pon);
	u8 opsd = pon->opsd_gpio ?
		  ((gpiod_get_value_cansleep(pon->opsd_gpio) > 0) ? 1U : 0U) :
		  0xffU;

	memset(info, 0, sizeof(*info));
	info->abi_version = ZTE_PON_ABI_VERSION;
	if (nnp_pon_serdes_hw_ready(pon)) {
		pll_reg = readl(pon->serdes_base + 0xd0U);
		rx_reg = readl(pon->serdes_base + 0xe4U);
	}
	nnp_pon_read_ugem_tx_cnt(pon, &ugem_pkts);

	spin_lock_irqsave(&pon->lock, flags);
	info->pon_mode = pon->pon_mode;
	info->onu_state = pon->onu_state;
	info->initialized = pon->mac_initialized ? 1U : 0U;
	info->tx_enabled = pon->tx_laser_enabled ? 1U : 0U;
	info->rx_los = los ? 1U : 0U;
	info->pll_locked = (pll_reg & BIT(0)) ? 1U : 0U;
	info->cdr_locked = (rx_reg & BIT(1)) ? 1U : 0U;
	info->ds_synced = (pon->pon_mode == NNP_PON_MODE_GPON) ?
			  (pon->onu_state >= 2U ? 1U : 0U) :
			  (pon->onu_state >= 3U ? 1U : 0U);
	info->keys_derived = pon->ploam_fsm.keys_derived;
	info->omci_mic_verified = pon->omci_mic_verified ? 1U : 0U;
	info->service_ready = pon->service_ready ? 1U : 0U;
	info->loid_auth_status = pon->loid_auth_status;
	info->onu_id = pon->onu_id;
	info->flow_count = pon->flow_count;
	info->eqd = (pon->pon_mode == NNP_PON_MODE_GPON) ?
		    pon->hw_eqd : pon->ploam_fsm.eqd;
	info->state_seq = pon->state_seq;
	info->ploam_rx_cnt = pon->ploam_rx_cnt;
	info->ploam_tx_cnt = pon->ploam_tx_cnt;
	info->omci_rx_cnt = pon->omci_rx_cnt;
	info->omci_tx_cnt = pon->omci_tx_cnt;
	info->omci_fifo_recoveries = pon->omci_fifo_recoveries;
	info->deactivate_cnt = pon->deactivate_cnt;
	info->disable_sn_cnt = pon->disable_sn_cnt;
	info->o5_stall_recoveries = pon->o5_stall_recoveries;
	info->ugem_omcc_tx_pkts = ugem_pkts;
	info->serdes_pll_reg = pll_reg;
	info->serdes_rx_reg = rx_reg;
	info->active_tx_path = pon->active_tx_path;
	info->omci_tx_mode = pon->omci_tx_mode;
	info->omci_ik_mode = pon->omci_ik_mode;
	info->bosa_opsd = opsd;
	memcpy(info->sn, pon->sn_str, sizeof(info->sn));
	memcpy(info->loid, pon->loid_str, sizeof(info->loid));
	memcpy(info->pon_tag, pon->pon_tag8, sizeof(info->pon_tag));
	spin_unlock_irqrestore(&pon->lock, flags);
}

static int nnp_pon_apply_uapi_config(struct nnp_pon_ctx *pon,
				      const struct zte_pon_config *cfg)
{
	unsigned long flags;
	char norm_sn[20];
	u8 sn8[8], regid36[36];
	int err;

	if (cfg->flags & ZTE_PON_CFG_F_SET_CRED) {
		char sn_in[21], reg_in[77];

		memcpy(sn_in, cfg->sn, 20U);
		sn_in[20] = '\0';
		memcpy(reg_in, cfg->regid, 76U);
		reg_in[76] = '\0';

		if (sn_in[0] != '\0') {
			err = nnp_pon_parse_sn(sn_in, norm_sn, sn8);
			if (err)
				return err;
		}
		err = nnp_pon_parse_regid(reg_in, regid36);
		if (err)
			return err;

		spin_lock_irqsave(&pon->lock, flags);
		if (sn_in[0] != '\0') {
			memcpy(pon->sn_str, norm_sn, sizeof(pon->sn_str));
			memcpy(pon->sn8, sn8, sizeof(pon->sn8));
		}
		memcpy(pon->loid_str, cfg->loid, sizeof(pon->loid_str) - 1U);
		pon->loid_str[sizeof(pon->loid_str) - 1U] = '\0';
		memcpy(pon->loid_pwd, cfg->loid_passwd,
		       sizeof(pon->loid_pwd) - 1U);
		pon->loid_pwd[sizeof(pon->loid_pwd) - 1U] = '\0';
		memcpy(pon->regid_str, cfg->regid, sizeof(pon->regid_str) - 1U);
		pon->regid_str[sizeof(pon->regid_str) - 1U] = '\0';
		memcpy(pon->regid36, regid36, sizeof(pon->regid36));
		nnp_pon_ploam_set_credentials(&pon->ploam_fsm, pon->sn8,
					      pon->regid36, pon->pon_tag8);
		(void)nnp_pon_omci_sec_install_ik(
			&pon->omci_sec, pon->ploam_fsm.pri_keys.omci_ik,
			NNP_PON_IK_IMMEDIATE);
		spin_unlock_irqrestore(&pon->lock, flags);
	}

	if (cfg->flags & ZTE_PON_CFG_F_SET_TUNING) {
		if (cfg->omci_ik_mode > ZTE_PON_IK_AFTER_TWO_TX)
			return -EINVAL;
		spin_lock_irqsave(&pon->lock, flags);
		pon->omci_tx_mode = cfg->omci_tx_mode;
		pon->omci_ik_mode = cfg->omci_ik_mode;
		spin_unlock_irqrestore(&pon->lock, flags);
	}

	if (cfg->flags & ZTE_PON_CFG_F_STOP_LASER) {
		nnp_pon_stop_laser(pon);
		return 0;
	}

	if (cfg->flags & (ZTE_PON_CFG_F_SET_MODE |
			  ZTE_PON_CFG_F_FORCE_REINIT |
			  ZTE_PON_CFG_F_REREGISTER)) {
		u8 target = (cfg->flags & ZTE_PON_CFG_F_SET_MODE) ?
			    cfg->pon_mode : pon->pon_mode;
		bool force = !!(cfg->flags & ZTE_PON_CFG_F_FORCE_REINIT);
		bool rereg = !!(cfg->flags & ZTE_PON_CFG_F_REREGISTER);
		bool same_live_mode = pon->mac_initialized && !pon->disabled &&
				      !pon->emergency_stop && !force && !rereg &&
				      target == pon->pon_mode;

		if (!nnp_pon_mode_is_valid(target))
			return -EINVAL;
		pon->disabled = false;
		pon->configured_by_uapi = true;
		if (same_live_mode) {
			if ((cfg->flags & ZTE_PON_CFG_F_SET_CRED) &&
			    (nnp_pon_mode_is_xgmac(pon->pon_mode) ||
			     pon->pon_mode == NNP_PON_MODE_GPON))
				nnp_pon_hw_apply_credentials(pon);
		} else {
			err = nnp_pon_hw_apply_mode(pon, target, force);
			if (err)
				return err;
		}
		nnp_pon_uapi_notify_state(pon);
	} else if ((cfg->flags & ZTE_PON_CFG_F_SET_CRED) &&
		   pon->mac_initialized &&
		   (nnp_pon_mode_is_xgmac(pon->pon_mode) ||
		    pon->pon_mode == NNP_PON_MODE_GPON)) {
		pon->configured_by_uapi = true;
		nnp_pon_hw_apply_credentials(pon);
		nnp_pon_uapi_notify_state(pon);
	}
	return 0;
}

static u8 nnp_pon_first_pbit(u8 pbit_mask)
{
	u8 p;

	if (pbit_mask == 0U || pbit_mask == 0xffU)
		return NNP_PON_PBIT_PRESERVE;
	for (p = 0U; p < 8U; ++p) {
		if (pbit_mask & (1U << p))
			return p;
	}
	return NNP_PON_PBIT_PRESERVE;
}

static int nnp_pon_apply_uapi_datapath(struct nnp_pon_ctx *pon,
					const struct zte_pon_datapath *dp)
{
	struct nnp_pon_vlan_cfg vcfg;
	unsigned long flags;
	u16 primary_gem = 0U;
	bool have_primary = false;
	bool has_uc = false, all_untagged_uc = true;
	unsigned int slot;
	u32 i;
	int err;

	if (dp->count > ZTE_PON_MAX_FLOWS)
		return -EINVAL;

	if (dp->count == 0U) {
		nnp_pon_clear_stale_data_hw(pon);
	} else {
		for (slot = 0U; slot < NNP_PON_MAX_GEMS; ++slot) {
			u16 gid = pon->gems[slot].gem_port_id;
			bool keep = false;

			if (!pon->gems[slot].valid ||
			    gid == pon->omcc_gem_id || gid == pon->onu_id)
				continue;
			for (i = 0U; i < dp->count; ++i) {
				if (dp->flows[i].gem_id == gid) {
					keep = true;
					break;
				}
			}
			if (!keep)
				(void)nnp_pon_provision_gem(
					pon, gid, 0U, 0U, false, false, false);
		}
	}

	memset(&vcfg, 0, sizeof(vcfg));
	vcfg.mode = NNP_PON_VLAN_MODE_PASS;
	vcfg.ani_pbit = NNP_PON_PBIT_PRESERVE;

	for (i = 0U; i < dp->count; ++i) {
		const struct zte_pon_flow *fl = &dp->flows[i];
		u8 tc_slot = 1U;
		u8 qid = 0U;

		if (fl->vlan_act > ZTE_PON_VLAN_PUSH_ANI)
			return -EINVAL;
		if (!fl->multicast) {
			u8 s;

			has_uc = true;
			if (fl->vlan_act != ZTE_PON_VLAN_PASS ||
			    fl->ani_vid != 0U || fl->uni_vid != 0U)
				all_untagged_uc = false;

			u8 free_slot = 0U;

			for (s = 1U; s <= NNP_PON_MAX_UOPC_DATA_TCONTS; ++s) {
				if (pon->ploam_fsm.data_alloc_ids[s - 1U] ==
				    fl->alloc_id ||
				    (pon->tconts[s].valid &&
				     pon->tconts[s].alloc_id == fl->alloc_id)) {
					tc_slot = s;
					free_slot = s;
					break;
				}
				if (!free_slot && !pon->tconts[s].valid)
					free_slot = s;
			}
			if (free_slot)
				tc_slot = free_slot;
			if (fl->alloc_id >= 256U) {
				err = nnp_pon_provision_tcont(
					pon, tc_slot, fl->alloc_id, true);
				if (err)
					return err;
			}
			qid = nnp_pon_first_pbit(fl->pbit_mask);
			if (qid > 7U)
				qid = 0U;
			err = nnp_pon_provision_gem(
				pon, fl->gem_id, tc_slot, qid,
				true, true, fl->aes_enable != 0U);
			if (err)
				return err;
			if (!have_primary && fl->gem_id != pon->omcc_gem_id) {
				primary_gem = fl->gem_id;
				have_primary = true;
			}

			if (vcfg.mode == NNP_PON_VLAN_MODE_PASS &&
			    fl->vlan_act != ZTE_PON_VLAN_PASS &&
			    fl->ani_vid >= 1U && fl->ani_vid <= 4094U) {
				vcfg.mode = fl->vlan_act;
				vcfg.ani_vid = fl->ani_vid;
				vcfg.uni_vid = (fl->uni_vid >= 1U &&
						fl->uni_vid <= 4094U) ?
					       fl->uni_vid : fl->ani_vid;
				vcfg.ani_pbit = nnp_pon_first_pbit(
					fl->pbit_mask);
				if (nnp_pon_validate_vlan_cfg(&vcfg) != 0)
					vcfg.mode = NNP_PON_VLAN_MODE_PASS;
			}
		} else {
			err = nnp_pon_provision_gem(
				pon, fl->gem_id, 0U, 0U, true, false, false);
			if (err)
				return err;
		}
	}

	nnp_pon_hw_finish_datapath(pon, primary_gem, have_primary);

	spin_lock_irqsave(&pon->lock, flags);
	pon->flow_count = (u16)dp->count;
	memcpy(pon->uapi_flows, dp->flows,
	       dp->count * sizeof(struct zte_pon_flow));
	pon->vlan_cfg = vcfg;
	pon->untagged_bridge_pass = has_uc && all_untagged_uc &&
				    pon->ndev &&
				    netif_is_bridge_port(pon->ndev);
	pon->core->pon_has_vlan_rewrite =
		!pon->untagged_bridge_pass &&
		(vcfg.mode != NNP_PON_VLAN_MODE_PASS);
	pon->service_ready = (dp->service_ready != 0U);
	if (!pon->service_ready && dp->count == 0U) {
		pon->data_tx_enabled = false;
		pon->active_data_meta4 = NNP_PON_TX_IDLE_META4;
	}
	spin_unlock_irqrestore(&pon->lock, flags);

	nnp_pon_sync_carrier(pon);
	nnp_pon_uapi_notify_state(pon);
	return 0;
}

static long nnp_pon_chr_ioctl(struct file *file, unsigned int cmd,
			       unsigned long arg)
{
	struct nnp_pon_file_priv *fpriv = file->private_data;
	void __user *uarg = (void __user *)arg;
	struct nnp_pon_ctx *pon;
	long ret = 0;

	down_read(&g_nnp_pon_rwsem);
	pon = READ_ONCE(g_nnp_pon);
	if (!pon || READ_ONCE(pon->stopping)) {
		up_read(&g_nnp_pon_rwsem);
		return -ENODEV;
	}

	switch (cmd) {
	case ZTE_PON_IOC_GET_INFO: {
		struct zte_pon_info *info = kzalloc(sizeof(*info), GFP_KERNEL);

		if (!info) {
			ret = -ENOMEM;
			break;
		}
		nnp_pon_fill_info(pon, info);
		if (fpriv)
			WRITE_ONCE(fpriv->seen_state_seq, info->state_seq);
		if (copy_to_user(uarg, info, sizeof(*info)))
			ret = -EFAULT;
		kfree(info);
		break;
	}

	case ZTE_PON_IOC_SET_CONFIG: {
		struct zte_pon_config *cfg;

		if (!capable(CAP_NET_ADMIN)) {
			ret = -EPERM;
			break;
		}
		cfg = memdup_user(uarg, sizeof(*cfg));
		if (IS_ERR(cfg)) {
			ret = PTR_ERR(cfg);
			break;
		}
		mutex_lock(&pon->cfg_lock);
		ret = nnp_pon_apply_uapi_config(pon, cfg);
		mutex_unlock(&pon->cfg_lock);
		memzero_explicit(cfg, sizeof(*cfg));
		kfree(cfg);
		break;
	}

	case ZTE_PON_IOC_SET_MSK: {
		struct zte_pon_msk msk;
		struct nnp_pon_itu_keys *dk;
		unsigned long flags;

		if (!capable(CAP_NET_ADMIN)) {
			ret = -EPERM;
			break;
		}
		if (copy_from_user(&msk, uarg, sizeof(msk))) {
			ret = -EFAULT;
			break;
		}
		if (msk.ik_mode > ZTE_PON_IK_AFTER_TWO_TX) {
			memzero_explicit(&msk, sizeof(msk));
			ret = -EINVAL;
			break;
		}
		dk = kzalloc(sizeof(*dk), GFP_KERNEL);
		if (!dk) {
			memzero_explicit(&msk, sizeof(msk));
			ret = -ENOMEM;
			break;
		}
		mutex_lock(&pon->cfg_lock);
		spin_lock_irqsave(&pon->lock, flags);
		nnp_pon_derive_keys_from_msk(msk.msk, pon->sn8,
					     pon->pon_tag8, dk);
		pon->ploam_fsm.pri_keys = *dk;
		pon->ploam_fsm.keys_derived = 1U;
		pon->ploam_fsm.msk_locked = 1U;
		ret = nnp_pon_omci_sec_install_ik(&pon->omci_sec, dk->omci_ik,
						  msk.ik_mode);
		spin_unlock_irqrestore(&pon->lock, flags);
		mutex_unlock(&pon->cfg_lock);
		memzero_explicit(dk, sizeof(*dk));
		kfree(dk);
		memzero_explicit(&msk, sizeof(msk));
		break;
	}

	case ZTE_PON_IOC_SET_DATAPATH: {
		struct zte_pon_datapath *dp;

		if (!capable(CAP_NET_ADMIN)) {
			ret = -EPERM;
			break;
		}
		dp = memdup_user(uarg, sizeof(*dp));
		if (IS_ERR(dp)) {
			ret = PTR_ERR(dp);
			break;
		}
		mutex_lock(&pon->cfg_lock);
		ret = nnp_pon_apply_uapi_datapath(pon, dp);
		mutex_unlock(&pon->cfg_lock);
		kfree(dp);
		break;
	}

	case ZTE_PON_IOC_SET_AUTH_STATE: {
		u32 st = 0U;

		if (!capable(CAP_NET_ADMIN)) {
			ret = -EPERM;
			break;
		}
		if (copy_from_user(&st, uarg, sizeof(st))) {
			ret = -EFAULT;
			break;
		}
		WRITE_ONCE(pon->loid_auth_status, (u8)(st & 0xffU));
		nnp_pon_uapi_notify_state(pon);
		break;
	}

	case ZTE_PON_IOC_GET_OMCI_CAP: {
		struct zte_pon_omci_cap *cap;
		unsigned long flags;
		u32 i, start;

		cap = kzalloc(sizeof(*cap), GFP_KERNEL);
		if (!cap) {
			ret = -ENOMEM;
			break;
		}
		spin_lock_irqsave(&pon->cap_lock, flags);
		cap->total_captured = pon->cap_total;
		cap->count = pon->cap_count;
		start = (pon->cap_head + ZTE_PON_OMCI_CAP_RING_SIZE -
			 pon->cap_count) % ZTE_PON_OMCI_CAP_RING_SIZE;
		for (i = 0U; i < pon->cap_count; ++i)
			cap->entries[i] =
				pon->cap_ring[(start + i) %
					      ZTE_PON_OMCI_CAP_RING_SIZE];
		spin_unlock_irqrestore(&pon->cap_lock, flags);
		if (copy_to_user(uarg, cap, sizeof(*cap)))
			ret = -EFAULT;
		kfree(cap);
		break;
	}

	case ZTE_PON_IOC_GET_DIAG_SNAP: {
		struct zte_pon_diag_snap *snap;

		snap = kzalloc(sizeof(*snap), GFP_KERNEL);
		if (!snap) {
			ret = -ENOMEM;
			break;
		}
		snap->version = ZTE_PON_DIAG_SNAP_VERSION;
		snap->flags = (pon->core && pon->core->hw_ready ? BIT(0) : 0U) |
			      (pon->mac_initialized ? BIT(1) : 0U) |
			      (pon->core && pon->core->is_zx279132 ? BIT(2) : 0U);
		snap->irq_cnt = pon->irq_cnt;
		snap->omci_tx_packets = pon->omci_tx_cnt;
		snap->flow_count = pon->flow_count;
		snap->scalar_count = ZTE_PON_DIAG_SCALAR_COUNT;
		if (pon->pon_base) {
			snap->scalars[0] = readl(pon->pon_base + NNP_PON_TOP_MAC_MODE);
			snap->scalars[1] = readl(pon->pon_base + NNP_PON_TOP_INT_MASK);
		}
		if (copy_to_user(uarg, snap, sizeof(*snap)))
			ret = -EFAULT;
		kfree(snap);
		break;
	}

	case ZTE_PON_IOC_GET_L2BR: {
		struct zte_pon_l2br_status *st;
		struct nnp_kmod_priv *vpriv =
			pon->core ? nnp_from_base(pon->core) : NULL;
		u32 k;

		st = kzalloc(sizeof(*st), GFP_KERNEL);
		if (!st) {
			ret = -ENOMEM;
			break;
		}
		st->version = ZTE_PON_L2BR_STATUS_VERSION;
		st->active_wan_port = pon->core ? pon->core->pon_hw_port : 6U;
		for (k = 0U; k < ZTE_PON_MAX_L2BR_SLOTS; ++k) {
			st->slots[k].tx_mon_slot = -1;
			st->slots[k].rx_mon_slot = -1;
		}
		if (vpriv && vpriv->v2_drv && vpriv->v2_drv->fw_loaded) {
			int br_ifidx = READ_ONCE(vpriv->l2_br_ifindex);
			u16 active_fdb = 0U;
			u8 lan_mask = 0U;
			size_t pos = 0U;

			mutex_lock(&vpriv->base.datapath_lock);
			for (k = 0U; k < ARRAY_SIZE(vpriv->l2_fdb_shadow); ++k) {
				if (vpriv->l2_fdb_shadow[k].active)
					active_fdb++;
			}
			st->ppu_armed = 1U;
			st->vid_key_active = 1U;
			st->fdb_cache_used = active_fdb;
			st->fdb_hw_programmed =
				(u16)min_t(u32, vpriv->v2_drv->l2_fdb_installed,
					   65535U);
			if (br_ifidx > 0) {
				struct net_device *br;
				u32 gi;

				st->active_count = 1U;
				st->slots[0].active = 1U;
				st->slots[0].fdb_learned = active_fdb;
				st->slots[0].fdb_hw_active =
					st->fdb_hw_programmed;
				rcu_read_lock();
				br = dev_get_by_index_rcu(&init_net, br_ifidx);
				if (br) {
					strscpy(st->slots[0].br_name, br->name,
						sizeof(st->slots[0].br_name));
					st->slots[0].vlan_filtered =
						br_vlan_enabled(br) ? 1U : 0U;
				}
				if (vpriv->base.pon_ndev)
					strscpy(st->slots[0].pon_ifname,
						vpriv->base.pon_ndev->name,
						sizeof(st->slots[0].pon_ifname));
				for (gi = 0U; gi < vpriv->base.ge_port_count; ++gi) {
					struct net_device *gdev =
						vpriv->base.ge_ports[gi].ndev;
					u8 hp = vpriv->base.ge_ports[gi].hw_port;

					if (!vpriv->base.ge_ports[gi].active ||
					    !gdev || !netif_is_bridge_port(gdev))
						continue;
					if (hp < 8U)
						lan_mask |= (u8)BIT(hp);
					pos += scnprintf(
						st->slots[0].lan_ports + pos,
						sizeof(st->slots[0].lan_ports) - pos,
						"%s%s", pos ? "," : "",
						gdev->name);
				}
				rcu_read_unlock();
				st->slots[0].lan_port_mask = lan_mask;
			}
			mutex_unlock(&vpriv->base.datapath_lock);
		}
		if (pon->pon_base && pon->mac_initialized) {
			st->pon_sta_tx_pkts = readl(pon->pon_base + 0x140184U);
			st->pon_sta_rx_pkts = readl(pon->pon_base + 0x140360U);
		}
		if (copy_to_user(uarg, st, sizeof(*st)))
			ret = -EFAULT;
		kfree(st);
		break;
	}

	case ZTE_PON_IOC_SET_EPON_CHURNING: {
		struct zte_pon_epon_churning ch;

		if (!capable(CAP_NET_ADMIN)) {
			ret = -EPERM;
			break;
		}
		if (copy_from_user(&ch, uarg, sizeof(ch))) {
			ret = -EFAULT;
			break;
		}
		if (!nnp_pon_mode_is_epon(pon->pon_mode)) {
			ret = -EOPNOTSUPP;
		} else if (ch.llid_idx > 7U || ch.key_idx > 1U ||
			   (ch.key_len != 3U && ch.key_len != 9U &&
			    ch.key_len != 16U)) {
			ret = -EINVAL;
		} else {
			pon->epon_churning_active = true;
			pon->epon_churning_key_idx = ch.key_idx;
			pon->epon_churning_keys_set++;
		}
		memzero_explicit(&ch, sizeof(ch));
		break;
	}

	case ZTE_PON_IOC_SET_EPON_CTRL: {
		struct zte_pon_epon_ctrl ctrl;

		if (!capable(CAP_NET_ADMIN)) {
			ret = -EPERM;
			break;
		}
		if (copy_from_user(&ctrl, uarg, sizeof(ctrl))) {
			ret = -EFAULT;
			break;
		}
		if (!nnp_pon_mode_is_epon(pon->pon_mode)) {
			ret = -EOPNOTSUPP;
			break;
		}
		if (ctrl.flags & ZTE_PON_EPON_CTRL_F_FEC_TX)
			pon->epon_fec_tx_en = !!ctrl.fec_tx;
		if (ctrl.flags & ZTE_PON_EPON_CTRL_F_FEC_RX)
			pon->epon_fec_rx_en = !!ctrl.fec_rx;
		if (ctrl.flags & ZTE_PON_EPON_CTRL_F_WAN_EN) {
			pon->service_ready = !!ctrl.wan_en;
			nnp_pon_sync_carrier(pon);
		}
		break;
	}

	case ZTE_PON_IOC_GET_EPON_INFO: {
		struct zte_pon_epon_info *ei;

		ei = kzalloc(sizeof(*ei), GFP_KERNEL);
		if (!ei) {
			ret = -ENOMEM;
			break;
		}
		ei->version = ZTE_PON_EPON_INFO_VERSION;
		ei->pon_mode = pon->pon_mode;
		ei->assigned_llid = pon->onu_id;
		ei->registered = (pon->onu_id < 0xfffeU) ? 1U : 0U;
		ei->fec_rx_en = pon->epon_fec_rx_en ? 1U : 0U;
		ei->fec_tx_en = pon->epon_fec_tx_en ? 1U : 0U;
		ei->churning_active = pon->epon_churning_active ? 1U : 0U;
		ei->churning_key_idx = pon->epon_churning_key_idx;
		ei->churning_keys_set = pon->epon_churning_keys_set;
		if (pon->ndev)
			memcpy(ei->mac_addr, pon->ndev->dev_addr, ETH_ALEN);
		if (pon->core) {
			ei->rx_oam_cnt = (u32)pon->core->rx_epon_oam_frames;
			ei->tx_oam_cnt = (u32)pon->core->tx_q0_oam_frames;
		}
		if (copy_to_user(uarg, ei, sizeof(*ei)))
			ret = -EFAULT;
		kfree(ei);
		break;
	}

	case ZTE_PON_IOC_GET_PEERS: {
		struct zte_pon_peers *peers;

		peers = kzalloc(sizeof(*peers), GFP_KERNEL);
		if (!peers) {
			ret = -ENOMEM;
			break;
		}
		peers->epoch = 1ULL;
		peers->now_ns = ktime_get_boottime_ns();
		peers->count = 0U;
		if (copy_to_user(uarg, peers, sizeof(*peers)))
			ret = -EFAULT;
		kfree(peers);
		break;
	}

	case ZTE_PON_IOC_CLEAR_PEERS:
		if (!capable(CAP_NET_ADMIN))
			ret = -EPERM;
		break;

	default:
		ret = -ENOTTY;
		break;
	}

	up_read(&g_nnp_pon_rwsem);
	return ret;
}

static const struct file_operations nnp_pon_misc_fops = {
	.owner		= THIS_MODULE,
	.open		= nnp_pon_chr_open,
	.release	= nnp_pon_chr_release,
	.read		= nnp_pon_chr_read,
	.write		= nnp_pon_chr_write,
	.poll		= nnp_pon_chr_poll,
	.unlocked_ioctl	= nnp_pon_chr_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
};

int nnp_pon_uapi_register(struct nnp_pon_ctx *pon)
{
	int ret;

	if (!pon)
		return -EINVAL;
	pon->miscdev.minor = MISC_DYNAMIC_MINOR;
	pon->miscdev.name = "zte-pon";
	pon->miscdev.fops = &nnp_pon_misc_fops;
	pon->miscdev.parent = pon->dev;

	down_write(&g_nnp_pon_rwsem);
	WRITE_ONCE(g_nnp_pon, pon);
	up_write(&g_nnp_pon_rwsem);

	ret = misc_register(&pon->miscdev);
	if (ret) {
		down_write(&g_nnp_pon_rwsem);
		if (g_nnp_pon == pon)
			WRITE_ONCE(g_nnp_pon, NULL);
		up_write(&g_nnp_pon_rwsem);
		return ret;
	}
	pon->misc_registered = true;
	return 0;
}

void nnp_pon_uapi_unregister(struct nnp_pon_ctx *pon)
{
	if (!pon)
		return;
	WRITE_ONCE(pon->stopping, true);
	wake_up_interruptible(&pon->omci_wq);

	if (pon->misc_registered) {
		misc_deregister(&pon->miscdev);
		pon->misc_registered = false;
	}
	down_write(&g_nnp_pon_rwsem);
	if (g_nnp_pon == pon)
		WRITE_ONCE(g_nnp_pon, NULL);
	up_write(&g_nnp_pon_rwsem);
}
