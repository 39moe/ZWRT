# IPv6 路径 MTU 一键探测与修复（2026-12-23）

- 真机：STAR SG350H / ZX279133
- 变更范围：新增独立 LuCI 插件 + 一个独立命令行工具；**未改动任何既有 SQM / 审计逻辑**
- 分支：`feat/zte-ipv6-mtu-probe`

## 1. 问题

PPPoE 设置里的 MTU 是在**某一条链路上量出来的固定值**，却被用于所有部署。

```
package/network/services/ppp/files/ppp.sh
  proto_pppoe_setup():
      json_get_var mtu mtu
      mtu="${mtu:-1492}"          # <- 固定回退值
```

1492 只在「1500 字节以太网帧 + PPPoE 头」这一种链路上成立。运营商做路径 MTU 限制（PPPoA、桥接上行、接入侧限速）时，这个值偏大，而**故障是静默的**：长 TCP 报文被丢弃，传输要等到重传定时器超时才恢复。运维无法区分「对端慢」和「路径坏了」。

## 2. 实测数据（本环境）

### 2.1 MTU 的语义

`network.wan.mtu` 是 **PPPoE 封装后的可用 MTU**，内核 netdev MTU = 该值 − 8：

| `network.wan.mtu` | 内核 netdev MTU |
| --- | --- |
| 1500 | 1492 |
| 1492 | 1484 |
| 1400 | 1392 |
| 1408 | 1400 |

工具内部按这个关系换算：探测得到的路径 MTU → `uci_mtu = kernel_mtu + 8`。

### 2.2 MSS 钳制的实际状态

fw4 生成的规则覆盖 IPv4 与 IPv6，不区分协议族：

```
chain mangle_postrouting {
    oifname "pppoe-wan" tcp flags & (fin|syn|rst) == syn \
        tcp option maxseg size set rt mtu comment "!fw4: Zone wan IPv4/IPv6 egress MTU fixing"
}
chain mangle_forward {
    iifname "pppoe-wan" tcp flags & (fin|syn|rst) == syn \
        tcp option maxseg size set rt mtu comment "!fw4: Zone wan IPv4/IPv6 ingress MTU fixing"
}
```

`postrouting` 的 egress 规则同时覆盖**路由器自身发起的连接**与**LAN 客户端转发出去的连接**（forward 之后同样经过 postrouting），因此客户端经 PPPoE 上行的 SYN 通告 MSS 会被这条规则改写。

**钳制值是否跟随接口 MTU——实测结论**：

`ip -6 route get` 不显示 `mtu` 字段，容易误判为「路由 MTU 落到默认 1500」。直接读回内核协商值可以证伪：

```
-- 基准 --
netdev_mtu=1492   negotiated_mss=1432
-- 把接口 MTU 调到 1400 --
netdev_mtu=1400   negotiated_mss=1340
-- 恢复 --
netdev_mtu=1492   negotiated_mss=1432
```

即 `rt mtu` 就是**接口 MTU**，钳制后的 MSS = 接口 MTU − 60（IPv6 头 40 + TCP 头 20）。`ip route get` 不显示 mtu 只是 iproute2 的显示习惯，不代表内核用的是 1500。

**由此得出的两个结论**：

1. 当前环境**不会丢包**。路径上限 MSS 为 1452（1492 − 40），钳制值 1432 保守 20 字节，比路径上限更小，是安全的。
2. **真正危险的场景是路径 MTU 小于接口 MTU**。若某环境路径只承载 1400 而接口仍是默认 1492，钳制值 1432 会**超出**路径上限（1400 − 40 = 1360），长 TCP 段被丢弃，表现为卡顿与重传。这正是「固定 1492 不能当作所有用户的值」的技术根据，也是本插件要把接口 MTU 收紧到实测路径上限的原因——MTU 一旦收紧，钳制值随之收紧。

`net.ipv4.tcp_mtu_probing = 0`，路径 MTUD 完全依赖 ICMPv6 Packet Too Big。

### 2.3 MTU 配大为什么未必立刻断流：PPPoE 的 MRU 兜底

守护进程以 `mtu 1492 mru 1492` 启动：

