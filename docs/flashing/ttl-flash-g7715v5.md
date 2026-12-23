# ZTE ZXHN G7715V5 持久化刷写与已知问题

2026-12-14 / 12-15：G7715V5 在上游 `next` 采用与 G7615AV5 相同的 nand-ubi 布局并开启双路 USB xHCI，实机验证持久化、重启自恢复、sysupgrade、PON O5、PPPoE 与 USB 存储枚举。

## 一、分区布局（8 分区）

| MTD | 名称 | 偏移 | 大小 | 属性 |
| :--- | :--- | :--- | :--- | :--- |
| mtd0 | `u-boot` | `0x0000000` | 3 MiB | 只读 |
| mtd1 | `others` | `0x0300000` | 2 MiB | 只读 |
| mtd2 | `parameter tags` | `0x0500000` | 2 MiB | 只读 |
| mtd3 | `wlan` | `0x0700000` | 2 MiB | 只读 |
| mtd4 | `usercfg` | `0x0900000` | 8 MiB | 只读 |
| mtd5 | `middle` | `0x1100000` | 6 MiB | 只读 |
| mtd6 | `kernel` | `0x1700000` | 16 MiB | 裸 FIT（`config-1`），可写 |
| mtd7 | `ubi` | `0x2700000` | 217 MiB | `linux,ubi`，可写 |

- 硬件/批次参考：中国移动版 `vid=115`，256 MiB SPI-NAND（擦除块 `0x20000`、页 `0x800`、OOB `256 B`，实测批次含 HeYangTek）；原厂 `U-Boot 2021.01`（`V3.0.6P1N1`）`133s` 启动链 `bootm` 可直接引导未签名裸 FIT。不同运营商/批次刷前请先核对 `mtd list` 与 `/proc/mtd`。
- 前 6 个原厂分区（共 23 MiB）保持 `read-only`；注意 U-Boot 的 `saveenv` 实际会擦写 `u-boot` 分区内 `[0x280000, 0x300000)` 区域，操作前务必完成 `mtd0..mtd5` 备份与 `printenv` 留档。
- 原厂 `kernel1` / `kernel2` / `osgi1` / `osgi2` / `plugin_data` 已全部并入 UBI，**没有原厂系统回退槽**；刷坏只能走 TTL + TFTP 救砖。
- UBI：本机 7 个出厂坏块、33 个保留 PEB；卷 0 `rootfs`（SquashFS，126 LEB ≈ 15.2 MiB）、卷 1 `rootfs_data`（UBIFS overlay，1566 LEB ≈ 189.6 MiB）。
- U-Boot 环境（`saveenv` 后）：`mtdparts` 同步为上述 8 分区；`bootcmd='mtd read kernel 0x88000000; bootm 0x88000000#config-1'`。

## 二、首次刷入流程

### 2.1 TTL + TFTP 首次刷入（推荐，可随时中断救砖）

1. TTL：3.3V、115200 8N1、TX/RX/GND（不接 VCC），上电连按回车停在 U-Boot。板载 4-pin UART 焊盘参考（方形焊盘在最左侧，从左至右，社区实测 #193）：`VCC`（留空禁接）、`TXD`（接 USB-TTL 的 `RXD`）、`RXD`（接 USB-TTL 的 `TXD`）、`GND`（接 `GND`）；该焊盘序实测与 `G7615AV5`、`F7615UV3b` 一致。进入 U-Boot 后先 `printenv`、`mtd list` 留档，并 `dd` 备份 mtd0–mtd5（含 `parameter tags` 身份/光校准）。
2. TFTP 启动 initramfs：

   ```text
   tftpboot 0x88000000 zwrt-zte-zx279133-zte_g7715v5-initramfs.itb
   bootm 0x88000000#config-1
   ```

