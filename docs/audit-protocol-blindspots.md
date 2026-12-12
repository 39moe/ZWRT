# 20 — 协议盲区与可见性说明（DoH/DoT/DoQ/ECH/IPv6）

- 任务：`team task-56`（W33，文档/验收部分）；实现代理：`w2-daemon`
- 适用版本：zte-audit ABI v3（QUIC Initial SNI 解密已启用且 `quic=1` 时；v4 UPDATE 回填见 `18-flow-teardown-bytes.md`）
- 约束：本文是**能力边界与 UI/验收说明**，不涉及设备操作；未刷机、未 commit。

---

## 0. 一句话结论

审计 daemon 只能看到**内核在慢路径上复制出来的明文字段**：TLS ClientHello 的 SNI、HTTP Host、明文 DNS QNAME，以及（`quic=1` 且采样成功时）QUIC v1/v2 Initial 里的 SNI。**DoH/DoT/DoQ 的查询内容、ECH 的内层真实 SNI、以及大部分加密 DNS/QUIC 载荷不可见**；这些流量仍会以“流元数据”（终端/应用/远端 IP/端口/字节/时间）出现在审计里，但 `domain` 为空或仅为外层可见名。UI/文档必须明确标注，不能用空 domain 推断“无访问”。

---

## 1. 可见性来源（daemon 实际拿到什么）

| 来源 | 可见字段 | 限制 |
| --- | --- | --- |
| 内核审计记录（ABI v3） | 终端 MAC/IP、远端 IP/端口、proto、hw_offload、engine、app_id/group、时间、bytes/pkts（connections join；v4 后 UPDATE 精确回填） | 首包记录；每流一条；App/OAF 依赖本地映射 |
| TLS SNI（TLS 引擎） | `domain` = ClientHello 的 server_name（lowercase） | 仅 TLS 1.2/1.3 明文 ClientHello 且**未 ECH**；TLS 1.3 ECH 只能看到外层名；QUIC 不走此路径 |
| HTTP Host（HTTP 引擎） | `domain` = Host 头 | 仅明文 HTTP/80；HTTPS 里的 Host 不可见（由 TLS SNI 替代） |
| DNS QNAME（DNS 引擎） | `domain` = 明文 DNS 查询名 | 仅 UDP/TCP 53 明文；DoH/DoT/DoQ 不可见 |
| QUIC Initial SNI（P2-c） | `domain` = QUIC v1/v2 Initial 解密出的 SNI，`engine=quic` | 仅 `quic=1`；仅 UDP/443；每流前 `quic_pkts`（默认 2）包；best-effort 无 hold；空 payload/丢包/offload 后可能采不到；ECH 不可见；DoQ（853）不采样 |
| ECH 标志 | QUIC 库 `ch.ech` / TLS 扩展 0xfe0d | 仅标记“存在 ECH”，**没有内层真实 SNI** |

> 结论：**审计是“元数据 + 可解密明文的尽力而为”**，不是全流量 DPI；对加密协议的“域名/内容”本身没有可靠来源。

## 2. 协议盲区矩阵

