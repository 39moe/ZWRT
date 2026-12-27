# 中国移动 FXM6000（繁星 FTTR Wi-Fi 6 主网关）TTL / TFTP 刷机教程

- **适用机型**：中国移动 FXM6000（繁星智算 FTTR Wi-Fi 6 主网关，`ZX279133`，`256 MiB` 并行 Denali NAND）
- **Target Profile**：`cmcc_fxm6000`
- **持久化方案**：**`zxboot-ubi` 双段拼接 UBI（方案 A）** — 原厂 `zxboot` 免改 U-Boot 环境变量（已实机验证原厂 `zxboot` 冷启动 `kernel1`、`initramfs -> sysupgrade` 落盘与二次 `sysupgrade` 闭环及 `zwrt-ppu-selftest --all` `PASS=9 FAIL=0`，默认同时产出 `initramfs.itb` 与 `squashfs-sysupgrade.bin`）
- **已确认硬件事实**（来自原厂 U-Boot `V6F4.AA1.02` 的 `printenv` / `mtd list`、原厂备份 DTB/内核/`kmodule`/脚本与运行中 RAM 镜像实测）：
  - SoC：`ZTE ZXIC ZX279133`（双核 Cortex-A53），串口 `ttyAMA0 @ 115200 8N1`
  - 内存：`512 MiB` DDR（平台默认内存节点 `0x80000000..0xa0000000`）
  - 闪存：`256 MiB` **并行 NAND**（`nand@01000000`，`denali-nand-dt`，擦除块 `128 KiB`、页 `2 KiB`、OOB `64 B`、ECC `4 bit / 512 B`、可用 OOB `30 B`）
  - 引导：原厂 `bootcmd=zxboot`；`bootargs` 携带 `0x200000 0x0 0x83 0x83`；`others+0x0` 为 `UpModeInfo=0x00000040,BootImageNum=0x00000000,...`，`others+0x400000` 为 `ZXICVID`（本机 `0x01080481`）
  - **2.5G 口**：1× `Motorcomm YT8821C`（C45 PHY ID `0x4f51ea10`，`bdinfo` `outerphy_desc_name="phy_YT8821"`、`user_outerphy_desc=<5 5>`，实机经 MDIO1 地址 5 读回 `0x4f51/0xea10`）：挂在 `MDIO1`（`0x14f02000`，引脚 `p2-0`/`p2-1`）地址 `5`，复位脚 `gpio1.6`（`p1-7`，低有效），经 `ZX279201` 伴随桥（`SSP0 CS0` + XMAC0 10GBASE-R + XMAC3 2500BASE-X）接到 `lan1`
  - 3× 1G 内置 GE PHY（`MDIO0` `0xb..0xd` → `lan2..lan4`）
  - **USB 3.0 接口**：1 个 USB 3.0（SuperSpeed）口，由 ZX279133 双 xHCI 控制器承载（`&usb2` @ `0x15008000` / `&usb3` @ `0x15010000`，原厂 DTB 两节点均 `okay`，板级 DTS 已显式全部启用，`usb=gpio2.6` 状态灯走 `usbport` 触发器绑定 `usb2_port1`/`usb3_port1`）；`MT7916` DBDC Wi-Fi 6（`PCIe0/1` + `32 MiB` WOE `@ 0x93000000`，`kmod-mt7915e` + `zte-wlan-caldata`）
  - 上行 `XG-PON` BOSA 位于 `I2C0` 默认引脚（`gpio0.7/0.8`）
  - **FTTR 下行 mini-OLT**：`ZX279201` 伴随桥 + `UX3326` BoB（I2C `p0-8`/`p0-9`，`i2c-gpio` 实现；`UX3326` 复位为 `ZX279201` GPIO6 低有效；`&nppt` 声明 `zte,companion-miniolt` / `zte,companion-fttr`，板级包含 `zte-fttrd` / `luci-app-zte-fttr` / `prplmesh`）
  - 内核已启用 `CONFIG_MOTORCOMM_PHY=y`（驱动 YT8821C）
  - **前面板 LED**：12 路独立低有效 GPIO LED：`power=gpio1.4`、`pon=gpio3.15`、`los=gpio2.2`、`net=gpio1.12`、`wlan=gpio4.1`、`wps=gpio1.0`（`p1-1`，已从 `SSP0` 释放）、`usb=gpio2.6`、`phone=gpio1.5`、`fttr=gpio1.11`、`lan2..lan4=gpio4.3..gpio4.5`；2.5G `lan1` 插口灯是 `YT8821C` 的 `LED0` 引脚（PHY 节点 `mdio1` 下 `yt8821: ethernet-phy@5` 的 `leds/led@0 { reg = <0>; function = "lan1"; }`，驱动写入 `0xA00C = 0x1E00` 即任意双工链路常亮 + 收发闪烁，`gpio4.2`（原厂 `led_lan0`）未连接任何 LED、不再占用）
  - **前面板按键**：3 路低有效 GPIO 按键（标准 `gpio-keys`）：`reset=gpio0.0`（`KEY_RESTART`）、`wps=gpio1.7`（`KEY_WPS_BUTTON`）、`ledctl=gpio2.3`（`KEY_STOP`）
