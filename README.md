<img src="https://avatars.githubusercontent.com/u/53193414?s=200&v=4" alt="ImmortalWrt logo" width="140" height="140" align="right">

# ZWRT (`next` 测试分支) — ImmortalWrt for ZTE ZX279133 / ZX279132

基于 [ImmortalWrt](https://github.com/immortalwrt/immortalwrt) `v25.12.1` 与 **Linux 7.3.8** 内核，面向中兴 **ZX279133 / ZX279132 (ARM64 Cortex-A53)** 路由与光猫家族的开源统一适配项目。

所有机型均遵循标准 ImmortalWrt 目录与构建规范，无需额外脚本或自定义 `defconfig`，直接通过 `make menuconfig` 选择机型即可编译产出可刷写固件。

> [!WARNING]
> **当前默认分支为 `next`（测试中，未来将取代 `master`）**
> - 本分支为 **ZWRT Next v3.0** 架构重构分支，将作为未来 ZWRT 的新一代底层基础。
> - **当前仅用于公开测试与实机验证**，在各机型充分测试稳定、确认无问题后，将正式取代原 `master` 分支；如需获取此前的稳定版源码，请切换至 `master` 分支（`git clone -b master https://github.com/fxfall/ZWRT.git`）。
> - **提交 Issue 必看**：请按本文下方 **[《测试接口、故障诊断与 Issue 提交规范》](#测试接口故障诊断与-issue-提交规范)** 先在实机运行 `zwrt-ppu-selftest --all` / `--json` 并附上对应模块调试输出。
> - **提交 PR 必看**：向本仓库提交任何新机型适配、驱动修复或插件 PR 前，**请务必先完整阅读 [`docs/new-device-and-pr-guide.md`](docs/new-device-and-pr-guide.md)**。

---

## `next` 分支核心改动（ZWRT Next v3.0）

相较于原 `master` 分支，`next` 分支完成了底层 NPU 微码、软件包架构与驱动抽象的全面重构：

1. **ZFP（ZWRT Fast-Path）微码架构重构与 4-Zone 槽位重规划**：将原有 `D-04..D-22` 编号全面统一为语义化 `zfp-*` / `ZFP_*` 加速器，按 **Zone G / Zone E1 / Zone E2 + 2,444 槽黄金预留区** 紧凑排布；按硬件能力按需加载，未启用功能与无对应外设的机型自动清零至 `IDLE`（零槽位占用）。
2. **`zte-core` 7 包域解耦与一站式自检**：将原单体 `zte-core` 拆分为 7 个独立原生 ELF/APK 软件包（`zte-core` 兼容垫片 + `zwrt-ppu-selftest`、`zte-client-limits`、`zte-wan-ports`、`npu-qos`、`sqm-npu-policy`、`zte-pon-tools` 含独立 `zte-pon-calibrate`、`zte-fwslot`），新增 `zwrt-ppu-selftest` 覆盖全部 ZFP 加速器与硬件通路健康验收。
3. **驱动去品牌化与 PHY / PON SerDes 抽象解耦**：共享直连光猫以太网驱动与设备树统一去品牌化为通用 `zx279133-ge`（保留 `STAR SG350H` 兼容）；解耦 `ZX279201` 中的 2.5G C45/C22 PHY（`RTL8221B` / `RTL8226` / `YT8821`）辅助逻辑，提炼 12 组声明式 PON SerDes HAL（`zx279133-pon-serdes.c`）。
4. **隧道与叠加链路硬件转发增强**：修复叠加 VLAN + PPPoE + 隧道内联封解包与预封装 GSO 分片，默认启用单通 4in6 / PPPoE+4in6 ZCAM 硬件封装（`zfp-tnl`）、隧道内层 IP 对称哈希 RSS（`zfp-tnl-rss`）与 IPv6 地址变更自动驱逐流表。
5. **FTTR / Mesh 预留与二层无线加固**：预留 FTTR `UNI56`（`zfp-mesh`）快转通路，隔离 802.11s `MESH_POINT` 与 WLTBL，豁免 4-addr WDS 回程客户端隔离，为 `zfp-l2b` 增加 STP `BR_STATE_FORWARDING` 防环守卫，并新增 `ZTE_NPU_CTL_IOC_MESH_ROAM`。
6. **发行版标识统一**：默认系统标识、主机名与无线 SSID 统一为 `ZWRT 25.12-SNAPSHOT` 与 `ZWRT-2G` / `ZWRT-5G`，并移除无效目标 `packages.adb` APK 源。

---

## ZFP（ZWRT Fast-Path）硬件加速器介绍

`next` 分支将 NPU PPU 微码划分为三大扩展区与 2,444 槽 `< 8192` 黄金预留区，所有加速模块统一以 `zfp-*` 命名，可在实机执行 `zwrt-ppu-selftest`（支持 `--toggle-test` 无损动态切换测试）核验加载状态：

- **Zone G（`PC 5272..8191`，2,920 槽）**：`< 8192` 条件分支黄金核心区（含 `PC 5748..8191` 共 2,444 槽连续预留）。
- **Zone E1（`PC 8192..10799`，2,608 槽）**：通用 `>= 8192` 扩展池（RSS、ONU/PPPoE、OMCI 及 `ZX279132` 专用入口）。
- **Zone E2（`PC 10800..12207`，1,408 槽）**：加速器 `>= 8192` 扩展池（SQM/ACL、互斥 WOE 覆盖区、L2B/USB/Mesh/隧道及 TUN/分片）。

| ZFP 模块 | 所在区域 / PC 范围 | 核心功能说明 | 加载与硬件门控策略 |
| :--- | :--- | :--- | :--- |
| **`zfp-rss`** | Zone E1 (`8192..8907`) | 硬件接收流哈希分发（RX RSS），多核负载均衡并协同 `zfp-tun` 分流队列 | 全机型默认启用 |
| **`zfp-esp`** | Zone G (`5272..5303`) | IPsec ESP 硬件接收分流与 GRO 卸载，联动 BTTL SEC 硬件加解密 | 全机型默认启用 |
| **`zfp-pppoe`** / **`zfp-onu`** | Zone G (`5304..5315`)<br>Zone E1 (`8908..8943`) | PPPoE 与直连 ONU 光口硬件封解包及快转分发入口 | 全机型 / 直连光猫按需启用 |
| **`zfp-omci`** | Zone E1 (`8944..8955`) | 原生光猫 OMCI 管理通道 IDM 硬件收发加速 | 仅 PON 机型启用；非 PON 机型 0 槽 IDLE |
| **`zfp-l2b`** / **`zfp-l2b-epon`** / **`zfp-l2b-wifi`** | Zone G (`5356..5639`)<br>Zone E2 (`11100..`) | 纯二层透明桥、LAN↔LAN、EPON 裸桥及有线↔无线二层单播硬件快转（替代原 `D-13 v2` / `D-21`），带 STP 转发态守卫 | 按桥接模式动态加载；纯 L3 模式下自动清零回 IDLE |
| **`zfp-tnl`** | Zone G (`5716..5723`)<br>Zone E2 (`11196..11199`) | 单通 / 双通 4in6、PPPoE+4in6 与 NAT66 的 ZCAM 硬件内联封装 | 全机型支持，默认启用 PPPoE+4in6 加速 |
| **`zfp-tnl-rss`** | Zone G (`5724..5747`)<br>Zone E2 (`11200..11315`) | 隧道封装流量（4in6 / 6in4 / GRE 等）按内层五元组对称哈希 RSS 分发 | 全机型默认启用 |
| **`zfp-sqm`** | Zone E2 (`10800..`) | NPU Smart SQM v5 硬件队列调度、2028 桶 PLCR 限速、DPI 与 USCH 遥测（原 `D-07`） | 支持无损动态开关（默认透传不降速） |
| **`zfp-acl`** | Zone E2 (`10808..`) | 本地转发 ACL 与客户端级硬件限速控制（原 `D-14 v2`） | 随 `zte-client-limits` / NPU 策略联动 |
| **`zfp-wifi`** / **`zfp-wmm`** | Zone E2 (`10824..10875`) | 无线硬件快转、Fake-IP 旁路、每 VAP 隔离/回环及 SQM→WMM DSCP 映射（原 `D-15` / `D-17`） | 通用无线快转常驻；WMM 仅带硬件 WOE 机型启用 |
| **`zfp-woe-mtk`** / **`zfp-woe-qca`** | Zone G (`5640..5715`)<br>Zone E2 (`10896..11099`) | 0-CPU WOE 无线硬件卸载互斥覆盖区：MT7916（`mt76`）与 QCN9224（`ath12k`）独立适配 | 按无线芯片互斥加载；无 Wi-Fi 机型 0 槽 IDLE |
| **`zfp-x2g5`** | Zone G (`5324..5355`)<br>Zone E2 (`11124..11179`) | `ZX279201` 伴随桥 10GBASE-R `UNI57` 2.5G 网口硬件卸载 | 仅配备 `ZX279201` 伴随桥机型启用 |
| **`zfp-mesh`** | Zone E2 (`11180..11195`) | FTTR `UNI56` 及 802.11s / 4-addr WDS Mesh 回程与漫游硬件快转预留 | 伴随桥 / FTTR & Mesh 场景按需启用 |
| **`zfp-usb`** | Zone E2 (`11136..11163`) | USB 网卡 / 外设 NPU 硬件回环快转（独立 vport 47 / SSCH Port 0） | 按设备树活跃 xHCI 节点动态门控加载 |
| **`zfp-tun`** | Zone E2 (`11800..11855`) | 多 TUN 零 `sk_buff` XDP 直通与双栈 Fake-IP Bit-Trie 硬件分流（原 `D-04`），适配 Mihomo / Sing-box / Prism 等 | `ZX279133` 随 `kmod-npu-tun` 启用（`ZX279132` 跳过） |
| **`zfp-frag`** | Zone E2 (`11856..11867`) | L3 MTU 检查与分片硬件协同处理（原 `D-12`） | 全机型默认启用 |

---

> [!IMPORTANT]
> **Wi-Fi 驱动架构与机型实测状态说明**
> - **ZTE ZXHN G7615AV5 已完成实机测试验收**：默认内置原生开源 `mac80211/mt76`（`kmod-mt7915e` + `kmod-mt7916-firmware` + `wpad-openssl` + 只读 `zte-wlan-caldata`）与 0-CPU WOE / `zfp-l2b-wifi` 二层硬件桥接卸载，实机 `LAN ↔ 5GHz HE160` 连续 `1000s` 压测不断流（平均 `913 Mbits/sec`）；`2.5G lan1`（`ZX279201A` `UNI57` + `RTL8226B`）与 Combo PON（XG-PON / GPON / 10G-EPON）均已实测通过（下行 FTTR mini-OLT 暂未适配，已屏蔽未支持端口）。
> - **其余带 Wi-Fi 硬件的 PON 机型仍处于【测试】阶段**（**ZTE ZXHN G7615**、**Skyworth SK-D849N CU**、**ZTE ZXHN F7615UV3b**、**ZTE ZXHN G7615V2**、**ZTE ZXHN G7715V5**），欢迎有真机的开发者提交 Issue 反馈（建议附 `zwrt-ppu-selftest --all`、`lspci`、`dmesg | grep -E 'pcie|woe|wifi|mt79|ath12k'`、`/sys/kernel/debug/zx279133-wifi/status` 与校准提取日志）。
> - **MT7916 Wi-Fi 6 架构统一为原生 `mac80211/mt76`**：仓库已全线退役树外闭源 `mtwifi`（`kmod-zte-mt7916-mtwifi`、`zte-mtwifi-support`、`luci-app-zte-mtwifi`），统一采用上游 `kmod-mt7915e` + 32 MiB `woe-ddr` 0-CPU WOE / `zfp-l2b-wifi` 硬件快转 + 只读 `zte-wlan-caldata`（`11-mt7916-caldata` 按需提取 `"wlan"` 分区校准）+ 标准 LuCI 无线管理（`09-zte-mt76-mac` 自动清理跨版本残留的旧 `mtwifi` 配置并派生出厂 BSSID）。
>   - **默认内置原生 `mt76`**：`G7615AV5`、`F7615UV3b`、`G7615V2`、`G7615` 机型配置已默认装配 `kmod-mt7915e` + `kmod-mt7916-firmware` + `wpad-openssl` + `zte-wlan-caldata`，无需额外勾选（注：`G7615` 因 `ZX279132` 冷启动避让暂在 DTS 禁用 PCIe/WOE）。
>   - **按需启用（`SK-D849N CU`）**：底层已预留 PCIe RC、32 MiB `woe-ddr` 与 `"wlan"` 分区，可在 `.config` 追加 `CONFIG_PACKAGE_kmod-mt7915e=y`、`CONFIG_PACKAGE_kmod-mt7916-firmware=y`、`CONFIG_PACKAGE_wpad-openssl=y`、`CONFIG_PACKAGE_zte-wlan-caldata=y`（或在 `make menuconfig` 勾选）后执行 `make defconfig && make -j$(nproc)`。
> - **ZTE ZXHN G7615** 与 **ZTE ZXHN G7715V5** 当前**暂仅产出 `initramfs.itb` 内存引导镜像**（`G7715V5` 默认内置高通 `QCN9224` Wi-Fi 7 `kmod-ath12k` + `zfp-woe-qca` 硬件加速与只读 `wlan` JFFS2 `caldata` 自动提取，全闪存分区只读保护）。

---

## 核心特性

- **统一硬件转发分层**：标准 `nf_flow_table` → `fnoffload.ko` → `npu.ko` 三层架构，支持 IPv4/IPv6、802.1Q VLAN、PPPoE、NAT44/NAT66 及 DS-Lite / 6in4 / 6rd / IPIP / GRE / VXLAN / WireGuard / IPsec 硬件加速。
- **NPU Smart SQM v5 与 L7 应用流控**：全机型启用 32 MiB `se-ddr`、1000 槽 PPU 纯 SRAM 硬件 DPI、2028 桶 PLCR-4K 硬件限速、内置 `ZOAF v2` 应用特征库、按应用/终端时长与流量配额管控及独立内存隔离守护 `sqm-npu-autorate`（默认 `experimental_sqm=0` 保持线速透传）。
- **TUN 零 `sk_buff` XDP 直通加速**：`kmod-npu-tun` 替代标准 `kmod-tun`，提供 64 帧批量 XDP 直灌与硬件 L4 校验和卸载，支持 Mihomo / Sing-box / Prism / Tailscale / EasyTier / ZeroTier / OpenVPN。
- **BTTL SEC / TRNG 硬件加解密**：支持 AES-GCM / CBC / CTR / CCM、SM4 / SM3、SHA1–512 等算法，配套 `/dev/crypto`、OpenSSL 硬件引擎、kTLS 与 IPsec ESP GRO 卸载。
- **原生光猫 PON 与纯二层透明桥加速**：支持 10G XG-PON / 10G-EPON（G7615AV5 确认支持 GPON），提供原生 PLOAM/OMCI（含华为 OLT 兼容、16 位 Hex SN、自定义 PON MAC）、独立 `zte-pon-calibrate` 多芯片 BOSA 光校准及 `zfp-l2b` / `zfp-l2b-epon` 纯二层光猫桥硬件加速。
- **原生 `mac80211/mt76` Wi-Fi 6 与 0-CPU WOE 硬件卸载**：全线切换至上游开源 `kmod-mt7915e` + `wpad-openssl` + 只读 `zte-wlan-caldata` + 原生 LuCI 无线管理，联动 32 MiB `woe-ddr`、`zfp-woe-mtk` 与 `zfp-l2b-wifi` 二层无线硬件快转；同时在 G7715V5 上实验性适配 `QCN9224` Wi-Fi 7（`kmod-ath12k` + `zfp-woe-qca`）。

---

## 支持机型

> 📘 **各机型 TTL 刷机教程、分区红线与新机型适配规范**：请参阅 [`docs/README.md`](docs/README.md)

在 `make menuconfig` 中依次选择：`Target System (ZTE SoCs)` → `Subtarget (ZX279133 based boards)` → `Target Profile`。

| 机型名称 | Target Profile | SoC / 内存 | 网口与光口硬件 | 闪存与分区方案 | 生成固件产物 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **ZTE ZXSLC SR1010** | `zte_zxslc-sr1010` | ZX279133 (双核 A53)<br>512 MiB | 1× 2.5G WAN + 4× 2.5G LAN (`RTL8372N` DSA 经 10GBase-R) + USB | 128 MiB SPI-NAND，保留原厂双槽 (`firmware-slot1/2` 各 41 MiB) + `Plugin/.owrt` 共享叠加层，可与原厂系统互切 | `squashfs-sysupgrade.bin`（原厂包格式）<br>`initramfs.itb` |
| **ZTE ZXSLC SR1010 Max** | `zte_zxslc-sr1010-max` | ZX279133 (双核 A53)<br>512 MiB | 同 SR1010 | 合并大空间单槽：`16 MiB` 纯 FIT `kernel` + `106 MiB` 共享动态 UBI（`ubi0:rootfs` + `ubi0:rootfs_data`） | `squashfs-sysupgrade.bin`<br>`initramfs.itb` |
| **STAR SG350H**<br>*(兼容 SG351 / SG350 v1.1)* | `star_sg350h` | ZX279133 (双核 A53)<br>512 MiB | 10G XG-PON/10G-EPON 光口（`UX3361`/`UX3360`/`GN28L95`/`GN28L97` + EEPROM 校准，10G-EPON 需匹配兼容波长/速率光头）+ 1× 2.5G (`GPY211C`) + 3× 1G + USB | 兼容并行 NAND 与 SPI-NAND；`32 MiB` `zxboot` `kernel1` 纯 FIT 槽 + `211 MiB` 共享动态 UBI | `squashfs-sysupgrade.bin`<br>`initramfs.itb` |
| **CMDC HX5-9saLite**<br>*(OEM F627 V6.0)* | `cmdc_hx5-9salite` | ZX279133 (双核 A53)<br>512 MiB | 10G XG-PON/10G-EPON 光口（`UX3361` 校准，10G-EPON 需匹配兼容波长/速率光头）+ 1× 2.5G (`RTL8226`/`RTL8221B` @ MDIO1 PHY5) + 3× 1G + 双 USB | 兼容并行 NAND 与 SPI-NAND（256 MiB）：`32 MiB` `zxboot` `kernel1` 纯 FIT 槽（按本机 SOFT VID 匹配 `conf@00180491` / `conf@00180191` 及回退节点）+ `211 MiB` 共享动态 UBI | `squashfs-sysupgrade.bin`<br>`initramfs.itb` |
| **ZTE ZXHN F7005MV3** | `zte_f7005mv3` | ZX279133 (双核 A53)<br>512 MiB | 10G XG-PON/10G-EPON 光口（`GN28L96`/`GN28L97` 校准）+ 1× 2.5G (`RTL8221B`) + 3× 1G | 256 MiB SPI-NAND：`16 MiB` `kernel` + `233 MiB` 共享动态 UBI | `squashfs-sysupgrade.bin`<br>`initramfs.itb` |
| **ZTE ZXHN F7005TV3**<br>*(中国电信无 Wi-Fi 光猫，vid=4)* | `zte_f7005tv3` | ZX279133 (双核 A53)<br>512 MiB | 10G-EPON/XG-PON 光口（`GN28L97` @ I2C1，自动读取 `bob_GN28L96_{epon,gpon}.bin` 校准）+ 1× 2.5G (`RTL8221B-VB-CG` @ MDIO0 PHY1) + 3× 1G | 256 MiB SPI-NAND：`16 MiB` `kernel`（`@ 0x1700000`）+ `216 MiB` 共享动态 UBI（前 23 MiB 原厂分区与尾部 1 MiB BBT 只读保留） | `squashfs-sysupgrade.bin`<br>`initramfs.itb` |
| **ZTE ZXHN G7615**<br>*([测试 / 未实机验证]，兼容 CU / CT)* | `zte_g7615` | ZX279132 (四核 A53)<br>512 MiB（含 32 MiB WOE 预留） | 10G XG-PON/10G-EPON 光口（自动读取 CU/CT `bob_GN28L95_{gpon,epon}.bin` 双制式校准）+ 1× 2.5G (`RTL8221B`) + 3× 1G + USB + MT7916 Wi-Fi 6（默认装配原生 `mt76`，DTS 因 `ZX279132` 冷启动避让暂禁 PCIe/WOE） | SPI-NAND：`8 MiB` `kernel` + 共享动态 UBI（64-bit FIT `conf@132SG`；分区待 webuboot 方案定型） | `initramfs.itb`（`sysupgrade.bin` 暂缓生成） |
| **ZTE ZXHN G7615AV5**<br>*(vid=104，FTTR 主网关，已实测)* | `zte_g7615av5` | ZX279133 (双核 A53)<br>512 MiB（含 32 MiB WOE 预留） | 上行 Combo PON 光口（`GN28L95` BOSA @ I2C0，默认 10G XG-PON，支持 GPON / 10G-EPON）+ `ZX279201A` 伴随桥 10GBASE-R `UNI57` 硬件卸载 1× 2.5G (`RTL8226B` @ MDIO0 PHY1) + 3× 1G + 双 USB + 16-bit 面板移位 LED + 默认内置原生 `MT7916` Wi-Fi 6（`mac80211/mt76` + `zfp-woe-mtk` / `zfp-l2b-wifi` + 只读 `zte-wlan-caldata` + 原生 LuCI 管理；下行 FTTR mini-OLT 暂未适配） | 256 MiB SPI-NAND：`16 MiB` `kernel`（`@ 0x1700000`）+ `217 MiB` 共享动态 UBI（前 23 MiB 原厂分区只读保留） | `squashfs-sysupgrade.bin`<br>`initramfs.itb` |
| **Skyworth SK-D849N CU**<br>*([测试 / 未实机验证]，中国联通 ONU，vid=2/TDY09)* | `skyworth_sk-d849n-cu` | ZX279133 (双核 A53)<br>512 MiB（含 32 MiB WOE 预留） | 10G XG-PON/10G-EPON 光口（`GN28L95`/`UX3361` BOSA，自动读取 `wlan` / `parameter tags` 校准）+ 1× 2.5G (`RTL8221B-VB-CG` @ MDIO1 PHY5) + 3× 1G + 双 USB + MT7916 Wi-Fi 6（可选原生 `mt76` + `zte-wlan-caldata`） | 256 MiB SPI-NAND，保留原厂分区序与偏移：`22 MiB` `kernel` + `224 MiB` 共享动态 UBI（`u-boot`/`parameter tags`/`others`/`wlan` 只读保留） | `squashfs-sysupgrade.bin`<br>`initramfs.itb` |
| **Skyworth SK-D840N**<br>*(中国移动无 Wi-Fi ONU，vid=5/TDY0A)* | `skyworth_sk-d840n` | ZX279133 (双核 A53)<br>512 MiB | 10G XG-PON/GPON/10G-EPON 自适应光口（`UX3361` 等多 BOSA 自适应，自动读取 `wlan` / `usercfg` / `parameter tags` 校准）+ 1× 2.5G (`RTL8226`/`RTL8221B` @ MDIO1 PHY5) + 3× 1G + 双 USB | 256 MiB SPI-NAND（`GD5F2GM7UExxG` / `Unim` / `Winbond` 等多批次）：`32 MiB` `zxboot` `kernel1` 纯 FIT 槽（`conf@133`）+ `196 MiB` 拼接共享动态 UBI（`boot`/`others`/`parameter tags`/`usercfg`/`middleware`/`wlan` 只读保留） | `squashfs-sysupgrade.bin`<br>`initramfs.itb` |
| **ZTE ZXHN F7615UV3b**<br>*([测试 / 实机验证中]，中国联通 FTTR 主网关，vid=63)* | `zte_f7615uv3b` | ZX279133 (双核 A53)<br>512 MiB（含 32 MiB WOE 预留） | 10G XG-PON/GPON/10G-EPON 自适应光口（`GN28L97` 等多 BOSA 自适应，I2C1 自动读取 `parameter tags` / `usercfg` 校准）+ 1× 2.5G (`RTL8221B`/`RTL8226B`/`ZX279051` @ MDIO0 PHY1 自动探测) + 3× 1G + 前面板 LAN1–4 LED + 双 USB + 默认内置原生 `MT7916` Wi-Fi 6（`mac80211/mt76` + `zfp-woe-mtk` + 只读 `zte-wlan-caldata`；下行 FTTR mini-OLT 暂未适配） | 256 MiB SPI-NAND：`16 MiB` `kernel`（`@ 0x1700000`）+ `216 MiB` 共享动态 UBI（前 23 MiB 原厂校准分区与尾部 1 MiB BBT 只读保留） | `squashfs-sysupgrade.bin`<br>`initramfs.itb` |
| **ZTE ZXHN G7615V2**<br>*([测试 / 未实机验证]，中国联通 FTTR 主网关，vid=77)* | `zte_g7615v2` | ZX279133 (双核 A53)<br>512 MiB（含 32 MiB WOE 预留） | 10G XG-PON/GPON/10G-EPON 自适应光口（`GN28L97` 等多 BOSA 自适应，I2C0 自动读取 `parameter tags` / `usercfg` 校准）+ 1× 2.5G (`RTL8226B`/`RTL8221B` @ MDIO0 PHY1) + 3× 1G + 双 USB + 默认内置原生 `MT7916` Wi-Fi 6（`mac80211/mt76` + `zfp-woe-mtk` + 只读 `zte-wlan-caldata`；下行 FTTR mini-OLT 暂未适配） | 256 MiB SPI-NAND：`16 MiB` `kernel`（`@ 0x1700000`）+ `216 MiB` 共享动态 UBI（前 23 MiB 原厂校准分区与尾部 1 MiB BBT 只读保留） | `squashfs-sysupgrade.bin`<br>`initramfs.itb` |
| **ZTE ZXHN F7015UV3b**<br>*([测试 / 未实机验证]，中国联通无 Wi-Fi 光猫，vid=80)* | `zte_f7015uv3b` | ZX279133 (双核 A53)<br>512 MiB | 10G XG-PON/GPON/10G-EPON 自适应光口（`GN28L97` 等多 BOSA 自适应，I2C1 自动读取 `parameter tags` / `usercfg` 校准）+ 1× 2.5G (`RTL8221B`/`RTL8226B` @ MDIO0 PHY1) + 3× 1G + 双 USB | 256 MiB SPI-NAND：`16 MiB` `kernel`（`@ 0x1700000`）+ `216 MiB` 共享动态 UBI（前 23 MiB 原厂校准分区与尾部 1 MiB BBT 只读保留） | `squashfs-sysupgrade.bin`<br>`initramfs.itb` |
| **ZTE ZXHN G7715V5**<br>*([测试 / 实机验证中]，中国移动 FTTR Wi-Fi 7 主网关)* | `zte_g7715v5` | ZX279133 (双核 A53)<br>512 MiB（含 96 MiB CMA + 32 MiB WOE 预留） | 10G XG-PON/GPON/10G-EPON 自适应光口（`GN28L97` BOSA @ I2C0）+ `ZX279201` 伴随桥（10GBASE-R 承载 1× 2.5G `RTL8221B` `lan1` 及可选 FTTR `mini-olt`）+ 3× 1G + `QCN9224` Wi-Fi 7（默认 `kmod-ath12k` + `zfp-woe-qca`） | 256 MiB SPI-NAND：首阶段全 11 个原厂分区只读保护（待实机核验 SecBoot 引导） | `initramfs.itb`（首阶段仅内存引导） |

---

## 插件与软件包支持情况

### 1. 默认随机型自动选装

通过标准 `target.mk`、`DEVICE_PACKAGES` 与 `target/linux/zte/image/Config.in` 自动按板型装配，无需手动维护包列表：

| 类别 | 软件包 / 插件 | 适用机型 | 说明 |
| :--- | :--- | :--- | :--- |
| **NPU 核心驱动** | `kmod-zte-npu`、`kmod-zte-fnoffload`、`kmod-npu-tun` | 全部机型 | NPU 硬件转发、flowtable 卸载与 XDP 加速 TUN 驱动（替代 `kmod-tun`） |
| **板级网络驱动** | `kmod-zte-rtl8372n` | SR1010 / SR1010 Max | RTL8372N DSA 交换机与 10G Conduit 驱动 |
| **板级光口驱动** | `kmod-zte-direct-ge`、`kmod-zte-npu-pon` | SG350H / HX5-9saLite / F7005MV3 / F7005TV3 / G7615 / G7615AV5 / SK-D849N CU / SK-D840N / F7615UV3b / G7615V2 / F7015UV3b / G7715V5 | 直连千兆口（`zx279133-ge.ko`）与原生 PON 光口驱动 |
| **核心控制与加密** | `zte-core`、`zte-client-limits`、`zte-wan-ports`、`zx-sec-ctl`、`libopenssl-devcrypto`、`kmod-tls` | 全部机型 | 解耦后的域独立控制工具（`/dev/zx279133-ctl` 二进制 `ioctl`）、`zwrt-ppu-selftest` ZFP 自检、BTTL SEC/kTLS 硬件加速 |
| **NPU SQM / DPI** | `npu-qos`、`sqm-npu-policy`、`luci-app-zte-sqm` | 全部机型 | NPU Smart SQM v5、ZOAF v2 应用识别/限速/配额、客户端行为统计与 `sqm-npu-autorate` |
| **原生 PON 管理** | `zte-pon-tools`、`luci-app-zte-pon` | SG350H / HX5-9saLite / F7005MV3 / F7005TV3 / G7615 / G7615AV5 / SK-D849N CU / SK-D840N / F7615UV3b / G7615V2 / F7015UV3b / G7715V5 | PON O1–O5 状态、光功率 DDM、独立 `zte-pon-calibrate` BOSA 校准、OMCI、SN/MAC 修改与脱敏诊断导出 |
| **原生 Wi-Fi 驱动** | `kmod-mt7915e`、`kmod-mt7916-firmware`、`wpad-openssl`、`zte-wlan-caldata`（MT7916）；`kmod-ath12k`、`ath12k-firmware-qcn9274`、`wpad-openssl`（QCN9224） | G7615AV5 / F7615UV3b / G7615V2 / G7615；G7715V5 | 上游开源 `mac80211/mt76`（`zfp-woe-mtk` + `zfp-l2b-wifi`）与 `ath12k` Wi-Fi 7 驱动、只读 `"wlan"` 校准提取及原生 LuCI 无线管理 |
| **双槽切换管理** | `zte-fwslot`、`zte-sr1010-shared-overlay`、`luci-app-zte-fwslot` | SR1010（双槽） | SR1010 原厂/ZWRT 双槽切换与 `Plugin/.owrt` 共享叠加层（`SR1010 Max` 仅保留 `zte-fwslot`） |
| **基础 LuCI 与系统** | `luci-base`、`luci-mod-admin-full`、`luci-app-firewall`、`luci-theme-design`、`luci-theme-bootstrap`、`luci-app-cpufreq`、`autocore`、`firewall4` | 全部机型 | 完整 LuCI Web 管理（默认 Design 主题与中文界面）、防火墙、CPU 调频与硬件流表状态 |

### 2. 仓库内置可选插件（`make menuconfig` 按需勾选）

| 插件 / 软件包 | 目录位置 | 功能说明 |
| :--- | :--- | :--- |
| **`luci-app-zte-iptv`**<br>*(含 `zte-iptv-omcproxy`、`zte-iptv-msd`)* | `package/zte/` | ZTE 专用 IPTV 管理：支持纯二层桥接（联动 `zfp-l2b` 硬件加速）、纯 `fw4` IGMPv2/v3 & MLDv2 组播代理、以及组播/FCC/RTSP 转 HTTP 单播（MSD Hub） |
| **`luci-app-prism`** | `package/fxfall/luci-app-prism` | 轻量级透明代理路由与 NPU TUN 直通控制器，支持大陆 CIDR 分流（保活硬件流表）、预留内存 Fake-IP 持久化及 NPU/SEC 状态监控 |
| **`luci-app-flowproxy`** | `package/fxfall/luci-app-flowproxy` | FlowProxy 流量分流管理界面 |
| **`dae`** | `package/network/services/dae` | eBPF 高性能透明代理服务（v2.1.1） |
| **`mcfast`** | `package/network/services/mcfast` | 基于 eBPF 的组播入口快速转发服务 |
| **`luci-app-fwupdate`** / `fwupdate` | `package/utils/` | GitHub Releases 固件版本检测与在线升级插件 |
| **`luci-app-lxc`** | `package/utils/luci-app-lxc` | LXC 容器 Web 管理界面 |
| **`luci-theme-aerowrt`** | `package/utils/luci-theme-aerowrt` | AeroWRT 主题 |

---

## 编译指南（标准 ImmortalWrt 流程）

### 1. 环境准备（Debian / Ubuntu Linux）

```bash
sudo apt update -y
sudo apt install -y ack antlr3 asciidoc autoconf automake autopoint binutils bison build-essential \
  bzip2 ccache clang cmake cpio curl device-tree-compiler ecj fastjar flex gawk gettext gcc-multilib \
  g++-multilib git gnutls-dev gperf haveged help2man intltool lib32gcc-s1 libc6-dev-i386 libelf-dev \
  libglib2.0-dev libgmp3-dev libltdl-dev libmpc-dev libmpfr-dev libncurses-dev libpython3-dev \
  libreadline-dev libssl-dev libtool libyaml-dev libz-dev lld llvm lrzsz mkisofs msmtp nano \
  ninja-build p7zip p7zip-full patch pkgconf python3 python3-pip python3-ply python3-docutils \
  python3-pyelftools qemu-utils re2c rsync scons squashfs-tools subversion swig texinfo uglifyjs \
  upx-ucl unzip vim wget xmlto xxd zlib1g-dev zstd
```

> ARM64 Linux 主机（如 Debian Trixie arm64）可省略 `gcc-multilib`、`g++-multilib`、`lib32gcc-s1`、`libc6-dev-i386`。

### 2. 拉取与安装 Feeds

```bash
./scripts/feeds update -a
./scripts/feeds install -a
```

### 3. 配置目标机型并编译

方式一：交互式 `menuconfig`（推荐）

```bash
make menuconfig
# Target System -> ZTE SoCs
# Subtarget     -> ZX279133 based boards
# Target Profile -> 选择 SR1010 / SR1010 Max / SG350H / HX5-9saLite / F7005MV3 / F7005TV3 / G7615 / G7615AV5 / SK-D849N CU / SK-D840N / F7615UV3b / G7615V2 / F7015UV3b / G7715V5
# （可选）Target Images -> ramdisk 以同时生成 initramfs.itb

make download -j$(nproc)
make -j$(nproc)
```

方式二：命令行快速生成单板 `.config`

```bash
cat > .config <<'EOF'
CONFIG_TARGET_zte=y
CONFIG_TARGET_zte_zx279133=y
CONFIG_TARGET_zte_zx279133_DEVICE_star_sg350h=y
EOF
# 可替换为: zte_zxslc-sr1010 | zte_zxslc-sr1010-max | star_sg350h | cmdc_hx5-9salite | zte_f7005mv3 | zte_f7005tv3 | zte_g7615 | zte_g7615av5 | skyworth_sk-d849n-cu | skyworth_sk-d840n | zte_f7615uv3b | zte_g7615v2 | zte_f7015uv3b | zte_g7715v5

make defconfig
make -j$(nproc)
```

编译完成后，固件镜像位于 `bin/targets/zte/zx279133/`。

---

## 测试接口、故障诊断与 Issue 提交规范

`next` 分支（v3.0）随固件内置了一整套一站式自检与分域原生测试工具，**提交任何 Issue 前请务必先在设备 SSH 终端运行下述测试接口并粘贴输出**（仅凭截图或“上不了网 / 跑不满速 / 掉线”一句话描述无法定位硬件加速层根因）。

### 1. 核心必跑一键自检接口：`zwrt-ppu-selftest`（`next` v3.0 新增）

所有固件默认在 `/usr/sbin/zwrt-ppu-selftest` 内置四分区 `ZFP` 全自动硬件自检命令，会自动识别当前设备画像（`ZX279133/ZX279132`、`DSA / 直连 ONU / ZX279201 伴随桥`、`0-WOE / mt76 / ath12k`、`PON`、`USB`、`BTTL SEC`）并逐域输出 `PASS / FAIL / SKIP` 矩阵：

```bash
# 默认全量自检（推荐提 Issue 时首先执行：覆盖全部 9 大加速域 + 网关流量探测 + zfp-sqm 无损热切换测试）
zwrt-ppu-selftest --all

# 导出单行结构化 JSON 汇总报告（提 Issue 必贴！与 --all 组合可拿到全量探测结果）
zwrt-ppu-selftest --all --json

# 其他可选参数：
zwrt-ppu-selftest --quick         # 纯只读毫秒级快速巡检（不发探测包、不触发动态热切换，适合业务高峰期采样）
zwrt-ppu-selftest --json          # 单独执行时等同 --quick（只读，不触发探测/热切换），仅改变输出格式
zwrt-ppu-selftest --live-traffic  # 单独执行 ZCAM 硬件流表命中与 BMU 缓冲池（bppe_cnt + bppi_cnt）零泄漏审计
zwrt-ppu-selftest --toggle-test   # 单独执行 NPU-SQM (zfp-sqm) 运行期动态挂载/卸载与无损恢复测试
```

`zwrt-ppu-selftest` 覆盖的 9 大测试域说明：
1. **`1.zfp-rss-esp-tnlrss`**：`npu.ko` 微码版本、Zone E1 `zfp-rss`、Zone G `zfp-esp`、隧道内层对称散列 `zfp-tnl-rss`、Zone E2 `zfp-frag`（`ZX279132` 额外校验 `PC 8972..9063` 冷启动 SPR 清零序言与 0 黄金槽占用）；
2. **`2.zfp-wifi-woe-overlay`**：`zx279133_wifi` 状态核验——`zfp-wifi`（D-15）无线快转槽位为全机型常驻；`0-WOE` 机型要求导出字段 `d16/d17/d21` 为 0 且 `woe_present=0`，`mt76` / `ath12k` 机型校验各自 WOE 覆盖区；
3. **`3.zfp-pppoe-tnl-acl`**：WAN 双栈 PPPoE/IPoE、`zfp-tnl` 单/双趟 `4in6` & `PPPoE+4in6`（`tun_4in6_pppoe`）及 `zfp-acl` 源 MAC 限速门控（读取 `zx279133-wanid` 记录并统计 `pppoe`/`4in6` 条数）；
4. **`4.fnoffload-ZCAM-BMU`**：`fnoffload.ko` ZCAM 硬件流表、IPv6 地址变更流表驱逐与 `zx279133-tm` BMU 页池（`bppe_cnt + bppi_cnt`，漂移 `<= 128`）零泄漏审计；
5. **`5.zfp-omci-PON-SerDes`**：PON SerDes 声明式 HAL、Zone E1 `PC 8944` `zfp-omci` IDM 队列零阻塞及光模块健康检查（读取 `zx279133_pon/status` 的 `mode/init_stage/onu_state/pll_locked/rx_los` 等）；
6. **`6.zfp-l2b-x2g5-mesh`**：去型号化 `zx279133-ge`、`zfp-l2b` / `zfp-l2b-epon` / `zfp-l2b-wifi` 二层桥接状态（读取 `zx279133-l2br` 的 `ppu_armed` 等）与 `ZX279201` `zfp-x2g5` / `zfp-mesh` 通路；
7. **`7.zfp-sqm-split-ELFs`**：`zfp-sqm`（`PC 10800`）无损热重载、USCH 硬件队列遥测与 `v3.0` 解耦套件核心 ELF（`sqm-npu-ctl`/`sqm-npu-autorate`/`npu-qos`/`zte-client-limits`/`zte-wan-ports`/`zte-core`）完整性核验；
8. **`8.zfp-tun-Prism`**：Zone E2 `PC 11800` `zfp-tun` 双栈 Fake-IP 位树钩子与 Prism / Mihomo / Sing-box XDP 直通协同状态；
9. **`9.zfp-usb-BTTL-SEC`**：DT `xHCI` 门控 `zfp-usb`（`PC 11136..11163`）与 `/dev/zx279133-sec`、`/proc/crypto` 硬件加解密引擎健康检查。

### 2. 分模块专项测试接口速查表（按故障类别选跑）

| 故障类别 | 专用 CLI 测试命令（v3.0 独立工具） | 内核 DebugFS / 状态节点 |
| :--- | :--- | :--- |
| **PON 光口注册 / O5 状态 / 光衰校准** | `zte-ponctl status`、`zte-ponctl status --json`<br>`zte-ponctl ddm`（光功率/温度/偏置电流）<br>`zte-ponctl datapath`、`zte-ponctl omci-dump`<br>`zte-pon-calibrate`（独立 BOSA 校准器）<br>**`zte-onu-diag snapshot`**（打印现场文本快照，公开前需自行脱敏） | `/sys/kernel/debug/zx279133_pon/status`、`/sys/kernel/debug/zx279133_pon/hw_regs`<br>`/tmp/run/zte-pon-calib.state` |
| **纯二层光猫桥 / IPTV 桥 / 2.5G 伴随口** | `zte-ponctl l2br --json`<br>`zte-onu-bridge-test`<br>`zte-miniolt-ctl`（`ZX279201` 伴随桥状态） | `/sys/kernel/debug/zx279133-l2br`（单文件，含 `ppu_armed` 等）<br>`/sys/bus/spi/drivers/zx279201/*` |
| **WAN/LAN 端口映射 / 硬件流表 / 4in6 隧道** | `/usr/libexec/zx279133-wan-ports` | `/sys/kernel/debug/zx279133-wanid`（单文件，每行一个 WANID）<br>`/sys/kernel/debug/zx279133-flows*`<br>`/sys/kernel/debug/zx279133-tm`（单文件，含 `bppe_cnt/bppi_cnt`）<br>`/sys/module/fnoffload/parameters/tun_4in6_pppoe`<br>`cat /proc/net/nf_flowtable_summary`、`cat /proc/net/nf_flowtable_clients` |
| **Wi-Fi 6 (`mt76`) / Wi-Fi 7 (`ath12k`) 硬件卸载** | `iw dev`、`lspci` | `/sys/kernel/debug/zx279133_wifi`（单文件，含 `d15/d16/d17/d21/woe_present`）<br>`/sys/kernel/debug/zx279133-woe`（MT7916 机型）<br>`/sys/kernel/debug/zx279133-qca-woe`（QCN9224 机型） |
| **NPU Smart SQM v5 / USCH 整形 / 单机限速** | `sqm-npu-ctl status`<br>`npu-qos status`<br>`zte-client-limits list` | `sqm-npu-ctl status` JSON（队列/计数器/`policy_gen`）；`zx279133-tm` 中的排队/BMU 计数 |
| **TUN 透明代理直通（Prism / Mihomo / Sing-box）** | `zwrt-ppu-selftest --quick`、`zx-sec-ctl` | `/sys/module/tun`（`kmod-npu-tun` 加载状态） |
| **USB WAN 硬件卸载 & BTTL SEC 硬件加密** | `zx-sec-ctl`（如已安装） | `/sys/kernel/debug/zx279133_usb`（USB 机型单文件）<br>`grep zx279133 /proc/crypto` |
| **SR1010 双分区槽位查询与切换** | `zte-fwslot status` | `/proc/mtd` |

### 3. 提交 Issue 必填信息与一键采集命令

提交 Issue 时请明确说明 **机型名称、固件版本、网络拓扑（如 XG-PON/10G-EPON 路由拨号或桥接、是否开启 SQM / Prism / Wi-Fi）与稳定复现步骤**，并在故障发生时复制执行以下一键采集命令将输出贴入代码块：

```bash
echo "=== 1. Release & Board ==="
cat /etc/os-release
echo "model=$(cat /tmp/sysinfo/model 2>/dev/null) board=$(cat /tmp/sysinfo/board_name 2>/dev/null)"
uname -a

echo "=== 2. ZFP 4-Zone Self-Test ==="
zwrt-ppu-selftest --all
zwrt-ppu-selftest --all --json

echo "=== 3. Kernel Alerts ==="
dmesg | grep -Ei 'zx27913|npu|ppu|pon|woe|fnoffload|warn|bug|oops|panic' | tail -n 80
```

> [!CAUTION]
> **隐私脱敏提醒**：公开发帖前请务必检查并打码您的 **光猫 SN、LOID / Password、PPPoE 宽带账号密码、公网 IPv4/IPv6 地址及设备真实 MAC 后三段**。`zte-onu-diag snapshot` 只打印现场文本快照（**不自动脱敏、不生成压缩包**），请先自行脱敏再粘贴；切勿在公开 Issue 中直接上传未脱敏的 `parameter tags` 或整机编程器固件备份。

---

## 新机型适配与 Pull Request 提交规范

欢迎社区开发者提交新机型适配、驱动修复与功能增强 PR！**在动手编写代码或发起 PR 前，请务必先完整阅读仓库内置标准规范文档：**

👉 **[`docs/new-device-and-pr-guide.md` — ZWRT `next` 分支（v3.0）新机型适配与 Pull Request 提交标准规范](docs/new-device-and-pr-guide.md)**

提交 PR 的核心要求摘要：
1. **对准 `next` 分支并采用通配准入与通用解耦范式**：构建系统已支持自动通配加载，新增社区机型允许直接增加纯源码设备树 `target/linux/zte/files/arch/arm64/boot/dts/zte/<soc>-<vendor>-<model>.dts` 与独立镜像文件 `target/linux/zte/image/boards/community/<vendor>_<model>.mk`；若同时需补充新外设支持或通用功能（如新 BOSA 校准、PHY / SerDes 参数、通用驱动或工具特性等），允许按通用抽象原则一并新增或扩展公共模块并建议分拆为独立 commit（**严禁把 `.dts` 写入内核补丁，严禁在 `02_network` / `01_leds` / C 驱动中硬编码单板特判，严禁继续使用已废弃的 `sg351-ge` 共用命名**）。
2. **严守原厂只读分区与首版安全引导红线**：必须基于真机 `cat /proc/mtd` 逐一核对并保护全部原厂引导与光/无线校准只读分区；尚未在真机完成闪存持久化与回退验证的机型，首版 PR 必须设置 `IMAGES :=` 仅生成 `initramfs.itb` 内存引导包。
3. **补丁 `100% 0-offset`、7 包解耦边界与 `ZFP` 微码门禁**：修改 `patches-7.3/` 必须保证 `make target/linux/{clean,prepare} QUILT=` 零 offset / 零 fuzz；用户态修改保持 7 个独立包职责分离；PPU 微码改动严守四分区 `ZFP` 架构（非 13-bit `CBR` 直接目标严禁占用 `< 8192` 黄金槽）。
4. **随 PR 附上编译验证与实机 `zwrt-ppu-selftest` 报告**：按 [`docs/new-device-and-pr-guide.md`](docs/new-device-and-pr-guide.md) 第六节模板勾选核对清单并粘贴实机 `zwrt-ppu-selftest --all` / `--all --json` 输出。

---

## 致谢与许可

- 基于 [OpenWrt](https://openwrt.org/) 与 [ImmortalWrt](https://github.com/immortalwrt/immortalwrt) 构建。
- 遵循 GPL-2.0-only 及各软件包对应开源许可证。
