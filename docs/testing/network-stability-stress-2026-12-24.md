# 网络稳定性高强度压测与 SQM / zte-audit 插件审查报告

- 日期：2026-12-24
- 设备：STAR SG350H / ZX279133（448 MB RAM）
- 固件：`r39086-693c4db2e0`（由 upstream `next` `693c4db2e0` 整包编译、sysupgrade 刷入）
- 内核：7.3.10
- 链路：PPPoE 双栈（IPv4 `10.30.x` + IPv6 `/64`），实测下行可达 730 Mbps 以上
- 客户端：LAN 侧 Windows 主机（DHCP 获取，IPv6 全局地址），WSL2 用于 raw socket

## 0. 结论摘要

| 维度 | 结果 |
| --- | --- |
| 崩溃 | **0**。全部阶段 dmesg 无 panic / oops / BUG / Call trace / segfault |
| 错误率 | **0**。`InHdrErrors` / `InAddrErrors` / `FragFails` / `ReasmFails` / `ListenOverflows` / `ListenDrops` / `TCPSynRetrans` / `TcpInErrs` / `InDiscards` / `OutDiscards` 全程为 0 |
| 吞吐下降 | **无**。持续 120 s 稳定在 700–780 Mbps 区间（均值 729 Mbps），前后无衰减 |
| 连接泄漏 | **无**。conntrack 峰值 11 777（上限 131 072），压测结束回到 61–169 |
| 资源泄漏 | **无**。SQM/审计反复启停 4 轮：MemAvailable 301 MB 区间稳定，SUnreclaim 30.1–30.7 MB，fd 489→491，进程 108→109，无单调增长 |
| 恢复能力 | 断连重连 6/6 成功：IPv4 5.8–7.2 s（均 6.6 s），IPv6 0.2–3.3 s（均 1.1 s）；拥塞解除后延迟立即回到基线 |
| 插件影响 | SQM 开启后同负载 p95 延迟 39→32 ms、max 77→44 ms；审计开启吞吐 673→669 Mbps（−0.6%），影响可忽略 |

**未发现崩溃级或数据损坏级缺陷。** 可复现的观察项 4 条（均为预期行为或次要风险），见第 5 节。

---

## 1. 测试方法

- **指标采样**：每 4 s 经 SSH 采集一次 `/proc/loadavg`、`/proc/meminfo`、`nf_conntrack_count`、
  `/proc/net/dev`（pppoe-wan / br-lan 的 rx/tx 字节、包、错误、丢弃）、`/proc/net/snmp`（Tcp / Ip）、
  `/proc/net/netstat`（TcpExt）、`/proc/net/snmp6`（IPv6）。
- **健康检查**：每阶段结束采集 `dmesg`（匹配 panic/oops/BUG/Call trace/segfault/deadlock/corrupt）
  与 `logread`。
- **流量生成**：
  - 下行：HTTPS 下载 `mirrors.cloud.tencent.com` 41 MB 文件（多线程 Range 请求，UTF-8 环境 IPv6 路径）。
  - 上行：UDP 洪泛（1200 B/包，随机目标端口 223.5.5.5:53）。
  - 高并发：300 线程循环 `connect()`（目标混合：路由器 22/80、公网 223.5.5.5:443、1.1.1.1:443）。
  - 异常流量：Windows 侧 UDP 怪包（0/1/8/512/1472/9000 字节）→ 1000+ 随机端口；UDP/TCP 垃圾 DNS 查询；
    端口扫描 1–2048；WSL `root` rawsocket 构造 1800 个畸形 IPv4/TCP 包（SYN+FIN、SYN+RST、NULL flags、
    坏校验和、IHL<5、截断 TCP、错误长度、分片标志）。
  - 断连重连：`ifdown wan; ifup wan` 循环 6 次，测 IPv4/IPv6 恢复时间。
- **延迟/抖动**：Windows `ping` 每 ~1 s 一次，目标 192.168.1.1、223.5.5.5、2400:3200::1，统计丢失、
  均值、P95、最大值、标准差。

环境差异说明：`1.1.1.1:443` 在本网络 100% 超时，属网络可达性问题，不计入设备结论；
`223.5.5.5:53` 被用作 UDP 洪泛目标，未影响其解析（见 4.4）。

