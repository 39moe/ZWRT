# 上海电信 A+B 双平面 IPTV 配置（`luci-app-zte-iptv`）

本文说明如何只用 `luci-app-zte-iptv` 插件完成上海电信 A/B 双平面机顶盒的单网线接入，不依赖手工修改 `/etc/config/dhcp`、`/etc/config/network`、`/etc/config/firewall`，也不需要旧的 `iptv-hybrid-setup` 自定义脚本。

> 适用：光猫/路由器由 ZWRT 驱动，机顶盒通过一根网线接到一个 LAN 口；A 面为未标记 VLAN 1 的主 LAN 网络，B 面为 802.1Q tagged VLAN 85 的专网。

## 1. 拓扑与数据流

| 平面 | 承载 | 地址/认证 | 在 LAN 口的封装 |
| :--- | :--- | :--- | :--- |
| **A 面（主 LAN）** | `br-lan` 的 VLAN 1 | 主 LAN DHCP（`192.168.1.x`），DHCP Option 125 由主 LAN dnsmasq 下发 | **未标记（untagged）** |
| **B 面（专网）** | 光口子接口 `pon.85`（单播）、`pon.51`（组播）→ `br-lan` 的 VLAN 85 域 | 运营商 B 面 DHCP（如 `30.150.x.x`） | **VLAN 85 tagged** |

- 选中的物理 LAN 口（上海电信预设为 `lan2`）**仍然留在 `br-lan`**，不抽到 `br-iptv`。
- `pon.85` 与 `pon.51` 都作为未标记 VLAN 85 加入 `br-lan`，因此组播 VLAN 51 的流量在 LAN 侧与单播一样以 **VLAN 85 tagged** 输出。
- `pon.51` 与 `pon.85` 之间用 nftables bridge 表 `zte_iptv_hybrid_iso` 隔离，避免组播/单播 VLAN 互窜。
- `br-lan` 运行时开启 `vlan_filtering=1`，关闭 `multicast_snooping` 与 `multicast_querier`；这些**只在运行时设置，不写入 UCI network**。

## 2. 上海电信预设值

插件页面「IPTV 专网 → 专网桥连 → 基础拓扑与 VLAN」提供「**一键填入上海电信 A+B 预设**」，等价值如下：

| 配置项 | UCI 键（`zte_iptv.main`） | 预设值 |
| :--- | :--- | :--- |
| 接入拓扑模式 | `mode` | `ipoe_bridge_hybrid`（A+B 混合口桥接） |
| 上游父接口 | `wan_dev` | `pon` |
| IPTV 业务 VLAN ID | `vlan_id` | `85` |
| 独立组播 VLAN ID | `mcast_vlan` | `51` |
| 绑定的物理 LAN 口 | `lan_ports` | `lan2` |
| 专网认证方式 | `auth_type` | `none` |
| 二层桥接 IGMP Snooping | `bridge_igmp_snooping` | `0`（混合口模式固定关闭网桥 Snooping） |
| A 面认证 DHCP Option 125 | `hybrid_opt125` | `125,00:00:00:00:0c:02:06:48:47:57:2d:43:54:0b:02:00:55` |

`hybrid_opt125` 支持填写完整的 `125,<hex>` 或只填十六进制载荷（冒号/空格/短横线均可），插件会规范化为 `125,aa:bb:...`；留空表示不注入 Option 125。

## 3. 配置步骤（LuCI 页面）

1. 打开 LuCI：**网络 → IPTV 专网**（`admin/network/zte-iptv`）。
2. 在「专网桥连」页的「专网接入拓扑模式」中选择 **A+B 混合口桥接**。
3. 点击「**一键填入上海电信 A+B 预设**」；或手工填写：
   - 上游父接口：`pon`（留空自动识别）
   - IPTV 业务 VLAN ID：`85`
   - 独立组播 VLAN ID：`51`
   - 绑定的物理 LAN 口：勾选接机顶盒的 `lan2`
   - 「专网拨号与认证」页：专网获取地址/拨号方式选 `IPoE 无认证纯 DHCP`（`none`）
4. 核对「A 面认证 DHCP Option 125」为上面的预设值。
5. 点击「**应用专网桥连**」保存并应用。

无需手工改 `/etc/config/dhcp`、`/etc/config/network` 或 `/etc/config/firewall`；也不要在系统里保留旧的 `/usr/sbin/iptv-hybrid-setup`、`/etc/hotplug.d/iface/99-iptv-hybrid`、`/etc/iptv-hybrid-iso.nft` 或 `firewall.iptv_hybrid_iso`。

## 4. 插件自动完成的工作

应用（`zte-iptv-ctl apply`）或开机/重载（`zte-iptv-ctl boot` / hotplug）时，插件会：

- 保持 `br-lan` 的全部物理端口不变（`lan1`–`lan4`，不会抽口）。
- 运行时创建 `pon.<vlan_id>` 与 `pon.<mcast_vlan>` 802.1Q 子接口并挂到 `br-lan`，不写入 `network` UCI。
- 运行时把 `br-lan` 的 `vlan_filtering` 置 1：
  - 所有物理口保留 VLAN 1 PVID untagged（A 面与 LAN1 管理口）；
  - 仅 `lan_ports` 追加 `vlan_id` tagged；
  - `pon.<vlan_id>` 与 `pon.<mcast_vlan>` 以 `vlan_id` pvid untagged 加入，并移除 VLAN 1。
- 关闭 `/sys/class/net/br-lan/bridge/multicast_snooping` 与 `multicast_querier`。
- 将组播子接口 `pon.<mcast_vlan>` 标记为非学习（`bridge link set learning off flood off`、`unicast_flood=0`）：中兴 NPU 的 L2 桥接卸载只有在第二个 PON 口不学习时才接受同一 VLAN 的双 PON 口（`slot mode=pon ... pon=pon.85 mcast=pon.51`）；否则会以 `reject ... reason=multi_pon_ports` 退回 CPU 软桥，导致 VLAN 85 点播/回看与长时间直播不稳定。
- 仅当 `zte_msd.main.enabled=1` 时，为电脑观看直播自动把 `br-lan` 的 CPU 口加入 `<vlan_id> tagged self` 并创建 `br-lan.<vlan_id>`（默认 `10.254.254.2/30`）；未启用 MSD 时不创建，避免 CPU 收到无谓的 IPTV 组播副本；禁用 MSD / IPTV / 切换模式时自动清理。
- 加载 nftables bridge 表 `zte_iptv_hybrid_iso`（只丢弃 `pon.<mcast_vlan>` ↔ `pon.<vlan_id>` 的转发）。
- 自动把 `hybrid_opt125` 写入主 LAN 的 `dhcp.lan.dhcp_option_force`：
  - 保留原有其它 `dhcp_option_force` 条目，不重复添加；
  - 首次修改前把原始列表快照保存到 `zte_iptv.main._hybrid_prev_force`；
  - 重新加载 dnsmasq，使 `dhcp-option-force=lan,125,...` 生效。
