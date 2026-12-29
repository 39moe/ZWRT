# NNP 外挂指令槽使用总表与申请表（`PC [4096..8176)`）

**简体中文** | [English](nnp-ext-hooks-slot-ledger.en.md) · [NNP 架构与开发指南](nnp-architecture-and-ext-hooks.md) · [文档目录](../README.md)

> **协作规范**：本文档是 ZWRT **`nnp`** 分支 PPU 运行时外挂指令槽（`ext_hooks` & `SPA_PROG`）的**唯一公共台账与申请表**。凡开发新外挂内核模块（Wi-Fi / USB / 隧道 / 自定义转发逻辑等）或修改现有外挂微码，请在提交 PR 前同步更新本表的占用记录与对应申请单，方便社区开发者并行协作并避免钩子链、寄存器与元数据冲突。

---

## 一、动态指令池规格与芯片配额（`TLV 0x0306`）

NNP 固件（`nnp.bin` / `nnp-eth.bin`）通过 Manifest TLV **`0x0306`（`NNP_TLV_EXT_HOOKS`）** 向核心驱动 `nnp.ko` 自描述外挂指令池边界与 Hook 锚点，运行时由 `package/kernel/nnp/src/nnp_ext_hooks.c` 按 **4 槽对齐块** 的位图统一分配、校验、挂接与安全擦除。

| 规格项 | `ZX279133` | `ZX279132` | 硬性约束 / 说明 |
| :--- | :---: | :---: | :--- |
| **芯片 IRAM 总容量** | `12,288` 槽 | `16,384` 槽 | 主固件占据低地址及尾段 80 槽 CRC 安全区，外挂严禁越界 |
| **开放动态扩展池** | **`PC [4096..8176)`** | **`PC [4096..8176)`** | 双芯片完全一致：**`4,080` 槽**（`1,020` 个 4 槽对齐块，`PC % 4 == 0`） |
| **常规 Hook 配额** | 最多 **`32`** 个模块<br>单模块 **`5..50`** 槽 | 最多 **`32`** 个模块<br>单模块 **`5..50`** 槽 | 核心自动在末尾补 1 条 `0x0108` 返回跳转，实际占 `ALIGN(N + 1, 4)` 槽；同锚点按 **LIFO** 链式串联 |
| **`SPA_PROG` 配额** | 最多 **`4`** 个程序<br>单程序 **`5..256`** 槽 | 最多 **`4`** 个程序<br>单程序 **`5..256`** 槽 | 实际占 `ALIGN(N, 4)` 槽（最大 256 槽 = 64 块），不追加尾跳转 |
| **`SPA_PROG` 端口域** | Pass 1 ⊆ `SPA[49..54]`<br>Pass 2 ⊆ `SPA[16..47]` | Pass 1 ⊆ `SPA[49..54]`<br>Pass 2 ⊆ `SPA[16..47]` | Pass 2 入口自原 `orig_spa[49]` 自动发现；`133` 带 `attr22=0x00c00000`，`132` 为 `0` |
| **确定性空闲填充字** | `0x0018000000000040ULL` | `0x0018000000000040ULL` | 所有未分配/已卸载槽位及对齐尾槽均刷写 `IDLE` 并读回校验 |
| **内核态申请接口** | `<zte/nnp_ext_api.h>` | `<zte/nnp_ext_api.h>` | `zte_npu_ext_hook_{register,unregister}` / `zte_npu_ext_spa_prog_{register,unregister}` |
| **用户态调试接口** | `/dev/nnp` (`0x0f`) | `/dev/nnp` (`0x0f`) | `NNP_IOC_EXT_HOOK_OP`（`REGISTER` / `UNREGISTER` / `STATUS` / `SELFTEST`） |

---

## 二、主固件标准 Hook 锚点坐标（当前 `nnp` 分支 `TLV 0x0306` 实测）