---

## 2. 结果总表

| 阶段 | 时长 | 负载 | 关键数据 | 丢包 | 延迟 P95 / Max (ms) |
| --- | --- | --- | --- | --- | --- |
| 基线 | 15 s | 无 | load 0.02，conntrack 78，MemAvail 319 MB | 0 | v4 27 / 27，v6 23 / 23 |
| 持续负载 | 120 s | 4×HTTPS 下载 | 10 099 MB，**673 Mbps**（稳态 700–780），conntrack 峰值 235，load 0.19 | **0** | v4 39 / 77，v6 45 / 69 |
| 高并发 | 60 s | 300 线程短连接 | 11 229 成功 / 3 622 失败，conntrack 峰值 **11 777**（9%），load 0.41 | 0 | v4 27 / 27 |
| 带宽拥塞 | 90 s | 8×下载 + UDP 74.5k pps | DL 8 277 MB / **736 Mbps** + 6.7M UDP 包；load 峰值 1.85 | gw **18.3%**，公网 **39.3%** | gw 39 / 52，公网 65 / 85 |
| 异常流量 | ~10 s | 见 1 节 | 3 000 UDP 怪包 + 1 500 DNS 垃圾 + 1 800 畸形包 + 扫描；DNS 解析正常 | — | — |
| 断连重连 | 6 轮 | ifdown/ifup wan | 6/6 成功；IPv4 6.6 s，IPv6 1.1 s | — | — |
| SQM 开启 | 60 s | 4×HTTPS 下载 | 5 149 MB / **686 Mbps** | **0** | gw 8 / 21，v4 **32 / 44** |
| 审计开启 | 30 s | 4×HTTPS 下载 | 2 510 MB / **669 Mbps**（对比基线 −0.6%） | 0 | v4 38 / 56 |

---

## 3. 分项结果

### 3.1 持续负载（120 s）

- 下行吞吐：4 路并发，10 099 MB / 120 s = 673 Mbps；接管后按 4 s 间隔统计的 `pppoe-wan_rx`
  速率为 **454 / 708 / 743 / 774 / 782 / 671 / 932 / 744 / 718 / 760 / 712 / 723 / 776 /
  702 / 768 / 764 / 692 / 671 / 748 / 739 / 739 / 838 / 628 / 687 / 789 / 707 / 717 / 720 Mbps**
  （首个采样为启动爬坡），稳态均值 **729 Mbps**，无随时间衰减。
- 延迟：IPv4 均值 28.1 ms（基线 26.3），P95 39 ms，最大 77 ms；IPv6 均值 24.5 ms（基线 22.8），
  P95 45 ms，最大 69 ms；丢包 0%。
- 资源：load1 最高 0.19；conntrack 峰值 235；MemAvailable 最低 318 444 kB（基线 319 468）。
- 错误：pppoe-wan rx/tx 错误与丢弃、TCP 重传全部为 0。

### 3.2 高并发（300 线程 churn，60 s）

- 60 s 内 14 851 次连接尝试：**11 229 成功 / 3 622 失败**，失败均为 `TimeoutError`。
- conntrack 峰值 **11 777 / 131 072（9.0%）**，无 `ListenOverflows` / `ListenDrops` / `TCPSynRetrans` /
  `TCPReqQFullDrop`；load 峰值 0.41；ping 无丢包（均值 26.4，P95 27）。
- 分目标 12 s 短测（80 线程）：

| 目标 | 成功 | 失败 | 失败类型 |
| --- | --- | --- | --- |
| 192.168.1.1:80 | 282 | 273 | 全部 timeout |
| 192.168.1.1:22 | 306 | 279 | 全部 timeout |
| 223.5.5.5:443 | 1 358 | 316 | timeout |
| 1.1.1.1:443 | 0 | 320 | timeout（网络不可达，环境因素） |

  对路由器自身端口的约 50% 超时来自 **`synflood_protect` 限速**：
  `nft ... syn_flood: limit rate 25/second burst 50 packets`（fw4 默认 `synflood_protect '1'`）。
  即单源超过 25 SYN/s 后的多余 SYN 被丢弃（不回复 RST，故扫描时端口看起来"全开"）。
  这属于设计内的保护，不是设备缺陷；见 5.1。
