// SPDX-License-Identifier: GPL-2.0-only
/*
 * ZWRT Optional Level-2 Wi-Fi WOE Adapter for MediaTek MT76 (`zte-npu-woe-mt76.ko`)
 *
 * Binds exclusively through `zte-npu-native.ko` exported `zte_npu_ext_api.h`
 * callbacks with zero dependency on `patches-7.3/` or out-of-tree mt76 patches.
 */

#define pr_fmt(fmt) "zte-npu-woe-mt76: " fmt

#include <linux/atomic.h>
#include <linux/debugfs.h>
#include <linux/device.h>
#include <linux/etherdevice.h>
#include <linux/fs.h>
#include <linux/hex.h>
#include <linux/if.h>
#include <linux/if_arp.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/notifier.h>
#include <linux/rtnetlink.h>
#include <linux/seq_file.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/workqueue.h>
#include <net/net_namespace.h>
#include <zte/zte_npu_ext_api.h>

#define MT76_WOE_MAX_VPORTS	32U
#define MT76_WOE_MAX_STAS	256U
#define MT76_WOE_BA_QUEUE_LEN	16U
#define MT76_WOE_DEFAULT_BA_WIN	64U
#define MT76_WOE_PARENT_HOPS	6U

struct mt76_woe_vport {
	bool active;
	int ifindex;
	u8 bss_idx;
	u8 band_idx;
	char ifname[IFNAMSIZ];
};

struct mt76_woe_sta {
	bool active;
	struct zte_npu_woe_sta_cfg cfg;
};

struct mt76_woe_ba_event {
	u8 mac[ETH_ALEN];
	u8 tid;
	u16 ssn;
};

struct mt76_woe_state {
	atomic_t registered;
	atomic_t tearing_down;
	atomic64_t rx_punts;
	atomic64_t rx_drops;
	atomic64_t addba_punts;
	atomic64_t addba_updates;
	atomic64_t addba_overflows;

	struct dentry *dbg_dir;
	struct work_struct ba_work;
	struct mt76_woe_ba_event ba_ring[MT76_WOE_BA_QUEUE_LEN];
	u32 ba_head;
	u32 ba_tail;

	struct mt76_woe_vport vports[MT76_WOE_MAX_VPORTS];
	struct mt76_woe_sta stas[MT76_WOE_MAX_STAS];
};

static DEFINE_MUTEX(mt76_woe_lock);
static DEFINE_SPINLOCK(mt76_ba_lock);
static struct mt76_woe_state mt76_woe;
static bool enable_woe = true;

static int mt76_param_set_enable_woe(const char *val, const struct kernel_param *kp)
{
	bool new_val;
	int ret;

	if (!val)
		val = "1";

	ret = kstrtobool(val, &new_val);
	if (ret)
		return ret;

	mutex_lock(&mt76_woe_lock);
	if (atomic_read(&mt76_woe.registered) && !atomic_read(&mt76_woe.tearing_down)) {
		ret = zte_npu_woe_set_enable(new_val);
		if (ret) {
			mutex_unlock(&mt76_woe_lock);
			return ret;
		}
	}
	*(bool *)kp->arg = new_val;
	mutex_unlock(&mt76_woe_lock);

	return 0;
}

static const struct kernel_param_ops mt76_enable_woe_ops = {
	.set = mt76_param_set_enable_woe,
	.get = param_get_bool,
};
module_param_cb(enable_woe, &mt76_enable_woe_ops, &enable_woe, 0644);
MODULE_PARM_DESC(enable_woe, "Enable NPU Wi-Fi WOE SDT 0 gate on load (default: 1)");

static bool mt76_is_wlan_netdev(const struct net_device *dev)
{
	const struct device *p;
	bool is_wlan = false;
	u32 depth;

	if (!dev || dev_net(dev) != &init_net)
		return false;
	if ((dev->flags & IFF_LOOPBACK) || dev->type != ARPHRD_ETHER)
		return false;

	if (dev->dev.type && dev->dev.type->name &&
	    strcmp(dev->dev.type->name, "wlan") == 0)
		is_wlan = true;
#if IS_ENABLED(CONFIG_CFG80211_HEADERS)
	if (dev->ieee80211_ptr)
		is_wlan = true;
#endif
	if (!is_wlan)
		return false;

	for (p = dev->dev.parent, depth = 0; p && depth < MT76_WOE_PARENT_HOPS;
	     p = p->parent, depth++) {
		const char *drv = dev_driver_string(p);

		if (drv && (strncmp(drv, "mt76", 4) == 0 ||
			    strncmp(drv, "mt79", 4) == 0))
			return true;
	}

	return false;
}

