# ZWRT Kernel Modules, 7-Package Core Suite & Built-in Plugins Matrix

[简体中文](packages-matrix.md) | **English** · [Back to Project Root](../../README.en.md) · [Documentation](../README.en.md)

ZWRT enforces a **decoupled 7-package standalone native ELF userspace architecture** paired with standard `target.mk` / `DEVICE_PACKAGES` role-based selection — zero monolithic bloat and zero closed-source `.ko` binaries.

---

## 1. Automatically Selected Hardware & Core Packages

Packages below are selected automatically according to each board's hardware profile (DSA router / PON ONU / companion FTTR / Wi-Fi 6·7 / `ZX279131`):

| Category | Packages | Target Scope | Description |
| :--- | :--- | :--- | :--- |
| **NNP Core Stack** | `kmod-nnp`, `nnp-firmware`, `kmod-zte-nnp-wed`, `kmod-npu-tun` | All `zte/zx279133` & `zte/zx279132` boards | Unified bare-metal NNP driver (open-source `nnp.bin` / `nnp-eth.bin`, `direct-FT v5` 3-tier pipeline with shared `SDT 2/3/9/10` 4-way SE-DDR pool, 512 MiB floor, `SDT 1=1024`, `Soft-Park`, 12 feature gates & `ext_hooks` pool), Wi-Fi 6/7 WOE offload module (enabled on 20 `mt76` boards), and XDP direct-TUN driver |
| **DSA Switch Driver** | `kmod-zte-rtl8372n` | `SR1010` / `SR1010 Max` / `SR7420` | `RTL8372N` 2.5G DSA switch and 10GBASE-R conduit hardware bridge offload |
| **Direct GE & Native PON** | `kmod-nnp` (built-in Direct GE & PON SerDes HAL) | All `zte/zx279133` & `zte/zx279132` PON ONUs/gateways | Direct internal GE ports and 10G XG-PON / XGS-PON / GPON / 10G-EPON declarative SerDes HAL integrated into monolithic `nnp.ko` |
| **Companion & Panel LEDs** | `kmod-zte-zx279201`, `kmod-leds-zx279133-sr`, `kmod-leds-zx279133-ledboard` | Boards with `ZX279201` / 74HC595 / RGB MCU | `ZX279201` companion switch (`UNI57` 2.5G & `UNI56` FTTR management), 16-bit shift-register LEDs, and `SR7420` RGB LED board driver |
| **Core Control & Crypto** | `zte-core`, `zte-client-limits`, `zte-wan-ports`, `zx-sec-ctl`, `libopenssl-devcrypto`, `kmod-tls` | All `zte/zx279133` & `zte/zx279132` boards | `/dev/nnp` control SDK, **`zwrt-ppu-selftest` 10-domain self-test** & `nnp_direct_ft_selftest.sh` gate, per-client MAC hardware rate limiter, WAN/LAN role synchronizer, and BTTL SEC `Half-ZC` / kTLS offload |
| **LAN Loop Detection** | `zte-loopd` | All `zte/zx279133` boards (opt-in) | Optional standalone package (not in `DEFAULT_PACKAGES`; enabled once installed): one broadcast test frame per wired LAN port every 2 s; when a frame of this unit comes back, the port is off for 300 s and then tried again. Never touches Wi-Fi, FTTR and WAN ports or a bridge with STP. Switch `zte_loopd.global.enabled`, state in `/var/run/zte-loopd.state` |
| **NPU Smart SQM v5** | `npu-qos`, `sqm-npu-policy`, `luci-app-zte-sqm` | All `zte/zx279133` & `zte/zx279132` boards | NPU USCH/SSCH shaper, DSCP classification/mapping, `PLCR-4K` shared policers, `ZOAF v3` application policies, and C11 `sqm-npu-autorate` |
| **Native PON Suite** | `zte-pon-tools`, `luci-app-zte-pon` | All `zte/zx279133` & `zte/zx279132` PON ONUs/gateways | `zte-pond` (with same-mode hot-restart deadlock guard) / `zte-ponctl` / standalone `zte-pon-calibrate` (multi-BOSA & dual-BoB calibration), DDM optical telemetry, SN/LOID/MAC setup, and `zte-onu-diag` snapshot |
| **FTTR Downlink mini-OLT** | `zte-fttrd`, `luci-app-zte-fttr` (plus optional `zte-miniolt`) | `G7615AV5` / `G7615V2` / `G7715V5` / `DCMG150` / `FXM6000` / `G100S-17N3` / `G7611V2` | Native 64-bit `ZX279201 + UX3326/S/C` downlink GPON mini-OLT control daemon, slave ONU discovery, `UNI 56 (0x0702)` 0-CPU offload, and automatic hiding of internal conduit interfaces (`eth0`/`mini-olt`) in LuCI |
| **Open-Source Wi-Fi 6 / 7** | `kmod-mt7915e` + `kmod-mt7916-firmware` + `zte-wlan-caldata` (MT7916); `kmod-ath12k` + `ath12k-firmware-qcn9274` (QCN6224/9224); `kmod-mt7996e` + `kmod-mt7990-firmware` (MT7993); `wpad-openssl` | Respective Wi-Fi 6 / Wi-Fi 7 boards (opt-in on `SK-D849N CU`) | Upstream `mac80211/mt76` and `ath12k` stacks with 0-CPU WOE hardware offload and read-only factory `"wlan"`/`parameter tags` calibration extraction |
| **EasyMesh / ZMesh Agent** | `prplmesh` + `prplmesh-helper` (or `zmesh-agent`), `zmesh-backhaul` | Preinstalled on Wi-Fi ONU profiles | EasyMesh roaming coordination and zero-config controlled mesh agent; `zmesh-backhaul` is the optional 802.11s backhaul of `zmeshd` / `zmesh-agent` |
| **Dual-Slot Firmware** | `zte-fwslot`, `zte-sr1010-shared-overlay`, `luci-app-zte-fwslot` | `SR1010` / `SR7420` (`zte-fwslot` only on `SR1010 Max`) | Vendor A/B dual-slot verification/flashing/switching, `SR7420` T1 trial + `bootfail` rollback, and `Plugin/.owrt` shared overlay |
| **`ZX279131` PON Stack** | `kmod-zx279131-pon`, `zx279131-pon-tools`, `luci-app-zx279131-pon` | `zx279131/generic` (`Ruijie T60G`) | Standalone `ZX279131` XPON kernel driver, CLI tools, and LuCI optical status UI |
| **Base System & Themes** | `firewall4`, `luci-mod-admin-full`, `luci-theme-design`, `luci-theme-bootstrap`, `luci-app-cpufreq`, `autocore` | All profiles (no `cpufreq` on `ZX279131`) | Full OpenWrt 25.12 `nftables/fw4` stack with Design & Bootstrap LuCI themes |