- 禁用或切换模式时：
  - 删除 nft 表、`pon.<vlan_id>` / `pon.<mcast_vlan>` 子接口与所有 VLAN 配置；
  - 通过 network reload 把 `br-lan` 恢复为常规桥接并恢复 `multicast_snooping` 原值；
  - 按快照恢复 `dhcp.lan.dhcp_option_force` 并重载 dnsmasq；
  - 保留 `lan_ports` 与 `hybrid_opt125` 配置，方便再次启用。

> **重要**：插件不会把 `vlan_filtering=1` 或 `bridge-vlan` 写入 `/etc/config/network`；`network.@device[0].vlan_filtering` 始终为 `0`。如果手工持久化这些选项，有可能导致管理口失联。

### 开机与热插拔自愈

- `/etc/hotplug.d/iface/96-zte-iptv`：`lan` 接口 `ifup/ifupdate` 时调用 `zte-iptv-ctl hybrid-sync` 重建运行时状态。
- `/etc/hotplug.d/net/96-zte-iptv`：`pon.<vid>` 设备 `add/move` 时再次同步（ZWRT 自带的 `40-zte-mcast` 会在 PON VLAN 加入桥时把 `multicast_snooping` 打开，这里再把它关回去）。
- `/etc/init.d/zte-iptv`：`boot` / `start_service` 执行 `zte-iptv-ctl boot`，并延迟 5 秒再 `hybrid-sync` 一次，覆盖 `zte-mcast` 同为 `START=96` 的启动顺序。

## 5. 验证要点

### 5.1 配置面

~~~sh
# 运行期桥 VLAN：应看到 lan2 同时有 VLAN 1 untagged 与 VLAN 85 tagged；
# pon.85 / pon.51 为 85 PVID Egress Untagged；br-lan 保持 VLAN 1
bridge vlan show

# 链路归属：pon.85、pon.51 均为 br-lan 的成员，lan1-lan4 仍全部在 br-lan
bridge link show

cat /sys/class/net/br-lan/bridge/vlan_filtering     # 1
cat /sys/class/net/br-lan/bridge/multicast_snooping # 0
cat /sys/class/net/br-lan/bridge/multicast_querier  # 0

nft list table bridge zte_iptv_hybrid_iso

# NPU L2 桥接卸载：应看到 br-lan 的 VLAN 85 PON 槽位（而不是 reject multi_pon_ports）
cat /sys/kernel/debug/zx279133-l2br
# slot[0] mode=pon l3=0 br=br-lan pon=pon.85 mcast=pon.51 ports=lan2:t(85) vf=1 br_vid=85 uni=85 wire=85 mc_vid=51

# Option 125 已由插件写入主 LAN
uci show dhcp.lan | grep dhcp_option_force
grep -n '125,' /var/etc/dnsmasq.conf.* | head

# 确认没有把 vlan_filtering=1 写进 UCI
uci show network.@device[0] | grep -E 'vlan_filtering|ports'
# vlan_filtering='0'；ports 仍为 'lan1' 'lan2' 'lan3' 'lan4'

/usr/sbin/zte-iptv-ctl status
ubus call luci.zte-iptv status
~~~

`status` 中应看到 `active: true`、`mode: "ipoe_bridge_hybrid"`，以及 `hybrid` 下 `vlan_filtering: 1`、`links_present` 含 `pon.85`/`pon.51`、`nft_isolated: true`、`opt125_active: true`、`br_lan_snooping: 0`、`br_lan_querier: 0`。

### 5.2 业务面

- **A 面**：`/tmp/dhcp.leases` 中机顶盒 MAC 获得 `192.168.1.x` 地址（例如 `192.168.1.210`）；dnsmasq 生成的配置包含 `dhcp-option-force=lan,125,00:00:...`。
- **B 面**：机顶盒在 VLAN 85 上获得 `30.150.x.x` 地址；在 `lan2` 上抓包应能看到两行 `vlan 85` 标记：
  - 组播：`233.18.x.x` 的 UDP 流（来自 `pon.51`，VLAN 85 tagged 输出）；
  - 单播：发往 `30.150.x.x` 的 TCP/UDP（来自 `pon.85`）。
- `bridge fdb show` 中同一机顶盒 MAC 应同时出现在 `vlan 1` 与 `vlan 85` 的 `lan2` 上。
- 管理口：`lan1` 仍在 `br-lan` 的 VLAN 1 untagged，SSH/LuCI 与主 LAN DHCP 不受影响。

## 6. 常见故障排查