> **铁律**：下表仅作排障与离线汇编参考。外挂驱动**严禁硬编码锚点 PC**，必须通过 `zte_npu_ext_hook_register(hook_id, ...)` 由核心从当前已加载固件的 TLV `0x0306` 动态解析，且传入的微码指令必须使用 **0 基相对前向跳转 PC**（由校验加载器在分配真实 `alloc_pc` 后自动重定位）。

| Hook 枚举常量（`hook_id`） | 挂载流水线位置 | `133 / nnp.bin`<br>(`anchor / ret`) | `133 / nnp-eth.bin`<br>(`anchor / ret`) | `132 / nnp.bin`<br>(`anchor / ret`) | `132 / nnp-eth.bin`<br>(`anchor / ret`) |
| :--- | :--- | :---: | :---: | :---: | :---: |
| `ZTE_NPU_HOOK_INGRESS_RAW` (`0`) | 原始入向解析前 | `46 / 47` | `46 / 47` | `46 / 47` | `46 / 47` |
| `ZTE_NPU_HOOK_POST_L3` (`1`) | L3 / 流表查表命中后 | `790 / 791` | `784 / 785` | `798 / 799` | `792 / 793` |
| `ZTE_NPU_HOOK_PRE_EGRESS` (`2`) | 出向封装后、送往硬件口/TM 前 | `1128 / 1129` | `1122 / 1123` | `1137 / 1138` | `1131 / 1132` |

### 关键上下文寄存器约定（以 `PRE_EGRESS` 为例）

- **只读 Live-In（不可破坏原语义）**：
  - `r28[19:18]`：转发动作码（`0 = FwdPort`）
  - `r28[11:6]`：`dst_port6` 目标逻辑端口（如 WOE `49 / 50 / 51`）
  - `r24[13:0]`：`pkt_len`（14-bit 包长）
  - `r25[11:0]`：`wcid12`；`r25[15:12]`：`bss4`（`xlate_fuser` `V2_EGRESS_AUX`）
- **可控修改字段（仅在命中自身目标流量时改写）**：
  - `r29[20:12]`：`V2_CTX1 qid9` 目标 TM 队列号
  - `r8[6]`：`PacketL2` 前置封装标志（清零以跳过多余 L2 封装）
  - `META+48..67` / `META+0[10:0]`：出向硬件元数据（仅针对命中自身目标口的帧写入，非目标帧必须 100% 透传退出）
- **常见临时寄存器（Scratch）**：`r16..r22`（视目标锚点实际活跃性核验）。

---

## 三、现网外挂指令槽使用总表（Active Ledger）

> 运行时可在板端执行 `cat /sys/kernel/debug/nnp/ext_hooks` 查看实时动态分配的 `alloc_pc` 与剩余槽位数。由于扩展池采用运行时位图动态分配，台账登记 **模块名、挂载类型、适用芯片、有效指令数与对齐占槽数**，不强制锁定静态 `PC` 地址。

| 编号 | 模块名称（`name`） | 归属软件包与源码 | 挂载类型与锚点 / 端口掩码 | 适用 SoC | 有效指令 / 占槽（4 槽块） | 装载触发条件 | 当前状态 |
| :---: | :--- | :--- | :--- | :---: | :---: | :--- | :---: |
| **`NNP-EXT-01a`** | `woe132_tx_meta` | `kmod-zte-nnp-wed`<br>`zte_nnp_woe_core.c` | 常规 Hook<br>`ZTE_NPU_HOOK_PRE_EGRESS` (`2`) | `ZX279132` | `24` 条 → **`28` 槽**（`7` 块） | MTK WOE 租约激活且 `is_zx279132` | **已验收（G7615）** |
| **`NNP-EXT-01b`** | `woe133_tx_meta` | `kmod-zte-nnp-wed`<br>`zte_nnp_woe_core.c` | 常规 Hook<br>`ZTE_NPU_HOOK_PRE_EGRESS` (`2`) | `ZX279133` | `27` 条 → **`28` 槽**（`7` 块） | MTK WOE 租约激活且 `!is_zx279132 && desc_mode==0` | **已验收（G7615AV5）** |
| **`NNP-EXT-02a`** | `woe132_rx_ingress`<br>*(诊断态：`woe132_rx_force_punt`)* | `kmod-zte-nnp-wed`<br>`zte_nnp_woe132_rx_mcode.c` | `SPA_PROG`<br>Pass 1: `SPA[49..50]`<br>Pass 2: `SPA[16..17]` | `ZX279132` | `125` 条 → **`128` 槽**（`32` 块） | MTK WOE 租约激活且 `is_zx279132` | **已验收（G7615）** |
| **`NNP-EXT-02b`** | `woe133_rx_ingress`<br>*(诊断态：`woe133_rx_force_punt`)* | `kmod-zte-nnp-wed`<br>`zte_nnp_woe132_rx_mcode.c` | `SPA_PROG`<br>Pass 1: `SPA[49,51,53]`<br>Pass 2: `SPA[16..18]` | `ZX279133` | `107` 条 → **`108` 槽**（`27` 块） | MTK Connac2 WOE 租约激活 | **已验收（G7615AV5）** |

