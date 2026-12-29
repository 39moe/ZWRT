<img src="https://avatars.githubusercontent.com/u/53193414?s=200&v=4" alt="ImmortalWrt logo" width="120" height="120" align="right">

# ZWRT (`nnp` Branch · Native NPU Programmable Microcode Offload)

[简体中文](README.md) | **English**

> **Branch Notice (Testing Status)**:
> The **`nnp`** branch is the **public testing & active development branch for ZWRT's clean-room open-source NNP (Native NPU Programmable Microcode Offload) stack** and **remains in testing status**. While the primary `ZX279133` bench platform (`G7615AV5`, 512 MiB) has completed its first end-to-end hardware validation pass, `ZX279132` regression testing, broader community board coverage, and edge-case paths are still actively being validated.
> For long-term daily production stability, please use the mainline **[`next`](../../tree/next)** branch.

Open-source [ImmortalWrt](https://github.com/immortalwrt/immortalwrt) (`openwrt-25.12`, Linux `7.3.10`) firmware for ZTE **ZX279133 / ZX279132 / ZX279131** routers and 10G PON optical gateways.

This branch replaces closed-source vendor `zte_fe` / `ppe` drivers and split proprietary microcode blobs with a clean-room open-source bare-metal NPU microcode (`nnp.bin`) and unified kernel driver (`kmod-nnp`), bridging standard Linux `nf_flow_table` directly to chip-level PPU/ZCAM/DDR/WOE/PON hardware pipelines.

Contents: [Features](#features) · [Current Hardware Test Progress](#current-hardware-test-progress-testing) · [Supported Devices](#supported-devices) · [Quick Build](#quick-build) · [Documentation](#documentation) · [Reporting Bugs & Contributing](#reporting-bugs--contributing) · [Acknowledgements & License](#acknowledgements--license)

---

## Features

- **NNP 3-Tier Hardware Packet Offload**: Hooks directly into OpenWrt's native `firewall4` / `nf_flow_table` offload (`direct-FT v5`, including `FLOW_DISSECTOR_KEY_PPPOE`) with a unidirectional **`L1 NPU (0-pkt direct) → L2 SW Flowtable (fallback) → L3 CPU`** pipeline and a 512 MiB minimum RAM baseline. `SDT 2/3/9/10` (IPv4 / IPv6 / NAPT66 / 4in6·XLATE46) share a 4-way SE-DDR hash pool (`229,376` buckets / 56 chunks on 512 MiB; `253,952` buckets / 62 chunks on 1 GiB) with on-demand chunk growth, `Soft-Park` burst protection (`12,000 / 6,000 cps`), `SDT 1` L2 FDB expanded to `1,024` slots, ZCAM victim caches (`2,432` on 133 / `1,408` on 132), and 1:1 `HW_AGE` on `ZX279133`.
- **Native 10G PON & FTTR Support**: Supports direct XG-PON, XGS-PON, GPON, and 10G-EPON fiber connections (including dual-BoB hardware), AXI-safe laser shutdown, same-mode `zte-pond` hot-restart protection, automatic read-only factory optical calibration loading, and LuCI optical power/temperature & LOID / SN / MAC registration UI. Selected `ZX279201 + UX3326` FTTR gateways support downlink mini-OLT management with end-to-end `UNI 56 (0x0702)` 0-CPU offload (`SDT 13`) and automatically hide internal conduit netdevs (`eth0`, `mini-olt`) in LuCI.
- **100% Open-Source Wi-Fi 6 & Wi-Fi 7 (0-CPU WED)**: Replaces legacy closed-source `mtwifi` drivers with upstream open-source `mt76` (MT7916 / MT7993) and `ath12k` (QCN6224 / QCN9224), paired with `kmod-zte-nnp-wed` bidirectional 0-CPU WOE hardware offload (`SDT 17/18` + `SPA_PROG`, enabled across 20 `mt76` boards), strict EQ2/EQ3 buffer conservation, automatic factory EEPROM extraction, and standard LuCI wireless management (802.11k/v/r and Wi-Fi 7 MLO).
- **Faster Proxies, VPNs & Hardware Crypto**: Includes `kmod-npu-tun` (batched XDP TUN path paired with NNP `SDT 15/16` Fake-IP/TUN hardware steering) for Mihomo, Sing-box, Tailscale, and WireGuard, plus the on-SoC BTTL SEC crypto engine for AES-GCM, SM4, SHA, IPsec, and TLS.
- **Hardware SQM & Dynamic External Instruction Slots**: Ships with flat wire-speed forwarding by default and optional NPU hardware SQM (`SDT 26` 4,096 `SE_PLCR` policers + DSCP classification/mapping + `SE_STAT 0x1d` real-time per-flow stats). External kernel modules can dynamically allocate PPU microcode slots inside `PC [4096..8176)` via `<zte/nnp_ext_api.h>` with static validation and 100% `IDLE` unload scrubbing.
- **Standard ImmortalWrt Build System**: No custom build wrapper scripts. Select your device in `make menuconfig` and build. Adding a new community board typically requires only two standalone files (`.dts` + `.mk`).

> Architecture references: [`docs/architecture/nnp-architecture-and-ext-hooks.en.md`](docs/architecture/nnp-architecture-and-ext-hooks.en.md) (NNP vs. OEM, SDT tables & ext-hook guide) · [`docs/architecture/nnp-ext-hooks-slot-ledger.en.md`](docs/architecture/nnp-ext-hooks-slot-ledger.en.md) (external instruction slot ledger & PR application form) · [`docs/build-and-packages/packages-matrix.en.md`](docs/build-and-packages/packages-matrix.en.md) (packages matrix).

---

## Current Hardware Test Progress (Testing)

> This branch **remains in testing status**. The summary below reflects real-hardware lab validation on our primary **`ZX279133` (`ZTE ZXHN G7615AV5`, 512 MiB DDR)** test bench across wired Ethernet (`lan1` WAN), dual-ONU GPON LOID + PPPoE, Wi-Fi 6 WED, and FTTR slave (`G1612-C`) topologies:

| Test Suite | Status | Measured Bench Results (`G7615AV5` · `ZX279133` · 512 MiB) |
| :--- | :--- | :--- |
| **T0 Boot & Selftest Gates** | <kbd>🟢 Pass</kbd> | `nnp_direct_ft_selftest.sh` **PASS=6 / FAIL=0**; `zwrt-ppu-selftest --all --json` 10 domains **fail=0** (including `5.v2-pon-omci-serdes` PASS in live GPON `O5`, idle `10.flowtable-hw-share` auto-SKIP); LuCI hides `eth0`/`mini-olt` and reports accurate `hw/sw` offload counts |
| **T1 IPv4/IPv6 & Shared DDR Scaling** | <kbd>🟢 Pass</kbd> | IPv4 UL/DL **941.3 / 941.0 Mbps** (`sirq 0.2%/0.3%`), IPv6 UL/DL **928.0 / 927.7 Mbps** (`sirq 0.0%/0.1%`), 0-pkt admission with zero loss; 10,400 single-stack / 12,800 dual-stack concurrent flows scale on demand to `4/56 chunks`, 1:1 `HW_AGE` drains cleanly to 0 with zero leaks |
| **T2 NAPT66 / 4in6 / GPON+PPPoE** | <kbd>🟡 Core Pass</kbd> | **NAPT66 (`SDT 9`)** TCP/UDP 0 loss & clean teardown; **GPON `O5` + LOID + PPPoE (`SDT 5`)** UL **709** / DL **723 Mbps** (peer software `pppoe-server` bound), DUT `sirq 0.2%–0.9%`, same-mode `zte-pond` hot-restart stays online without deadlock; **4in6 (`SDT 10`)** `encap` hardware offloaded with 0 loss, `decap` via companion port falls back to L2 SW (`rej=1`, 0 loss; standalone NAT64 pending) |
| **T3 L2 Bridging & FTTR (`UNI 56`)** | <kbd>🟢 Pass</kbd> | `SDT 1` L2 FDB `cap=1024` stable with 0 LRU evictions; FTTR slave `UNI 56 (0x0702)` end-to-end 0-CPU offload verified (`eth0 RX=0`, 80/80 1B–1452B frames, 0 loss) |
| **T4 Wi-Fi WED / HW SQM / Burst Flush** | <kbd>🟢 Pass</kbd> | MT7916 WED bidirectional **~883.8 Mbps** (`sirq 2.98%`, UL ~97.8% / DL 99.96% 0-CPU, `EQ2=4096/4096` & `EQ3=4032/4032` conserved); `zte-client-limits` 200M hardware shaping UL 182.3 / DL 181.3 Mbps, unshaped 941.2 Mbps; `~23.8k flows/s` burst reaches 50,002 HW flows and `ifdown/ifup wan` flushes cleanly to 0 in <2s (`bmu_free` conserved) |

**Pending Validation & Known Testing-Stage Items**:
- **`ZX279132` full regression**: Architecture and capacity limits (2:1 `HW_AGE`, 512M/1G shared SE-DDR, 1,408 ZCAM victim) are in place, while full hardware stress regression on `direct-FT v5` is still pending.
- **Edge-case paths**: `4in6 decap` over companion ports currently falls back cleanly to L2 SW; standalone NAT64, OAF + proxy high-concurrency stress, and stale `SDT 5` PPPoE session pruning across redials are still under iteration. OF `mediatek,eeprom-file` nodes for 3 `MT7916` boards are merged and `dtc`-verified, awaiting next image rebuild to confirm clean `dmesg` without `eeprom load fail`.
- **Broader board matrix**: Community boards beyond the primary bench hardware are still being verified progressively.

---

## Supported Devices

The table below inherits **35 physical board entries** from `next` (`target/linux/zte/` contains 57 `.mk` profiles across 33 `ZX279133`/`ZX279132` boards including `-nowifi` variants, plus separate `ZX279131`/`ZX279128` targets). On the **`nnp` testing branch**, primary bench validation currently covers `ZX279133` (`G7615AV5`), with `ZX279132` and remaining boards undergoing ongoing NNP verification. Check the **Status** and **Flashing Method** columns before building or flashing:

- <kbd>🟢 Verified</kbd> **(15 boards)**: Ready for daily persistent flash use. Configuration survives power cycles, and core Ethernet, PON (or DSA switch), and Wi-Fi paths are tested on real hardware.
- <kbd>🟡 Partial</kbd> **(6 boards)**: Persistent boot or primary functions work on hardware, with specific peripherals still under repair or extra build requirements noted inline.
- <kbd>🔵 Testing</kbd> **(9 boards)**: Builds a flashable `sysupgrade.bin` based on verified OEM partition layouts and hardware dumps; community test reports are welcome.
- <kbd>🧪 RAM-only</kbd> **(5 boards)**: Persistent flashing is intentionally disabled (`IMAGES :=`) for safety. Only `initramfs.itb` is built for temporary UART + TFTP boot in RAM; power-cycling returns cleanly to stock firmware.

> **Important Notes**:
> 1. Analog **telephone ports (POTS / VoIP) are not supported** on any model.
> 2. Most PON ONUs require opening the case and connecting a **3.3V UART-TTL adapter** (`TX`/`RX`/`GND` only — **never connect `VCC`**, and never erase factory calibration partitions) for the initial install. Read **[`docs/flashing/README.en.md` (Flashing Safety Rules & Partition Schemes)](docs/flashing/README.en.md)** before flashing.

### 1. Ethernet & Wi-Fi 7 Routers (4 Boards, No Fiber PON Port)

| Model | Target Profile | SoC / RAM / Flash | Network & Wireless Hardware | Status & Notes | Artifacts & Flashing |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **ZTE ZXSLC SR1010** | `zte_zxslc-sr1010` | ZX279133 (2-core)<br>512M / 128M SPI-NAND | 5× 2.5G ports (`RTL8372N`) + USB | <kbd>🟢 Verified</kbd><br>Keeps stock dual-firmware slots; can switch back to stock firmware | `sysupgrade.bin` + `initramfs.itb`<br>[Dual-slot guide](docs/flashing/ttl-flash-sr1010.md) |
| **ZTE ZXSLC SR1010 Max** | `zte_zxslc-sr1010-max` | ZX279133 (2-core)<br>512M / 128M SPI-NAND | 5× 2.5G ports (`RTL8372N`) + USB | <kbd>🟢 Verified</kbd><br>Merged single-slot layout with 106M UBI storage (no stock fallback slot) | `sysupgrade.bin` + `initramfs.itb`<br>[Single-slot guide](docs/flashing/ttl-flash-sr1010.md) |
| **ZTE ZXSLC SR7420**<br>*(BE7200 MAX)* | `zte_zxslc-sr7420` | ZX279133 (2-core)<br>1G / 256M SPI-NAND | 1× 10G SFP+ + 4× 2.5G + USB 3.0 + **Wi-Fi 7** (`2× QCN6224` MLO) + RGB LEDs | <kbd>🟡 Partial</kbd><br>Dual-slot rollback, 10G SFP+, and Wi-Fi 7 AP/MLO verified; **requires external boot blobs when building**, 2.5G max throughput untested | `sysupgrade.bin` (with external blobs)<br>[CLI flash guide](docs/flashing/ttl-flash-sr7420.md) · [Notes](docs/flashing/sr7420.md) |
| **ZTE ZXHN Z500** (China Telecom)<br>*(theoretically supports Z503 China Mobile, Z507 China Unicom, Z506 retail)* | `zte_zxhn-z500` (`zx279128`) | ZX279128S (2-core A9)<br>128M / 128M SPI-NAND | 3× 1G ports (PPE) + MT7613BE / MT7603E | <kbd>🟡 Partial</kbd><br>Standalone `zx279128` target; wired NAT, PPE flow offload, single-file `sysupgrade.bin`, 2.4G/5G Wi-Fi (MT7603E + MT7613BE), and two consecutive warm reboots verified | `sysupgrade.bin` + `initramfs.uImage`<br>[TTL/TFTP flashing guide](docs/flashing/ttl-flash-zxhn-z500.md) |

### 2. Wired 10G PON ONUs (11 Boards, No Wi-Fi)

| Model | Target Profile | SoC / RAM / Flash | Optical, Ethernet & USB Hardware | Status & Notes | Artifacts & Flashing |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **STAR SG350H**<br>*(SG351 / SG350 v1.1)* | `star_sg350h` | ZX279133 (2-core)<br>512M / 256M NAND | 10G XG-PON/10G-EPON + 1× 2.5G (`GPY211C`) + 3× 1G + USB | <kbd>🟢 Verified</kbd><br>TTL flash without U-Boot env edits (`zxboot-ubi`, 211M UBI) | `sysupgrade.bin` + `initramfs.itb`<br>[TTL guide](docs/flashing/ttl-flash-sg350h.md) |
| **CMDC HX5-9saLite**<br>*(OEM F627 V6.0)* | `cmdc_hx5-9salite` | ZX279133 (2-core)<br>512M / 256M NAND | 10G XG-PON/10G-EPON + 1× 2.5G (`RTL8226/8221B`) + 3× 1G + Dual USB | <kbd>🟢 Verified</kbd><br>TTL flash without U-Boot env edits (multi-VID FIT) | `sysupgrade.bin` + `initramfs.itb`<br>[TTL guide](docs/flashing/ttl-flash-hx5-9salite.md) |
| **Skyworth SK-D840N**<br>*(CMCC `vid=5`)* | `skyworth_sk-d840n` | ZX279133 (2-core)<br>512M / 256M SPI-NAND | Adaptive 10G PON + 1× 2.5G (`RTL8226/8221B`) + 3× 1G + Dual USB | <kbd>🟢 Verified</kbd><br>TTL flash without U-Boot env edits (196M UBI) | `sysupgrade.bin` + `initramfs.itb`<br>[TTL guide](docs/flashing/ttl-flash-sk-d840n.md) |
| **Skyworth SK-D840L**<br>*(CT `vid=5 / TDY0A`)* | `skyworth_sk-d840l` | ZX279133 (2-core)<br>512M / 256M SPI-NAND | 10G XG-PON/10G-EPON + 1× 2.5G (`RTL8221B`) + 3× 1G + Dual USB (no Wi-Fi) | <kbd>🟢 Verified</kbd><br>TTL flash with U-Boot env write from stock telnet (`22M kernel + 224M UBI`; keeps `wlan` / `parameter tags` calibration) | `sysupgrade.bin` + `initramfs.itb`<br>[TTL / telnet guide](docs/flashing/ttl-flash-sk-d840l.md) |
| **ZTE ZXHN F7005MV3**<br>*(CMCC)* | `zte_f7005mv3` | ZX279133 (2-core)<br>512M / 256M SPI-NAND | 10G XG-PON/10G-EPON + 1× 2.5G (`RTL8221B`) + 3× 1G | <kbd>🟢 Verified</kbd><br>TTL flash with U-Boot env change (233M UBI) | `sysupgrade.bin` + `initramfs.itb`<br>[TTL guide](docs/flashing/ttl-flash-f7005mv3.md) |
| **ZTE ZXHN F7005TV3**<br>*(CT `vid=4`)* | `zte_f7005tv3` | ZX279133 (2-core)<br>512M / 256M SPI-NAND | 10G-EPON/XG-PON + 1× 2.5G (`RTL8221B`) + 3× 1G | <kbd>🟢 Verified</kbd><br>TTL flash with U-Boot env change (preserves 4M calibration, 216M UBI) | `sysupgrade.bin` + `initramfs.itb`<br>[TTL guide](docs/flashing/ttl-flash-f7005tv3.md) |
| **ZTE ZXHN F7015TV3**<br>*(CT `vid=1`)* | `zte_f7015tv3` | ZX279133 (2-core)<br>512M / 256M SPI-NAND | 10G XG-PON + 1× 2.5G (`RTL8221B`) + 3× 1G (no USB) | <kbd>🟡 Partial</kbd><br>Ports, PON, and LAN/PON LEDs verified; remaining status LEDs unmapped. Kernel starts at `0x900000` (back up stock flash first) | `sysupgrade.bin` + `initramfs.itb`<br>[Flashing overview](docs/flashing/README.en.md) |
| **Skyworth SK-D841N**<br>*(CMCC w/ POTS)* | `skyworth_sk-d841n` | ZX279133 (2-core)<br>512M / 256M SPI-NAND | Adaptive 10G PON + 1× 2.5G (`RTL8226/8221B`) + 3× 1G + Dual USB | <kbd>🔵 Testing</kbd><br>Sister hardware to SK-D840N; zero U-Boot env edits (active slot `@0x200000`) | `sysupgrade.bin` + `initramfs.itb`<br>[Flashing overview](docs/flashing/README.en.md) |
| **ZTE ZXHN F7015MV3**<br>*(CMCC `vid=2`)* | `zte_f7015mv3` | ZX279133 (2-core)<br>512M / 256M SPI-NAND | Adaptive 10G PON + 1× 2.5G (`RTL8226B`) + 3× 1G + USB 3.0/2.0 | <kbd>🔵 Testing</kbd><br>TTL flash with U-Boot env change (`16M @0x1700000 + 216M UBI`) | `sysupgrade.bin` + `initramfs.itb`<br>[Flashing overview](docs/flashing/README.en.md) |
| **ZTE ZXHN F7015UV3b**<br>*(CU `vid=80`)* | `zte_f7015uv3b` | ZX279133 (2-core)<br>512M / 256M SPI-NAND | Adaptive 10G PON + 1× 2.5G (`RTL8221B/8226B/ZX279051`) + 3× 1G + Dual USB | <kbd>🔵 Testing</kbd><br>TTL flash with U-Boot env change (`16M @0x1700000 + 216M UBI`) | `sysupgrade.bin` + `initramfs.itb`<br>[TTL guide](docs/flashing/ttl-flash-f7015uv3b.md) |
| **STAR SG651H** | `star_sg651h` | ZX279133 (2-core)<br>512M / 256M SPI-NAND | 10G XG-PON (`UX3361`) + 1× 2.5G (`YT8821`) + 3× 1G | <kbd>🟢 Verified</kbd><br>Hardware-verified (`12M @0x200000 + 224M UBI`; keeps OEM `usercfg`/`parameter tags` RO) | `sysupgrade.bin` + `initramfs.itb`<br>[Flashing overview](docs/flashing/README.en.md) |

### 3. Wi-Fi 6 / Wi-Fi 7 PON & FTTR Gateways (19 Boards, `ZX279133` 2-Core & `ZX279132` 4-Core)

| Model | Target Profile | SoC / RAM / Flash | Optical, Ethernet, Wi-Fi & FTTR Hardware | Status & Notes | Artifacts & Flashing |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **ZTE ZXHN G7615AV5**<br>*(FTTR Master `vid=104`)* | `zte_g7615av5` | ZX279133 (2-core)<br>512M / 256M SPI-NAND | Combo PON + 1× 2.5G (`ZX279201A`+`RTL8226B`) + 3× 1G + Dual USB + **Wi-Fi 6** (`MT7916`) + `zte-fttrd` | <kbd>🟢 Verified</kbd><br>XG-PON / GPON / 10G-EPON, 2.5G port, and 5 GHz 160 MHz sustained load verified | `sysupgrade.bin` + `initramfs.itb`<br>[TTL guide](docs/flashing/ttl-flash-g7615av5.md) |
| **ZTE ZXHN F7615MV3**<br>*(CMCC `vid=29`)* | `zte_f7615mv3` | ZX279133 (2-core)<br>512M / 256M SPI-NAND | Adaptive 10G PON + 1× 2.5G (`RTL8221B/8226B`) + 3× 1G + Dual USB + **Wi-Fi 6** (`MT7916`) | <kbd>🟢 Verified</kbd><br>Tested across both 128B & 256B OOB SPI-NAND batches; PON O5, 2.5G, Wi-Fi, and USB verified | `sysupgrade.bin` + `initramfs.itb`<br>[TTL guide](docs/flashing/ttl-flash-f7615mv3.md) |
| **ZTE ZXHN F7615TV3**<br>*(CT `vid=142`)* | `zte_f7615tv3` | ZX279133 (2-core)<br>512M / 256M SPI-NAND | Adaptive 10G PON + 1× 2.5G (`ZX279051`/`RTL8221B`) + 3× 1G + USB + **Wi-Fi 6** (`MT7916`) | <kbd>🔵 Testing</kbd><br>Board DTS verified on live hardware for 5 front-panel LEDs & RESET key; donor `wlan` calibration dump needed to bring up Wi-Fi on the tested unit | `sysupgrade.bin` + `initramfs.itb`<br>[Flashing overview](docs/flashing/README.en.md) |
| **Skyworth SK-D847N**<br>*(CMCC `vid=2`)* | `skyworth_sk-d847n` | ZX279133 (2-core)<br>512M / 256M SPI-NAND | Adaptive 10G PON + 1× 2.5G (`RTL8221B`) + 3× 1G + Dual USB + **Wi-Fi 6** (`MT7916`) | <kbd>🟢 Verified</kbd><br>TTL flash without U-Boot env edits (`zxboot-ubi`, 196M UBI) | `sysupgrade.bin` + `initramfs.itb`<br>[TTL guide](docs/flashing/ttl-flash-sk-d847n.md) |
| **Skyworth SK-D849L**<br>*(CMCC `vid=0 / TDY09`)* | `skyworth_sk-d849l` | ZX279133 (2-core)<br>512M / 256M SPI-NAND | Adaptive 10G PON + 4× 1G (internal GE PHYs, no 2.5G) + 1× USB 3.0 + 1× USB 2.0 + **Wi-Fi 6** (`MT7916`) | <kbd>🔵 Testing</kbd><br>TTL flash without U-Boot env edits (`zxboot-ubi`, 196M UBI); verified on hardware 2026-12-26: 4x 1G, dual-band MT7916, dual USB, 196M UBI OK; live fiber PON registration/dial-up pending | `sysupgrade.bin` + `initramfs.itb`<br>[TTL guide](docs/flashing/ttl-flash-sk-d849l.md) |
| **ZTE ZXHN G7615A**<br>*(CMCC/CU `vid=139`)* | `zte_g7615a` | **ZX279132 (4-core)**<br>512M / 256M SPI-NAND | Dual-BoB PON (`GN28L95+GN25L95`) + 1× 2.5G + 3× 1G + Dual USB + **Wi-Fi 6** (`MT7916`) | <kbd>🟢 Verified</kbd><br>Persistent flash via Syzygy dual-UBI, Wi-Fi, and USB verified (external FPGA FTTR port unsupported) | `sysupgrade.bin` + `initramfs.itb`<br>[Syzygy guide](docs/flashing/ttl-flash-g7615.md) |
| **ZTE ZXHN F7615MV30**<br>*(CMCC `vid=83`)* | `zte_f7615mv30` | ZX279133 (2-core)<br>512M / 256M SPI-NAND | 10G XG-PON + 1× 2.5G (`RTL8221B`) + 3× 1G + Dual USB + **Wi-Fi 6** (`MT7916`) | <kbd>🟢 Verified</kbd><br>Persistent cold boot, live fiber XG-PON O5 registration, 2.5G/1G ports, Wi-Fi 6, and Dual USB all verified | `sysupgrade.bin` + `initramfs.itb`<br>[Flashing overview](docs/flashing/README.en.md) |
| **ZTE ZXHN G7715V5**<br>*(CMCC Wi-Fi 7 FTTR)* | `zte_g7715v5` | ZX279133 (2-core)<br>512M / 256M SPI-NAND | 10G PON + 1× 2.5G (`ZX279201`+`RTL8221B`) + 3× 1G + Dual USB + **Wi-Fi 7** (`QCN9224`) | <kbd>🟡 Partial</kbd><br>Persistent flash, XG-PON PPPoE, and Dual USB work; **`QCN9224` Wi-Fi 7 AP and downlink FTTR are currently broken / WIP** | `sysupgrade.bin` + `initramfs.itb`<br>[TTL guide](docs/flashing/ttl-flash-g7715v5.md) |
| **ZTE ZXHN HX5-FM1Pro**<br>*(CMCC FTTR `vid=155`)* | `zte_hx5_fm1pro` | **ZX279132 (4-core)**<br>512M / 256M SPI-NAND | Adaptive 10G PON + 1× 2.5G (`RTL8221B`) + 3× 1G + Dual USB + **Wi-Fi 6** (`MT7916`) | <kbd>🟡 Partial</kbd><br>10G-EPON cold boot, Wi-Fi power rails, and `40M+192M` layout verified; stock signed bootloader requires BootWeb or an unsigned-FIT loader | `sysupgrade.bin` + `initramfs.itb`<br>[Flashing overview](docs/flashing/README.en.md) |
| **CMDC HX5-FM1Pro**<br>*(CMCC FTTR `vid=155` · Syzygy)* | `cmdc_hx5-fm1pro` | **ZX279132 (4-core)**<br>512M / 256M SPI-NAND | Adaptive 10G PON + 1× 2.5G (`RTL8221B`) + 3× 1G + Dual USB + **Wi-Fi 6** (`MT7916`) | <kbd>🟢 Verified</kbd><br>Syzygy M6.17-OPEN (`prod-single-104`) cold boot, warm reboot, Wi-Fi 6, Dual USB, and LAN LEDs verified | `sysupgrade.bin` + `initramfs.itb`<br>[Syzygy guide](docs/flashing/ttl-flash-g7615.md) |
| **ZTE ZXHN G7615**<br>*(CU `vid=57` / CT `vid=141`)* | `zte_g7615` | **ZX279132 (4-core)**<br>512M / 256M SPI-NAND | Adaptive 10G PON + 1× 2.5G (`RTL8221B`) + 3× 1G + Dual USB + **Wi-Fi 6** (`MT7916`) | <kbd>🔵 Testing</kbd><br>Uses Syzygy dual-UBI layout (TFTP RAM-boots on stock U-Boot; persistent flash requires installing Syzygy U-Boot first) | `sysupgrade.bin` + `initramfs.itb`<br>[TTL & boot guide](docs/flashing/ttl-flash-g7615.md) |
| **ZTE ZXHN G7615V2**<br>*(CU FTTR `vid=77`)* | `zte_g7615v2` | ZX279133 (2-core)<br>512M / 256M SPI-NAND | Adaptive 10G PON + 1× 2.5G (`ZX279201`+`RTL8226B`) + 3× 1G + Dual USB + **Wi-Fi 6** + `zte-fttrd` | <kbd>🔵 Testing</kbd><br>TTL flash with U-Boot env change (`16M @0x1700000 + 216M UBI`) | `sysupgrade.bin` + `initramfs.itb`<br>[TTL guide](docs/flashing/ttl-flash-g7615v2.md) |
| **ZTE ZXHN F7615UV3b**<br>*(CU FTTR `vid=63`)* | `zte_f7615uv3b` | ZX279133 (2-core)<br>512M / 256M SPI-NAND | Adaptive 10G PON + 1× 2.5G (`RTL8221B/8226B`) + 3× 1G + Dual USB + **Wi-Fi 6** (`MT7916`) | <kbd>🔵 Testing</kbd><br>TTL flash with U-Boot env change (downlink FTTR port unadapted) | `sysupgrade.bin` + `initramfs.itb`<br>[TTL guide](docs/flashing/ttl-flash-f7615uv3b.md) |
| **Skyworth SK-D849N CU**<br>*(CU `vid=2`)* | `skyworth_sk-d849n-cu` | ZX279133 (2-core)<br>512M / 256M SPI-NAND | 10G PON + 1× 2.5G (`RTL8221B`) + 3× 1G + Dual USB + Optional **Wi-Fi 6** (`MT7916`) | <kbd>🔵 Testing</kbd><br>TTL flash with U-Boot env change (enable `mt76` in `menuconfig` if Wi-Fi module is installed) | `sysupgrade.bin` + `initramfs.itb`<br>[TTL guide](docs/flashing/ttl-flash-sk-d849n-cu.md) |
| **CMDC DCMG150**<br>*(Combo PON + FTTR)* | `cmdc_dcmg150` | ZX279133 (2-core)<br>512M / 256M Parallel NAND | Combo PON + 1× 2.5G (`ZX279201A`+`YT8821`) + 3× 1G + `UX3326C` FTTR + **Wi-Fi 6** | <kbd>🟡 Partial</kbd><br>Persistent install and cold boot verified (185 MiB UBI). [Known issues](docs/flashing/ttl-flash-dcmg150.md#九已知问题) | `sysupgrade.bin` + `initramfs.itb`<br>[Installation and recovery](docs/flashing/ttl-flash-dcmg150.md) |
| **CMCC FXM6000**<br>*(Fanxing FTTR)* | `cmcc_fxm6000` | ZX279133 (2-core)<br>512M / 256M Parallel NAND | XG-PON + 1× 2.5G (`ZX279201`+`YT8821C`) + 3× 1G + USB 3.0 + `UX3326` FTTR + **Wi-Fi 6** | <kbd>🟢 Verified</kbd><br>Hardware verified (parallel-NAND stock `zxboot-ubi`, 185 MiB UBI + `zwrt-ppu-selftest` pass) | `sysupgrade.bin` + `initramfs.itb`<br>[TTL Flashing Guide](docs/flashing/ttl-flash-fxm6000.md) |
| **ZTE ZXHN G7611V2**<br>*(`vid=81` 4×GE FTTR)* | `zte_g7611v2` | ZX279133 (2-core)<br>512M / 256M SPI-NAND | 10G PON + 4× 1G + Dual USB + `ZX279201` internal FTTR + **Wi-Fi 6** (`MT7916`) | <kbd>🧪 RAM-only</kbd><br>All factory partitions kept read-only for TFTP RAM-boot testing | **`initramfs.itb` only**<br>[TFTP RAM boot](docs/flashing/README.en.md) |
| **STAR SG659HZ**<br>*(CU Wi-Fi 6)* | `star_sg659hz` | ZX279133 (2-core)<br>512M / 256M SPI-NAND | XG-PON + 1× 2.5G (`YT8821`) + 3× 1G + Dual USB + **Wi-Fi 6** (`MT7916`) | <kbd>🧪 RAM-only</kbd><br>6M LZMA kernel slot layout prepared; persistent image withheld pending flash validation | **`initramfs.itb` only**<br>[TFTP RAM boot](docs/flashing/README.en.md) |
| **ZTE ZXEN G100S/G100P-17N3**<br>*(512M NAND Wi-Fi 7 FTTR)* | `zte_g100s-17n3` | ZX279133 (2-core)<br>512M / **512M SPI-NAND** | XG-PON + 1× 2.5G (`ZX279201`+`RTL8226B`) + 4× 1G + Dual USB + `UX3326S` FTTR + **Wi-Fi 7** (`MT7993`) | <kbd>🧪 RAM-only</kbd><br>For 512M NAND units only (incompatible with 256M G100P); persistent image withheld pending full self-test | **`initramfs.itb` only**<br>[TFTP RAM boot](docs/flashing/README.en.md) |

### 4. `ZX279131` PON ONUs (1 Board, Standalone `zx279131` Target)

| Model | Target Profile | SoC / RAM / Flash | Optical & Wired Hardware | Status & Notes | Artifacts & Flashing |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **Ruijie T60G** | `ruijie_t60g` | **ZX279131**<br>512M / 256M Parallel NAND | XG-PON (`GN28L95`) + 4× 1G (supports Ethernet TC flower hardware offload) | <kbd>🧪 RAM-only</kbd><br>Boots 64-bit FIT in RAM over UART + TFTP with Denali NAND mounted read-only | **`initramfs.itb` only**<br>[TFTP RAM boot](docs/flashing/README.en.md) |

---

## Quick Build

Install standard OpenWrt build dependencies on Debian / Ubuntu (full package list and board-specific options in [`docs/build-and-packages/build-guide.en.md`](docs/build-and-packages/build-guide.en.md)), then run:

```bash
# 1. Update and install feeds
./scripts/feeds update -a && ./scripts/feeds install -a

# 2. Select your board (use `make menuconfig`, or write a minimal 3-line .config)
cat > .config <<'EOF'
CONFIG_TARGET_zte=y
CONFIG_TARGET_zte_zx279133=y
CONFIG_TARGET_zte_zx279133_DEVICE_star_sg350h=y
EOF
# For ZX279131 boards, use CONFIG_TARGET_zx279131=y and CONFIG_TARGET_zx279131_generic_DEVICE_ruijie_t60g=y
make defconfig

# 3. Download sources and compile (images output under bin/targets/zte/zx279133/)
make download -j$(nproc)
make -j$(nproc)
```

> **Note for SR7420 (BE7200 MAX)**: `sr7420-uboot.bin` and `sr7420-header.bin` are not included in this repository. To generate `sysupgrade.bin`, prepare both files and verify their SHA256 hashes per [`docs/flashing/sr7420.md`](docs/flashing/sr7420.md), then run `SR7420_UBOOT_BIN=... SR7420_HEADER_BIN=... make -j$(nproc)`.

---

## Documentation

Detailed guides and technical references are organized by topic under [`docs/`](docs/README.en.md) in both Chinese and English:

| Directory | English Docs | 中文文档 | Contents |
| :--- | :--- | :--- | :--- |
| **`docs/flashing/`** | [Flashing Safety & Board Index](docs/flashing/README.en.md) | [刷机安全须知与机型刷机总表](docs/flashing/README.md) | 3.3V UART-TTL safety rules, comparison of the 5 partition schemes, and 22 per-board flashing guides |
| **`docs/build-and-packages/`** | [Build Guide](docs/build-and-packages/build-guide.en.md) · [Packages Matrix](docs/build-and-packages/packages-matrix.en.md) | [编译指南](docs/build-and-packages/build-guide.md) · [内置软件包与插件说明](docs/build-and-packages/packages-matrix.md) | Build dependencies, board-specific flags, default kernel/userspace drivers, and optional LuCI apps |
| **`docs/diagnostics/`** | [Self-Test & Troubleshooting](docs/diagnostics/selftest-and-troubleshooting.en.md) | [硬件自检、常见排障与提单指南](docs/diagnostics/selftest-and-troubleshooting.md) | `zwrt-ppu-selftest` 10-domain & `nnp_direct_ft_selftest.sh` guide, PON/Wi-Fi/SQM diagnostic CLI tools, and log redaction checklist |
| **`docs/architecture/`** | **[NNP Architecture & Ext-Hooks Guide](docs/architecture/nnp-architecture-and-ext-hooks.en.md)** · **[External Slot Ledger & Application Form](docs/architecture/nnp-ext-hooks-slot-ledger.en.md)** | **[NNP 架构对比、SDT 表清单与外挂指令槽开发](docs/architecture/nnp-architecture-and-ext-hooks.md)** · **[外挂指令槽使用总表与申请表](docs/architecture/nnp-ext-hooks-slot-ledger.md)** | NNP vs. OEM comparison, logical SDT/DDR tables, `nnp_ext_api.h` development, active slot ledger & PR template |
| **`docs/development/`** | [Board Porting & PR Standards](docs/development/new-device-and-pr-guide.en.md) | [新机型适配与 PR 提交规范](docs/development/new-device-and-pr-guide.md) | 10 OEM facts to collect before porting, `.dts + .mk` templates, patch hygiene, and microcode rules |

---

## Reporting Bugs & Contributing

### Opening an Issue

When reporting routing, PON registration, Wi-Fi, or stability issues, **log into the device over SSH and run the built-in hardware self-test first**, then paste the text output into your Issue (screenshots alone rarely show driver state; see [`docs/diagnostics/selftest-and-troubleshooting.en.md`](docs/diagnostics/selftest-and-troubleshooting.en.md) for details):

```bash
cat /etc/os-release && uname -a
zwrt-ppu-selftest --all
zwrt-ppu-selftest --all --json
/usr/sbin/nnp_direct_ft_selftest.sh 2>/dev/null
cat /sys/kernel/debug/nnp/status /sys/kernel/debug/nnp/tables /sys/kernel/debug/nnp/ft_stats /sys/kernel/debug/nnp/ext_hooks 2>/dev/null
dmesg | grep -Ei 'zx27913|nnp|npu|ppu|pon|woe|wed|warn|bug|oops|panic' | tail -n 80
```

> **Privacy Reminder**: Mask your **ONU serial number (SN), LOID / password, PPPoE credentials, public IP addresses, and the last 3 bytes of device MAC addresses** before posting publicly. Never upload unredacted `parameter tags` partitions or raw full-flash dumps to public Issues.

### Submitting a Pull Request

New board ports, driver fixes, and package improvements are welcome. Please read [`docs/development/new-device-and-pr-guide.en.md`](docs/development/new-device-and-pr-guide.en.md) before opening a PR:
- New community boards drop in via a standalone `.dts` and `image/boards/community/<vendor>_<model>.mk`. Keep all factory bootloader and optical/wireless calibration partitions `read-only;`, and set `IMAGES :=` (RAM-boot image only) until persistent flash writing and recovery are tested on hardware.
- Kernel patches must apply with `100% 0-offset` and fold fixes into their owning driver patch; any NPU microcode change must follow the `Register → Arm → Scrub` slot rules and pass `zwrt-ppu-selftest --all` (`FAIL=0`).

---

## Acknowledgements & License

ZWRT builds upon years of upstream open-source work and the hands-on efforts of community members who opened hardware enclosures, wired UART consoles, backed up calibration partitions, and tested builds across carrier variants. Sincere thanks to every project and individual involved:

### 1. Upstream Open-Source Foundations

- **[OpenWrt](https://openwrt.org/) & [ImmortalWrt](https://github.com/immortalwrt/immortalwrt)**: For the build system, `firewall4` (`nftables`), `ubus` / `rpcd` / `ucode` runtime infrastructure, and the modern LuCI web framework that make a standard open-source experience possible on ZTE hardware.
- **[coolsnowwolf (Lean)](https://github.com/coolsnowwolf)**: Sincere thanks to Lean for generous development guidance and technical insight throughout this project; his deep experience in the OpenWrt ecosystem and low-level board adaptation helped steer us past countless pitfalls.
- **Linux Kernel & Wireless Communities (`mac80211` / `mt76` / `ath12k`)**: To the kernel networking maintainers and the `mt76` and `ath12k` teams whose upstream drivers allow ZWRT to run a 100% open-source Wi-Fi 6 / Wi-Fi 7 stack (`MT7916`, `MT7993`, `QCN6224`, `QCN9224`) coordinated with NPU hardware offload.
- **Bundled Ecosystem Projects & Theme Authors**: To **[@0x5826](https://github.com/0x5826)** and **[`0x5826/openwrt-packages-extras`](https://github.com/0x5826/openwrt-packages-extras)** for the `fw4` transparent policy routing, DNS coordination, failover, and modern LuCI architecture behind [`luci-app-flowproxy`](package/fxfall/luci-app-flowproxy/README.md), together with **[Netfilter / nftables](https://netfilter.org/)**, `iproute2`, `iputils`, `cURL`, and the maintainers of public GeoIP / Chnroute / AdBlock rule lists; to the **prpl Foundation (`prplMesh`)** and Andrei Ovcharenko's stock OpenWrt packaging work for the EasyMesh foundation; **`msd_lite`** and **`rtp2httpd`** for pioneering multicast-to-HTTP unicast streaming and FCC fast channel change designs; **OpenAppFilter (OAF)** for inspiring application signature classification; and the authors and maintainers of **`luci-theme-design`**, **AeroWRT (`luci-theme-aerowrt`)**, and **`luci-theme-argon`**.

### 2. Bootloader & Hardware Pioneers

- **Syzygy U-Boot**: For bringing modern 64-bit FIT booting, dual-UBI partition layouts, and web recovery support to `ZX279132` quad-core ONUs (`G7615` / `G7615A`).
- All early hardware researchers who documented `ZX279133` / `ZX279132` / `ZX279131` pinouts, stock partition tables, and optical BOSA calibration behavior.

### 3. Community Code & Board Contributors

Special thanks to the community developers who contributed board ports, kernel driver fixes, PON calibration improvements, Wi-Fi/Mesh enhancements, LuCI refinements, and flashing guides to this repository:

`vhu231`, `39moe`, `1948067484`, `cc201008`, `Heroicus`, `zhoufla`, `epyc66`, `gcshr`, `nKsyn`, `Nattsu39`, `ASDguy9527`, `deepsleepv4`, `fan0312`, `oyy321`, `danbao`, `Kikoch`, `Opnwall`, `sanwupro`, `sy1989`, `xiaoxiaozhou-zcx`, `YangHaoNing-CN`, `Aabandon`, `Adams`, `aybru`, `ccqwertyui`, `cheneylaw`, `DickDock`, `DreamLighter`, `fang`, `Morrowind`, `MousenIvan`, `OCEagle`, `oneshu`, `sKyissKy`, `wyd19841002-create`, `xe5700`, `yousalovehanser`, `YuZu` (`柚子`), and `Zlion-Y`.

Thanks as well to every user who tested `initramfs` builds over TFTP, shared `zwrt-ppu-selftest` logs, verified LED/button GPIOs across hardware batches, and reported detailed Issues.

### 4. License

This repository is distributed under **[GPL-2.0-only](COPYING)**, while individual bundled packages, firmware blobs, and themes remain governed by their respective open-source licenses (GPL-2.0, Apache-2.0, BSD, MIT, AGPL-3.0, etc.).