| 现象 | 常见原因与处理 |
| :--- | :--- |
| **A 平面认证 DHCP 不成功**、机顶盒拿不到 `192.168.1.x` | ① 当前不是 `ipoe_bridge_hybrid`，而是旧的 `ipoe_bridge`（会把 LAN 口抽到 `br-iptv`，A 面必断）；② `dhcp.lan.dhcp_option_force` 缺少 Option 125 或 dnsmasq 未重载；③ `lan2` 已不在 `br-lan`。检查 `bridge link show`、`uci show zte_iptv` 与 `uci show dhcp.lan`，重新应用即可。 |
| **B 面没有地址 / 没有 VLAN 85 流量** | 检查 `bridge vlan show` 是否同时存在 `lan2 ... 85` 与 `pon.85 / pon.51 ... 85`；检查 `/sys/class/net/br-lan/bridge/vlan_filtering` 是否为 1；可执行 `zte-iptv-ctl apply` 或 `zte-iptv-ctl hybrid-sync` 重建运行时状态（不会写 UCI）。 |
| **组播正常但电视卡顿/丢包/重复** | 检查 `multicast_snooping=0`、`multicast_querier=0`；ZWRT 的 `40-zte-mcast` 在 PON VLAN 加入桥时会重开 snooping，插件的 net hotplug 与 init 延迟同步会关回去，可查 `logread` 是否在运行后又被打开。 |
| **无法点播/回看，或直播一段时间后停止** | 先看 `cat /sys/kernel/debug/zx279133-l2br`：若出现 `reject ... dev=br-lan ... br_vid=85 ... reason=multi_pon_ports`，说明组播子接口未被标记为非学习，VLAN 85 四元组退回了 CPU 软桥（该问题已在 ZTE F7005TV3 上定位并修复）。确认 `bridge link show dev pon.51` 为 `learning off flood off` 后重新 `zte-iptv-ctl apply`（或 `hybrid-sync`）；正常时应看到 `slot mode=pon ... pon=pon.85 mcast=pon.51 ... br_vid=85`，修复后机顶盒点播、回看与连续直播实测正常。 |
| **电脑播放 `/rtp/...` 无流 / MSD 显示 mcast_iface 为空或 br-lan.85 不存在** | 确认已启用 MSD 且处于 A+B 混合口模式：`zte_msd.main.enabled=1` 时插件应创建 `br-lan.<vlan_id>` 并执行 `bridge vlan add dev br-lan vid <vlan_id> tagged self`（必须带 `self`，否则内核报 `RTNETLINK answers: Not supported`）。可执行 `zte-iptv-ctl apply-msd`（或 `hybrid-sync`）恢复；`/var/run/zte-iptv-msd/status.json` 应显示 `mcast_iface: "br-lan.85"`。 |
| **开启后管理口（LAN1）失联** | 确认没有手工把 `vlan_filtering=1` 或 `bridge-vlan` 写入 UCI network。插件只在运行时配置 VLAN；`br-lan` 自身与 `lan1` 始终保留 VLAN 1 PVID untagged。 |
| **切换模式/停用后残留** | 执行 `zte-iptv-ctl disable`（或页面「停用专网并归还端口」）会清理 {nft 表, pon.* 子接口, bridge VLAN} 并恢复 `dhcp.lan.dhcp_option_force` 快照；之后查看 `nft list tables` 应不再有 `zte_iptv_hybrid_iso`。 |
| **不要与旧 ipoe_bridge 纯 B 面模式混用** | `ipoe_bridge` 会把所选 LAN 口抽到 `br-iptv`，只适合纯 B 面透传；A+B 双平面必须使用 `ipoe_bridge_hybrid`，所选口保留在 `br-lan`。 |
| **不要保留旧的 `iptv-hybrid-setup` / `99-iptv-hybrid` / `iptv-hybrid-iso.nft`** | 旧脚本会与插件争抢同一个 LAN 口和 VLAN 配置；迁移到插件前请先停用并备份旧脚本、删除 `firewall.iptv_hybrid_iso` include 与旧 nft 表。 |

## 7. 真机实测记录

在 **ZTE F7005TV3（HW V3.1，ZWRT r0-d8a3519，上海电信 EPON + 上海电信 A+B 双平面机顶盒）** 上按本文配置，并在移除旧自定义脚本后仅由 `luci-app-zte-iptv` 插件（`mode=ipoe_bridge_hybrid`）应用验证：

- 使用 `ipoe_bridge_hybrid` 预设（`pon` / VLAN 85 / 组播 VLAN 51 / `lan2` / `auth_type=none` / Option 125 预设）可一次应用成功，全部物理口保留在 `br-lan`；
- A 面机顶盒获得 `192.168.1.x` 租约（dnsmasq 租约文件可见），`dhcp.lan.dhcp_option_force` 与 dnsmasq 生成配置均含 `125,...`，Option 125 生效；
- `lan2` 上抓到 VLAN 85 tagged 的组播（`233.18.x.x`）与单播（`30.150.x.x`）流量，`pon.51` 计数持续增长；
- **NPU L2 桥接卸载**：`/sys/kernel/debug/zx279133-l2br` 显示 `slot mode=pon l3=0 br=br-lan pon=pon.85 mcast=pon.51 ports=lan2:t(85) vf=1 br_vid=85 ...`（`active_count=2 / pon_active_count=1`）；修复前该槽位为 `reject ... br_vid=85 ... reason=multi_pon_ports`；
- IGMP：OLT 查询后机顶盒的 IGMPv2 report 在 `lan2`（VLAN 85 tagged）、`pon.85`、`pon.51` 均可见；
- **用户真机确认（2026-12-26）：修复 NPU L2 卸载后，机顶盒点播、回看与连续直播正常**；
- **电脑观看直播（仅直播 MSD）**：启用 MSD 后自动出现 `br-lan.85`（`10.254.254.2/30`）与 `br-lan` VLAN 85 self tagged；MSD 状态显示 `mcast_iface/igmp_iface=br-lan.85`、`active_channels=1`。本机 `curl` 拉取 `/rtp/<组播IP>:<端口>` 持续输出 MPEG-TS（实测 6 秒约 6.7–7.2 MB，38530 个 188B 包全部以 0x47 同步）；PotPlayer 打开同一 URL 实际播放正常，MSD status 客户端字节数持续增长；
- **上海电信 EPG 自动播放列表**：仅通过插件页面/UCI 配置并启用后，`zte-iptv-msd` 内置拉取器自动走完 `4kLogAuth → ottauth → EPG` 认证链并生成 217 个频道的 M3U（含 EPG 频道名与 `/rtp/...` 单播地址）；`http://192.168.1.1:4022/playlist.m3u` 与 `/iptv.m3u` 返回 `audio/x-mpegurl`，根路径 `/` 显示 M3U 与频道入口；失败时保留上一份有效 M3U；MSD 重启、`apply-msd` 与模拟 `lan` hotplug 后均可自动恢复；
- 禁用后 `pon.*`、`nft` 表、VLAN 85 与 Option 125 均按预期清理/回滚；重新应用可恢复；
- `ubus call network reload` 后状态保持；模拟 `pon.51` 设备 hotplug 与 init 启动顺序后 `multicast_snooping` 会自动回到 0。

> 注意：不同 OLT/地区的业务 VLAN、组播 VLAN 与 Option 125 可能不同，请以当地抓包或运营商参数为准；不要在公开 Issue/PR 中张贴 LOID、PPPoE 账号密码、SN、MAC 或设备备份。

## 8. 在电脑上看直播：仅直播单播转换（MSD）

