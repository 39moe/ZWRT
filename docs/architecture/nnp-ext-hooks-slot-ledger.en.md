# NNP External Instruction Slot Ledger & Application Form (`PC [4096..8176)`)

[简体中文](nnp-ext-hooks-slot-ledger.md) | **English** · [NNP Architecture & Ext-Hooks Guide](nnp-architecture-and-ext-hooks.en.md) · [Documentation](../README.en.md)

> **Collaboration Policy**: This file is the **single public ledger and application form** for PPU runtime external instruction slots (`ext_hooks` and `SPA_PROG`) on the ZWRT **`nnp`** branch. Whenever you add a new external kernel offload module (Wi-Fi, USB, tunnels, custom packet logic, etc.) or modify existing external microcode, update the usage ledger and archive/application record in your PR so contributors can collaborate safely without hook-chain, register, or metadata conflicts.

---

## 1. Dynamic Pool Specification & SoC Quotas (`TLV 0x0306`)

NNP firmware images (`nnp.bin` / `nnp-eth.bin`) self-describe the external instruction pool bounds and hook anchors via Manifest TLV **`0x0306` (`NNP_TLV_EXT_HOOKS`)**. At runtime, `package/kernel/nnp/src/nnp_ext_hooks.c` manages allocation, static validation, atomic hook patching, and `IDLE` scrubbing using a **4-slot aligned block** bitmap.

| Parameter | `ZX279133` | `ZX279132` | Enforcement / Notes |
| :--- | :---: | :---: | :--- |
| **Total Chip IRAM** | `12,288` slots | `16,384` slots | Main pipeline occupies low IRAM; final 80-slot tail CRC zone is off-limits |
| **Open Dynamic Pool** | **`PC [4096..8176)`** | **`PC [4096..8176)`** | Identical across both SoCs: **`4,080` slots** (`1,020` × 4-slot blocks, `PC % 4 == 0`) |
| **Regular Hook Quota** | Max **`32`** modules<br>**`5..50`** slots each | Max **`32`** modules<br>**`5..50`** slots each | Core auto-appends 1 `0x0108` return JMP; allocates `ALIGN(N + 1, 4)` slots; **LIFO** chaining per anchor |
| **`SPA_PROG` Quota** | Max **`4`** programs<br>**`5..256`** slots each | Max **`4`** programs<br>**`5..256`** slots each | Allocates `ALIGN(N, 4)` slots (max 256 slots = 64 blocks); no auto-appended return JMP |
| **`SPA_PROG` Port Scope** | Pass 1 ⊆ `SPA[49..54]`<br>Pass 2 ⊆ `SPA[16..47]` | Pass 1 ⊆ `SPA[49..54]`<br>Pass 2 ⊆ `SPA[16..47]` | Pass 2 entry auto-discovered from `orig_spa[49]`; `attr22 = 0x00c00000` on `133`, `0` on `132` |
| **Deterministic Idle Word** | `0x0018000000000040ULL` | `0x0018000000000040ULL` | All free, unregistered, and alignment padding slots are scrubbed to `IDLE` and read-back verified |
| **Kernel Registration API** | `<zte/nnp_ext_api.h>` | `<zte/nnp_ext_api.h>` | `zte_npu_ext_hook_{register,unregister}` / `zte_npu_ext_spa_prog_{register,unregister}` |
| **Userspace Debug IOCTL** | `/dev/nnp` (`0x0f`) | `/dev/nnp` (`0x0f`) | `NNP_IOC_EXT_HOOK_OP` (`REGISTER` / `UNREGISTER` / `STATUS` / `SELFTEST`) |

---

## 2. Main Firmware Standard Hook Anchors (Current `nnp` Branch `TLV 0x0306`)

> **Rule**: The coordinates below are for offline assembly and debugging reference only. External modules **must never hardcode anchor PCs**. Always call `zte_npu_ext_hook_register(hook_id, ...)` so the core resolves anchors dynamically from the loaded firmware's TLV `0x0306`, and encode all local jumps as **0-based forward relative PCs** (auto-relocated by the validator after `alloc_pc` is assigned).

| Hook Enum (`hook_id`) | Pipeline Stage | `133 / nnp.bin`<br>(`anchor / ret`) | `133 / nnp-eth.bin`<br>(`anchor / ret`) | `132 / nnp.bin`<br>(`anchor / ret`) | `132 / nnp-eth.bin`<br>(`anchor / ret`) |
| :--- | :--- | :---: | :---: | :---: | :---: |
| `ZTE_NPU_HOOK_INGRESS_RAW` (`0`) | Before raw ingress parsing | `46 / 47` | `46 / 47` | `46 / 47` | `46 / 47` |
| `ZTE_NPU_HOOK_POST_L3` (`1`) | After L3 / flow-table lookup hit | `790 / 791` | `784 / 785` | `798 / 799` | `792 / 793` |
| `ZTE_NPU_HOOK_PRE_EGRESS` (`2`) | After egress encap, before HW port / TM | `1128 / 1129` | `1122 / 1123` | `1137 / 1138` | `1131 / 1132` |