static u8 mt76_derive_band_idx(const struct net_device *dev)
{
	const char *s = NULL;
	unsigned int idx = 0;

	if (strncmp(dev->name, "phy", 3) == 0)
		s = dev->name + 3;
	else if (strncmp(dev->name, "wlan", 4) == 0)
		s = dev->name + 4;

	if (s && *s >= '0' && *s <= '9') {
		while (*s >= '0' && *s <= '9') {
			idx = idx * 10U + (unsigned int)(*s - '0');
			if (idx >= 4U)
				break;
			s++;
		}
	}

	return (u8)(idx & 0x3U);
}

static int mt76_vport_find_locked(int ifindex)
{
	u32 i;

	for (i = 0; i < MT76_WOE_MAX_VPORTS; i++) {
		if (mt76_woe.vports[i].active &&
		    mt76_woe.vports[i].ifindex == ifindex)
			return (int)i;
	}
	return -1;
}

static int mt76_vport_bind_locked(struct net_device *dev)
{
	u32 slot = MT76_WOE_MAX_VPORTS;
	u8 band_idx;
	u8 bss_idx;
	u32 i;
	int ret;

	if (mt76_vport_find_locked(dev->ifindex) >= 0)
		return 0;

	for (i = 0; i < MT76_WOE_MAX_VPORTS; i++) {
		if (!mt76_woe.vports[i].active) {
			slot = i;
			break;
		}
	}
	if (slot >= MT76_WOE_MAX_VPORTS) {
		pr_warn("vport table full (%u), skipping %s\n",
			MT76_WOE_MAX_VPORTS, dev->name);
		return -ENOSPC;
	}

	bss_idx = (u8)slot;
	band_idx = mt76_derive_band_idx(dev);
	ret = zte_npu_woe_vport_add(dev, bss_idx, band_idx);
	if (ret) {
		pr_warn("vport_add failed for %s (bss=%u band=%u): %d\n",
			dev->name, bss_idx, band_idx, ret);
		return ret;
	}

	mt76_woe.vports[slot].active = true;
	mt76_woe.vports[slot].ifindex = dev->ifindex;
	mt76_woe.vports[slot].bss_idx = bss_idx;
	mt76_woe.vports[slot].band_idx = band_idx;
	strscpy(mt76_woe.vports[slot].ifname, dev->name,
		sizeof(mt76_woe.vports[slot].ifname));

	pr_info("bound MT76 vport %s (ifindex=%d bss=%u band=%u)\n",
		dev->name, dev->ifindex, bss_idx, band_idx);
	return 0;
}

static void mt76_vport_unbind_locked(struct net_device *dev)
{
	int idx = mt76_vport_find_locked(dev->ifindex);
	int ret;

	if (idx < 0)
		return;

	ret = zte_npu_woe_vport_del(dev);
	if (ret)
		pr_warn("vport_del failed for %s: %d\n", dev->name, ret);
	else
		pr_info("unbound MT76 vport %s (bss=%u band=%u)\n",
			dev->name, mt76_woe.vports[idx].bss_idx,
			mt76_woe.vports[idx].band_idx);

	memset(&mt76_woe.vports[idx], 0, sizeof(mt76_woe.vports[idx]));
}

static int mt76_sta_find_locked(const u8 mac[ETH_ALEN])
{
	u32 i;

	for (i = 0; i < MT76_WOE_MAX_STAS; i++) {
		if (mt76_woe.stas[i].active &&
		    ether_addr_equal(mt76_woe.stas[i].cfg.mac, mac))
			return (int)i;
	}
	return -1;
}