| 场景 | 端口/协议 | 审计能看到 | 看不到（盲区） | 展示建议 |
| --- | --- | --- | --- | --- |
| **DoH**（DNS over HTTPS） | TCP/443（或 DoH3 UDP/443） | 流元数据；TLS SNI = **DoH 解析器域名**（如 `dns.google`、`cloudflare-dns.com`；DoH3 时 QUIC SNI 同）；`app_id` 可能为浏览器/应用 | **被查询的域名（qname）完全不可见**；多个不同域名访问看起来是同一解析器连接 | UI 标注“加密 DNS（DoH）”；`domain` 显示解析器名，不把空 qname 当成无访问；按端口/SNI 归类到“加密 DNS” |
| **DoT**（DNS over TLS） | TCP/853 | 流元数据；TLS SNI = 解析器域名（如 `one.one.one.one`、`dns.google`） | **qname 不可见**；853 端口不被 QUIC/DNS 引擎覆盖 | 按端口 853 + TLS SNI 归类“加密 DNS（DoT）”，domain 为解析器名 |
| **DoQ**（DNS over QUIC） | UDP/853 | 流元数据（proto=udp, dport=853）；`quic=1` 时**不采样**（采样器仅 UDP/443），engine 通常为 `quic_meta`/`unknown` | qname、SNI 均不可见（853 不在 QUIC sampler 端口范围） | 标注“DoQ（无法解析查询）”；不要展示为普通 QUIC 域名 |
| **ECH**（Encrypted ClientHello） | TCP/443、UDP/443 | 外层 SNI（可能是公开名/`*.cloudflare-ech.com` 等）；元数据；QUIC 库 `ech=1` 标志（TLS ECH 扩展存在） | **内层真实 SNI 不可见**（TLS/QUIC 均如此）；因此无法知道真实站点 | UI 标记“ECH/加密 SNI”；不要把外层 SNI 当成真实访问域名；可显示“加密 SNI（ECH）”分类 |
| **QUIC 采样失败/不足** | UDP/443 | 流元数据 + `engine=quic_meta`（domain 空） | SNI（采样未命中/包被 offload/不足 2 包/PQ 跨更多包/丢包/关闭 quic） | 显示“QUIC（未解出 SNI）”；与“QUIC 已解出”区分（`engine=quic` vs `quic_meta`） |
| **QUIC v2/PQ 跨包** | UDP/443 | 前 2 包通常足够；大 PQ ClientHello 需按采样数调整 `quic_pkts`（1–4） | 超过采样包数的剩余 CRYPTO → SNI 可能缺失 | 设备默认 `quic_pkts=2`；若命中率低可调大（4），代价是更多 CPU/采样槽 |
| **IPv6** | 任意 | uapi v2+ 记录 saddr/daddr 16B，`family=6` 时 `inet_ntop` 显示真实 IPv6；IPv4-mapped 仍点分十进制 | 部分 SQM/OAF 统计、hw offload 元数据对 IPv6 的覆盖有限；上游仅 IPv4 的终端画像可能不完整 | UI 标注 family；IPv6 设备的 app/bytes 可能缺失（SQM 口径） |
| **硬件 offload / SQM 关闭** | 任意 | `hw_offload` 标志；审计-only 慢路径记录 | offload 后后续包不经过慢路径 → 无更多域名/字节样本；SQM 未启用时 bytes 多来自 connections join（短流可能 0） | status 显示 hw_offload；列表 bytes 可能 0，标注“SQM 未启用/短流” |
| **TLS 1.3 非 ECH、QUIC v1/v2 非 ECH** | 443 | SNI 可见（TLS 引擎/QUIC 解密），`domain` 正常 | 仅内容加密（审计本来就不解析内容） | 正常显示域名/应用 |

## 3. 对统计与 UI 的影响

1. **域名覆盖率不是 100%**：`domain==""` 的比例取决于加密 DNS/ECH/QUIC 采样命中率；UI 应区分“未识别域名”与“无域名协议”，不要用空 domain 推断未访问。
2. **加密 DNS 会让“按域名”统计少算**：DoH/DoT/DoQ 只显示解析器名；如果需要 qname，必须依赖 DNS 拦截/DoH 降级策略（本项目未做，属于后续网络策略）。
3. **ECH 的“外层名”不可用于真实站点归类**：应标记“ECH/加密 SNI”，可保留 outer name 作为参考但注明不真实。
4. **QUIC 与 TLS 双引擎**：同一浏览行为可能 QUIC 解出 `engine=quic`，也可能回退 `quic_meta`；UI 可把二者合并为“QUIC”，但需保留“是否解出 SNI”状态。
5. **DoQ 在 853**：当前 sampler 仅 443，因此 DoQ 通常完全不可见 SNI；建议按端口单独归类。
6. **IPv6**：显示/过滤均支持（v2+），但 SQM/OAF 的上游统计可能只覆盖 IPv4，设备画像需注明口径。

## 4. 建议的 UI/文档文案（可直接用）

- 明细行：`domain` 为空时显示“—（加密/未识别）”；`engine=quic_meta` 显示“QUIC（未解出 SNI）”；`engine=quic` 显示“QUIC（已解出 SNI）”。
- 详情/帮助：
  - “DoH/DoT/DoQ 的查询域名在外层加密中不可见；审计仅显示解析器域名/连接元数据。”
  - “ECH 会隐藏真实 SNI；外层域名可能为公开名，不代表真实访问站点。”
  - “应用识别依赖 OAF 元数据；加密协议不解析内容。”
- 统计页脚注：`domain` 覆盖率、`quic` 解出率（`engine=quic` / (`quic`+`quic_meta`)）、`hw_offload` 比例；这些指标可解释“为什么某些设备/应用只有 IP 没有域名”。

## 5. 验收/复现用例（可离线或实验室）