### Key Context Register Conventions (`PRE_EGRESS` Reference)

- **Read-Only Live-In (do not clobber semantics)**:
  - `r28[19:18]`: forwarding action (`0 = FwdPort`)
  - `r28[11:6]`: `dst_port6` target logical port (e.g., WOE `49 / 50 / 51`)
  - `r24[13:0]`: `pkt_len` (14-bit packet length)
  - `r25[11:0]`: `wcid12`; `r25[15:12]`: `bss4` (`xlate_fuser` `V2_EGRESS_AUX`)
- **Controlled Modifiable Fields (modify only for matched target packets)**:
  - `r29[20:12]`: `V2_CTX1 qid9` target TM queue ID
  - `r8[6]`: `PacketL2` prepend flag (clear to suppress redundant L2 prepend)
  - `META+48..67` / `META+0[10:0]`: egress hardware metadata (non-matching frames must pass through untouched)
- **Typical Scratch Registers**: `r16..r22` (verify liveness against the specific anchor stage).

---

## 3. Active External Instruction Slot Usage Ledger

> Inspect live runtime allocations via `cat /sys/kernel/debug/nnp/ext_hooks`. Because the pool is bitmap-allocated dynamically, this ledger tracks **module name, hook type, target SoC, instruction count, and aligned slot reservation** rather than pinning static PC addresses.

| ID | Module Name (`name`) | Package & Source | Hook Type & Anchor / Port Mask | Target SoC | Insns / Aligned Slots (4-Slot Blocks) | Activation Gate | Status |
| :---: | :--- | :--- | :--- | :---: | :---: | :--- | :---: |
| **`NNP-EXT-01a`** | `woe132_tx_meta` | `kmod-zte-nnp-wed`<br>`zte_nnp_woe_core.c` | Regular Hook<br>`ZTE_NPU_HOOK_PRE_EGRESS` (`2`) | `ZX279132` | `24` → **`28` slots** (`7` blocks) | MTK WOE lease active & `is_zx279132` | **Verified (G7615)** |
| **`NNP-EXT-01b`** | `woe133_tx_meta` | `kmod-zte-nnp-wed`<br>`zte_nnp_woe_core.c` | Regular Hook<br>`ZTE_NPU_HOOK_PRE_EGRESS` (`2`) | `ZX279133` | `27` → **`28` slots** (`7` blocks) | MTK WOE lease active & `!is_zx279132 && desc_mode==0` | **Verified (G7615AV5)** |
| **`NNP-EXT-02a`** | `woe132_rx_ingress`<br>*(diag: `woe132_rx_force_punt`)* | `kmod-zte-nnp-wed`<br>`zte_nnp_woe132_rx_mcode.c` | `SPA_PROG`<br>Pass 1: `SPA[49..50]`<br>Pass 2: `SPA[16..17]` | `ZX279132` | `125` → **`128` slots** (`32` blocks) | MTK WOE lease active & `is_zx279132` | **Verified (G7615)** |
| **`NNP-EXT-02b`** | `woe133_rx_ingress`<br>*(diag: `woe133_rx_force_punt`)* | `kmod-zte-nnp-wed`<br>`zte_nnp_woe132_rx_mcode.c` | `SPA_PROG`<br>Pass 1: `SPA[49,51,53]`<br>Pass 2: `SPA[16..18]` | `ZX279133` | `107` → **`108` slots** (`27` blocks) | MTK Connac2 WOE lease active | **Verified (G7615AV5)** |

### Pool Utilization Summary (`PC [4096..8176)` = `4,080` Slots)

| Platform Profile | Regular Hooks | `SPA_PROG` | Total Allocated | Free Headroom |
| :--- | :---: | :---: | :---: | :---: |
| **`ZX279132`** (Wi-Fi WOE active) | `1 / 32` (`28` slots) | `1 / 4` (`128` slots) | **`156` slots** (`39` blocks) | **`3,924 / 4,080` slots (96.2%)** |
| **`ZX279133`** (MTK WOE active) | `1 / 32` (`28` slots) | `1 / 4` (`108` slots) | **`136` slots** (`34` blocks) | **`3,944 / 4,080` slots (96.7%)** |
| **Wired-only / No external modules** | `0 / 32` (`0` slots) | `0 / 4` (`0` slots) | **`0` slots** | **`4,080 / 4,080` slots (100%)** |

