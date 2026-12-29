# NNP（Native NPU Programmable Microcode Offload）架构对比与外挂指令槽开发指南

**简体中文** | [English](nnp-architecture-and-ext-hooks.en.md) · [外挂指令槽使用总表与申请表](nnp-ext-hooks-slot-ledger.md) · [返回文档目录](../README.md) · [返回项目首页](../../README.md)

> **分支说明**：本文档对应 ZWRT **`nnp`** 测试分支（全自研开源裸机微码栈）。目前 `nnp` 分支处于持续测试与架构完善阶段；日常生产稳定使用请继续以 **`next`** 分支为准。

---

## 一、什么是 NNP？

**NNP** 全称为 **Native NPU Programmable Microcode Offload（原生 NPU 可编程微码卸载栈）**，是 ZWRT 为中兴 **ZX279133 / ZX279132** SoC 从零构建的全开源裸机 NPU 微码与内核驱动栈：

- **全开源模块化微码（`nnp.bin`）**：由结构化 IR 模块（`00_ingress_parse` ~ `11_wiretap`）编译生成，携带自描述 Manifest 与 TLV（含 `0x0306` 扩展钩子表），彻底脱离原厂闭源二进制微码 blob。
- **单体统一内核驱动（`kmod-nnp` / `nnp.ko`）**：统一驱动 `ZX279133` 与 `ZX279132`，直接对接 Linux 标准 `nf_flow_table` / `TC_SETUP_CLSFLOWER`（无闭源 `zte_fe`/`ppe` 耦合），并经 `nnp_ext_api.h` 向 `kmod-zte-nnp-wed`、USB、隧道等二级伴生模块开放标准动态扩展接口。

---

## 二、NNP vs 原厂 OEM 全方位对比

下表基于 `ZX279133` / `ZX279132` 实硅逆向与真机联调实证数据，对比 **ZWRT NNP** 与 **原厂 OEM（`zte_fe` / `ppe` / `np.ko` + 闭源微码）** 在关键维度的差异：

| 对比维度 | 原厂 OEM（闭源微码 + `zte_fe`/`ppe`） | ZWRT **NNP**（自研开源裸机微码栈） | 工程收益 |
| :--- | :--- | :--- | :--- |
| **微码形态与源码** | 闭源二进制，且不同无线平台分裂为 `mcode_intel` / `mcode_mtk` 等多套不兼容微码 | 12 个开源业务 IR 模块统一编译为 `nnp.bin` / `nnp-eth.bin`，自携带 Manifest | 零黑盒、可审计、跨机型单一真源 |
| **驱动与平台统一** | `ZX279133` 与 `ZX279132` 驱动与寄存器硬编码分裂，严重耦合老旧内核补丁 | 单体 `nnp.ko` 统一支撑 `ZX279133` & `ZX279132`，按 Manifest 自动适配硬件差异 | 维护成本骤降，核心驱动与二级模块完全解耦 |
| **三层流表与共享 DDR 池** | `FAST_IKEY (0x2c)` 仅 **4,096** 槽；原厂 `SE-DDR Type 2` 在实硅上存在查表超时 | **`L1 NPU (0-pkt 直通) → L2 SW → L3 CPU`**（`direct-FT v5`，512 MiB 底线）；`SDT 2/3/9/10` 共享 4-Way SE-DDR 池（512M **229,376 桶 / 56 chunks**，1G **253,952 桶 / 62 chunks**）+ ZCAM Victim（`133` `2,432` / `132` `1,408`）+ `133` 1:1 `HW_AGE` | 大并发按需扩容、精准老化零泄漏，内置 `Soft-Park`（12k/6k cps）抗建流风暴 |
| **IPv6 与双栈 PPPoE** | `mcode_intel` 缺对称双栈 PPPoE，`mcode_mtk` 缺 `4in6` 及 13 张表项 | 原生支持 **IPv6 Exact40（`SDT 3`）+ NAPT66（`SDT 9`）+ XLATE46（`SDT 10`）+ VLAN/QinQ + PPPoE（`SDT 5`）+ L2 FDB（`SDT 1=1024`）+ FTTR `UNI 56 (0x0702)`（`SDT 13`）** | 运营商双栈 PPPoE / DS-Lite / FTTR 一套固件全通 |
| **Wi-Fi 6/7 WOE 卸载** | 依赖 `0x533` 指令（`ZX279132` 不兼容）与硬编码微码槽，易触发卡死/不可热卸载 | **0-ERAM MLO `ext32` + 动态 `SDT 17/18`（4,096 槽）+ `SPA_PROG` 双向 0-CPU 卸载**（覆盖 20 款 `mt76` 机型）+ L2 SW / CPU 控制面兜底 | `G7615AV5` 实测双向 ~884 Mbps（UL ~97.8% / DL 99.96% 0-CPU，`EQ2/EQ3` 100% 守恒） |
| **表项组织复杂度** | **71 张**历史遗留表项高度耦合，边界不透明 | 精简重构为 **20 张职责清晰的逻辑 SDT**（`SDT 0..18, 26` + DDR 4-way） | 查找确定性高，单包流水线预算可静态验证 |
| **QoS / SQM 硬件限速** | 与原厂 `FFE` / 多层私有表绑定，难与 OpenWrt 流表/SQM 协同 | `SDT 11`（DSCP 映射）+ `SDT 26`（**4,096 组** `SE_PLCR` 硬件限速器），按端口特性位门控 | 关闭时零额外开销，开启时支持精细每终端/队列硬件限速 |
| **扩展指令槽能力** | 无标准动态槽池，修改或追加逻辑需冒险覆写固定地址，缺乏校验器与清理闭环 | 开放 **`PC [4096..8176)` 4,080 槽**动态池（3 锚点 Hook + 4 `SPA_PROG`），内建硬件指令校验器 | 支持外挂驱动运行时热挂载、热替换与零残留卸载 |
| **验证与热卸载能力** | 缺乏独立仿真与热卸载归零保证，`rmmod` 易引发微线程飞跑或硬件锁死 | 支持 Z3/仿真器离线验证 + 卸载先还原 Hook → `ME_NOT_IDLE` 排空 → **100% 刷 `IDLE`** | 故障可定位、模块可反复加载卸载而不拖垮整机 |