### 容量汇总（`PC [4096..8176)` 共 `4,080` 槽）

| 芯片平台 | 常规 Hook 占用 | `SPA_PROG` 占用 | 合计已占槽数 | 剩余可用槽数（占比） |
| :--- | :---: | :---: | :---: | :---: |
| **`ZX279132`**（启用 Wi-Fi WOE） | `1 / 32` 模块（`28` 槽） | `1 / 4` 程序（`128` 槽） | **`156` 槽**（`39` 块） | **`3,924 / 4,080` 槽（96.2%）** |
| **`ZX279133`**（启用 MTK WOE） | `1 / 32` 模块（`28` 槽） | `1 / 4` 程序（`108` 槽） | **`136` 槽**（`34` 块） | **`3,944 / 4,080` 槽（96.7%）** |
| **无外挂 / 纯有线机型** | `0 / 32` 模块（`0` 槽） | `0 / 4` 程序（`0` 槽） | **`0` 槽** | **`4,080 / 4,080` 槽（100%）** |

> 欢迎社区基于剩余 `3,900+` 槽位开发新扩展模块（如 QCA Wi-Fi 7 WOE、USB 硬件加速、自定义 L3/隧道报文处理等），按第五节模板登记提单即可。

---

## 四、已验收申请单归档

### 申请单 `NNP-EXT-01`：`woe132_tx_meta` & `woe133_tx_meta` — MTK Wi-Fi 0-CPU 下行 WOE TX 元数据构建

| 申请项 | 登记内容 |
| :--- | :--- |
| **模块标识与状态** | `woe132_tx_meta`（`ZX279132`）/ `woe133_tx_meta`（`ZX279133`），归属 `kmod-zte-nnp-wed`（`package/kernel/zte-nnp-wed/src/zte_nnp_woe_core.c`）；**主固件 `nnp.bin` 零修改** ｜ `已通过 G7615AV5 (133) 与 G7615 (132) 真机全量验收` |
| **挂载类型与锚点** | `ZTE_NPU_HOOK_PRE_EGRESS` (`2`)，通过 `zte_npu_ext_hook_register()` 挂载至 TLV `0x0306` 动态锚点 |
| **指令与槽位开销** | `ZX279132`：`24` 条 + 1 尾跳 → `28` 对齐槽（`7` 块）；`ZX279133`：`27` 条 + 1 尾跳 → `28` 对齐槽（`7` 块）；内含 `static_assert` 边界断言 |
| **核心转发行为** | 仅当 `r28[19:18] == 0 (FwdPort)` 且 `dst_port6 ∈ {49, 50}`（132）或 `{49, 50, 51}`（133）时介入，其余所有有线/PON/本地流量直接跳转至末尾 `EXIT NOP` 零开销放行：<br>• `ZX279132`：填充 20B `META+48..67` `NP_SECTION`（`eff_len >= 60`, `META+48 >= 0x48`, `eff_len+32`, `0x80000000`, `eff_len<<16`, `{nbuf=1, wcid12=r25[11:0], bss4=r25[15:12]}`），重映射 `qid9` 至 `0x191/0x192`，清除 `r8[6]`；<br>• `ZX279133`：填充 10B `META+48..57` `NP_SECTION`（不截断 72B 以保留精确包长给 TM RED），置位 `META+0[10:0] = 0x700`，重映射 `qid9` 至 `0x1b1/0x1b3/0x1b5`，清除 `r8[6]`。 |
| **卸载与归零闭环** | 无线租约释放或 `rmmod zte_nnp_wed` 时调用 `zte_npu_ext_hook_unregister()`：先原子还原前驱 `JMP` → 排空 `ME_NOT_IDLE` → 100% 刷写 `IDLE` 校验 → 释放位图。 |
| **真机实测结果** | `G7615AV5`（133）：781 Mbps 5GHz 下载下 `napi/phy0-0` 单核 9.0%、`EQ2/EQ3=PASS`；<br>`G7615`（132）：756 Mbps 持续 4.6 GB 5GHz 下载下整机 **97% CPU 空闲**、下行 WOE 硬件卸载率 **97.7%**、`EQ2=4096/4096 PASS`、`EQ3=4032/4032 PASS`、`stat_err=0`。 |