A+B 混合口启用后，可以不依赖机顶盒，由 `zte-iptv-msd` 在光猫上加入直播组播并把 MPEG-TS 通过 HTTP 转给电脑播放（仅直播；FCC 秒切台与 RTSP 回看不启用）。

### 8.1 页面配置预设（仅直播）

进入 **IPTV 专网 → 单播转换**，点击「**一键填入仅直播预设**」，或手工设置：

| 配置项 | UCI 键（`zte_msd.main`） | 值 |
| :--- | :--- | :--- |
| 启用单播转换 | `enabled` | `1` |
| HTTP 端口 | `port` | `4022` |
| 监听范围 | `bind_scope` | `all` |
| 上游组播接口 | `mcast_iface` | `auto`（A+B 混合口下自动解析为 `br-lan.<vlan_id>`，即 `br-lan.85`） |
| IGMP 上行接口 | `igmp_iface` | `auto`（跟随组播接口） |
| IGMP 版本 | `igmp_version` | `2` |
| 单播接口 | `ucast_iface` | `auto` |
| 缓冲预设 | `profile` | `4k_stable` |
| FCC 快速切台 | `enable_fcc` | `0`（关闭） |
| RTSP 回看代理 | `enable_rtsp` | `0`（关闭） |

保存时页面会先提交 `zte_msd` 并调用 `zte-iptv-ctl apply-msd`：插件在 A+B 混合口模式下自动执行 `bridge vlan add dev br-lan vid <vlan_id> tagged self`、创建 `br-lan.<vlan_id>`（`10.254.254.2/30`）并重启 MSD；不需要手工建 VLAN 接口。

### 8.2 播放地址规则与 M3U

- 单频道 URL：`http://<光猫主LAN IP>:<端口>/rtp/<组播IP>:<端口>`，例如 `http://192.168.1.1:4022/rtp/233.18.204.79:5140`。
- 组播 `IP:端口` 可用 `tcpdump -i lan2 -nn vlan 85` 或从频道清单获取，插件代码中不写死任何频道地址。
- M3U 播放列表：可在「IPTV 专网 → 单播转换 → 播放列表获取」中启用上海电信 EPG 自动获取（见第 9 节），由插件直接提供 `http://<光猫主LAN IP>:4022/playlist.m3u`；也可在「M3U 转换」区域粘贴已有频道列表手工生成 `/rtp/...` 链接。
- 仅直播预设已关闭 FCC 与 RTSP：点播/回看仍由机顶盒或运营商应用完成，本轮不通过 MSD 代理回看。

### 8.3 验证与清理

~~~sh
ip -4 -o addr show dev br-lan.85        # inet 10.254.254.2/30
bridge vlan show dev br-lan             # br-lan 有 1 PVID untagged 与 85 tagged(self)
cat /var/run/zte-iptv-msd/status.json   # mcast_iface/igmp_iface = br-lan.85, active_channels >= 1
curl -o /tmp/live.ts --max-time 6 http://192.168.1.1:4022/rtp/<组播IP>:<端口>
~~~

- `curl` 输出应为 188 字节对齐的 MPEG-TS（每包首字节 `0x47`），PotPlayer 打开同一 URL 应正常播放且 MSD status 的 `bytes` 持续增长。
- 停止 MSD（页面「停用单播转换」或 `zte-iptv-ctl stop-msd`）会删除 `br-lan.85` 与 `br-lan` 的 VLAN 85 self 条目，但保留 A+B 混合口、`pon.85/pon.51`、VLAN 1 与机顶盒配置；再次启用或 `apply-msd` 会自动恢复。
- `ubus call network reload` / lan hotplug 后由 `zte-iptv-ctl hybrid-sync` 重建 `br-lan.85` 并重启 MSD；已实测清理与恢复均不影响机顶盒 A+B 桥接。

## 9. 上海电信 EPG 自动获取播放列表与 4022 M3U 入口

播放列表获取与 4022 网页播放器由可选扩展包 `zte-iptv-epg-shanghai`（Apache-2.0）提供，不包含在 GPL-2.0-only 的核心包 `zte-iptv-msd` 中；核心包只保留轻量挂载入口，检测到扩展文件存在时才暴露 `/playlist.m3u`、`/iptv.m3u`、`/player`、`/mpegts.min.js` 与 LuCI「播放列表获取」页签。扩展包声明依赖 `luci-app-zte-iptv`、`zte-iptv-msd`、`ucode`、`ucode-mod-fs`、`ucode-mod-uci`、`curl`、`openssl-util`、`ip-full`、`ip-bridge`、`kmod-macvlan`；`udhcpc` 使用 BusyBox 内置 applet（本仓库无独立 udhcpc 包）。安装可选扩展包：`apk add zte-iptv-epg-shanghai`（旧版包管理器用 `opkg install zte-iptv-epg-shanghai`）。

在插件页面填写本机机顶盒的 IPTV 认证参数并启用后，后台守护进程自动完成上海电信 EPG 认证链，解析频道名与组播地址，生成可直接给 PotPlayer / VLC / TiviMate 等播放器使用的 M3U。全部配置项归属 `zte_msd.main` 与 LuCI 页面，不需要 Python 或额外手工脚本；机顶盒的 UserID / SN / MAC 只保存在本机 UCI，**公开展示的预设与文档不包含真实凭证**。

### 9.1 页面配置预设

前置：已安装可选扩展包 `zte-iptv-epg-shanghai`，已按第 3 节启用 A+B 混合口（`ipoe_bridge_hybrid`）并按第 8 节启用仅直播 MSD。进入 **IPTV 专网 → 单播转换 → 播放列表获取**：

| 配置项 | UCI 键（`zte_msd.main`） | 预设 / 说明 |
| :--- | :--- | :--- |
| 启用播放列表自动获取 | `playlist_enabled` | `1`（默认 `0`） |
| 认证服务器 (Auth Host) | `playlist_auth_host` | `222.68.208.73:7001` |
| 自动刷新间隔（秒） | `playlist_interval` | `900`；`0` 表示仅手动刷新，小于 60 秒按 60 秒处理 |
| 机顶盒 UserID | `playlist_userid` | **必须填写真实 IPTV 业务账号**，不能伪造，否则 ottauth 返回 `2001` 用户不存在；占位示例 `12345678@etv1`（不是宽带账号） |
| 机顶盒序列号 | `playlist_sn` | **必须非空**；实测上海电信只要求 SN 非空，可填真实 SN/STBID，也可填随机非空值（建议真实）；占位示例 `12345678901234567890` |
| 机顶盒 MAC | `playlist_mac` | **必须非空且符合 MAC 格式**；实测可填随机合法 MAC，建议填真实 MAC（可填背标 MAC）；占位示例 `AA:BB:CC:DD:EE:FF` |