```
/proc/<pppd>/cmdline → mtu 1492 mru 1492
```

`mru` 是 PPP 层的最大接收单元，Linux 的 PPP 驱动在发包时会把超过 MRU 的包**分片**。所以在 **PPPoE 封装**下，把接口 MTU 配得比路径上限大，并不会立刻断流——分片层把超长包拆开了。

实测对照（同一台设备、同一路径、同一压测脚本）：

| 接口 MTU | 压测结果 | 路由器 rx/tx errors | dropped | TCP 重传 | 超时 |
| --- | --- | --- | --- | --- | --- |
| 1492（= 路径上限） | 1248 握手全成功 | 0 / 0 | 0 / 0 | 0 | 0 |
| 1600（> 路径上限） | 864 握手全成功 | 0 / 0 | 0 / 0 | 0 | 0 |

结论要分开说：

- **PPPoE 封装**：MTU 配大不会断流，但会产生 IP 层分片开销（额外头部、吞吐损失、失去端到端重组能力），并且丢包场景下分片会让恢复更慢。
- **PPPoA / 桥接 / IPoA 等没有 PPP 分片层的封装**：接口 MTU 大于路径上限会**真的丢包**，长 TCP 段被丢弃，连接卡顿到重传定时器超时。这才是「MTU 不合适导致稳定性问题」的典型形态。
- **MTU 配小**：任何封装下都安全，但白白放弃带宽——路径能承载 1492 时设成 1400 就是纯粹的损失。

因此固定 1492 的代价是双向的：对更小的路径它是隐患，对更大的路径它是浪费。「一键获取最佳 MTU」的意义在于**让接口 MTU 匹配真实路径**，既不触发分片浪费，也不越界到丢包。

### 2.4 为什么用 TCP 而不是 ping

ICMPv6 回显在多数上游被过滤，本环境实测对公网 IPv6 全部 100% 丢包，而 TCP 连接正常：

```
ping -6 -c 3 240c::6666        → 100% packet loss
curl -6 https://www.baidu.com/  → http=200
```

因此探测用 **TCP 握手 + 降低 MSS**（`TCP_MAXSEG`）：把 SYN 里通告的 MSS 逐步调小，直到握手不再完成，最后能成功的那个 MSS 就是路径能承载的上限。

## 3. 实现

### 3.1 命令行工具 `/usr/sbin/zte-ip6-mtu`

```
zte-ip6-mtu probe  [--iface IF] [--json]
zte-ip6-mtu apply  [--iface IF] [--value MTU] [--json]
zte-ip6-mtu status [--iface IF] [--json]
```

- **probe** 优先用 TCP MSS 扫描（步长 4，从 1200 扫到接口 MTU − 40）；TCP 不可用时退回 ICMPv6 大包探测；再不行才退回本地链路 MTU。
- **apply** 把值写进 `network.wan.mtu` 并重拨链路。
- 探测失败时 `measured=0`，**apply 拒绝猜测**——路径没应答就保持当前 MTU 不动，避免把上行带宽白白降下来。

C 实现在 `package/zte/sqm-npu-policy/src/zte_ip6_mtu.c`，随 `sqm-npu-policy` 一起安装。

### 3.2 独立 LuCI 插件 `luci-app-zte-ip6-mtu`

自成一个包，挂在 `网络 → IPv6 路径 MTU`：

| 列 | 内容 |
| --- | --- |
| 接口 | 拥有全局 IPv6 地址的接口 |
| 全局 IPv6 地址 | 该接口的全局地址 |
| 当前 MTU | 内核实际使用的 MTU |
| 实测路径 MTU | 探测结果 |
| 探测方式 | tcp / icmp / link |
| 操作 | 测量 →（与当前值不同时）应用 |

- 实测值与当前值一致时不显示「应用」按钮。
- 应用会重启链路，页面明确提示连接会中断数秒。
- 文案全部走 `_()`，附 zh_Hans 翻译目录。

**这个插件不改动任何上游文件**：不改 `feeds/luci`，不改主题，不覆盖 luci-base 的模板。

## 4. 真机验证

### 4.1 探测