---

## 三、当前 NNP 使用的全部表项与特性位

### 3.1 逻辑 SDT 表清单（`SDT 0..18, 26`）

当前 NNP 固件与驱动共定义了以下逻辑表项（可通过 `/sys/kernel/debug/nnp/tables` 实时查看芯片实际绑定状态）：

| SDT 编号 | 逻辑名称 | 存储介质 | Key / Row 字节 | 容量 / 深度 | 关键参数 / 起始块 | 功能说明 |
| :---: | :--- | :---: | :---: | :---: | :--- | :--- |
| **`0`** | `port_cfg` | ERAM | `4B / 16B` | `64` | `blk 20480`（6-bit 掩码） | 入向物理/虚拟端口配置（12-bit 特性门控、PVID、NAT66 模式、MTU） |
| **`1`** | `l2_fdb` | ZCAM | `8B / 16B` | `1024`（ABI 256） | `tid5=0x01` | 纯二层硬件桥接 MAC FDB 转发表（配 `l2_fdb_shadow[1024]`） |
| **`2`** | `ipv4_flow` | ZCAM + SE-DDR | `16B / 32B` | ZCAM `1536`（实 `1408`）+ 共享 DDR | `tid5=0x02` | IPv4 五元组 + `eff_vid12` 流表（与 `SDT 3/9/10` 共享 4-Way SE-DDR 池） |
| **`3`** | `ipv6_exact` | ZCAM + SE-DDR | `40B / 16B` | ZCAM `512` + 共享 DDR | `tid5=0x03` | IPv6 无损 128-bit SIP+DIP + 端口 + `eff_vid12` 精确转发流表（共享 SE-DDR 池） |
| **`4`** | `nh_encap` | ZCAM | `4B / 32B` | `511` | `tid5=0x04`（索引 `1..511`） | 共享 NextHop 封装表（MAC 改写、VLAN/QinQ、PPPoE Push、PON GEM/QID 或 WOE `wcid12`/`ba_mask8`） |
| **`5`** | `pppoe_sess` | ZCAM | `8B / 16B` | `64` | `tid5=0x05` | 入向 PPPoE Session 识别与剥离会话表（Peer MAC + SID + 外层 VLAN） |
| **`6`** | `vxlan_tep` | ZCAM | `16B / 32B` | `128` | `tid5=0x06` | VXLAN VTEP 隧道端点与封装/解封装表 |
| **`7`** | `ddos_reason` | ERAM | `4B / 16B` | `256` | `blk 20736` | DDoS 防护与异常上送原因码表 |
| **`8`** | `wiretap` | ZCAM | `16B / 16B` | `64` | `tid5=0x08` | 硬件镜像 / Wiretap 抓包匹配表 |
| **`9`** | `ipv6_napt66` | ZCAM + SE-DDR | `28B / 32B` | ZCAM `256` + 共享 DDR | `tid5=0x09` | IPv6 NAT66 / NPTv6 地址转换流表（与 `SDT 3` 水平互斥，共享 SE-DDR 池） |
| **`10`** | `xlate46` | ZCAM + SE-DDR | `16B / 32B` | ZCAM `133: 512` / `132: 256` + 共享 DDR | `tid5=0x0a` | IPv4 ↔ IPv6 翻译（DS-Lite / 4in6 / XLATE46）流表（共享 SE-DDR 池） |
| **`11`** | `sqm_dscp` | ERAM | `4B / 16B` | `64` | `blk 21248` | DSCP → 硬件队列 / SQM 策略映射表 |
| **`12`** | `woe_sta` | ZCAM | `8B / 16B` | `512` | `tid5=0x0c` | Wi-Fi WOE 终端会话与无线转发关联表 |
| **`13`** | `fttr_node` | ZCAM | `8B / 16B` | `128` | `tid5=0x0d` | FTTR 从光猫节点（`0x0703` 伴生标签与 `UNI 56` `0x0702` 0-CPU 转发）映射表 |
| **`14`** | `acl_rule` | ZCAM | `16B / 16B` | `256` | `tid5=0x0e` | 硬件 L3/L4 ACL 过滤与策略匹配表 |
| **`15`** | `fakeip_rss` | ERAM | `4B / 16B` | `64` | `blk 21504` | FakeIP / 透明代理分流与多核 RSS 映射表 |
| **`16`** | `tun_dport` | ERAM | `4B / 16B` | `2048` | `blk 21568` | TUN / 代理目标端口快速识别表 |
| **`17`** | `woe_wcid_ctx` | ERAM | `4B / 16B` | `4096` | `blk 23616`（动态按需绑定） | Wi-Fi WOE 每 WCID 硬件上下文表（BSS / VPort / 状态标志） |
| **`18`** | `woe_rx_ba` | ERAM | `4B / 16B` | `4096` | `blk 27712`（动态按需绑定） | Wi-Fi WOE RX BA / NPPT Reorder 窗口与控制表 |
| **`26`** | `se_plcr` | SE_PLCR | `4B / 16B` | `4096` | `blk 133: 40960` / `132: 45056` | 硬件双桶限速计量器（SQM / 每终端限速 / Wi-Fi AQL 控速） |