页面提供「**一键填入上海电信预设**」：只填入 `playlist_auth_host=222.68.208.73:7001`、`playlist_interval=900`（占位值分别为 `222.68.208.73:7001` 与 `900`），不会填入真实凭证。本插件仅内置上海电信 EPG 自动认证，不提供无意义的数据源选择或自定义 URL 字段。填写机顶盒真实 UserID（必填）、SN 与 MAC（建议真实，非空即可）后点击「**启用并应用单播转换**」持久化并启动后台刷新；之后可随时点击「**立即刷新播放列表**」——它会先保存当前 MSD 表单并立即拉取一次。

> 不知道 UserID / SN / MAC 怎么获取？见第 10 节「通过抓包获取 IPTV UserID / SN / MAC」。

### 9.2 后台拉取机制

- 启用后由 procd 在 `zte-iptv-msd` 服务下增加 `playlist` 实例，运行 `/usr/libexec/zte-iptv-playlist daemon`；这些脚本由扩展包安装，核心包仅在检测到扩展脚本时启动。停止服务或关闭播放列表时自动结束并清理。
- 每次刷新根据 `network.lan.device`、UCI bridge section（与 `zte-iptv-ctl find_br_lan_section()` 相同的配置化父桥回退，支持如 `network.lan.device=br-lan.1` → 父桥 `br-lan`）以及 `zte_iptv.main.vlan_id` 动态解析 `<bridge>.<vlan_id>`，不再硬编码 `br-lan.85`；在其上临时创建 `bp<vlan_id>`（VLAN 85 时为 `bp85`）macvlan 接口，通过 `udhcpc` 一次性获取 B 面 `30.150.x.x` 地址；只添加上海电信认证/EPG 网段的策略路由，**不安装默认路由**，不改变 `br-lan.<vlan_id>` 静态地址、主 WAN 或机顶盒配置；拉取结束或收到 EXIT/INT/TERM 时由 `trap` 清理逻辑删除临时接口与临时 HTTP/Cookie 文件。
- 认证 `authenticator` 的明文 JSON 直接通过管道 stdin 交给 `openssl enc`，不再写入 `/var/run/zte-iptv-msd/.playlist.aes.in`；wrapper 使用 `umask 077`，正常或异常退出都会清理 `.playlist.http.body`、`.playlist.cookies` 等临时文件。
- 认证链：`4kLogAuth.do`（GET + POST 取 `encrytoken`）→ `ottauth`（`authenticator` 为 AES-128-ECB，密钥 `MD5("123456")`，明文 JSON 含 `Randon`/`EncryToken`/`UserID`/`SN`/`MAC`/`MagicCode`/`UpdateTime`，**不包含 IP 字段**）→ EPG `index.jsp` / `funcportalauth.jsp` / `portal.jsp` → `AuthByAjax.jsp` → `epg7getChannelByAjax.jsp`。
- 频道名来自 EPG 频道表 JSON（`name`、`mixNo`、`ID`），与 `ottauth` 的 `channelArray` 按 PID 零填充规则匹配组播地址；4K 频道带内置名称映射。EPG 未收录的频道显示为 `频道 <编号>`。
- 生成 `/var/run/zte-iptv-msd/playlist.m3u` 与 `/var/run/zte-iptv-msd/playlist.status.json`；失败时**保留上一份有效 M3U**，记录 `last_error`、`last_success`、频道数，约 60 秒后重试；每次刷新都会重新认证，不依赖长期会话；`playlist_interval=0` 时守护进程不自动拉取，重启 MSD 会保留上一份有效 M3U 供手动刷新前继续使用。

### 9.3 为什么必须认证（2026-12-26 实测）

在上海电信 B 面临时接口（`bp85t`，不改动机顶盒）上验证 EPG 授权链的必要性：

- **无会话直接访问 EPG**：不带 Cookie 请求 `218.83.165.39:8084/iptvepg/frame1413/portal.jsp`、`service/auth/AuthByAjax.jsp?action=auth`、`function/ajax/epg7getChannelByAjax.jsp`（GET 与 POST `action=getChannelList&cateID=000406`）均返回 `302` 到 `/iptvepg/function/rebuildsessionrequest.jsp?frameurl=...`；跟随跳转后页面为 `<title>rebuildsession</title>`，要求机顶盒端 `Authentication.CTCGetConfig("UserToken")` 重建会话；带随机 `JSESSIONID` 同样被重定向。`/iptvepg/frame1413/` 与 `/iptvepg/` 直接访问为 404；备用主机 `218.83.165.50:8084` 本次从 B 面超时不可达。
- **只做 4kLogAuth 不 ottauth**：完成 `pre4kLogAuth` GET 与 `r4kLogAuth`（已取得 `encrytoken`）后，Cookie Jar 为空，没有 EPG `SessionID`/UserToken；用该 Cookie 请求 `portal.jsp`、`AuthByAjax.jsp` 与频道接口仍全部 `302` 到 `rebuildsessionrequest.jsp`。
- **缺失/错误参数**（客户端绕过本地校验后实测）：缺 UserID（只带 SN/MAC 或全空）在 `pre4kLogAuth` 得到故障代码 `2023`「智能机顶盒参数不全错误」，无表单；缺 SN 在 `r4kLogAuth` 得到 `2901` 系统异常错误页，无 `encrytoken`；缺 MAC 时 `r4kLogAuth` 成功但 `ottauth` 得到 `2006` 机顶盒异常，无 `usertoken`；伪造 UserID 在 `ottauth` 得到 `2001` 用户不存在，无 `usertoken`。SN/MAC 缺失会被拒，但非空时本次用随机/错误值配真实 UserID 也可返回 217 频道（运营商当前校验较宽松）；插件仍建议填写真实机顶盒 SN/MAC，不依赖该宽松行为。
- **结论**：必须先经 `4kLogAuth → ottauth` 获取 `usertoken`/EPG `SessionID`（`funcportalauth` 的 `jsSetConfig`），再访问 `portal.jsp` → `AuthByAjax.jsp` → `epg7getChannelByAjax.jsp`；无法跳过认证直接拉取频道表。UserID 必须真实（伪造返回 2001），SN/MAC 必须非空（实测可随机，建议真实）；该流程只依赖本机 UserID/SN/MAC 与临时 B 面网络，不依赖机顶盒在线或修改机顶盒配置。