static int mt76_sta_add_locked(const struct zte_npu_woe_sta_cfg *cfg)
{
	int idx;
	u32 i;
	int ret;

	if (!cfg || is_zero_ether_addr(cfg->mac))
		return -EINVAL;

	idx = mt76_sta_find_locked(cfg->mac);
	if (idx < 0) {
		for (i = 0; i < MT76_WOE_MAX_STAS; i++) {
			if (!mt76_woe.stas[i].active) {
				idx = (int)i;
				break;
			}
		}
		if (idx < 0)
			return -ENOSPC;
	}

	ret = zte_npu_woe_sta_add(cfg);
	if (ret)
		return ret;

	mt76_woe.stas[idx].active = true;
	mt76_woe.stas[idx].cfg = *cfg;
	return 0;
}

static int mt76_sta_del_locked(const u8 mac[ETH_ALEN])
{
	int idx;
	int ret;

	if (!mac || is_zero_ether_addr(mac))
		return -EINVAL;

	ret = zte_npu_woe_sta_del(mac);
	idx = mt76_sta_find_locked(mac);
	if (idx >= 0)
		memset(&mt76_woe.stas[idx], 0, sizeof(mt76_woe.stas[idx]));

	return ret;
}

static int mt76_woe_rx_punt_cb(struct sk_buff *skb, u8 cpu_q, u32 meta3, void *ctx)
{
	struct mt76_woe_state *st = ctx;

	if (unlikely(!skb))
		return -EINVAL;

	if (st)
		atomic64_inc(&st->rx_punts);

	if (unlikely(!skb->dev)) {
		if (st)
			atomic64_inc(&st->rx_drops);
		kfree_skb(skb);
		return -ENODEV;
	}

	if (netif_rx(skb) != NET_RX_SUCCESS && st)
		atomic64_inc(&st->rx_drops);

	return 0;
}

static int mt76_woe_addba_punt_cb(const u8 mac[6], u8 tid, u16 ssn, void *ctx)
{
	struct mt76_woe_state *st = ctx;
	unsigned long flags;
	u32 next_head;

	if (unlikely(!mac || !st))
		return -EINVAL;

	atomic64_inc(&st->addba_punts);
	if (atomic_read(&st->tearing_down))
		return 0;

	spin_lock_irqsave(&mt76_ba_lock, flags);
	next_head = (st->ba_head + 1U) % MT76_WOE_BA_QUEUE_LEN;
	if (next_head == st->ba_tail) {
		atomic64_inc(&st->addba_overflows);
		spin_unlock_irqrestore(&mt76_ba_lock, flags);
		return -ENOSPC;
	}
	ether_addr_copy(st->ba_ring[st->ba_head].mac, mac);
	st->ba_ring[st->ba_head].tid = tid;
	st->ba_ring[st->ba_head].ssn = ssn;
	st->ba_head = next_head;
	spin_unlock_irqrestore(&mt76_ba_lock, flags);

	schedule_work(&st->ba_work);
	return 0;
}

static void mt76_ba_work_fn(struct work_struct *work)
{
	struct mt76_woe_state *st = container_of(work, struct mt76_woe_state, ba_work);

	for (;;) {
		struct mt76_woe_ba_event ev;
		unsigned long flags;
		int idx;
		u16 win_size;
		u16 sta_idx;
		int ret;

		if (atomic_read(&st->tearing_down))
			return;

		spin_lock_irqsave(&mt76_ba_lock, flags);
		if (st->ba_tail == st->ba_head) {
			spin_unlock_irqrestore(&mt76_ba_lock, flags);
			return;
		}
		ev = st->ba_ring[st->ba_tail];
		st->ba_tail = (st->ba_tail + 1U) % MT76_WOE_BA_QUEUE_LEN;
		spin_unlock_irqrestore(&mt76_ba_lock, flags);

		mutex_lock(&mt76_woe_lock);
		if (atomic_read(&st->tearing_down)) {
			mutex_unlock(&mt76_woe_lock);
			return;
		}

		idx = mt76_sta_find_locked(ev.mac);
		if (idx >= 0) {
			sta_idx = st->stas[idx].cfg.wcid;
			win_size = st->stas[idx].cfg.win_size ?
				   st->stas[idx].cfg.win_size : MT76_WOE_DEFAULT_BA_WIN;
			st->stas[idx].cfg.tid = ev.tid;
			st->stas[idx].cfg.ssn = ev.ssn;
			ret = zte_npu_woe_sta_ba_update(sta_idx, ev.tid, ev.ssn, win_size);
			if (!ret)
				atomic64_inc(&st->addba_updates);
			else
				pr_debug("sta_ba_update failed for %pM (wcid=%u tid=%u): %d\n",
					 ev.mac, sta_idx, ev.tid, ret);
		}
		mutex_unlock(&mt76_woe_lock);
	}
}