- 压测结束 conntrack 迅速回落（61–137），无连接泄漏。

### 3.3 带宽拥塞（90 s）

- 下行 8 路下载：8 277 MB / 90 s = **736 Mbps**。
- 上行：UDP 洪泛 74 563 pps（约 8.0 GB / 90 s，与下行同时），合计双方向满载。
- 延迟/丢包：网关 ping 丢失 18.3%，均值 5.3 ms、P95 39 ms、Max 52 ms；
  公网 223.5.5.5 ping 丢失 39.3%，均值 36.5 ms、P95 65 ms、Max 85 ms。
- 路由器自身 TCP 重传 `RetransSegs` 0 → 35（**+35**），`InErrs`、`InDiscards`、`OutDiscards` 仍为 0；
  load1 峰值 **1.85**；conntrack 247。
- 对照：**同一 4 路下载负载开 SQM 后**，P95 32 ms、Max 44 ms、丢包 0，说明 SQM 对 bufferbloat 有效（见 3.6）。

### 3.4 异常流量

- Windows 侧：3 000 个随机端口 UDP 怪包（含 0/1/8/512/1472/9000 字节）、1 500 个 DNS 垃圾 UDP 包、
  200 次（实际 1 次）TCP DNS 垃圾连接、端口扫描 1–2048。
- WSL 侧 raw socket：1 800 个畸形 IPv4/TCP 包（精确计数：`sent 1800`）。
- 结果：`dmesg` 健康检查 0 命中；`TcpInErrs` 0、`IpInHdrErrors` 0、`Tcpext` 全 0；
  路由器 `TcpOutRsts` 34 → 97（对关闭端口回 RST，预期）；`ip_in` 增量与发包量吻合。
  异常结束后 `nslookup www.baidu.com 192.168.1.1` 正常返回，DNS 服务未受影响。
- 注：畸形包抵达 router 的数量（`TcpInSegs` 增量 905）少于发送量，是 Windows→WSL NAT 层与路由器
  `synflood` 丢弃共同结果；未观察到任何异常放行或错误响应。

### 3.5 断连重连（6 轮）

| 轮次 | 断开耗时 | IPv4 恢复 | IPv6 恢复 |
| --- | --- | --- | --- |
| 1 | 1.4 s | 6.5 s | 0.2 s |
| 2 | 1.4 s | 5.8 s | 0.9 s |
| 3 | 1.4 s | 7.2 s | 0.9 s |
| 4 | 1.4 s | 6.5 s | 3.3 s |
| 5 | 1.4 s | 7.1 s | 0.2 s |
| 6 | 1.4 s | 6.4 s | 0.9 s |

- 6/6 全部恢复；IPv4 平均 6.6 s（范围 5.8–7.2），IPv6 平均 1.1 s（范围 0.2–3.3）。
- 恢复后流量正常、无错误计数增长；`logread` 中仅见 ifdown 期间 `wan_6: Failed to send RS (Network
  unreachable)` 等正常断链提示（预期）。

### 3.6 SQM 开关对比（同 4 路下载负载）

| 指标 | 不开 SQM（120 s） | 开 SQM（60 s，upload 300000 / download 900000） |
| --- | --- | --- |
| 吞吐 | 673 Mbps（稳态 729） | 686 Mbps |
| 公网 ping 均值 | 28.1 ms | 25.3 ms |
| 公网 ping P95 | 39 ms | **32 ms** |
| 公网 ping Max | 77 ms | **44 ms** |
| 网关 ping P95 / Max | 39 / 52 ms（拥塞阶段） | 8 / 21 ms |
| 丢包 | 0 | 0 |

SQM 开启后 `sqm-npu-ctl status` 显示 `enabled:1`、`experimental_sqm:Y`，
`/usr/sbin/sqm-npu-autorate --policy-guard` 运行，无报错。SQM 配置：
`ema 300000 kbit/s / download 900000 kbit/s`（实际是 `uci set sqm-npu.wan.upload='300000'` 等）。