> 注：运行时 `nnp.bin` 固件共暴露 **21 张基础 SDT**（`SDT 0..20`）以及 `SDT 26`（`SE_PLCR`）与 DDR Way 扩展表；当加载 `kmod-zte-nnp-wed` 等无线卸载模块时，`nnp` 会幂等地动态绑定 `SDT 17` / `SDT 18` ERAM 区域，并在固件重载后自动重绑。

### 3.2 三层直通架构（`direct-FT v5`）与共享 4-Way SE-DDR 流表池

NNP `nnp` 测试分支已演进为单向三层流表架构 **`L1 NPU (0-pkt 直通准入) → L2 SW Flowtable (兜底) → L3 CPU`**，并确立 **512 MiB 为最低内存底线**（不再维护 256 MiB / `Tier-S` 裁剪档位）：
- **共享 4-Way SE-DDR 池**：`SDT 2` (IPv4)、`SDT 3` (IPv6)、`SDT 9` (NAPT66) 与 `SDT 10` (4in6/XLATE46) 统一共享按需扩容的 4-Way SE-DDR 哈希池（每个 Chunk `4,096` 桶 / `128 KiB`，物理上限 `64 chunks`）：
  - **512 MiB (`ddr_tier=1`)**：上限 **`229,376` 桶**（`56 chunks`，约 `114,688` 双向流）；`zte-conntrack-tune` 默认 `114,688`（高 CMA 512M 为 `98,304`）。
  - **1 GiB (`ddr_tier=2`)**：上限 **`253,952` 桶**（`62 chunks`，约 `126,976` 双向流）；`zte-conntrack-tune` 默认 `131,072`。