### 申请单 `NNP-EXT-02`：`woe132_rx_ingress` & `woe133_rx_ingress` — Wi-Fi 0-CPU 上行 Pass 1 RX Reorder 入口微码

| 申请项 | 登记内容 |
| :--- | :--- |
| **模块标识与状态** | `woe132_rx_ingress`（`ZX279132`）/ `woe133_rx_ingress`（`ZX279133` MTK Connac2），归属 `kmod-zte-nnp-wed`（`package/kernel/zte-nnp-wed/src/zte_nnp_woe132_rx_mcode.c`）；**主固件 `nnp.bin` 零修改** ｜ `已通过 G7615 (132) 与 G7615AV5 (133) 真机全量验收` |
| **挂载类型与端口域** | `SPA_PROG`（`zte_npu_ext_spa_prog_register()`）：<br>• `ZX279132`：Pass 1 `SPA[49..50]` → Pass 2 `SPA[16..17]`（`attr22 = 0`）<br>• `ZX279133`：Pass 1 `SPA[49,51,53]` → Pass 2 `SPA[16..18]`（`attr22 = 0x00c00000`）<br>Pass 2 主流水线入口自 `orig_spa[49]` 自动发现，零硬编码主固件 PC。 |
| **指令与槽位开销** | `ZX279132`：`125` 条 → `128` 对齐槽（`32` 块）；`ZX279133`：`107` 条 → `108` 对齐槽（`27` 块）；单程序 `<= 256` 槽上限内。 |
| **核心转发与安全兜底** | Pass 1 仅对满足 `HDR_TRANS==1 && FCS_ERR==0 && FRAG==0 && SDT17(valid&auth&!bridge_punt) && SDT18(valid)` 的 802.3 数据帧构造 32B `META+0x80..0x9f` 提交 `NPPT Reorder`（进入 Pass 2 归一化 RX 虚口走全套硬件流表）；其余一切帧（管理/控制/EAPOL/非 802.3/未认证/无 BA/诊断 `force_punt`）100% 经 `0x62` 安全网回退至 `mac80211`（Path A），Pass 2 流表 Miss 经 `IDM Q0` 回退至 `phyX-apY`（Path B）。 |
| **`SPR` 与指令红线** | 入口带 `clr.hi` 清零；查 `SDT 17/18` 仅使用 `key_load_540 + se_lookup_002`（**0 条 `0x0533`、0 触碰 `bank2[48..51]`、0 条 `CALL/RET/TRAP/LOOP`、0 向后跳转**）；全部分支 0 基相对编码并由加载器静态校验重定位。 |
| **卸载与归零闭环** | 反序执行：先还原 Pass 1 `SPA[49..54]` 切断新帧 → `ME_NOT_IDLE` 排空 → 再还原 Pass 2 `SPA[16..47]` → 排空 → 100% 刷写 `IDLE` 并读回校验 → 释放位图。卸载后 `ext_hooks` 归零 `free_slots=4080/4080, active=0/32`。 |
| **真机与单测验收** | 宿主 64 线程 ASan+UBSan `wed_woe_race_sim` 全绿；`G7615` 实机上行卸载率 **97.3%**、`rx_bad_pa=0`、`rx_punt_drops=0`、`sta_fb=0`、`EQ2/EQ3` 全量守恒零泄漏。 |