3. 核对 `/proc/mtd` 已是 8 分区（`mtd6=kernel`、`mtd7=ubi`）后，先分离可能自动挂载的 UBI 再格式化并刷入：

   ```bash
   ubidetach -m 7 2>/dev/null || true
   ubiformat /dev/mtd7 -y
   sysupgrade -n /tmp/zwrt-zte-zx279133-zte_g7715v5-squashfs-sysupgrade.bin
   ```

   首次 `sysupgrade -n` 会写 `mtd6`（kernel）与 UBI 的 `rootfs` 并重建干净的 `rootfs_data`（不保留配置）；后续日常升级在 LuCI 上传或执行不带 `-n` 的 `sysupgrade` 会保留 `rootfs_data` 配置。

4. `sysupgrade` 完成后重启时立即打断进入 U-Boot，按实际 `mtd list` 显示的设备名（通常为 `spi-nand0`）设置 `mtdparts` 与 `bootcmd` 并保存：

   ```text
   setenv mtdparts 'mtdparts=spi-nand0:256m@0x0(whole flash),3m@0x0(u-boot),2m@0x300000(others),2m@0x500000(parameter tags),2m@0x700000(wlan),8m@0x900000(usercfg),6m@0x1100000(middle),16m@0x1700000(kernel),217m@0x2700000(ubi)'
   setenv bootcmd 'mtd read kernel 0x88000000; bootm 0x88000000#config-1'
   mtd list
   saveenv
   reset
   ```

   *(等价裸片偏移写法：`setenv bootcmd 'mtd read spi-nand0 0x88000000 0x1700000 0x1000000; bootm 0x88000000#config-1'`；若需还原 U-Boot 环境变量，请以第 1 步 `printenv` 留档为准。)*

5. 断电冷启动确认：`mtd6` 与包内 kernel 的 sha256 一致、`ubiblock0_0` 与包内 root 一致、overlay 可写。

注意事项：`flash_erase` 必须整段擦，U-Boot 的 `mtd write` 不自动擦除（只擦头会得到 ECC -74 / FIT 校验失败）；写入长度按 2048 页对齐；U-Boot 没有 `iminfo`/`md5sum`，以 `bootm` 的 crc32+sha1 OK 为准；`ping` 可能被主机防火墙挡 ICMP，但 `tftpboot` 正常。

### 2.2 免拆（无 TTL）首次刷入流程（原厂 Telnet，实机验证）

适用前提（已在移动版 `HW V2.0`、`vid=115`、原厂 `V3.0.6P2N4` / `U-Boot V3.0.6P1N1`、256 MiB Winbond `W25N02KV` SPI-NAND 实机跑通）：
- 已获取原厂 root Telnet/Shell，且原厂 `kernel1`（偏移 `0x1700000`）当前为空闲槽位（系统运行在 `kernel2`）。
- U-Boot 环境变量以**明文 + 4 字节小端 IEEE CRC32** 存放在原厂 `u-boot` 分区（通常为 `/dev/mtd1`）偏移 `0x280000`、长度 `0x20000`（128 KiB）。**不同批次写入前必须先读出校验 CRC32 与 `bootcmd=zxboot`；校验不通过立即停止。**
- 原厂 `/bin/nand kerase/kwrite` 受 `factorymode` 安全门控拒绝写入，需使用标准 Linux `/dev/mtd*` `MEMERASE`/`write` ioctl 工具（静态交叉编译的 AArch64 程序，建议硬编码限制 `/dev/mtd1` 仅允许操作 `0x280000` 长度 `0x20000`，禁止触碰 `mtd0` 及校准分区，且写入后全字节回读校验）。

> **风险提示**：切到 217 MiB UBI 全盘布局后没有原厂系统回退槽；请务必在 Stage 0 与 Stage 1 全部通过且已完整备份原厂 `mtd0..mtd5` 后再执行 `ubiformat` 与 `sysupgrade -n`。