### 9.4 4022 HTTP 入口与 M3U

- `http://<光猫主 LAN IP>:4022/`（`/index.html` 与 `/status` 同页）：状态页，显眼位置提供 M3U 下载/打开链接，并在浏览器中异步加载频道按钮；加载成功后清空“正在加载频道列表...”占位文字，仅当 `playlist.m3u` 不存在或加载失败时显示提示。点击频道按钮打开 `http://<光猫主 LAN IP>:4022/player?url=<流路径>&name=<频道名>`。未安装扩展包时不显示播放列表区块；直接访问扩展路径则返回 `404`。
- `http://<光猫主 LAN IP>:4022/player`（`/player.html` 同页，由扩展包 `zte-iptv-epg-shanghai 1.0.0-r1` / 核心 `zte-iptv-msd 1.0.0-r11` 提供）：HTML5 网页播放器，使用本机自托管 `/mpegts.min.js`（mpegts.js 1.8.0，Apache-2.0，位于 `/usr/share/zte-iptv-msd/`）＋ MSE 播放 `/rtp/<组播IP>:<端口>` 直播流；页面包含 `<video controls>`、返回频道列表链接、正在播放的频道名与流地址、加载/错误状态、重新连接按钮以及 PotPlayer/VLC 直链和 M3U 链接。仅允许同源 `/rtp/...` 或 `/udp/...` 地址，不依赖公网 CDN。传给 mpegts.js 的流地址使用绝对地址（`window.location.origin + streamUrl`），避免 Worker 内 fetch 相对路径报 NetworkError；错误事件用 `JSON.stringify(info)` 展示详情而不是 `[object Object]`。开启 token 时，页面动态加载 `/mpegts.min.js?token=...`，并自动把 token 带入 M3U/iptv.m3u/状态页链接、直链与 mpegts.js 播放地址。
- `http://<光猫主 LAN IP>:4022/mpegts.min.js`：自托管 mpegts.js 静态资源（`application/javascript; charset=utf-8`，可缓存 1 天）；`mpegts.LICENSE` 随扩展包安装。
- `http://<光猫主 LAN IP>:4022/playlist.m3u`（别名 `http://<光猫主 LAN IP>:4022/iptv.m3u`）：仅当扩展包已安装时提供；每次请求实时读取最新 M3U，返回 `Content-Type: audio/x-mpegurl; charset=utf-8` 与 `Content-Disposition: inline; filename="playlist.m3u"`。在 PotPlayer / VLC 中选择「打开 URL」填入该地址即可加载频道列表；也可直接下载。若设置了 `zte_msd.main.token`，响应会动态为每条 `/rtp/`、`/udp/`、`/fcc/` URL 追加当前请求的 `?token=...`（已有查询串时用 `&token=`），磁盘上的 M3U 文件本身不保存 token。
- M3U 为 `#EXTM3U` 标准格式，每条包含 `#EXTINF:-1 tvg-id="..." tvg-chno="..." tvg-name="..." group-title="IPTV",<频道名>` 与 `http://<光猫主 LAN IP>:4022/rtp/<组播IP>:<端口>`；不写死任何频道地址。
- `http://192.168.1.1:4022/status.json` 提供 MSD 运行状态；`ubus call luci.zte-iptv status` 的 `playlist` 对象与 `zte-iptv-ctl status` 同步暴露 `installed`、`enabled`、`m3u_url` 与 `status`（`ok`/`last_success`/`channel_count`/`last_error` 等）。
- 默认 `zte_msd.main.token` 为空时，局域网内访问 4022 无需鉴权；一旦设置 token，所有 4022 路径（`/`、`/status`、`/playlist.m3u`、`/iptv.m3u`、`/player`、`/mpegts.min.js` 与 `/rtp/...` 等）都必须携带 `?token=<TOKEN>`（或 `r2h-token=`），否则返回 `403`。从 `http://<光猫主 LAN IP>:4022/?token=<TOKEN>` 打开页面后，状态页会自动把 token 透传到 M3U fetch、M3U 链接与频道播放器链接；`player.html` 会把 token 透传到 mpegts.min.js 与播放流。修改 token 后重新下载 M3U 即可；直接使用 PotPlayer / VLC 时请在 URL 后附带 `?token=<TOKEN>`。

### 9.5 验证（2026-12-26 实测）

在仅由 `luci-app-zte-iptv` 插件管理的光猫（旧 `iptv-hybrid-setup`、`99-iptv-hybrid` 与旧 nft include 已移除）上验证：

