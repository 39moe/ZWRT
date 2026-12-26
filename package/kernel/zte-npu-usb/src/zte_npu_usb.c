// SPDX-License-Identifier: GPL-2.0-only
/*
 * ZWRT Optional Level-2 USB WAN Offload Adapter (`zte-npu-usb.ko`)
 *
 * Binds exclusively through `zte-npu-native.ko` exported `zte_npu_ext_api.h`
 * callbacks with zero dependency on `patches-7.3/` or `usbcore` symbols.
 */

#define pr_fmt(fmt) "zte-npu-usb: " fmt

#include <linux/atomic.h>
#include <linux/debugfs.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/if.h>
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
#include <linux/string.h>
#include <net/net_namespace.h>
#include <zte/zte_npu_ext_api.h>

#define ZTE_USB_MAX_DEVS	16U
#define ZTE_USB_PARENT_HOPS	8U

struct zte_usb_dev_entry {
	bool active;
	int ifindex;
	char ifname[IFNAMSIZ];
};

struct zte_usb_state {
	atomic_t registered;
	atomic_t tearing_down;
	atomic64_t tx_enqueued;
	atomic64_t tx_drops;
	struct dentry *dbg_dir;
	struct zte_usb_dev_entry devs[ZTE_USB_MAX_DEVS];
};

static DEFINE_MUTEX(zte_usb_lock);
static struct zte_usb_state zte_usb;

static bool auto_attach = true;
module_param(auto_attach, bool, 0644);
MODULE_PARM_DESC(auto_attach, "Auto-attach USB WAN netdevs via notifier (default: 1)");

static bool zte_usb_has_usb_parent(const struct net_device *dev)
{
	const struct device *p;
	u32 depth;

	for (p = dev->dev.parent, depth = 0; p && depth < ZTE_USB_PARENT_HOPS;
	     p = p->parent, depth++) {
		if (p->bus && p->bus->name && strcmp(p->bus->name, "usb") == 0)
			return true;
	}

	return false;
}

static bool zte_usb_is_candidate_netdev(const struct net_device *dev)
{
	bool name_match = false;

	if (!dev || dev_net(dev) != &init_net)
		return false;
	if (dev->flags & IFF_LOOPBACK)
		return false;

	/* Exclude USB Wi-Fi dongles; those belong to WOE rather than USB WAN. */
	if (dev->dev.type && dev->dev.type->name &&
	    strcmp(dev->dev.type->name, "wlan") == 0)
		return false;

	if (!zte_usb_has_usb_parent(dev))
		return false;

	if (strncmp(dev->name, "usb", 3) == 0 ||
	    strncmp(dev->name, "wwan", 4) == 0 ||
	    strncmp(dev->name, "eth", 3) == 0)
		name_match = true;
	else if (dev->dev.type && dev->dev.type->name &&
		 strcmp(dev->dev.type->name, "wwan") == 0)
		name_match = true;

	return name_match;
}

static int zte_usb_find_locked(int ifindex)
{
	u32 i;

	for (i = 0; i < ZTE_USB_MAX_DEVS; i++) {
		if (zte_usb.devs[i].active &&
		    zte_usb.devs[i].ifindex == ifindex)
			return (int)i;
	}
	return -1;
}

static int zte_usb_attach_locked(struct net_device *dev)
{
	u32 slot = ZTE_USB_MAX_DEVS;
	u32 i;
	int ret;

	if (zte_usb_find_locked(dev->ifindex) >= 0)
		return 0;

	for (i = 0; i < ZTE_USB_MAX_DEVS; i++) {
		if (!zte_usb.devs[i].active) {
			slot = i;
			break;
		}
	}
	if (slot >= ZTE_USB_MAX_DEVS) {
		pr_warn("device table full (%u), skipping %s\n",
			ZTE_USB_MAX_DEVS, dev->name);
		return -ENOSPC;
	}

	ret = zte_npu_usb_dev_attach(dev);
	if (ret) {
		pr_warn("usb_dev_attach failed for %s: %d\n", dev->name, ret);
		return ret;
	}

	zte_usb.devs[slot].active = true;
	zte_usb.devs[slot].ifindex = dev->ifindex;
	strscpy(zte_usb.devs[slot].ifname, dev->name,
		sizeof(zte_usb.devs[slot].ifname));

	pr_info("attached USB netdev %s (ifindex=%d)\n", dev->name, dev->ifindex);
	return 0;
}