---

## 五、新外挂指令槽标准申请表模板（社区 PR 必填）

如您计划为 NNP 新增外挂微码模块，请复制下表填入本文第四节并在第三节总表新增一行，随 PR 一同提交：

```markdown
### 申请单 `NNP-EXT-<序号>`：`<module_name>` — <一句话功能说明>

| 申请项 | 填写内容与硬性准入判据 |
| :--- | :--- |
| **模块标识与归属** | `<name>`（归属 `kmod-<pkg>` / `<source_file.c>`）；`nnp.bin` 零修改 |
| **目标 SoC 范围** | `ZX279133` / `ZX279132` / 双芯片通用 |
| **挂载类型与锚点** | 常规 Hook（`INGRESS_RAW=0` / `POST_L3=1` / `PRE_EGRESS=2`）或 `SPA_PROG`（写明 `pass1_ports_mask ⊆ 49..54` & `pass2_ports_mask ⊆ 16..47`） |
| **指令数与对齐槽** | 有效指令 `<N>` 条 → 占用 `<ALIGN>` 槽（`<M>` 块）；常规 Hook 须满足 `5 <= N <= 50`（含自动尾跳 `ALIGN(N+1, 4)`），`SPA_PROG` 须满足 `5 <= N <= 256`（`ALIGN(N, 4)`），已加 `static_assert` |
| **触发门控与透传** | 明确命中条件（例如 `dst_port6` / 端口掩码 / 协议位）；非目标报文必须零副作用透传至出口 |
| **寄存器与 Metadata 影响** | 列出只读 `Live-In`、临时 `Scratch` 与改写的 `SPR` / `META` 偏移，确认不污染核心约定字段 |
| **加载与卸载归零** | 确认仅调用 `zte_npu_ext_*_register` / `unregister`，外设拔除或 `rmmod` 时 100% 归零 |
| **七大门禁自检** | `[ ]` 全部局部跳转为 0 基前向相对 PC，无越界/后向跳转<br>`[ ]` `>= 1-NOP` RAW 流水线冒险检查通过<br>`[ ]` 零 `0x533` / `bank2[48..51]` / `CALL` / `TRAP` / `LOOP` / 内嵌 `IDLE`<br>`[ ]` 无外挂自写硬件 `ZCAM/ERAM` 越权操作<br>`[ ]` `Kbuild` 开启 `-Wall -Wextra` 零警告（双芯片编通）<br>`[ ]` 实机 `rmmod` 后 `ext_hooks` 归零且 `me_not_idle_mask=0x00`<br>`[ ]` `zwrt-ppu-selftest --all --json` 全绿（`FAIL=0`） |
```

---

## 六、上机验收观测命令

注册与卸载外挂模块后，请使用以下命令完成必检闭环：

```bash
# 1. 查看动态指令池状态、已挂 Hook 与 SPA_PROG 占用
cat /sys/kernel/debug/nnp/ext_hooks
# 卸载后预期归零：
# ready=1 pool=[4096..8176) total_slots=4080 free_slots=4080 active=0/32

# 2. 查看 8 核 ME 忙闲掩码与 BMU 缓冲守恒
cat /sys/kernel/debug/nnp/me_stats

# 3. 跑全量 NNP 10 域硬件自检（含 8.v2-ext-hooks-tun 与 10.flowtable-hw-share）及直通流表门禁
zwrt-ppu-selftest --all --json
/usr/sbin/nnp_direct_ft_selftest.sh 2>/dev/null
```