- 页面预设参数（`222.68.208.73:7001` / 900 秒）+ 本机机顶盒 UserID / SN / MAC 保存后，`/usr/sbin/zte-iptv-ctl playlist-refresh` 返回 `{"ok":true}`，生成 217 个频道（约 36 KB M3U）；
- IP 字段实测（2026-12-26）：`ottauth` 的 `authenticator` 中 **省略 IP 字段、空串、`0.0.0.0`、`000.000.000.000`、bp85 临时 DHCP 地址（原样或补零）、机顶盒真实 IP（补零或原样）以及任意错误 IP** 均成功返回完整 217 频道列表，说明认证服务器不校验该字段；因此 `playlist_stb_ip` 与 IP 字段已从插件 UI、UCI、默认配置和代码中彻底移除；
- `curl -D - http://192.168.1.1:4022/playlist.m3u` 返回 `200 OK` 与 `audio/x-mpegurl; charset=utf-8`，内容条目的地址均为 `http://192.168.1.1:4022/rtp/...`；
- 从 M3U 中选择当前频道（如上海电信组播示例 `233.18.204.79:5140`，CCTV-13HD），电脑 `curl --max-time 6` 收到约 6.7 MB、35,847 个 188B TS 包且 0 同步错误；用 PotPlayer 打开同一 URL 播放正常，MSD status 显示 `active_channels=1`、客户端 `192.168.1.100`、约 9 Mbps，`bytes` 从约 16.9 MB 增至 20.3 MB（3 秒）；
- 故意将 Auth Host 改为不可达地址：刷新失败但 M3U 文件 MD5 不变，旧 `last_success` 与 217 频道计数保留；恢复后刷新成功；
- `playlist_interval=0` 重启 MSD 后保留旧 M3U 且不会自动请求认证；恢复 `900` 并重启后自动重新拉取；
- `zte-iptv-ctl apply-msd`、`stop-msd` 后重新启用、模拟 `lan` hotplug（删除 `br-lan.85` 后触发 `ACTION=ifupdate INTERFACE=lan`）均可自动重建 `br-lan.85` / 重启 MSD / 重新拉取播放列表；机顶盒 A 面租约 `192.168.1.210`、A+B 桥接与 NPU L2 slot 保持正常。
- 授权必要性：无 Cookie/仅 4kLogAuth/缺参数均无法取得频道表，完整 `4kLogAuth → ottauth` 才可拉取 217 频道（详见 9.3）；默认未设置 `zte_msd.main.token` 时 `curl http://192.168.1.1:4022/playlist.m3u` 匿名返回 200（2026-12-26 实测），设置 token 后的统一鉴权行为见 9.4 与 2026-12-27 复测记录。
- 网页播放器/占位修复（2026-12-26）：`GET /` 返回 200；无头 Edge 执行页面 JS 后 DOM 中不再含“正在加载频道列表...”占位文字，频道按钮指向 `/player?url=...&name=...`；`GET /player?url=%2Frtp%2F233.18.204.79%3A5140&name=CCTV-13HD` 与 `GET /mpegts.min.js`（273,227 字节，`application/javascript; charset=utf-8`）均返回 200；`/playlist.m3u` 仍返回 200 与 217 条目，`/rtp/...` 流保持正常。浏览器复测 CCTV-13HD 页面状态显示“正在播放：CCTV-13HD”，无 NetworkError；无头浏览器未完成实际画面解码，页面/JS 逻辑已通过 DOM 与 mock 验证；浏览器端实际解码能力取决于编码（H.264 通常可播，4K HEVC 可能不支持）。

- **2026-12-27 整改复测（拆包 / token / 清理）**：
  - 拆包暴露检测：临时移走扩展文件模拟未安装时，`/playlist.m3u`、`/iptv.m3u`、`/player`、`/mpegts.min.js` 全部返回 `404`，`/` 状态页 HTML 不含任何 `playlist`/`m3u`/`chlist` 内容且仍正常显示状态表；恢复扩展文件后全部返回 `200`，`ubus call luci.zte-iptv status` 中 `playlist.installed=true`。
  - token 鉴权：临时设置包含 `+`、`/` 的测试 token（验证 URL 编解码后已清除，当前 token 为空）后，所有 4022 路径在无 token 时均返回 `403`；带 URL 编码 `?token=...` 的 `/`、`/status`、`/playlist.m3u`、`/iptv.m3u`、`/player`、`/mpegts.min.js`、`/status.json` 全部返回 `200`。`/playlist.m3u` 返回 217 条流地址且全部动态附带 `?token=...`，磁盘上的 `/var/run/zte-iptv-msd/playlist.m3u` 本身不含 token。无头 Edge 打开带 token 的状态页后“正在加载频道列表...”占位已清空，频道按钮/直链均带 token；播放器页动态加载 `/mpegts.min.js?token=...` 且 `ch-url`、raw 直链和 mpegts.js 播放地址均带 token。带 token 的 `/rtp/233.18.204.79:5140` 拉流 5 秒得到 5,560,100 字节、188B 对齐且 TS 首字节为 `0x47`。清除 token 后匿名 `/` 恢复 `200`。
  - 刷新与清理：`zte-iptv-ctl playlist-refresh` 约 6 秒成功生成 217 频道；刷新进行中 `/var/run/zte-iptv-msd/` 只出现权限 `0600` 的 `.playlist.cookies` 等临时文件、**没有 `.playlist.aes.in`**；结束后临时文件全部清理，M3U/状态文件为 `0600`，`bp85` 接口已删除。对刷新进程发送 SIGTERM 后 `bp85` 同样被 `trap ... EXIT INT TERM` 清理，playlist daemon 不受影响。
  - 回归：`zte-ponctl l2br --json` 保持 `active_count=1`；`br-lan` 仍含 `lan1`–`lan4`、`pon.85`、`pon.51`，`lan2` 保持 VLAN1 untagged + VLAN85 tagged；`br-lan.85`（`10.254.254.2/30`）存在；机顶盒 A 面租约 `192.168.1.210` 保持不变；最终 token 已恢复为空。

### 9.6 已知限制

- 仅内置上海电信 EPG 自动认证，无数据源选择或自定义 URL 源。
- 仅用于直播列表；FCC 快速切台与 RTSP 回看未启用，EPG 节目单、点播与回看仍由机顶盒或运营商应用完成。
- 频道名称和数量以运营商 EPG 返回为准。
- 认证请求的 UserID 必须为本机机顶盒真实业务账号；SN/MAC 必须非空（实测当前可随机，建议填真实值）。请仅在自有设备上使用，不要把这些值提交到公开仓库、Issue 或 PR。
- 4022 默认对局域网无鉴权开放；开启 `zte_msd.main.token` 后所有 4022 路径均需 `?token=...`，状态页/播放器/M3U 会自动透传 token，但请勿在不可信网络中暴露 4022 端口或分享带 token 的 M3U。
- 浏览器网页播放器依赖 MSE/H.264；4K HEVC 等浏览器不支持解码的频道可能黑屏/报错，页面会提示改用 PotPlayer / VLC 或打开 M3U。未内置公网 CDN fallback，完全依赖本机自托管 `/mpegts.min.js`。

## 10. 通过抓包获取 IPTV UserID / SN / MAC

上海电信 A+B 混合口正常、机顶盒接 `lan2`、光猫可 SSH 时，可以从机顶盒开机认证请求中读到 `UserID` 与 `SN`；MAC 可直接看机顶盒背标或系统信息。先确认以下前提：