static int zte_usb_detach_locked(struct net_device *dev)
{
	int idx = zte_usb_find_locked(dev->ifindex);
	int ret;

	if (idx < 0)
		return -ENOENT;

	ret = zte_npu_usb_dev_detach(dev);
	if (ret)
		pr_warn("usb_dev_detach failed for %s: %d\n", dev->name, ret);
	else
		pr_info("detached USB netdev %s (ifindex=%d)\n",
			dev->name, dev->ifindex);

	memset(&zte_usb.devs[idx], 0, sizeof(zte_usb.devs[idx]));
	return ret;
}

static int zte_usb_tx_enqueue_cb(struct sk_buff *skb, struct net_device *dev,
				 void *ctx)
{
	struct zte_usb_state *st = ctx;
	int ret;

	if (unlikely(!skb))
		return -EINVAL;

	if (unlikely(!dev || !netif_running(dev) || !netif_carrier_ok(dev))) {
		if (st)
			atomic64_inc(&st->tx_drops);
		dev_kfree_skb_any(skb);
		return -ENETDOWN;
	}

	skb->dev = dev;
	ret = dev_queue_xmit(skb);
	if (ret == NET_XMIT_SUCCESS || ret == NET_XMIT_CN) {
		if (st)
			atomic64_inc(&st->tx_enqueued);
		return 0;
	}

	if (st)
		atomic64_inc(&st->tx_drops);
	return -EIO;
}

static const struct zte_npu_usb_ops zte_usb_ops = {
	.name = "zte-npu-usb",
	.tx_enqueue_cb = zte_usb_tx_enqueue_cb,
	.ctx = &zte_usb,
};

static int zte_usb_netdev_event(struct notifier_block *nb, unsigned long event,
				void *ptr)
{
	struct net_device *dev = netdev_notifier_info_to_dev(ptr);
	int idx;

	if (!dev || dev_net(dev) != &init_net)
		return NOTIFY_DONE;

	mutex_lock(&zte_usb_lock);
	if (atomic_read(&zte_usb.tearing_down)) {
		mutex_unlock(&zte_usb_lock);
		return NOTIFY_DONE;
	}

	switch (event) {
	case NETDEV_REGISTER:
		if (auto_attach && zte_usb_is_candidate_netdev(dev))
			zte_usb_attach_locked(dev);
		break;
	case NETDEV_CHANGENAME:
		idx = zte_usb_find_locked(dev->ifindex);
		if (idx >= 0)
			strscpy(zte_usb.devs[idx].ifname, dev->name,
				sizeof(zte_usb.devs[idx].ifname));
		else if (auto_attach && zte_usb_is_candidate_netdev(dev))
			zte_usb_attach_locked(dev);
		break;
	case NETDEV_UNREGISTER:
		zte_usb_detach_locked(dev);
		break;
	default:
		break;
	}

	mutex_unlock(&zte_usb_lock);
	return NOTIFY_DONE;
}

static struct notifier_block zte_usb_netdev_nb = {
	.notifier_call = zte_usb_netdev_event,
};