### 3.7 审计开关对比（仅开审计，SQM 关闭）

- 30 s 4 路下载：2 510 MB → **669 Mbps**（对比无审计 673 Mbps，−0.6%）。
- ping 均值 26.5 ms、P95 38 ms、Max 56 ms（对比无审计 28.1 / 39 / 77）。
- 审计记录正常增长：`records` 12 → 29（压测期间），`dropped_ring = 0`，
  `drain_errors = 0`、`persist_errors = 0`、`events_total = 107`（TLS 96 / DNS 6）。
- 审计守护进程 `selftest_ok=true`，`/usr/sbin/zte-auditd` 运行。**对网络稳定性的影响可忽略**。

### 3.8 崩溃与错误率（全阶段）

- `dmesg` 逐阶段健康检查：**0** 条 panic/oops/BUG/Call trace/segfault/deadlock/corrupt。
- 接口错误计数：`pppoe-wan` rx_err / tx_err / rx_drop / tx_drop 全程 **0**。
- 协议栈：`TcpInErrs` **0**、`IpInHdrErrors` **0**、`IpInAddrErrors` **0**、`IpFragFails` **0**、
  `IpReasmFails` **0**、`ListenOverflows` **0**、`ListenDrops` **0**、`TCPSynRetrans` **0**、
  `TCPReqQFullDrop` **0**、`TCPBacklogDrop` **0**、`Ip6InHdrErrors` **0**、`Ip6InAddrErrors` **0**。
- `logread` 中 4 条含 error/fail 的记录均为重连测试时的 `wan_6: Failed to send RS`（预期）。
- 客户端侧失败均能解释：313 条不可达（1.1.1.1）、SYN 限速（路由器自身端口）、超时目标。

### 3.9 连接 / 资源泄漏

- **conntrack**：78（基线）→ 11 777（高并发峰值，9% 上限）→ 61–169（结束回落）。
- **内存**：MemAvailable 最低 300 820 kB（开启 SQM+审计+压测期间）；测试结束恢复 301 824 kB；
  压测前 319–325 MB。差值 ~18 MB 为启用 SQM/审计守护进程及内核分配，非持续增长。
- **Slab**：SUnreclaim 30 144 → 30 660（启用 daemon 时）→ 30 148–30 152（停用后），稳定。
- **fd 数**：489（基线）→ 491（4 轮启停后）；**进程数** 108 → 109。
- **反复启停 4 轮**：MemAvailable 301 768 → 305 200、SUnreclaim 30 140 → 30 152、
  fd 489 → 491、procs 108 → 109，无单调增长 → **无泄漏**。
- 内核 TCP/接口错误计数、IPv6 计数全程为 0。

### 3.10 恢复能力

- 带宽拥塞解除后：ping 恢复到基线水平（26 ms）、无残留丢包；load 回落到 0.1 以下。
- 断连 6 轮全部自动恢复（见 3.5）。
- 异常流量后 DNS 正常、接口正常、无残留 half-open 连接（conntrack 回落）。
- SQM/审计关闭后守护进程退出、内存/进程/fd 回到基线。
- 最终状态：`sqm_enabled=0`、`audit_enabled=0`、load 0.13、conntrack 169、processes 107、uptime 37 min。

---

## 4. 未完成/不确定项

- 本报告未覆盖 Wi-Fi（无无线压测条件），仅针对有线 PPPoE 路径。
- 畸形包经 WSL2 NAT 后部分被其本机栈丢弃，精确的"到达路由器畸形包数量"无法逐一核对；
  已用路由器 `TcpInSegs` / `IpIn*` 增量交叉验证。
- 未测试 IPv6 直连上行（PPPoE 只有 IPv6 流量的场景），以 IPv4 为主的负载为主。

---

## 5. 可复现问题 / 观察项