- **片上 ZCAM Victim 缓冲与 `HW_AGE`**：ZCAM 配额 `5,119`（`ZX279132` 上限 `4,863`），Victim 溢出缓冲 `ZX279133` **`2,432`** 槽 / `ZX279132` **`1,408`** 槽；硬件老化表在 `ZX279133` 上为 **1:1 `HW_AGE`**（`262,144` 深，零兄弟流滞留），在 `ZX279132` 上为 **2:1 `HW_AGE`**（`131,072` 深）。
- **突刺保护与观测**：内置 `Soft-Park` 建流突刺保护（`soft_park_enter_cps=12000` / `soft_park_exit_cps=6000`），避免瞬时建流风暴阻塞控制面；可通过 `/sys/kernel/debug/nnp/{tables,ft_stats}` 实时查看 `ddr_chunks`、`ddr_active`、`ddr_sdt2/3/9/10`、`zcam_victim`、`smmu_err` 与 `stat_err`。

### 3.3 12 个端口特性门控位（`SDT 0` Feature Bits `0..11`）

| Bit | 特性名 | 对应模块 / 作用 | Bit | 特性名 | 对应模块 / 作用 |
| :---: | :--- | :--- | :---: | :--- | :--- |
| `0` | `ingress-parse` | `00_ingress_parse`（常开；入向 L2/VLAN/PPPoE 归一化，FG-142 强制 PPPoE `eff_vid12=0`） | `6` | `ddos-acl` | DDoS 防护与 `SDT 14` ACL 过滤 |
| `1` | `pppoe` | `01_pppoe`（出向 PPPoE 封装与 PMTU 1492 上送 Q3） | `7` | `sqm` | `SDT 11` / `SDT 26` 硬件 SQM 流控（默认关，按需开） |
| `2` | `vlan` | `02_vlan`（`SDT 4` NextHop 解析与 802.1Q 封装） | `8` | `vxlan` | `SDT 6` VXLAN 硬件封装/解封装 |
| `3` | `nat-v4` | `03_nat_v4`（IPv4 精确转发/NAPT 与增量校验和） | `9` | `tun-fakeip` | `SDT 15/16` FakeIP/TUN 透明代理硬件分流 |
| `4` | `nat-v6` | `04_nat_v6`（`SDT 3` Exact40 / `SDT 9` NAT66 水平分支） | `10` | `woe` | Wi-Fi 无线硬件加速（`SDT 12/17/18` + WOE TX/RX） |
| `5` | `pon-egress` | GPON / XG-PON / EPON 出向 GEM/QID 映射 | `11` | `wiretap` | `SDT 8` 硬件镜像抓包 |

---

## 四、如何开发外挂指令槽驱动（`ext_hooks` & `SPA_PROG`）

NNP 通过 `package/kernel/nnp/src/nnp_ext_api.h`（编译后同步安装到 `staging_dir` 的 `<zte/nnp_ext_api.h>`）提供**零内核补丁依赖、零循环依赖**的二级外挂扩展接口，允许独立内核模块在不修改 `nnp.bin` 固件的前提下向 PPU 动态注入微码逻辑。

### 4.1 IRAM 指令空间布局与锚点坐标

1. **运行时外挂指令池（`ZX279133` 与 `ZX279132` 统一约束）**：
   - 开放范围：**`PC [4096..8176)`**，共 **`4,080` 条指令槽**（按 4 槽对齐切分为 `1,020` 个分配块）。
   - 配额上限：常规 Hook 最多同时注册 **32 个模块**，单模块 **`5..50` 槽**；`SPA_PROG` 最多同时注册 **4 个程序**，单程序 **`5..256` 槽**。
   - 物理全池参考：`ZX279133` 总 IRAM `12,288` 槽（Pool2B `8192..12127` 共 `3,936` 槽），`ZX279132` 总 IRAM `16,384` 槽（Pool2B `8192..16223` 共 `8,032` 槽）；固件末尾安全区严禁外挂越界写入。

2. **3 个标准 Hook 锚点（自动从 `nnp.bin` TLV `0x0306` 解析）**：