- **明确未描述（未采集，不做猜测）**：`BOSA txp-gpios` 与 `pad-cfg`、VoIP SLIC

---

## 一、分区布局与持久化方案（方案 A：`zxboot-ubi`）

| # | 分区名 | 起始偏移 | 大小 | 结束偏移 | 属性 / 说明 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| 0 | `boot` | `0x00000000` | `2 MiB` | `0x00200000` | 原厂引导代码，**RO** |
| 1 | `ubiconcat0` | `0x00200000` | `32 MiB` | `0x02200000` | 回收原厂 `kernel0` 槽；UBI 拼接段 0，**可写** |
| 2 | `kernel1` | `0x02200000` | `32 MiB` | `0x04200000` | ZWRT 纯 FIT 内核槽（`0x99999999` 容器 + `+0x1e0` FIT，`rootfs_size=0`），**可写** |
| 3 | `others` | `0x04200000` | `6 MiB` | `0x04800000` | 原厂元数据（`UpModeInfo` / `BootImageNum` / `ZXICVID`），**RO** |
| 4 | `parameter tags` | `0x04800000` | `4 MiB` | `0x04c00000` | 出厂 MAC/SN + BOSA 校准，**RO** |
| 5 | `usercfg` | `0x04c00000` | `8 MiB` | `0x05400000` | 原厂配置 / 备份校准，**RO** |
| 6 | `middleware` | `0x05400000` | `4 MiB` | `0x05800000` | 原厂中间件，**RO** |
| 7 | `wlan` | `0x05800000` | `4 MiB` | `0x05c00000` | Wi-Fi 校准数据，**RO** |
| 8 | `ubiconcat1` | `0x05c00000` | `153.375 MiB` (`0x09960000`) | `0x0f560000` | 合并原厂 `phoneapp0`/`phoneapp1`/`osgi0`/`osgi1`/`plugin_data`；UBI 拼接段 1，**可写** |
| 9 | `GN25L95_datas` | `0x0f560000` | `640 KiB` (`0x000a0000`) | `0x0f600000` | BOSA 校准批次数据，**RO** |
| — | *(未分配)* | `0x0f600000` | `10 MiB` | `0x10000000` | 不在原厂 `mtdparts`，不声明、不使用 |

- 虚拟 `ubi`：通过 `mtd-concat` 拼接 `ubiconcat0` + `ubiconcat1`，大小 **`0x0b960000` = 185.375 MiB**，暴露为 `linux,ubi`：
  - `ubi0:rootfs`（SquashFS，只读系统）
  - `ubi0:rootfs_data`（UBIFS，overlay 配置持久化）