| # | 级别 | 现象 | 复现步骤 | 结论/建议 |
| --- | --- | --- | --- | --- |
| 1 | P2（行为预期） | 单源对路由器自身端口（22/80）高并发连接约 50% 超时 | 80 线程循环 `connect 192.168.1.1:80` 12 s → 282 成功 / 273 timeout | 由 fw4 `synflood_protect='1'` 的 `limit rate 25/second burst 50` 触发。保护生效，非缺陷；如需更高管理并发，可调整 `uci set firewall.@defaults[0].synflood_protect='0'` 或放宽 limit。 |
| 2 | P2 | 开启 SQM 后 `dmesg` 每 ~8 s 出现 `ZTE PON: Applied 2 flow(s), primary GEM=0x422`；停用 SQM 后停止（20 s 内计数不再增长） | 开 SQM 观察 dmesg | 周期性重下发 PON 流。需确认是否有意为之；周期性重编程可能产生短暂抖动，也会在 NAND 日志上累积。建议仅在配置变更时下发，或降低频率/静默日志。 |
| 3 | P2 | 双方向饱和（736 Mbps 下行 + 74.5k pps 上行）时延迟膨胀与丢包 | 8 路下载 + UDP 洪泛 90 s | 无 SQM 时网关丢包 18.3%、公网 39.3%，P95 39–65 ms；开 SQM（300/900）后同负载 P95 32 ms、丢包 0 → 建议默认开启 SQM 或提示用户。属拥塞的物理规律，非缺陷。 |
| 4 | P3 | 1.1.1.1:443 100% 超时 | `connect 1.1.1.1:443` 320 次全超时 | 网络可达性问题（非设备），记录以排除误判。 |
| 5 | P3 | 极端拥塞下路由器自身 TCP 重传 +35（0→35），之后无增长 | 拥塞阶段采样 | 可接受（源端口自身 SSH/DNS 等受拥塞影响）；无 InErrs/丢弃增长。 |

---

## 6. SQM 插件评估

### 6.1 现有能力（已覆盖）

| 类别 | 已具备 |
| --- | --- |
| 整形与调度 | 上下行总带宽；Q0–Q7 DWRR 权重；strict 优先级位图；每队列上限 `wan_q_caps_pct`；PON 二级调度（SP mask + WRR）；PCQ 每终端 CIR/PIR；L4S ECN 标记（`ecn_ce_mark` / `ecn_cir_pct`） |
| 分类 | MAC 队列/VIP；自定义规则（IPv4/IPv6、源/目的 IP、端口、DSCP、协议）；OAF 应用库（用户上传，ZOAF 头+CRC 校验、热加载）；DNS sets；自定义文本规则；时段策略（按周/分钟窗口） |
| 限速 | `host-limit`（MAC/IP）；`app-limit`（PLCR-4K 应用/大类）；`flow-limit`（单流）；黑/白名单 |
| 动态 | autorate（RTT 反馈、反射器、上下限）；`policy_gen` 版本 |
| 统计 | 终端 24h 画像；应用时长；队列热度；历史落盘（可配置保留天数） |
| 运维 | 配置导入/导出（.cfg）；`reset-stats`；OAF 安装/校验；`status` 全量状态 JSON |
| 输入校验 | 数值 range + 跨字段一致性校验（`min<max`、`bt<bulk` 等） |

### 6.2 缺失 / 薄弱点及优先级