> Over **`3,900` slots** remain open for community extensions (QCA Wi-Fi 7 WOE, USB hardware offload, custom L3/tunnel pipelines, etc.) using the application template in Section 5.

---

## 4. Approved Application Archive

### Application `NNP-EXT-01`: `woe132_tx_meta` & `woe133_tx_meta` — MTK Wi-Fi 0-CPU Downlink WOE TX Metadata

| Field | Details |
| :--- | :--- |
| **Module & Status** | `woe132_tx_meta` (`ZX279132`) / `woe133_tx_meta` (`ZX279133`), owned by `kmod-zte-nnp-wed` (`package/kernel/zte-nnp-wed/src/zte_nnp_woe_core.c`); **zero edits to `nnp.bin`** ｜ `Verified on G7615AV5 (133) & G7615 (132)` |
| **Hook Point** | `ZTE_NPU_HOOK_PRE_EGRESS` (`2`) via `zte_npu_ext_hook_register()`, resolved from TLV `0x0306` |
| **Slot Footprint** | `ZX279132`: `24` insns + 1 return JMP → `28` aligned slots (`7` blocks); `ZX279133`: `27` insns + 1 return JMP → `28` aligned slots (`7` blocks); guarded by `static_assert` |
| **Forwarding Behavior** | Triggers strictly when `r28[19:18] == 0 (FwdPort)` and `dst_port6 ∈ {49, 50}` (`132`) or `{49, 50, 51}` (`133`); all other wired/PON/local frames exit via `EXIT NOP` untouched:<br>• `ZX279132`: writes 20B `META+48..67` `NP_SECTION` (`eff_len >= 60`, `META+48 >= 0x48`, `eff_len+32`, `0x80000000`, `eff_len<<16`, `{nbuf=1, wcid12=r25[11:0], bss4=r25[15:12]}`), remaps `qid9` to `0x191/0x192`, clears `r8[6]`;<br>• `ZX279133`: writes 10B `META+48..57` `NP_SECTION` (no 72B clamp so TM RED sees true packet size), sets `META+0[10:0] = 0x700`, remaps `qid9` to `0x1b1/0x1b3/0x1b5`, clears `r8[6]`. |
| **Unload & Scrub** | On lease release or `rmmod zte_nnp_wed`, `zte_npu_ext_hook_unregister()` atomically restores the predecessor JMP → drains `ME_NOT_IDLE` → scrubs 100% of allocated slots to `IDLE` with read-back verification → frees bitmap. |
| **Hardware Results** | `G7615AV5` (133): 781 Mbps 5 GHz DL @ 9.0% single-core `napi/phy0-0`, `EQ2/EQ3=PASS`;<br>`G7615` (132): 756 Mbps sustained 4.6 GB 5 GHz DL @ **97% CPU idle**, **97.7%** DL WOE offload, `EQ2=4096/4096 PASS`, `EQ3=4032/4032 PASS`, `stat_err=0`. |

### Application `NNP-EXT-02`: `woe132_rx_ingress` & `woe133_rx_ingress` — Wi-Fi 0-CPU Uplink Pass 1 RX Reorder Ingress