- 升级流程：`sysupgrade` tar 由 `/lib/upgrade/platform.sh` 的 `zte_zxboot_ubi_do_upgrade()` 处理 —— 先把纯 FIT 内核写入 `kernel1`，再通过 `nand_do_upgrade` 写入 `ubi` 并重建 `rootfs_data`。
- 引导流程：首次刷写后原厂 `kernel0` 被格式化为 UBI（`UBI#`）。原厂 `zxboot` 扫描 `kernel0` 的 `0x99999999` 魔数时会跳过 UBI，自动从 `kernel1`（`0x02200000`）启动；FIT 配置名按 `ZXICVID`（`0x01080481`）选择，镜像内同时生成 `conf@01080481`（默认）、`conf@1080481`、`conf@01080440`、`conf@1080440`、`conf@133` 兜底节点。
- **U-Boot 环境变量不需要修改**（`mtdparts`、`bootcmd` 均保持原厂）；`kernel1`、`ubiconcat0`、`ubiconcat1` 会被写入，其余只读分区严禁擦除。
- 尾部 10 MiB 因被只读的 `GN25L95_datas` 与 `plugin_data` 隔开，无法拼入 UBI，暂不使用。

---

## 二、产物与编译

标准编译（见 [编译指南](../build-and-packages/build-guide.md)）默认同时产出以下两个镜像：

| 用途 | 文件名 |
| :--- | :--- |
| **内存引导包**（TFTP RAM 启动） | `immortalwrt-zte-zx279133-cmcc_fxm6000-initramfs.itb` |
| **正式持久化包**（RAM 系统或已刷机系统中 `sysupgrade`） | `immortalwrt-zte-zx279133-cmcc_fxm6000-squashfs-sysupgrade.bin` |

本地编译：

```bash
cat > .config <<'EOF'
CONFIG_TARGET_zte=y
CONFIG_TARGET_zte_zx279133=y
CONFIG_TARGET_zte_zx279133_DEVICE_cmcc_fxm6000=y
EOF
make defconfig
make -j$(nproc)
```

产物位于 `bin/targets/zte/zx279133/`；`squashfs-sysupgrade.bin` 为标准 OpenWrt sysupgrade tar（内含 `sysupgrade-cmcc_fxm6000/kernel` 与 `sysupgrade-cmcc_fxm6000/root`）。

---

## 三、首次刷入步骤（TTL + TFTP，免改 U-Boot 环境变量）

1. **接线与网络**：`3.3V` USB-TTL 仅接 `TX`/`RX`/`GND`（**严禁接 VCC**），串口 `115200 8N1`，流控 `None`；电脑网口直连光猫 LAN 口，静态 IP `192.168.1.100/24`，TFTP 服务端放行 UDP 69，并放入 `initramfs.itb`。
2. **进入 U-Boot 并 TFTP 内存引导**（**不要修改/保存环境变量**）：

```text
setenv ipaddr 192.168.1.1
setenv serverip 192.168.1.100
setenv initrd_high 0x8f800000
ping 192.168.1.100
tftpboot 0x88000000 immortalwrt-zte-zx279133-cmcc_fxm6000-initramfs.itb
bootm 0x88000000
```

   - `bootm 0x88000000` 命中 FIT 默认配置节点 `conf@01080481`（各配置节点内容相同）；也可显式执行 `bootm 0x88000000#conf@01080481`。
   - `initrd_high=0x8f800000` 将 FIT/ramdisk 限制在 `0x84000000..0x8f800000` 安全区，避开 `ipsec`（`0x8f800000`）、WOE（`0x93000000`）与 EL3 `secmon`（`0x9ff70000`）。
3. **备份只读分区**（进入 RAM 系统后，**刷写前必须完成**）：