- 机顶盒接在 `lan2`，插件 A+B 混合口（`ipoe_bridge_hybrid`）运行正常，SSH 可登录光猫（下文命令均以 root 在光猫执行，按实际接口名调整 `lan2` / `br-lan.85`）；
- 机顶盒「终端管理/自检页」只显示宽带号，**不是 IPTV UserID**，专家入口通常需要密码；`UserID` 形如 `12345678@etv1`，**必须使用机顶盒真实 IPTV 业务账号**（伪造或不存在会在 `ottauth` 返回 `2001` 用户不存在）；文档中的示例值仅作格式参考；
- `SN` 必须非空（实测随机非空值也可通过 `r4kLogAuth`，建议真实）；`MAC` 必须非空且为合法 MAC（实测随机合法 MAC 也可通过 `ottauth`，建议真实背标 MAC）；缺失 `SN` 会在 `r4kLogAuth` 返回 `2901`，缺失 `MAC` 会在 `ottauth` 返回 `2006`；
- 抓包文件含认证参数/会话 token，属于敏感信息：仅保存到本机临时目录，取证后立即删除，**不要提交到公开仓库、Issue 或 PR**。

### 10.1 常规方法（B 面单播未走 NPU offload 时）

当 B 面单播在 CPU 上可见（例如 `zte-ponctl l2br --json` 没有 active 的 PON slot，或 `br-lan.85` 上能看到 B 面 HTTP 单播）时，直接抓机顶盒开机认证：

```sh
# 在路由器抓 B 面（按实际接口调整；若在 lan2 抓不到 tagged 单播，可用 br-lan.85 或在过滤器加 vlan 85 and）
tcpdump -i lan2 -A -nn -s0 'tcp port 7001 or tcp port 80'
# 若桥 VLAN 接口可见：
tcpdump -i br-lan.85 -A -nn -s0 'tcp port 7001 or tcp port 80'
```

1. 保持 tcpdump 运行，给机顶盒断电再上电（或重启机顶盒），等待其启动进入正常画面；
2. 在抓包输出中查找：

   ```text
   GET /iptv3a/4kLogAuth.do?Action=Login&UserID=<USERID>&SN=<SN>&Type=iptv4k&Mode=MENU.SMG-4K&FCCSupport=1
   ```

3. 对 `UserID` 与 `SN` 做 URL 解码（如 `%40` → `@`），取 `UserID`（形如 `12345678@etv1`）与 `SN`；
4. MAC 可看机顶盒背面标签/系统信息，或从抓包中的 HTTP 请求参数读取（若 B 面请求中带 MAC）；
5. 停止 tcpdump（`Ctrl+C`），删除临时抓包。

### 10.2 ZWRT A+B 混合口（NPU L2 offload 已激活，单播抓包看不到时）

`zte-ponctl l2br --json` 显示 PON slot active 时，VLAN 85 单播由 NPU 硬件直通，CPU 侧 `br-lan.85` 看不到 B 面 HTTP；需临时让 `pon.51` 变为 learning/flood 口，触发 NPU `multi_pon_ports` reject，使 VLAN 85 退回 CPU 软桥后抓包：

1. 先记录当前状态并确保机顶盒业务正常：`zte-ponctl l2br --json`（应看到 `active_count>=1`，slot 含 `pon=pon.85 mcast=pon.51`）。
2. 临时关闭 `pon.51` 的非学习标记（触发 NPU reject、VLAN 85 走 CPU）：

   ```sh
   bridge link set dev pon.51 learning on flood on
   [ -w /sys/class/net/br-lan/brif/pon.51/learning ] && echo 1 > /sys/class/net/br-lan/brif/pon.51/learning
   [ -w /sys/class/net/br-lan/brif/pon.51/unicast_flood ] && echo 1 > /sys/class/net/br-lan/brif/pon.51/unicast_flood
   zte-ponctl l2br --json   # 应不再显示 active 的 PON slot（或 active_count=0）
   ```

3. 抓 B 面流量（只抓单播，避免组播把 pcap 撑大）：

   ```sh
   tcpdump -i br-lan.85 -n -s0 -U -w /tmp/stb-auth.pcap 'ip and not multicast'
   # 可选：同时抓 lan2 上的 VLAN 85 单播
   # tcpdump -i lan2 -n -s0 -U -w /tmp/stb-auth-lan2.pcap 'vlan 85 and ip and not multicast'
   ```

4. 给机顶盒断电再上电（或重启机顶盒）一次，等其启动完成并能正常播放后，按 `Ctrl+C` 停止抓包；
5. **立即恢复硬件加速**：

   ```sh
   /usr/sbin/zte-iptv-ctl hybrid-sync
   zte-ponctl l2br --json
   ```

   确认 PON slot 重新 active（`active_count>=1`、slot 含 `pon=pon.85 mcast=pon.51`），且机顶盒直播/点播/回看恢复正常。若 `hybrid-sync` 后未恢复，可手工还原并再次同步：

   ```sh
   bridge link set dev pon.51 learning off flood off
   [ -w /sys/class/net/br-lan/brif/pon.51/learning ] && echo 0 > /sys/class/net/br-lan/brif/pon.51/learning
   [ -w /sys/class/net/br-lan/brif/pon.51/unicast_flood ] && echo 0 > /sys/class/net/br-lan/brif/pon.51/unicast_flood
   /usr/sbin/zte-iptv-ctl hybrid-sync
   zte-ponctl l2br --json
   ```

   另可核对 `cat /sys/class/net/br-lan/bridge/multicast_snooping` 为 `0`（`hybrid-sync` 会恢复混合口运行时状态）。

6. 解析抓包：

   ```sh
   tcpdump -A -nn -s0 -r /tmp/stb-auth.pcap 'tcp port 7001' | grep -E '4kLogAuth|UserID=|SN='
   ```

   找到 `GET /iptv3a/4kLogAuth.do?Action=Login&UserID=<USERID>&SN=<SN>&Type=iptv4k&Mode=MENU.SMG-4K&FCCSupport=1`，URL 解码后取 `UserID` 与 `SN`；也可把 pcap 复制到 PC 用 Wireshark/字符串/正则解析。MAC 可在机顶盒背面标签、系统信息或抓包中的请求参数中获取（缺失 MAC 会导致 `ottauth 2006`，缺失 SN 会导致 `r4kLogAuth 2901`，伪造 UserID 会导致 `ottauth 2001`）。
7. 抓包/关闭 offload 期间可能短暂影响机顶盒直播、点播或回看，完成后必须确认硬件卸载已恢复；最后删除临时 pcap：

   ```sh
   rm -f /tmp/stb-auth.pcap /tmp/stb-auth-lan2.pcap
   ```

> 如果只需确认参数，可只保留包含 `4kLogAuth.do` 的最小抓包输出；不要将完整 pcap、UserID、SN、MAC 上传到公开仓库、Issue 或 PR。