| Field | Details |
| :--- | :--- |
| **Module & Status** | `woe132_rx_ingress` (`ZX279132`) / `woe133_rx_ingress` (`ZX279133` MTK Connac2), owned by `kmod-zte-nnp-wed` (`package/kernel/zte-nnp-wed/src/zte_nnp_woe132_rx_mcode.c`); **zero edits to `nnp.bin`** ｜ `Verified on G7615 (132) & G7615AV5 (133)` |
| **Hook Type & Ports** | `SPA_PROG` (`zte_npu_ext_spa_prog_register()`):<br>• `ZX279132`: Pass 1 `SPA[49..50]` → Pass 2 `SPA[16..17]` (`attr22 = 0`)<br>• `ZX279133`: Pass 1 `SPA[49,51,53]` → Pass 2 `SPA[16..18]` (`attr22 = 0x00c00000`)<br>Pass 2 main pipeline entry auto-discovered from `orig_spa[49]` (zero hardcoded main-FW PC). |
| **Slot Footprint** | `ZX279132`: `125` insns → `128` aligned slots (`32` blocks); `ZX279133`: `107` insns → `108` aligned slots (`27` blocks); within `<= 256` cap. |
| **Forwarding & Fallback** | Pass 1 constructs 32B `META+0x80..0x9f` and submits to `NPPT Reorder` only for 802.3 data frames matching `HDR_TRANS==1 && FCS_ERR==0 && FRAG==0 && SDT17(valid&auth&!bridge_punt) && SDT18(valid)` (Pass 2 enters the standard flow pipeline on virtual RX ports). All other frames (mgmt/ctrl/EAPOL/non-802.3/unauthenticated/no-BA/diag `force_punt`) punt via `0x62` to `mac80211` (Path A); Pass 2 misses punt via `IDM Q0` to `phyX-apY` (Path B). |
| **SPR & ISA Safety** | Entry clears upper register halves via `clr.hi`; `SDT 17/18` lookups use `key_load_540 + se_lookup_002` (**zero `0x0533`, zero `bank2[48..51]`, zero `CALL/RET/TRAP/LOOP`, zero backward jumps**); all local jumps are 0-based forward relative PCs validated & relocated on load. |
| **Unload & Scrub** | Strict reverse order: restore Pass 1 `SPA[49..54]` → drain `ME_NOT_IDLE` → restore Pass 2 `SPA[16..47]` → drain → 100% `IDLE` scrub & read-back verify → free bitmap (`free_slots=4080/4080, active=0/32`). |
| **Verification** | 64-thread host ASan+UBSan `wed_woe_race_sim` PASS; `G7615` live hardware UL WOE offload **97.3%**, `rx_bad_pa=0`, `rx_punt_drops=0`, `sta_fb=0`, `EQ2/EQ3` zero leak. |

---

## 5. New External Slot Application Template (Required for PRs)

Copy this template into Section 4 and add a summary row to Section 3 when proposing a new NNP external microcode module:

```markdown
### Application `NNP-EXT-<ID>`: `<module_name>` — <One-line summary>

| Field | Details & Mandatory Gate Criteria |
| :--- | :--- |
| **Module & Owner** | `<name>` (`kmod-<pkg>` / `<source_file.c>`); zero edits to `nnp.bin` |
| **Target SoC** | `ZX279133` / `ZX279132` / Dual-SoC |
| **Hook Type & Target** | Regular Hook (`INGRESS_RAW=0` / `POST_L3=1` / `PRE_EGRESS=2`) or `SPA_PROG` (`pass1_ports_mask ⊆ 49..54`, `pass2_ports_mask ⊆ 16..47`) |
| **Instruction & Slot Budget** | `<N>` insns → `<ALIGN>` aligned slots (`<M>` blocks); regular hook `5..50` (`ALIGN(N+1, 4)`), `SPA_PROG` `5..256` (`ALIGN(N, 4)`), guarded by `static_assert` |
| **Match Gate & Passthrough** | Exact match predicate (`dst_port6`, port mask, protocol flag); non-matching traffic passes through untouched |
| **Register & Metadata Impact** | List read-only `Live-In`, temporary `Scratch`, and mutated `SPR`/`META` offsets; confirm no core field corruption |
| **Lifecycle & Unload** | Uses `zte_npu_ext_*_register`/`unregister` exclusively; 100% zero-residue on device unplug or `rmmod` |
| **7-Gate Checklist** | `[ ]` All local jumps are 0-based forward relative PCs (no out-of-range/backward branches)<br>`[ ]` `>= 1-NOP` RAW pipeline hazard check passed<br>`[ ]` Zero `0x533` / `bank2[48..51]` / `CALL` / `TRAP` / `LOOP` / embedded `IDLE`<br>`[ ]` No direct bypass writes to hardware `ZCAM`/`ERAM` registers<br>`[ ]` Builds cleanly with `-Wall -Wextra` on both `ZX279133` and `ZX279132`<br>`[ ]` `rmmod` returns `ext_hooks` to `free_slots=4080/4080, active=0/32` and `me_not_idle_mask=0x00`<br>`[ ]` `zwrt-ppu-selftest --all --json` passes with `FAIL=0` |
```

---

## 6. On-Device Verification Commands

Run the following checks after loading and after unloading your external module:

```bash
# 1. Inspect dynamic pool headroom, active hooks, and SPA_PROG masks
cat /sys/kernel/debug/nnp/ext_hooks
# Expected zero-residue state after unload:
# ready=1 pool=[4096..8176) total_slots=4080 free_slots=4080 active=0/32

# 2. Verify 8-core ME idle mask and BMU buffer conservation
cat /sys/kernel/debug/nnp/me_stats

# 3. Run full 10-domain NNP hardware self-test (including 8.v2-ext-hooks-tun & 10.flowtable-hw-share) and direct-FT gate
zwrt-ppu-selftest --all --json
/usr/sbin/nnp_direct_ft_selftest.sh 2>/dev/null
```