| Hook 枚举常量 | 挂载阶段 | `133 / nnp.bin` (`anchor / ret`) | `133 / nnp-eth` (`anchor / ret`) | `132 / nnp.bin` (`anchor / ret`) | `132 / nnp-eth` (`anchor / ret`) |
| :--- | :--- | :---: | :---: | :---: | :---: |
| `ZTE_NPU_HOOK_INGRESS_RAW` (`0`) | 原始入向解析前 | `46 / 47` | `46 / 47` | `46 / 47` | `46 / 47` |
| `ZTE_NPU_HOOK_POST_L3` (`1`) | L3/流表命中后 | `790 / 791` | `784 / 785` | `798 / 799` | `792 / 793` |
| `ZTE_NPU_HOOK_PRE_EGRESS` (`2`) | 出向封装后、送往硬件口前（如 `woe133_tx_meta` / `woe132_tx_meta`） | `1128 / 1129` | `1122 / 1123` | `1137 / 1138` | `1131 / 1132` |

3. **`SPA_PROG`（端口入口直驱微码，如 `woe133_rx_ingress` / `woe132_rx_ingress`）**：
   - 用于需要接管特定无线入口端口的 Pass 1 → Pass 2 流水线：
     - `pass1_ports_mask`：严格限定在 WOE 入口端口 **`SPA[49..54]`**；
     - `pass2_ports_mask`：严格限定在归一化 RX 虚口 **`SPA[16..47]`**；
     - Pass 2 主流水线入口由驱动自动从原始 `orig_spa[49]` 自发现（`133` 带 `attr22 = 0x00c00000`，`132` 为 `0`），外挂模块无需硬编码主固件 PC。

### 4.2 `nnp_ext_api.h` 公开 API 速查

| 分类 | 导出符号 | 用途 |
| :--- | :--- | :--- |
| **动态 Hook** | `zte_npu_ext_hook_register()` / `zte_npu_ext_hook_unregister()` | 在 3 个标准锚点申请槽位、校验并原子挂钩/安全卸载 |
| **入口 `SPA_PROG`** | `zte_npu_ext_spa_prog_register()` / `zte_npu_ext_spa_prog_unregister()` | 绑定 Pass 1 (`49..54`) + Pass 2 (`16..47`) 入口微码并安全还原 |
| **WOE / USB 控制面** | `zte_npu_woe_{register,unregister,set_enable,vport_add,vport_del,sta_add,sta_del,sta_ba_update}`<br>`zte_npu_usb_{register,unregister,dev_attach,dev_detach}` | 二级 WOE 与 USB 硬件卸载模块向核心 NNP 注册回调与表项 |
| **Wi-Fi 6/7 加速与流控** | `nnp_wifi_accel_get_ops()`、`nnp_wifi_{register_vport,sta_upsert,sta_mlo_update,tx_ba_set,rx_ba_cmd,tm_free_ring_poll}`<br>`nnp_wifi_hw_{datapath_config,bp_reset_band,bp_push_doorbell,tx_band_drop,reorder_flush_all,reorder_read_en_reg}`<br>`nnp_wifi_flow_{defer_cookie,setup_tc}`、`nnp_wifi_{dump_ba_table,register_rx_punt_cb,unregister_rx_punt_cb,sta_set_plcr,sta_plcr_reset_all,l2_fdb_touch,get_wired_pressure}` | `kmod-zte-nnp-wed` / `mt76` / `ath12k` 协同：VPort/STA/MLO/BA、FREE_RING 回收、Reorder 排空、V2 流表延迟与 PLCR 控速 |

### 4.3 微码校验器强制红线（注册时静态拦截）

所有传入 `zte_npu_ext_hook_register()` / `zte_npu_ext_spa_prog_register()` 的微码指令数组，均在写入 IRAM 前由 `nnp_ext_hooks.c` 逐条校验，违反任一条直接返回 `-EINVAL`：

1. **槽位与对齐**：基址严格 `PC % 4 == 0`；常规 Hook `5..50` 槽，`SPA_PROG` `5..256` 槽；末尾跳转指令由核心自动补齐或校验指向合法返回锚点。
2. **禁止危险指令**：严禁超过 59-bit 非法编码、嵌套 `CALL`（`0x0110..0x011f`）、`0x533`（`ZX279132` 不兼容）、访问 `bank2 SPR[48..51]`、`TRAP`（`0x0080..0x0087`）、`LOOP`（`0x02c0..0x02ff`）、非法 `LD/ST` 以及内嵌 `IDLE`（`0x0`）。
3. **控制流与流水线**：严禁向后跳转（防死循环）或越出本模块分配区间的分支；严禁 `0-NOP` RAW 冒险（关键读后写至少留 `>= 1 NOP` 间隔）。
4. **`SPA_PROG` 专属白名单**：`CLR` / `EOP` / `0x0408` / `0x0200..0x027f` / `0x0520..0x0527` 等入口收包与 Reorder 相关指令**仅对 `SPA_PROG` 放行**，常规 Hook 禁止使用。