static const struct zte_npu_woe_ops mt76_woe_ops = {
	.name = "zte-npu-woe-mt76",
	.rx_punt_cb = mt76_woe_rx_punt_cb,
	.addba_punt_cb = mt76_woe_addba_punt_cb,
	.ctx = &mt76_woe,
};

static int mt76_netdev_event(struct notifier_block *nb, unsigned long event, void *ptr)
{
	struct net_device *dev = netdev_notifier_info_to_dev(ptr);
	int idx;

	if (!dev || dev_net(dev) != &init_net)
		return NOTIFY_DONE;

	mutex_lock(&mt76_woe_lock);
	if (atomic_read(&mt76_woe.tearing_down)) {
		mutex_unlock(&mt76_woe_lock);
		return NOTIFY_DONE;
	}

	switch (event) {
	case NETDEV_REGISTER:
		if (mt76_is_wlan_netdev(dev))
			mt76_vport_bind_locked(dev);
		break;
	case NETDEV_CHANGENAME:
		idx = mt76_vport_find_locked(dev->ifindex);
		if (idx >= 0)
			strscpy(mt76_woe.vports[idx].ifname, dev->name,
				sizeof(mt76_woe.vports[idx].ifname));
		else if (mt76_is_wlan_netdev(dev))
			mt76_vport_bind_locked(dev);
		break;
	case NETDEV_UNREGISTER:
		mt76_vport_unbind_locked(dev);
		break;
	default:
		break;
	}

	mutex_unlock(&mt76_woe_lock);
	return NOTIFY_DONE;
}

static struct notifier_block mt76_netdev_nb = {
	.notifier_call = mt76_netdev_event,
};