static int zte_usb_status_show(struct seq_file *m, void *v)
{
	u32 cnt = 0;
	u32 i;

	mutex_lock(&zte_usb_lock);
	for (i = 0; i < ZTE_USB_MAX_DEVS; i++)
		if (zte_usb.devs[i].active)
			cnt++;

	seq_printf(m, "driver: zte-npu-usb\n");
	seq_printf(m, "registered: %d\n", atomic_read(&zte_usb.registered));
	seq_printf(m, "auto_attach: %d\n", auto_attach ? 1 : 0);
	seq_printf(m, "tx_enqueued: %lld\n",
		   (long long)atomic64_read(&zte_usb.tx_enqueued));
	seq_printf(m, "tx_drops: %lld\n",
		   (long long)atomic64_read(&zte_usb.tx_drops));
	seq_printf(m, "devices: %u\n", cnt);
	for (i = 0; i < ZTE_USB_MAX_DEVS; i++) {
		if (!zte_usb.devs[i].active)
			continue;
		seq_printf(m, "  dev[%u]: name=%s ifindex=%d\n",
			   i, zte_usb.devs[i].ifname, zte_usb.devs[i].ifindex);
	}
	mutex_unlock(&zte_usb_lock);

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(zte_usb_status);

static ssize_t zte_usb_ctl_write(struct file *file, const char __user *ubuf,
				 size_t count, loff_t *ppos)
{
	char buf[64];
	char ifname[IFNAMSIZ];
	char *cmd;
	struct net_device *dev;
	ssize_t n;
	int ret = -EINVAL;

	if (*ppos != 0 || count == 0 || count >= sizeof(buf))
		return -EINVAL;

	n = simple_write_to_buffer(buf, sizeof(buf) - 1, ppos, ubuf, count);
	if (n < 0)
		return n;
	buf[n] = '\0';
	cmd = strim(buf);

	rtnl_lock();
	mutex_lock(&zte_usb_lock);
	if (atomic_read(&zte_usb.tearing_down)) {
		ret = -ENODEV;
		goto out_unlock;
	}

	if (strncmp(cmd, "attach ", 7) == 0) {
		if (sscanf(cmd + 7, "%15s", ifname) == 1) {
			dev = __dev_get_by_name(&init_net, ifname);
			ret = dev ? zte_usb_attach_locked(dev) : -ENODEV;
		}
	} else if (strncmp(cmd, "detach ", 7) == 0) {
		if (sscanf(cmd + 7, "%15s", ifname) == 1) {
			dev = __dev_get_by_name(&init_net, ifname);
			ret = dev ? zte_usb_detach_locked(dev) : -ENODEV;
		}
	}

out_unlock:
	mutex_unlock(&zte_usb_lock);
	rtnl_unlock();
	return ret ? ret : (ssize_t)count;
}

static const struct file_operations zte_usb_ctl_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = zte_usb_ctl_write,
	.llseek = noop_llseek,
};

static int __init zte_usb_init(void)
{
	int ret;

	atomic_set(&zte_usb.registered, 0);
	atomic_set(&zte_usb.tearing_down, 0);
	atomic64_set(&zte_usb.tx_enqueued, 0);
	atomic64_set(&zte_usb.tx_drops, 0);

	ret = zte_npu_usb_register(&zte_usb_ops);
	if (ret) {
		pr_err("zte_npu_usb_register failed: %d\n", ret);
		return ret;
	}
	atomic_set(&zte_usb.registered, 1);

	ret = register_netdevice_notifier(&zte_usb_netdev_nb);
	if (ret) {
		pr_err("register_netdevice_notifier failed: %d\n", ret);
		atomic_set(&zte_usb.registered, 0);
		zte_npu_usb_unregister(&zte_usb_ops);
		return ret;
	}

	zte_usb.dbg_dir = debugfs_create_dir("zte-npu-usb", NULL);
	if (!IS_ERR_OR_NULL(zte_usb.dbg_dir)) {
		debugfs_create_file("status", 0444, zte_usb.dbg_dir,
				    NULL, &zte_usb_status_fops);
		debugfs_create_file("ctl", 0200, zte_usb.dbg_dir,
				    NULL, &zte_usb_ctl_fops);
	}

	pr_info("loaded (auto_attach=%d)\n", auto_attach ? 1 : 0);
	return 0;
}

static void __exit zte_usb_exit(void)
{
	u32 i;

	atomic_set(&zte_usb.tearing_down, 1);

	debugfs_remove_recursive(zte_usb.dbg_dir);
	zte_usb.dbg_dir = NULL;

	unregister_netdevice_notifier(&zte_usb_netdev_nb);

	rtnl_lock();
	mutex_lock(&zte_usb_lock);

	for (i = 0; i < ZTE_USB_MAX_DEVS; i++) {
		struct net_device *dev;

		if (!zte_usb.devs[i].active)
			continue;
		dev = __dev_get_by_index(&init_net, zte_usb.devs[i].ifindex);
		if (dev)
			zte_npu_usb_dev_detach(dev);
		memset(&zte_usb.devs[i], 0, sizeof(zte_usb.devs[i]));
	}

	atomic_set(&zte_usb.registered, 0);
	mutex_unlock(&zte_usb_lock);
	rtnl_unlock();

	zte_npu_usb_unregister(&zte_usb_ops);

	pr_info("unloaded\n");
}

module_init(zte_usb_init);
module_exit(zte_usb_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("ZWRT Contributors");
MODULE_DESCRIPTION("ZTE ZX279133/132 NPU USB WAN Offload Adapter");
MODULE_VERSION("1.0.0");
