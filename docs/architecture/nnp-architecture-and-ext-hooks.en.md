# NNP (Native NPU Programmable Microcode Offload) Architecture & External Hook Development Guide

[简体中文](nnp-architecture-and-ext-hooks.md) | **English** · [External Slot Ledger & Application Form](nnp-ext-hooks-slot-ledger.en.md) · [Documentation](../README.en.md) · [Back to Project Root](../../README.en.md)

> **Branch Note**: This document covers the ZWRT **`nnp`** testing branch (fully open-source bare-metal NPU microcode stack). The `nnp` branch is actively developed and hardware-tested; for long-term daily production stability, continue using the **`next`** branch.

---

## 1. What Is NNP?

**NNP (Native NPU Programmable Microcode Offload)** is ZWRT's clean-room open-source bare-metal NPU microcode and kernel driver stack built from scratch for ZTE **ZX279133 / ZX279132** SoCs:

- **Fully Open-Source Modular Microcode (`nnp.bin`)**: Compiled from structured IR modules (`00_ingress_parse` through `11_wiretap`) with a self-describing Manifest and TLVs (including TLV `0x0306` external hook descriptors), completely eliminating closed-source vendor microcode blobs.
- **Unified Monolithic Kernel Driver (`kmod-nnp` / `nnp.ko`)**: Drives both `ZX279133` and `ZX279132` from one codebase, binds directly to Linux `nf_flow_table` / `TC_SETUP_CLSFLOWER` (zero closed-source `zte_fe`/`ppe` coupling), and exposes a clean dynamic extension API (`nnp_ext_api.h`) for secondary companion modules such as `kmod-zte-nnp-wed`, USB, and tunnels.

---

## 2. NNP vs. Vendor OEM Comparison

| Dimension | Vendor OEM (Closed Microcode + `zte_fe`/`ppe`) | ZWRT **NNP** (Open-Source Bare-Metal Stack) | Engineering Benefit |
| :--- | :--- | :--- | :--- |
| **Microcode Format** | Closed-source binaries split across incompatible wireless variants (`mcode_intel` / `mcode_mtk`) | 12 open-source IR modules compiled into unified `nnp.bin` / `nnp-eth.bin` with self-describing Manifest | Auditable single source of truth across boards |
| **Platform Unification** | Split `ZX279133` / `ZX279132` drivers with hardcoded registers and legacy kernel patches | Single `nnp.ko` supporting both `ZX279133` & `ZX279132` with Manifest-driven hardware adaptation | Dramatically lower maintenance and clean module boundaries |
| **IPv4 Flow Capacity** | `FAST_IKEY (0x2c)` limited to **4,096** slots; vendor `SE-DDR Type 2` hits lookup timeouts on silicon | **DDR 4-way 262,144 buckets** (`65,536 × 4`, `64B` each) + `SDT 2` ZCAM `1,408` slots | **64×** flow capacity, zero table thrashing under heavy concurrency |
| **IPv6 & Dual-Stack PPPoE** | `mcode_intel` lacks symmetric dual-stack PPPoE; `mcode_mtk` omits `4in6` and 13 tables | Native **IPv6 Exact40 (`SDT 3`) + NAT66 (`SDT 9`) + XLATE46 (`SDT 10`) + VLAN/QinQ + PPPoE (`SDT 5`)** | One firmware handles ISP dual-stack PPPoE / DS-Lite / MAP-E |
| **Wi-Fi 6/7 WOE Offload** | Relies on `0x533` (`ZX279132`-incompatible) and hardcoded microcode slots; unsafe hot-unload | **0-ERAM MLO `ext32` + dynamic `SDT 17/18` (4,096 slots) + `SPA_PROG` bidirectional 0-CPU offload** + V2 CPU-First fallback | **97–99%** bidirectional 0-CPU offload on GPON+PPPoE+5 GHz with 90%+ idle CPU |
| **Table Complexity** | **71** tightly coupled legacy tables with opaque boundaries | Streamlined to **20** well-defined logical SDTs (`SDT 0..18, 26` + DDR 4-way) | Deterministic lookup latency and statically verifiable WCET |
| **QoS / SQM & Real-Time Stats** | Coupled to vendor `FFE` and proprietary tables | `SDT 11` (DSCP) + `SDT 26` (**4,096** `SE_PLCR` policers) + `SE_STAT 0x1d` (`base_blk=0x9081`, 1,024 per-flow/shared counter groups) | Zero overhead when disabled; exact per-flow real-time rates with zero double-counting |
| **External Instruction Slots** | No dynamic pool; patching fixed addresses is risky and lacks verification/cleanup | Open **`PC [4096..8176)` 4,080-slot** dynamic pool (3 hook anchors + 4 `SPA_PROG`) with built-in ISA validator | Safe runtime hot-attach, hot-replace, and zero-residue unload |
| **Verification & Hot Unload** | No independent simulation or unload zeroing guarantee; `rmmod` risks runaway microthreads | Offline simulation + unload restores hook → `ME_NOT_IDLE` drain → **100% `IDLE` scrub** | Repeatable load/unload without destabilizing the system |