static int mt76_status_show(struct seq_file *m, void *v)
{
	u32 vport_cnt = 0;
	u32 sta_cnt = 0;
	u32 i;

	mutex_lock(&mt76_woe_lock);
	for (i = 0; i < MT76_WOE_MAX_VPORTS; i++)
		if (mt76_woe.vports[i].active)
			vport_cnt++;
	for (i = 0; i < MT76_WOE_MAX_STAS; i++)
		if (mt76_woe.stas[i].active)
			sta_cnt++;

	seq_printf(m, "driver: zte-npu-woe-mt76\n");
	seq_printf(m, "registered: %d\n", atomic_read(&mt76_woe.registered));
	seq_printf(m, "enable_woe: %d\n", enable_woe ? 1 : 0);
	seq_printf(m, "rx_punts: %lld\n", (long long)atomic64_read(&mt76_woe.rx_punts));
	seq_printf(m, "rx_drops: %lld\n", (long long)atomic64_read(&mt76_woe.rx_drops));
	seq_printf(m, "addba_punts: %lld\n", (long long)atomic64_read(&mt76_woe.addba_punts));
	seq_printf(m, "addba_updates: %lld\n", (long long)atomic64_read(&mt76_woe.addba_updates));
	seq_printf(m, "addba_overflows: %lld\n", (long long)atomic64_read(&mt76_woe.addba_overflows));
	seq_printf(m, "vports: %u\n", vport_cnt);
	for (i = 0; i < MT76_WOE_MAX_VPORTS; i++) {
		if (!mt76_woe.vports[i].active)
			continue;
		seq_printf(m, "  vport[%u]: dev=%s ifindex=%d bss=%u band=%u\n",
			   i, mt76_woe.vports[i].ifname,
			   mt76_woe.vports[i].ifindex,
			   mt76_woe.vports[i].bss_idx,
			   mt76_woe.vports[i].band_idx);
	}
	seq_printf(m, "stas: %u\n", sta_cnt);
	for (i = 0; i < MT76_WOE_MAX_STAS; i++) {
		const struct zte_npu_woe_sta_cfg *c;

		if (!mt76_woe.stas[i].active)
			continue;
		c = &mt76_woe.stas[i].cfg;
		seq_printf(m, "  sta[%u]: mac=%pM wcid=%u bss=%u band=%u tid=%u ssn=%u win=%u plcr=%u flags=0x%x\n",
			   i, c->mac, c->wcid, c->bss_idx, c->band_idx,
			   c->tid, c->ssn, c->win_size, c->dl_plcr_idx, c->flags);
	}
	mutex_unlock(&mt76_woe_lock);

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(mt76_status);

static ssize_t mt76_ctl_write(struct file *file, const char __user *ubuf,
			      size_t count, loff_t *ppos)
{
	char buf[128];
	char mac_str[24];
	char *cmd;
	ssize_t n;
	int ret = -EINVAL;

	if (*ppos != 0 || count == 0 || count >= sizeof(buf))
		return -EINVAL;

	n = simple_write_to_buffer(buf, sizeof(buf) - 1, ppos, ubuf, count);
	if (n < 0)
		return n;
	buf[n] = '\0';
	cmd = strim(buf);

	mutex_lock(&mt76_woe_lock);
	if (atomic_read(&mt76_woe.tearing_down)) {
		mutex_unlock(&mt76_woe_lock);
		return -ENODEV;
	}

	if (strncmp(cmd, "enable ", 7) == 0) {
		unsigned int en = 0;

		if (sscanf(cmd + 7, "%u", &en) == 1) {
			ret = zte_npu_woe_set_enable(en != 0);
			if (!ret)
				enable_woe = (en != 0);
		}
	} else if (strncmp(cmd, "sta_add ", 8) == 0) {
		struct zte_npu_woe_sta_cfg cfg;
		unsigned int wcid = 0, bss = 0, band = 0, tid = 0;
		unsigned int ssn = 0, win = MT76_WOE_DEFAULT_BA_WIN;
		unsigned int plcr = 0, flags = 0;
		int fields;

		memset(&cfg, 0, sizeof(cfg));
		fields = sscanf(cmd + 8, "%23s %u %u %u %u %u %u %u %u",
				mac_str, &wcid, &bss, &band, &tid,
				&ssn, &win, &plcr, &flags);
		if (fields >= 5 && mac_pton(mac_str, cfg.mac) &&
		    wcid <= 0xffffU && bss <= 0xffU && band <= 0xffU &&
		    tid <= 15U && ssn <= 0xffffU && win <= 0xffffU &&
		    plcr <= 0xffffU && flags <= 0xffU) {
			cfg.wcid = (u16)wcid;
			cfg.bss_idx = (u8)bss;
			cfg.band_idx = (u8)band;
			cfg.tid = (u8)tid;
			cfg.ssn = (u16)ssn;
			cfg.win_size = (u16)win;
			cfg.dl_plcr_idx = (u16)plcr;
			cfg.flags = (u8)flags;
			ret = mt76_sta_add_locked(&cfg);
		}
	} else if (strncmp(cmd, "sta_del ", 8) == 0) {
		u8 mac[ETH_ALEN];

		if (sscanf(cmd + 8, "%23s", mac_str) == 1 &&
		    mac_pton(mac_str, mac))
			ret = mt76_sta_del_locked(mac);
	} else if (strncmp(cmd, "ba_update ", 10) == 0) {
		unsigned int sta_idx = 0, tid = 0, ssn = 0, win = 0;

		if (sscanf(cmd + 10, "%u %u %u %u", &sta_idx, &tid, &ssn, &win) == 4 &&
		    sta_idx <= 0xffffU && tid <= 15U &&
		    ssn <= 0xffffU && win <= 0xffffU)
			ret = zte_npu_woe_sta_ba_update((u16)sta_idx, (u8)tid,
							(u16)ssn, (u16)win);
	}

	mutex_unlock(&mt76_woe_lock);
	return ret ? ret : (ssize_t)count;
}

static const struct file_operations mt76_ctl_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = mt76_ctl_write,
	.llseek = noop_llseek,
};