```bash
cat /proc/mtd
mkdir -p /tmp/bak
for m in boot others "parameter tags" usercfg middleware wlan GN25L95_datas; do
  idx=$(grep "\"$m\"\$" /proc/mtd | sed 's/^mtd\([0-9]*\):.*/\1/')
  [ -n "$idx" ] && dd if=/dev/mtd$idx of="/tmp/bak/$m.bin" bs=131072
done
# 建议同时备份完整 256 MiB 闪存（便于回退原厂）：
# dd if=/dev/mtd0 ... 或按需读取各分区后 scp 拉回电脑
```

4. **刷入持久化固件**：

```bash
cat /proc/mtd   # 应看到 boot, ubiconcat0, kernel1, others, parameter tags,
                # usercfg, middleware, wlan, ubiconcat1, GN25L95_datas, 以及虚拟 ubi
sysupgrade -n /tmp/immortalwrt-zte-zx279133-cmcc_fxm6000-squashfs-sysupgrade.bin
```

   - `sysupgrade` 自动写 `kernel1`（32 MiB 纯 FIT 槽，`KERNEL_SIZE=32256k`），并把 `ubiconcat0`/`ubiconcat1` 初始化为共享 UBI，完成之后自动重启。
   - 若报 UBI 相关错误，可先确认 `/proc/mtd` 中 `ubi` 对应的 mtd 编号后执行 `ubiformat /dev/mtd<ubi>` 再重试。

5. **重启验证**：
   - 串口出现 `search kernel0 image failed`（或同类跳过 UBI 提示）属正常，原厂 `zxboot` 会自动从 `kernel1` 启动。
   - 进入系统后检查：

```bash
cat /proc/mtd
mount | grep overlay     # 应为 overlayfs on /overlay (ubifs)
ubinfo -a
```

   - 首次 `sysupgrade -n` 不保留配置；后续日常升级在 LuCI「系统 → 备份与升级」上传 `squashfs-sysupgrade.bin` 或执行不带 `-n` 的 `sysupgrade`，会保留 `rootfs_data` 配置。

---

## 四、回退原厂

本方案未修改 `boot`、`others`、`parameter tags`、`usercfg`、`middleware`、`wlan`、`GN25L95_datas`，也**未修改 U-Boot 环境变量**。但首次刷写已覆盖 `kernel0`（`ubiconcat0`）、`kernel1` 与 `phoneapp0/1`+`osgi0/1`+`plugin_data`（`ubiconcat1` 区域）。如需回退原厂：

1. TTL 进入 U-Boot，使用首次备份的完整闪存镜像恢复 `kernel0`、`kernel1`、`phoneapp0`、`phoneapp1`、`osgi0`、`osgi1`、`plugin_data`（或整片回写）；
2. 因 `bootcmd` 仍为 `zxboot` 且 `mtdparts` 未改动，恢复 `kernel0` 后原厂 `zxboot` 会重新优先引导原厂 `kernel0` 系统；
3. 若备份不完整，请使用拆机编程器或 TTL/U-Boot `nand write` 恢复完整原厂备份。

---

## 五、验证状态与注意事项

- **已实机验证**（#645）：原厂 `zxboot`（未修改 env）在 `kernel0`（`ubiconcat0`）格式化为 UBI 后自动跳过并从 `kernel1` 引导纯 FIT，185.375 MiB 拼接 UBI（`ubi0:rootfs` + `ubi0:rootfs_data` UBIFS overlay）正常挂载；已于两台样机完成 `initramfs -> sysupgrade` 首刷、断电冷启及系统内再次 `sysupgrade` 升级验证，`zwrt-ppu-selftest --all` `PASS=9 FAIL=0 SKIP=0`。
- 若引导失败：`boot` 与原厂只读分区、U-Boot 环境变量均未改动，断电重启仍可通过 TTL/U-Boot 恢复；必要时用备份恢复 `kernel0` 等已写入区域。
- 不要擦除 `boot` / `others` / `parameter tags` / `usercfg` / `middleware` / `wlan` / `GN25L95_datas`；这些分区承载引导、MAC/SN、BOSA 与 Wi-Fi 校准。