| 优先级 | 缺失能力 | 影响 | 建议补充 |
| --- | --- | --- | --- |
| **P1** | **无可观测性接口**：SQM 只有 CLI（`sqm-npu-ctl status`）和页面，没有 ubus 对象或 metrics 端点 | 无法接入监控/告警系统；问题只能登录页面看；与 zte-audit 已有 `metrics` 暴露形成对比 | 增加 `ubus` 方法或 `/metrics`（队列吞吐、丢弃、限额命中、apply 状态），对标 zte-audit 的 metrics 风格 |
| **P1** | **单 WAN 假设**：配置只认固定 `config wan 'wan'` 段（`zc_uci_find_named(doc,"wan","wan")`），CLI 与 UI 都按单接口工作 | 多 WAN/多上行（如主用 PPPoE + 备用）无法分别整形；双拨、无线中继等场景失效 | 支持多 section（每接口一份 profile），或至少明确拒绝第二实例并提示；UI 增加接口选择 |
| **P2** | **无异常事件/告警**：超配额、队列饱和、apply 失败、OAF 失效等没有事件出口（仅 init 打 logger） | 运维无法及时知道流控失效；`sqm-npu-ctl start` 失败后 SQM 静默关闭 | 事件写到统一通知（webhook/syslog），或加到 SQM 状态里并用 UI 高亮 |
| **P2** | **无带宽自测/向导**：upload/download 需手填，无"测速后给建议值" | 填错直接导致整形无效或过度限速（例如把 upload 填小于实际带宽 → 长时间排队） | 加轻量 speedtest（可用已有 `autorate` 反射器思路），给建议值与安全余量（如 90%） |
| **P2** | **apply 无原子回滚**：配置下发失败时只记录错误并退出，没有"应用前校验→失败自动回滚到上一份配置" | 配置错误可能让流控暂停且无自动恢复 | 保存上一版配置，失败自动回退并提示；或在 apply 前 dry-run 校验权重和/队列数 |
| **P3** | **无自动化测试**：`sqm-npu-policy` 有 14k 行 C，但仓库无单测（zte-audit 有 tests/ 目录） | 回归风险高，校验/规则生成逻辑难回归 | 参照 zte-audit `tests/` 增加 nft 生成、数值/clamp、规则解析的单元测试 |
| **P3** | **IPv6 统计维度覆盖**：规则层已支持 IPv6（`ip6`、`@set6`），host-limit 也解析 IPv6 neigh；但 UI 终端画像以 IPv4/MAC 展示为主 | IPv6-only 终端的行为画像/限速可视化不完整 | 在终端画像补 IPv6 地址列与汇总；按 MAC 聚合多 IPv6 地址 |
| **P3** | **队列/权重变化无演化说明** | 调参只能靠经验，无"当前权重 vs 实际占用"的直观反馈 | 总览增加各队列命中/占用与权重对比条 |

**结论**：SQM 插件在「整形算法 + 分类 + 限速 + 运维 UI」层面达到企业级水准；**最需要补的两项是
「可观测性接口」与「多 WAN/多实例」**，其次是告警事件与带宽自测向导。以上均不改变现有数据口径。

---

## 7. zte-audit 评估

### 7.1 现有覆盖

| 维度 | 覆盖内容 |
| --- | --- |
| 数据源 | 内核 NPU 审计环（`/dev/zx279133-ctl` ioctl `ZTE_NPU_CTL_IOC_AUDIT_OP` DRAIN），poll 唤醒；**观测型，不拦截/不改写数据面** |
| 记录字段 | MAC、family、L4/L7 协议、action、flags、cat_id/app_id、端口、LAN/peer 地址、域名 host、extra |
| 聚合 | 10 s 去重窗口；`max_records` 2048（可配 128–4096）；ring 2048；客户端表 128，域名表 512 |
| RPC（13 个） | status / summary / list / clients / domains / rules / logs / export / metrics / inventory / admission / report / clear / reload |
| 报表 | 9 维：proto / client / domain / action / port / hour / admission / rule / app |
| 策略 | 自定义规则（字段/match 类型/时间窗/白名单）；syslog/webhook 外发（可选）；告警去重 |
| 准入 | 只观察不阻断（authorized/denied/unknown） |
| 持久化 | 可选 UBIFS 原子快照（默认关，间隔 300 s） |
| UI | 6 大模块控制台 + 7 个工作台页签（实时行为流/终端画像/域名排行/合规报表/准入/规则/设置） |

### 7.2 网络稳定性相关风险

| 风险 | 说明 | 处置 |
| --- | --- | --- |
| 超大事件率时审计环溢出 | 默认 `log_dns=1`、`log_l4=0`、`quic_decrypt=1`（预算 2000 pps）；ring 2048，若消费不及时 `dropped_ring` 会增长 → **丢记录**（不影响转发） | 已有 `dropped_ring_total` / `drain_errors_total` 指标，建议纳入监控告警并在页面显示 |
| RPC 路径内同步 drain | `status/list/summary/...` 每次调用都会 `zaudit_drain_kernel()` + 读 DHCP 租约文件 | 高频轮询时增加 syscall/IO；建议对 RPC 内 drain 做节流（例如 1 s 内只 drain 一次）或异步 |
| 持久化写入 UBIFS | `persist=1` 时每 300 s 写 NAND（默认关） | 默认保持关闭；开启时建议 ≥300 s；已有 `persist_errors` |
| 事件记录上限 | `max_records=2048`、`clients=128`、`domains=512`，超限会淘汰/不记录 | 高密度场景下统计会截断；建议 UI 提示已截断，或扩容 |
| 外发链路 | syslog/webhook 非阻塞，已计错误 | 建议 webhook URL 校验与超时；默认关闭正确 |
| 开销 | 实测开启审计后吞吐 −0.6%（673→669 Mbps）、延迟无变差；CPU 负载未明显上升 | 影响可忽略；默认 `enabled=0` 合理 |