| # | 操作 | 预期审计结果 |
| --- | --- | --- |
| 1 | `curl https://example.com`（无 ECH） | TLS 引擎记录 `domain=example.com`、engine=tls；remote IP/端口正确 |
| 2 | `curl --http2 https://dns.google/dns-query?...`（DoH） | 记录 `domain=dns.google`（或对应解析器 SNI）、engine=tls；**看不到查询的 qname** |
| 3 | `kdig +tls @1.1.1.1 example.org`（DoT） | 记录 dport=853、domain=`one.one.one.one`/解析器名；看不到 `example.org` |
| 4 | 浏览器访问 QUIC 站点（Chrome/Edge，`quic=1`） | engine=quic、domain=站点 SNI；若采样失败则 engine=quic_meta、domain 空 |
| 5 | 访问 ECH 测试站（如 Cloudflare ECH 测试页） | `domain` 为外层名或空；TLS 引擎 flag ECH（如有）/QUIC `ch.ech=1`；**无真实内层 SNI** |
| 6 | DoQ 客户端访问 UDP/853 | 记录 proto=udp dport=853；无 SNI/域名（sampler 不覆盖 853） |
| 7 | IPv6 站点（`curl -6`） | family=ipv6、remote_ip 为真实 v6；SQM 相关 bytes/app 可能缺失（口径说明） |

> 实验室可用 `tcpdump`/`openssl s_client` 对照；设备上以 `ubus call zte.audit list '{"limit":20,"filter":{"engine":"tls"}}'` 检查。

## 6. 后续可改进（不在本期范围）

1. DNS 拦截/DoH 降级策略（把 DoH 引导到本地解析器）可获得 qname，但属于网络策略，非审计只读范围。
2. QUIC sampler 扩展到 853/其他端口或“所有 UDP 首包”（成本/隐私权衡需评估）。
3. ECH 内层 SNI 理论上不可解（无密钥），只能依赖 outer/元数据；无改进空间。
4. IPv6 的 OAF/SQM 统计补齐（依赖 SQM 上游）。
5. UI 增加 `domain 覆盖率`/`QUIC 解出率` 指标，解释盲区。

## 7. 变更记录

| 时间 | 内容 |
| --- | --- |
| 12:2x | 新建本文档（task-56/W33）：DoH/DoT/DoQ/ECH/QUIC 采样/IPv6 可见性矩阵、统计影响、UI 文案、7 条验收用例、后续方向 |

## 8. W33 更新（ABI v4 恢复，2026-12-12 12:44）

- W32 内核 teardown 加固后 daemon 重新启用 ABI v4：审计记录的 `bytes/pkts` 在流结束时由 UPDATE 精确回填（短流/已 offload 流不再恒为 0），**不改变**本文的协议可见性结论：DoH/DoT/DoQ/ECH 的域名/查询内容仍然不可见，QUIC SNI 仍受采样/ECH/端口限制。
- UI 可把 `bytes/pkts` 视为“流结束后的精确流统计”；加密 DNS/ECH 的 `domain` 仍按本文矩阵处理。
- 验证：selftest 575/0、单测 171/0、test-daemon 79 PASS；构建 0/0（见 `02-daemon.md` §6）。

## 9. 实机验证补充（SG350H，2026-12-12）

- 最终固件已用真实转发流量验证：TLS SNI、HTTP Host、DNS、QUIC 均能产生记录。
- QUIC v1 Initial 实机：`QUIC sampler: samples=8 decoded=4 failed=0`，记录 `engine=quic`、`domain=cloudflare-quic.com`；v2 Initial 也能被采样/解码（样本数继续增长）。
- 每流 bytes/pkts 由 ABI v4 flow-end UPDATE 回填，`update_hits` 增长、`update_missed=0`；详见 `audit-flow-bytes-v4.md`。
- 上述 DoH/DoT/DoQ/ECH 盲区结论不变：只复用可见元数据，不解密这些层的内容。

## 10. 可见性指标（UI）

- **域名覆盖率** = `coverage.with_domain / coverage.sampled`：只统计审计记录中拿到可见域名/SNI 的比例；DoH/DoT/DoQ 内容、ECH 内层不可见，所以该比例不会达到 100%。
- **QUIC 解出率** = `quic_sampler.decoded / quic_sampler.samples`：QUIC Initial 采样成功解码 SNI 的比例；`failed` 为解码失败数，失败时回退到 QUIC 元数据，不影响转发。
- 两者均为当前 daemon/ring 代的累计值，重启后从 0 开始；UI 在概览页展示，并附“可见性与盲区”说明。
- 这些指标不改变内核 ABI、采样路径或隐私边界，只把已知盲区量化，避免把空域名误判为“无访问”。