### 4.4 外挂指令槽驱动最小代码模板

```c
#include <linux/module.h>
#include <nnp_ext_api.h>

/* 示例：挂载在 PRE_EGRESS 锚点的外挂微码（不含尾跳转，由核心自动链接回 ret_pc） */
static const u64 my_ext_mcode[] = {
	/* 由汇编工具生成，满足 >=5 槽、无嵌套 CALL / 0x533 / bank2 / 向后分支 */
	0x0000000000000001ULL, /* 实际替换为真实已验指令字 */
	/* ... */
};

static u32 g_hook_handle;

static int __init my_nnp_ext_init(void)
{
	int ret;

	/* 原子申请 [4096..8176) 4 槽对齐块 → 校验 → 写高址回读 → 改写 anchor JMP */
	ret = zte_npu_ext_hook_register(ZTE_NPU_HOOK_PRE_EGRESS,
					"my_ext_demo",
					my_ext_mcode,
					ARRAY_SIZE(my_ext_mcode),
					&g_hook_handle);
	if (ret) {
		pr_err("my_nnp_ext: hook register failed: %d\n", ret);
		return ret;
	}
	return 0;
}

static void __exit my_nnp_ext_exit(void)
{
	if (g_hook_handle) {
		/* 先还原前驱 JMP → ME_NOT_IDLE 排空 → 100% 刷 IDLE 校验 → 释放位图 */
		zte_npu_ext_hook_unregister(g_hook_handle);
		g_hook_handle = 0U;
	}
}

module_init(my_nnp_ext_init);
module_exit(my_nnp_ext_exit);
MODULE_LICENSE("GPL");
```

`Kbuild` 中通过 `ccflags-y += -I$(STAGING_DIR)/usr/include/zte` 引入 `<nnp_ext_api.h>`，并在 OpenWrt `Makefile` 中设置 `DEPENDS:=+kmod-nnp` 即可自动链接 `nnp.symvers`。

---

## 五、开发如何申领与注销（全生命周期闭环）

为避免指令槽冲突、残留飞跑微线程或跨机型不兼容，所有涉及外挂指令槽或新表项的开发必须严格执行 **「登记 → 校验 → 申领挂钩 → 观测 → 安全注销」** 闭环：

### 5.1 指令槽申领流程

```mermaid
flowchart LR
    A["1. 文档登记与离线汇编校验"] --> B["2. 传入 register API<br/>静态指令校验器检查"]
    B --> C["3. 位图分配 4 槽对齐块<br/>PC in [4096..8176)"]
    C --> D["4. 写入高地址 IRAM<br/>并逐字回读校验"]
    D --> E["5. 预检 Anchor 状态<br/>-ESTALE 防并发冲突"]
    E --> F["6. 原子切换 JMP / SPA<br/>返回 handle"]
```

1. **离线设计与登记**：编写外挂微码前，先在 **[`nnp-ext-hooks-slot-ledger.md`](nnp-ext-hooks-slot-ledger.md)（外挂指令槽使用总表与申请表）** 查重并填写标准申请表，明确所需槽数、目标芯片（`ZX279133` / `ZX279132`）、模块名、Hook 锚点与寄存器/Metadata 读写范围（禁污染核心 `Meta40`/`Meta52`/`Meta56` 约定字段），并在 PR 中同步提交台账更新。
2. **常规 Hook 动态申领**：调用 `zte_npu_ext_hook_register(hook_id, name, words, slot_count, &handle)`：
   - 核心自动执行：① 全量指令合法性校验 → ② 从 `[4096..8176)` 位图申请 4 槽对齐块 → ③ 预检锚点当前跳转链 → ④ 先写高地址指令槽并逐字回读校验 → ⑤ 经 `-ESTALE` 原子一致性检查后改写锚点 `JMP` 接入流水线。