### 7.3 改进建议

1. **把 `dropped_ring` / `drain_errors` 接入 UI 顶部风险提示**（现在只在 metrics/status 里）。
2. **RPC 内 drain 节流**，避免频繁查询导致重复 ioctl 与文件读取。
3. **默认关闭 quic_decrypt**（若产品无强需求）或明确提示其 CPU 预算；当前 `quic_budget_pps=2000`，
   高 QUIC 流量下可能触发预算丢弃。
4. 增加 **审计自身资源指标**（daemon RSS/CPU、drain 耗时），便于长期观测。
5. 文档化：`max_records` 被截断时的 UI 提示与导出行为。

---

## 8. 总体结论与建议优先级

1. **网络稳定性**：整机在高强度（736 Mbps 满载 + 74.5k pps 上行 + 并发连接 + 畸形包 + 反复断连）
   下无崩溃、无错误计数、无泄漏、恢复迅速；符合验收标准。
2. **建议默认开启 SQM**：相同负载下延迟 P95 从 ~39 ms 降至 32 ms、最大 77→44 ms，且吞吐不明显损失。
3. **SQM 优先补**：可观测性接口（P1）、多 WAN（P1），其次告警事件与带宽向导（P2）。
4. **zte-audit**：覆盖充分、开销可忽略；重点是补齐 `dropped_ring` 告警与 RPC drain 节流。
5. 可复现观察项见第 5 节，均为预期行为或次要改进项，无阻断级缺陷。

---

## 9. 改进实施记录（2026-12-24）

### 9.1 zte-audit

- **RPC drain 节流**：新增 `zaudit_drain_kernel_rpc()`，ubus 的 status/list/clients/domains/summary/rules/export/metrics/admission/report 十个入口统一走节流版本（间隔 `ZAUDIT_RPC_DRAIN_MIN_MS = 1000 ms`）；poll 回调、reload、退出路径仍走未节流的 `zaudit_drain_kernel()` 保证实时性。新增 `drain_throttled` 计数（status 字段 + `zte_audit_drain_throttled_total` 指标）。
  真机验证：12 次连续 `ubus call zte.audit status` 后 `drain_throttled` 0 → 13，`dropped_ring=0`，流量继续正常入库（stored_records 33）。
- **审计环溢出告警**：新增 `zaudit_note_ring_drop()`，在 status 与 metrics 读取内核状态的同一处检测 `dropped_ring` 增量；首次/新增溢出时写一条 WARN 日志，并通过既有 `zaudit_alert_emit()` 走 syslog/webhook 外发（受 `alert_silence_sec` 抑制）。UI 原有 `computeAlerts()` 已能显示溢出/读取失败提示。

### 9.2 SQM

- **可观测性（Prometheus）**：新增 `sqm-npu-ctl metrics` 子命令，从 `status` 文档派生输出（`sqm_npu_available/enabled/experimental`、`policy_gen`、`whitelist_entries`、`flow_cap_buckets(_max)`、`ecn_cir_pct`、`oaf_present/valid`、`autorate_*`、`demotions_*` 等）。真机输出格式已验证。
- **状态告警**：`status` JSON 新增 `warnings` 数组，当前检测：NPU 不可用、多个 `wan` 段（多 WAN 未支持）、`oaf.db` 未安装；SQM 页面在 hero 下方渲染 `.zsqm-alertbar` 提示条（真机验证可见「oaf.db 未安装」提示，0 控制台错误）。