---

## 3. Logical Tables & Feature Gates

### 3.1 Logical SDT Inventory (`SDT 0..18, 26`)

Inspect live hardware bindings at `/sys/kernel/debug/nnp/tables`:

| SDT ID | Logical Name | Backing Store | Key / Row | Depth | Key Params / Base Block | Purpose |
| :---: | :--- | :---: | :---: | :---: | :--- | :--- |
| **`0`** | `port_cfg` | ERAM | `4B / 16B` | `64` | `blk 20480` (6-bit mask) | Ingress port config (12-bit feature gate, PVID, NAT66 mode, MTU) |
| **`1`** | `l2_fdb` | ZCAM | `8B / 16B` | `256` | `tid5=0x01` | Pure L2 hardware bridge MAC FDB |
| **`2`** | `ipv4_flow` | ZCAM | `16B / 32B` | `cap 1536` (`1408` usable) | `tid5=0x02` | IPv4 5-tuple + `eff_vid12` ZCAM flow table (also Way 0 when DDR enabled) |
| **`3`** | `ipv6_exact` | ZCAM | `40B / 16B` | `512` | `tid5=0x03` | Lossless 128-bit SIP+DIP + port + `eff_vid12` IPv6 flow table |
| **`4`** | `nh_encap` | ZCAM | `4B / 32B` | `511` | `tid5=0x04` (`1..511`) | Shared NextHop encapsulation (MAC rewrite, VLAN/QinQ, PPPoE Push, PON GEM/QID, WOE `wcid12`/`ba_mask8`) |
| **`5`** | `pppoe_sess` | ZCAM | `8B / 16B` | `64` | `tid5=0x05` | Ingress PPPoE session match & strip (Peer MAC + SID + outer VLAN) |
| **`6`** | `vxlan_tep` | ZCAM | `16B / 32B` | `128` | `tid5=0x06` | VXLAN VTEP tunnel encap/decap table |
| **`7`** | `ddos_reason` | ERAM | `4B / 16B` | `256` | `blk 20736` | DDoS protection & exception punt reason table |
| **`8`** | `wiretap` | ZCAM | `16B / 16B` | `64` | `tid5=0x08` | Hardware mirroring / Wiretap match table |
| **`9`** | `ipv6_napt66` | ZCAM | `28B / 32B` | `256` | `tid5=0x09` | IPv6 NAT66 / NPTv6 translation table (mutually exclusive with `SDT 3`) |
| **`10`** | `xlate46` | ZCAM | `16B / 32B` | `133: 512` / `132: 256` | `tid5=0x0a` | IPv4 ↔ IPv6 translation (DS-Lite / 4in6 / XLATE46) |
| **`11`** | `sqm_dscp` | ERAM | `4B / 16B` | `64` | `blk 21248` | DSCP → hardware queue / SQM policy map |
| **`12`** | `woe_sta` | ZCAM | `8B / 16B` | `512` | `tid5=0x0c` | Wi-Fi WOE STA session & forwarding table |
| **`13`** | `fttr_node` | ZCAM | `8B / 16B` | `128` | `tid5=0x0d` | FTTR slave ONU node (`0x0703` companion tag) map |
| **`14`** | `acl_rule` | ZCAM | `16B / 16B` | `256` | `tid5=0x0e` | Hardware L3/L4 ACL filter & policy match table |
| **`15`** | `fakeip_rss` | ERAM | `4B / 16B` | `64` | `blk 21504` | FakeIP / transparent proxy steering & multi-core RSS map |
| **`16`** | `tun_dport` | ERAM | `4B / 16B` | `2048` | `blk 21568` | TUN / proxy destination port fast lookup bitmap |
| **`17`** | `woe_wcid_ctx` | ERAM | `4B / 16B` | `4096` | `blk 23616` (dynamic bind) | Wi-Fi WOE per-WCID hardware context (BSS / VPort / flags) |
| **`18`** | `woe_rx_ba` | ERAM | `4B / 16B` | `4096` | `blk 27712` (dynamic bind) | Wi-Fi WOE RX BA / NPPT Reorder window & control table |
| **`26`** | `se_plcr` | SE_PLCR | `4B / 16B` | `4096` | `133: 40960` / `132: 45056` | Dual-bucket hardware policers (SQM / per-client limits / Wi-Fi AQL) |