3. **`SPA_PROG` 入口程序申领**：填充 `struct zte_npu_ext_spa_prog_desc`（指定 `pass1_ports_mask` ⊆ `49..54` 与 `pass2_ports_mask` ⊆ `16..47`）并调用 `zte_npu_ext_spa_prog_register(&desc, &handle)`：
   - 核心自动执行：① 写高地址指令槽并回读校验 → ② 备份原始 `SPA` 表项并自发现 Pass 2 入口 → ③ **先绑定 Pass 2 虚口** → ④ **再绑定 Pass 1 物理入口**（严格保证 Pass 1 首帧入队时 Pass 2 路由已就绪）。
4. **表项申领约定**：
   - 优先复用现有标准表项（如经 `nnp_wifi_sta_upsert` / `SDT 12/17/18`、`SDT 26` PLCR、或标准 `nf_flow_table` 写入 `SDT 2/3/4/5`），严禁外挂驱动绕过 `nnp` 直接裸写硬件 `ZCAM/ERAM` 寄存器。
   - 若确需扩展新逻辑表，须先在 `nnp` 核心层分配唯一 `SDT` 号与 ERAM 非重叠块区间，并提供幂等的动态绑定与 FW reload 重绑钩子（参考 `SDT 17/18`）。

### 5.2 指令槽注销与归零验收

当外设拔除、业务停用或执行 `rmmod` 时，**必须对称调用注销 API**（严禁仅释放内核内存而遗留 IRAM 跳转）：

1. **常规 Hook 注销（`zte_npu_ext_hook_unregister(handle)`）**：
   - ① 将前驱节点 `JMP` 原子还原指向原 `ret_pc`（或下一个外挂节点）→ ② 轮询硬件 `ME_NOT_IDLE` 排空所有在途微线程 → ③ 将原占用区间 **100% 刷写为 `IDLE` 并逐字回读校验** → ④ 释放位图并注销 `handle`。
2. **`SPA_PROG` 注销（`zte_npu_ext_spa_prog_unregister(handle)`）**：
   - 严格反序执行：① **先还原 Pass 1 入口 `SPA[49..54]`** 切断新帧进入 → ② 轮询 `ME_NOT_IDLE` 排空全部在途 Pass 1/2 微线程 → ③ **再还原 Pass 2 `SPA[16..47]`** → ④ 100% 刷写 `IDLE` 校验并释放槽位。
3. **无外设 / 卸载零残留验收**：
   在实机执行模块卸载（例如 `wifi down && rmmod mt7915e && rmmod zte_nnp_wed`）后，检查 `/sys/kernel/debug/nnp/ext_hooks` 与 `dmesg`：
   ```bash
   cat /sys/kernel/debug/nnp/ext_hooks
   # 预期归零输出：
   # ready=1 pool=[4096..8176) total_slots=4080 free_slots=4080 active=0/32
   cat /sys/kernel/debug/nnp/me_stats
   # 预期：me_not_idle_mask="0x00"，bmu_free_buffers 无泄漏，dmesg 零 Oops/BUG
   ```

---

## 六、常用调试观测入口

| DebugFS 路径 | 查看内容 |
| :--- | :--- |
| `/sys/kernel/debug/nnp/status` | 芯片型号、`nnp.bin` 状态、12 个特性位开关与端口启用状态、收发包计数 |
| `/sys/kernel/debug/nnp/tables` | 全部已绑定 `SDT` 表的存储介质、Key/Row 规格、容量与活跃条目数、`SDT 0` 端口配置 |
| `/sys/kernel/debug/nnp/ext_hooks` | 动态指令池剩余槽数（`free_slots/4080`）、已挂载 Hook 句柄/PC 区间与 `SPA_PROG` 掩码 |
| `/sys/kernel/debug/nnp/ft_stats` | DDR v4 (`262,144`) 与 ZCAM v6 活跃/安装/删除/老化统计、`SE_STAT 0x1d`（`base_blk=0x9081`, 1024 组）实时包/字节计数、`nh` 与 `ppp_sess` 计数 |
| `/sys/kernel/debug/nnp/me_stats` | 8 核 ME 忙闲掩码（`me_not_idle_mask`）、SOP/EOP 守恒、BMU 空闲缓冲与 IDM 队列统计 |
| `/sys/kernel/debug/nnp/woe` | Wi-Fi 硬件加速状态、`rx_raw_ports`、`FREE_RING` 回收计数与 `idm_bp` 背压状态 |