---

## 2. Optional Built-in Feature Packages (`make menuconfig`)

| Package / LuCI App | Source Path | Highlights |
| :--- | :--- | :--- |
| **`zte-audit`** + **`luci-app-zte-audit`** | `package/zte/{zte-audit,luci-app-zte-audit}` | **NPU-Coordinated Zero-Polling L7 Behavior Audit**: `STATIC_KEY` guarantees zero instructions & zero dynamic RAM when off; inspects TLS SNI (including post-quantum fragmented ClientHello), HTTP Host, and QUIC v1/v2 Initial packets with `<= 96 KiB` streaming CRC32 UBIFS snapshots |
| **`zmesh`** + **`luci-app-zmesh`** | `package/fxfall/zmesh` | **Cross-Platform Mesh Controller**: Modular IR protocol translator (`zmeshd` + `libzmeshd_ir` + `zmesh-ctl`) unifying OpenWrt `ubus`, EasyMesh/prplMesh, and FTTR roaming |
| **`luci-app-zte-iptv`**<br>*(with `zte-iptv-omcproxy`, `zte-iptv-msd`)* | `package/zte/` | **Full-Mode ZTE IPTV Suite**: Dedicated IPTV persistent PPPoE dial-up (auto-derived unique MAC), NNP `SDT 1` hardware L2 bridging, A+B hybrid port bridge (A-plane untagged VLAN 1 + B-plane tagged VLAN passthrough + automatic Option 125 injection; see [Shanghai Telecom IPTV](../iptv-shanghai.en.md)), pure-`fw4` IGMPv2/v3 & MLDv2 multicast proxy, and Multicast/FCC/RTSP-to-HTTP unicast hub (MSD) |
| **`luci-app-prism`** | `package/fxfall/luci-app-prism` | **Smart Policy Routing & NPU Bridge (Prism)**: Orchestrates `kmod-npu-tun` XDP direct-TUN + NNP `SDT 15/16` FakeIP/TUN hardware steering, CN CIDR bypass preserving hardware flowtables, forward-chain QUIC UDP/443 rejection, and BTTL SEC telemetry |
| **`luci-app-flowproxy`** | `package/fxfall/luci-app-flowproxy` | **FlowProxy Policy & Telemetry UI**: Wait-free `FPSM v4` 4 KiB `/tmp/flowproxy/telemetry.shm` seqlock telemetry and adblock rule coordination |
| **`luci-app-lumen`** | `package/fxfall/luci-app-lumen` | **Lightweight Pure-C Edge Gateway (Lumen)**: Unified DDNS, automated ACME TLS certificates, reverse proxy, port forwarding, and edge system hardening |
| **`dae`** | `package/network/services/dae` | High-performance eBPF transparent proxy service (v2.1.1) |
| **`mcfast`** | `package/network/services/mcfast` | eBPF-powered fast multicast ingress forwarding daemon |
| **`fwupdate`** + **`luci-app-fwupdate`** | `package/utils/{fwupdate,luci-app-fwupdate}` | GitHub Releases firmware update checker and one-click online upgrader |
| **`luci-app-lxc`** | `package/utils/luci-app-lxc` | LuCI web management interface for LXC Linux containers |
| **`luci-theme-aerowrt`** | `package/utils/luci-theme-aerowrt` | AeroWRT modern LuCI theme |