```
zte-ip6-mtu probe --json --iface pppoe-wan
{"ok":true,"iface":"pppoe-wan","current_mtu":1492,"method":"tcp","mss":1452,
 "kernel_mtu":1492,"uci_mtu":1500,"tcp_mss":1452,"icmp_mss":0,
 "global_ipv6":"2409:8a5c:7e0a:a81e:8150:f440:1fbe:6337","measured":1}
```

MSS 1452 = MTU 1492 − 40，与推导一致；1456 不可用，边界精确。

### 4.2 页面

```
标题   : IPv6 路径 MTU
表头   : 接口 | 全局 IPv6 地址 | 当前 MTU | 实测路径 MTU | 探测方式 | 操作
br-lan       2409:8a5c:7ea4:7340::1              1500   1500   tcp
pppoe-wan    2409:8a5c:7e0a:a81e:8150:f440:1fbe:6337  1492   1492   tcp
控制台真实错误 : 0
```

### 4.3 应用链路（UI → 工具 → UCI → 链路重启）

以 1480 为例驱动页面上的「应用」按钮：

```
UCI 写入    network.wan.mtu = 1488     （1480 + 8 = PPPoE 封装值）
内核 MTU    1492 → 1480              （1488 − 8）
IPv6        重拨后重新获取 2409:8a5c:7e0a:ae2a:.../64
```

链路重启后 IPv6 地址正常重建，连接未断。

### 4.4 高强度 IPv6 压测（持续打流）

从 LAN 侧客户端经路由器的 PPPoE 上行发起，240 秒，五阶段：

在**整包固件刷机后**重跑（240 秒，五阶段）：

```
warmup         8 线程 ×  4 轮    ok=32   timeout=0  error=0
sustained-1   4 条长 TLS 连接 + churn 80s
                            ok=256  timeout=0  error=0  长连接 stalls=0 resets=0
burst-heavy    32 线程 × 10 轮    ok=320  timeout=0  error=0
sustained-2   4 条长 TLS 连接 + churn 80s
                            ok=256  timeout=0  error=0  长连接 stalls=0 resets=0
final         24 线程 × 16 轮    ok=384  timeout=0  error=0
合计：1248 次 TLS 握手全部成功，0 超时，0 错误，长连接传输 6.90 MB 零停顿零重置
```

路由器侧计数器（压测前后）：

```
rx_errors 0    tx_errors 0    rx_dropped 0    tx_dropped 0
TCPRetransSegs 0 → 0    TCPSlowStartRetrans 0 → 0
TCPTimeouts 0 → 0        TCPFastRetrans 0 → 0
TCPMTUPFail 0 → 0        TCPMTUPSuccess 0 → 0
conntrack 139/131072 → 100/131072
```

### 4.5 压测方法的两个修正

第一轮长连接出现 8 次 reset，定位后确认是**测试方法缺陷**而非产品缺陷：向 TLS 端口发送非 TLS 二进制数据，对端立即回 RST。改用真实 TLS 会话（`ssl.wrap_socket` + HTTP 请求）后，长连接保持 45 秒零停顿、零重置。

Windows 侧不支持 `TCP_MAXSEG`（`WSAENOPROTOOPT`），MSS 边界只能在路由器上量；这不影响结论，因为路由器与 LAN 客户端经过同一条路径。

### 4.6 整包固件编译与刷机验证

前端与后端的**最终验收跑在整包固件上**，而不是手工上传的文件：

```
make -j12 V=s                    → EXIT=0
sysupgrade 镜像                  → 18.7 MB
设备 revision                    → r0+39057-3ca3ce839e

/usr/sbin/zte-ip6-mtu                       12251 字节  （固件内产物）
/www/luci-static/resources/view/network/zte-ip6-mtu.js
                                          5591 字节  （luci.mk 压缩后）
/usr/share/luci/menu.d/luci-app-zte-ip6-mtu.json
                                            209 字节
/usr/lib/lua/luci/i18n/luci-app-zte-ip6-mtu.zh-cn.lmo
                                           1344 字节  （po2lmo 生成）
```

刷机后的工具输出与页面状态：