> Base `v2-xlate-mc` firmware binds the 16 core tables (`SDT 0..15, 26`); loading `kmod-zte-nnp-wed` idempotently binds `SDT 17` and `SDT 18` in ERAM and automatically rebinds them after firmware reloads.

### 3.2 DDR 4-Way IPv4 Flow Table & `SE_STAT 0x1d` Counters

- **DDR 4-Way Flow Table**: Way 0 reuses `SDT 2` (`TID5=2`), Ways 1..3 use `SDT 20/21/22` (`TID5={16, 20, 24}`), giving `65,536 × 4 = 262,144` buckets (`64B` per entry).
- **`SE_STAT 0x1d` Hardware Flow Stats**: `base_blk=0x9081`, `1,024` groups (`128` shared fallback + `896` dedicated per-flow slots) feeding `/proc/net/nf_flowtable_clients` and `sqm-npu-ctl connections` with exact real-time packet/byte rates and zero double-counting.

### 3.3 12 Port Feature Gate Bits (`SDT 0` Bits `0..11`)

| Bit | Name | Module / Function | Bit | Name | Module / Function |
| :---: | :--- | :--- | :---: | :--- | :--- |
| `0` | `ingress-parse` | `00_ingress_parse` (always on; L2/VLAN/PPPoE normalization) | `6` | `ddos-acl` | DDoS protection & `SDT 14` ACL filtering |
| `1` | `pppoe` | `01_pppoe` (egress PPPoE push & PMTU 1492 punt to Q3) | `7` | `sqm` | `SDT 11` / `SDT 26` hardware SQM (off by default) |
| `2` | `vlan` | `02_vlan` (`SDT 4` NextHop & 802.1Q encap) | `8` | `vxlan` | `SDT 6` VXLAN hardware encap/decap |
| `3` | `nat-v4` | `03_nat_v4` (IPv4 exact forward/NAPT & incremental checksum) | `9` | `tun-fakeip` | `SDT 15/16` FakeIP/TUN proxy steering |
| `4` | `nat-v6` | `04_nat_v6` (`SDT 3` Exact40 / `SDT 9` NAT66 branch) | `10` | `woe` | Wi-Fi wireless offload (`SDT 12/17/18` + WOE TX/RX) |
| `5` | `pon-egress` | GPON / XG-PON / EPON egress GEM/QID mapping | `11` | `wiretap` | `SDT 8` hardware mirroring / capture |

---

## 4. Developing External Instruction Slot Drivers (`ext_hooks` & `SPA_PROG`)

NNP exposes `<zte/nnp_ext_api.h>` (`package/kernel/nnp/src/nnp_ext_api.h`) so external kernel modules can dynamically attach PPU microcode with **zero kernel patches, zero edits to `nnp.bin`, and zero circular dependencies**.

> **Before writing code**, check current allocations and register your module in **[`nnp-ext-hooks-slot-ledger.en.md`](nnp-ext-hooks-slot-ledger.en.md)**.

### 4.1 Pool Layout & TLV `0x0306` Hook Anchors

1. **Dynamic External Pool (Unified across `ZX279133` & `ZX279132`)**:
   - Range: **`PC [4096..8176)`** = **`4,080` slots** (`1,020` × 4-slot aligned blocks).
   - Quotas: up to **32** regular hooks (`5..50` slots each, core auto-appends `0x0108` return JMP → `ALIGN(N+1, 4)`); up to **4** `SPA_PROG` programs (`5..256` slots each → `ALIGN(N, 4)`).
2. **3 Standard Hook Anchors (Auto-resolved from `nnp.bin` TLV `0x0306`)**:

| Hook Enum | Stage | `133 / nnp.bin` (`anchor / ret`) | `133 / nnp-eth` (`anchor / ret`) | `132 / nnp.bin` (`anchor / ret`) | `132 / nnp-eth` (`anchor / ret`) |
| :--- | :--- | :---: | :---: | :---: | :---: |
| `ZTE_NPU_HOOK_INGRESS_RAW` (`0`) | Pre-ingress parse | `46 / 47` | `46 / 47` | `46 / 47` | `46 / 47` |
| `ZTE_NPU_HOOK_POST_L3` (`1`) | Post L3 / flow hit | `790 / 791` | `784 / 785` | `798 / 799` | `792 / 793` |
| `ZTE_NPU_HOOK_PRE_EGRESS` (`2`) | Pre-egress / TM enqueue | `1128 / 1129` | `1122 / 1123` | `1137 / 1138` | `1131 / 1132` |

3. **`SPA_PROG` Direct Port Entry**:
   - `pass1_ports_mask` ⊆ `SPA[49..54]`; `pass2_ports_mask` ⊆ `SPA[16..47]`.
   - Pass 2 main pipeline entry is auto-discovered from `orig_spa[49]` (`attr22 = 0x00c00000` on `133`, `0` on `132`).

### 4.2 Static Validator Rules (Enforced at Registration)

`nnp_ext_hooks.c` validates every word before touching IRAM (returning `-EINVAL` on any violation):
1. **Alignment & Bounds**: `PC % 4 == 0`; regular hooks `5..50` slots, `SPA_PROG` `5..256` slots.
2. **Forbidden Opcodes**: No >59-bit encodings, nested `CALL` (`0x0110..0x011f`), `0x533` (`ZX279132`-incompatible), `bank2 SPR[48..51]`, `TRAP` (`0x0080..0x0087`), `LOOP` (`0x02c0..0x02ff`), illegal `LD/ST`, or embedded `IDLE` (`0x0`).
3. **Control Flow & Hazards**: All local jumps must be 0-based forward relative PCs strictly inside `[0, slot_count)`; no `0-NOP` RAW pipeline hazards.
4. **`SPA_PROG`-Only Whitelist**: `CLR`, `EOP`, `0x0408`, `0x0200..0x027f`, and `0x0520..0x0527` are permitted only in `SPA_PROG` mode.

### 4.3 Lifecycle: Register → Verify → Unregister

- **Register**: Log your slot application in [`nnp-ext-hooks-slot-ledger.en.md`](nnp-ext-hooks-slot-ledger.en.md), then call `zte_npu_ext_hook_register()` or `zte_npu_ext_spa_prog_register()`. Core validates → allocates 4-slot blocks → writes high IRAM with read-back check → verifies `-ESTALE` → atomically patches anchor JMP / SPA (Pass 2 first, then Pass 1).
- **Unregister**: Symmetrically call `zte_npu_ext_hook_unregister()` / `zte_npu_ext_spa_prog_unregister()` on unplug or `rmmod`. Core restores predecessor JMP (or Pass 1 SPA first) → drains `ME_NOT_IDLE` → scrubs 100% of allocated slots to `IDLE` with read-back verification → frees bitmap.

```bash
cat /sys/kernel/debug/nnp/ext_hooks
# Expected zero-residue output after unload:
# ready=1 pool=[4096..8176) total_slots=4080 free_slots=4080 active=0/32
```

---

## 5. Core DebugFS Observability Nodes

| DebugFS Path | Description |
| :--- | :--- |
| `/sys/kernel/debug/nnp/status` | SoC ID, `nnp.bin` state, 12 feature gates, port enable mask, packet counters |
| `/sys/kernel/debug/nnp/tables` | Bound SDT media, key/row widths, active counts, and `SDT 0` port config |
| `/sys/kernel/debug/nnp/ext_hooks` | Dynamic pool free headroom (`free_slots/4080`), active hook handles/PCs, `SPA_PROG` masks |
| `/sys/kernel/debug/nnp/ft_stats` | DDR v4 (`262,144`) & ZCAM v6 flow counts, `SE_STAT 0x1d` (`base_blk=0x9081`, 1,024 groups), `nh`, `ppp_sess` |
| `/sys/kernel/debug/nnp/me_stats` | 8-core `me_not_idle_mask`, SOP/EOP conservation, BMU free buffers, IDM queues |
| `/sys/kernel/debug/nnp/woe` | Wi-Fi hardware offload state, `rx_raw_ports`, `FREE_RING` recycling, `idm_bp` |