static int __init mt76_woe_init(void)
{
	int ret;

	atomic_set(&mt76_woe.registered, 0);
	atomic_set(&mt76_woe.tearing_down, 0);
	atomic64_set(&mt76_woe.rx_punts, 0);
	atomic64_set(&mt76_woe.rx_drops, 0);
	atomic64_set(&mt76_woe.addba_punts, 0);
	atomic64_set(&mt76_woe.addba_updates, 0);
	atomic64_set(&mt76_woe.addba_overflows, 0);
	INIT_WORK(&mt76_woe.ba_work, mt76_ba_work_fn);

	ret = zte_npu_woe_register(&mt76_woe_ops);
	if (ret) {
		pr_err("zte_npu_woe_register failed: %d\n", ret);
		return ret;
	}
	atomic_set(&mt76_woe.registered, 1);

	ret = zte_npu_woe_set_enable(enable_woe);
	if (ret) {
		pr_err("zte_npu_woe_set_enable(%d) failed: %d\n",
		       enable_woe ? 1 : 0, ret);
		atomic_set(&mt76_woe.registered, 0);
		zte_npu_woe_unregister(&mt76_woe_ops);
		return ret;
	}

	ret = register_netdevice_notifier(&mt76_netdev_nb);
	if (ret) {
		pr_err("register_netdevice_notifier failed: %d\n", ret);
		zte_npu_woe_set_enable(false);
		atomic_set(&mt76_woe.registered, 0);
		zte_npu_woe_unregister(&mt76_woe_ops);
		return ret;
	}

	mt76_woe.dbg_dir = debugfs_create_dir("zte-npu-woe-mt76", NULL);
	if (!IS_ERR_OR_NULL(mt76_woe.dbg_dir)) {
		debugfs_create_file("status", 0444, mt76_woe.dbg_dir,
				    NULL, &mt76_status_fops);
		debugfs_create_file("ctl", 0200, mt76_woe.dbg_dir,
				    NULL, &mt76_ctl_fops);
	}

	pr_info("loaded (enable_woe=%d)\n", enable_woe ? 1 : 0);
	return 0;
}

static void __exit mt76_woe_exit(void)
{
	u32 i;

	atomic_set(&mt76_woe.tearing_down, 1);
	zte_npu_woe_set_enable(false);

	debugfs_remove_recursive(mt76_woe.dbg_dir);
	mt76_woe.dbg_dir = NULL;

	unregister_netdevice_notifier(&mt76_netdev_nb);
	cancel_work_sync(&mt76_woe.ba_work);

	rtnl_lock();
	mutex_lock(&mt76_woe_lock);

	for (i = 0; i < MT76_WOE_MAX_STAS; i++) {
		if (!mt76_woe.stas[i].active)
			continue;
		zte_npu_woe_sta_del(mt76_woe.stas[i].cfg.mac);
		memset(&mt76_woe.stas[i], 0, sizeof(mt76_woe.stas[i]));
	}

	for (i = 0; i < MT76_WOE_MAX_VPORTS; i++) {
		struct net_device *dev;

		if (!mt76_woe.vports[i].active)
			continue;
		dev = __dev_get_by_index(&init_net, mt76_woe.vports[i].ifindex);
		if (dev)
			zte_npu_woe_vport_del(dev);
		memset(&mt76_woe.vports[i], 0, sizeof(mt76_woe.vports[i]));
	}

	atomic_set(&mt76_woe.registered, 0);
	mutex_unlock(&mt76_woe_lock);
	rtnl_unlock();

	zte_npu_woe_unregister(&mt76_woe_ops);
	cancel_work_sync(&mt76_woe.ba_work);

	pr_info("unloaded\n");
}

module_init(mt76_woe_init);
module_exit(mt76_woe_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("ZWRT Contributors");
MODULE_DESCRIPTION("ZTE ZX279133/132 NPU Wi-Fi WOE Adapter for MediaTek MT76");
MODULE_VERSION("1.0.0");