1. **全量备份**：在原厂 Shell 中先通过 U 盘完整备份 `mtd0..mtd6`（含 `u-boot`、`parameter tags`、`wlan`、`usercfg`、`middle`），并读出 `mtd1 @ 0x280000 len 0x20000` 保存为 `env_orig.bin`，在宿主机核对 IEEE CRC32 与明文 `bootcmd=zxboot`、`mtdparts`。
2. **Stage 0 金丝雀测试（零风险验证环境变量生效）**：基于 `env_orig.bin` 仅修改 `bootcmd` 并重算 CRC32：

   ```text
   bootcmd=setenv zwrt_test ok; setenv bootcmd zxboot; saveenv; zxboot
   ```

   擦写 `mtd1 @ 0x280000`（128 KiB）并重启回原厂；再次读出 `0x280000` 确认出现 `zwrt_test=ok` 且 `bootcmd` 已自动恢复为 `zxboot`，即可证明 U-Boot 环境变量读写链路完全可靠。
3. **准备 `< 16 MiB` 精简过渡 `initramfs`**：完整 `zte_g7715v5-initramfs.itb` 含 `ath12k` 固件约 20 MiB，超过 `kernel` 16 MiB 窗口；在 `.config` 中临时关闭 `kmod-ath12k`、`ath12k-firmware-qcn9274`、`wpad-openssl` 编译出 `< 16 MiB`（约 14.9 MiB）的精简 8 分区 `initramfs.itb`，并用 `dd bs=2048 conv=sync` 页对齐。
4. **Stage 1 一次性安全引导验证（自恢复防变砖）**：将精简 `initramfs.itb` 写入空闲的 `kernel1` 起始 16 MiB（原厂通常为 `/dev/mtd7`，操作前先核对 `/proc/mtd`），并写入一次性 `bootcmd`（在 `bootm` 前先将环境恢复为 `zxboot`，即使失败重启也能回到原厂）：

   ```text
   fdt_high=84000000
   initrd_high=0x8f800000
   bootcmd=setenv bootcmd zxboot; saveenv; mtd read spi-nand0 0x88000000 0x1700000 0x1000000; bootm 0x88000000#config-1; zxboot
   ```

   重启确认能够顺利进入 ZWRT 8 分区内存系统（`192.168.1.1` SSH 可登录，`/proc/mtd` 为 8 分区 `mtd6=kernel` 16 MiB、`mtd7=ubi` 217 MiB）。
5. **Stage 2 固化引导并刷入完整官方包**：
   - 因 8 分区 ZWRT 将 `mtd0`（`u-boot`）设为 `read-only`，确认 Stage 1 正常后重启回原厂，将永久 `bootcmd` 写入 `mtd1 @ 0x280000`（无需改动原厂 `mtdparts`/`bootargs`，直接按裸片偏移读取 `0x1700000`）：

     ```text
     fdt_high=84000000
     initrd_high=0x8f800000
     bootcmd=mtd read spi-nand0 0x88000000 0x1700000 0x1000000; bootm 0x88000000#config-1; zxboot
     ```

   - 重启再次进入过渡 `initramfs` 后，上传完整官方 `zwrt-zte-zx279133-zte_g7715v5-squashfs-sysupgrade.bin` 到 `/tmp/`，按 2.1 第 3 步执行：

     ```bash
     ubidetach -m 7 2>/dev/null || true
     ubiformat /dev/mtd7 -y
     sysupgrade -n /tmp/zwrt-zte-zx279133-zte_g7715v5-squashfs-sysupgrade.bin
     ```

   - 自动重启即进入完整持久化 ZWRT 系统（`/overlay` ≈ 173 MiB 可用，后续升级直接走常规 `sysupgrade` 或 LuCI 上传即可）。

## 三、实机验证