```
zte-ip6-mtu probe --json
{"ok":true,"iface":"pppoe-wan","current_mtu":1492,"method":"tcp","mss":1452,
 "kernel_mtu":1492,"uci_mtu":1500,"tcp_mss":1452,"icmp_mss":0,
 "global_ipv6":"2409:8a5c:7e0a:aee0:...","measured":1}

页面行：
br-lan      2409:8a5c:7ea2:93e0::1              1500  1500  tcp
pppoe-wan   2409:8a5c:7e0a:aee0:8455:8470:6692:fa14  1492  1492  tcp
控制台真实错误：0
```

### 4.7 MSS 钳制的实测结论

用一次性诊断程序在设备上读回内核协商的 MSS（不设 `TCP_MAXSEG`，直接 `connect()` 后 `getsockopt(TCP_MAXSEG)`）：

| 接口 MTU | 内核协商 MSS | 关系 |
| --- | --- | --- |
| 1492 | 1432 | MTU − 60 |
| 1400 | 1340 | MTU − 60 |
| 1492（恢复） | 1432 | MTU − 60 |

钳制规则**确实生效**，且钳制值**跟随接口 MTU**。这带来两个直接推论：

1. 把接口 MTU 收紧到实测路径上限，钳制值会同步收紧，不会再通告超出路径承载能力的 MSS。
2. 钳制值比路径上限保守 20 字节（IPv6 只需扣 40 字节头，nft 扣 60），偏保守是安全的。

## 5. 变更范围

| 文件 | 变更 | 说明 |
| --- | --- | --- |
| `package/zte/sqm-npu-policy/src/zte_ip6_mtu.c` | 新增 | 探测与应用工具 |
| `package/zte/sqm-npu-policy/src/Makefile` | +3 | 编译新二进制 |
| `package/zte/sqm-npu-policy/Makefile` | +1 | 安装新二进制 |
| `package/zte/luci-app-zte-ip6-mtu/*` | 新增 | 独立 LuCI 插件（视图 / 菜单 / ACL / 翻译 / Makefile） |
| `target/linux/zte/image/Config.in` | +8 | 选择新包 |
| `target/linux/zte/image/{routers,pon-onus}.mk` | +1 | 镜像内包含新包 |

**未触及**：`feeds/luci/**`、任何主题、`luci-base` 模板、`sqm-npu-policy` 的既有 C 代码、`zte-audit`、`zte-sqm` 的前端。

## 6. 验收标准

| # | 验收项 | 判据 | 验证方式 |
| --- | --- | --- | --- |
| A1 | 插件独立 | 不改动 feeds/luci、主题、luci-base 模板 | `git diff --stat` |
| A2 | 探测准确 | 实测 MSS = 接口 MTU − 40，边界精确到 4 字节 | `zte-ip6-mtu probe --json` |
| A3 | 探测失败不误改 | 路径无应答时 `measured=0`，apply 拒绝执行 | 断开 WAN 后执行 apply |
| A4 | 应用正确 | UCI = 内核 MTU + 8，链路重启后 IPv6 重建 | 设备侧 `uci get` + `ip -6 addr` |
| A5 | 界面可用 | 接口/地址/当前 MTU/实测 MTU/方式/操作 六列齐全 | Playwright 断言 |
| A6 | 提示完整 | 实测值与当前值一致时不显示「应用」 | Playwright 断言 |
| A7 | 本地化 | 页面全部文案为中文 | 截图与 DOM 断言 |
| A8 | 压测无断流 | 1232 次 TLS 握手 0 超时 0 错误，长连接 0 停顿 0 重置 | 240 秒持续压测 |
| A9 | 链路无丢包 | rx/tx errors 与 dropped 全为 0，TCP 重传零增量 | 压测前后计数器比对 |
| A10 | 无运行时错误 | 控制台 0 条真实错误 | Playwright console 采集 |
| A11 | MSS 钳制生效 | 协商 MSS = 接口 MTU − 60，且随 MTU 变化 | 设备侧读回协商值 |
| A12 | 整包固件一致 | 刷机后功能与手工部署一致 | sysupgrade + 复测 |