- **持久化**：断电冷启动进入系统，`/` 为 `overlayfs on /overlay (ubifs)`，配置跨重启保留。
- **sysupgrade**：升级后 `mtd6` 更新为包内 kernel（sha256 实测一致），重启后 PON 自动回到 O5。
- **PON（XG-PON，华为 OLT）**：LOID 认证通过 → `O5`，ONU-ID 2，OMCI rx/tx ≈ 393/397，`service_ready=1`，3 条 flow（VLAN 50 / 3502 / multicast）；DDM RX ≈ -23.3 dBm、TX ≈ 2.6 dBm、Bias ≈ 10.6 mA。
- **PPPoE**：`pon.3502`（8021q VLAN 3502）拨号成功，IPv4/IPv6 正常。
- **USB（xHCI）**：`&usb2`（`0x15008000`）与 `&usb3`（`0x15010000`）均已开启，`/sys/bus/usb/devices` 注册 4 个 root hub（`1-0..4-0`），实机插入 U 盘枚举通过（`usb-storage 2-1:1.0`、`uas` 注册）。
- **面板与后置指示灯（13 颗直连 `gpio-leds`）**：原厂固件无 `ex_gpio.ko` 移位寄存器，全部 13 颗灯均为 SoC 直连 `GPIO_ACTIVE_LOW`（仅光信号 LOS 为红色，其余 12 颗均为绿色），已逐颗实机点亮确认并替换原 `panel-leds` 移位寄存器节点：
  - `green:power`（`gpio1.10` / 538，`led-boot/failsafe/running/upgrade` 别名）、`green:pon`（`gpio3.0` / 560）、`red:los`（`gpio1.11` / 539）、`green:net`（`gpio1.12` / 540）、`green:fttr`（`gpio3.5` / 565）、`green:wlan`（`gpio0.6` / 518，`phy0radio`）、`green:wps`（`gpio3.2` / 562）、`green:usb`（`gpio2.15` / 559，`usbport` 监听 `&usb2_port1`/`&usb3_port1`）、`green:phone`（`gpio1.6` / 534）、`green:lan1..4`（`gpio4.2` / 578、`gpio4.5` / 581、`gpio4.4` / 580、`gpio4.3` / 579，`01_leds`/`99-zte-leds-sync` 自动绑定 `netdev` `link tx rx`）。
- **硬件加速自检**：`zwrt-ppu-selftest --all` 实测 `PASS=9 FAIL=0 SKIP=0`。
- **救砖**：TTL + TFTP 重写 `mtd6`（`flash_erase` 整段 + `nandwrite -p`）；UBI 分区用 `ubiformat` 重建。

PON 使用注意：

- `pon.main.enabled` 默认 `0`，首次需 `uci set pon.main.enabled=1 && uci commit pon`（或 LuCI 打开 PON Optical Master Switch）再 `zte-ponctl apply`。
- `uci pon.main.loid` 需设为 OLT 认可的 LOID（默认可能来自工厂值）。
- 光模块校准来自 `parameter tags` 的 `bob_GN28L96_gpon.bin`，每次开机自动重写（BOSA 的 LUT 在 RAM 中）。**不要**改用 `bobdefault_gpon.bin`，其 APD LUT 会导致 RX 读数为 -40 dBm、无法注册。

## 四、已知问题

- **Wi-Fi（QCN9224 / ath12k）**：当前仍待修复。本批次出现 `invalid OTP board id 0x0` → `board_id 0xff`、`VDEV_START` 超时 `-110` → 固件 recovery，`scan` 可用但无法起 AP（`woe_enable=0` 在本批次同样无效）；另有其他批次反馈开启 WOE 时触发 `ath12k_dp_tx_completion_handler` kernel panic，写入 `ath12k woe_enable=0` 到 `/etc/modules.d/ath12k` 曾可作为双频 AP 兼容绕行（具体表现受硬件批次与 `caldata` 影响）。
- **FTTR 下行**：`UX3326` mini-OLT 无驱动，`port@2` 未启用。
- **外设**：双路 USB xHCI 与全部 13 颗直连 GPIO 指示灯已启用并实机验证（见第三节）；当前尚无复位键/WPS 按键（`gpio-keys`）DTS 节点。
- **无原厂回退**：见第一节布局说明。

---

规范参考：[新机型与 PR 规范](../development/new-device-and-pr-guide.md) · [刷机总览](README.md)。
