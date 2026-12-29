# RTL8221B-VB-CG 外置原厂 PHY 微码提取与部署指南

**简体中文** | [English](rtl8221b-oem-phy-firmware.en.md) · [返回文档目录](../README.md)

部分采用中兴 ZX279132 / ZX279133 平台且外挂 Realtek **RTL8221B-VB-CG**（C45 PMAPMD PHY ID `0x001cc849`）2.5G 铜口 PHY 的光猫（如 F7005TV3），在开机经过 GPIO 硬复位后，PHY 内部 SRAM 会回退至出厂 ROM 默认状态（`31.0x801e` 读回 `0x0006`）。在对端为 Intel I225-V / I226-V 等 2.5G 网卡的场景下，裸 ROM 默认均衡参数可能导致 2.5GBASE-T 链路间歇性闪断（详见 Issue `#600`）。

为兼顾内核许可证合规与开箱即用，ZWRT 不在内核源码树中直接内置原厂闭源微码数组，而是在 `realtek_main.c` 中通过 `request_firmware_direct()` 按需加载可选外置固件：

- **固件部署路径**：`/lib/firmware/zte/rtl8221b-vb-cg-patch.bin`
- **严格门控条件**：仅在 `zte,zx279132` / `zte,zx279133` 平台、非 Gen1 的 C45 `RTL8221B-VB-CG`（`0x001cc849`）且当前 `31.0x801e` 版本号 `< 0x0018` 时才尝试加载。
- **静默降级回退**：未放置该固件文件时驱动直接返回并沿用 ROM 默认值，不产生告警刷屏，也不阻塞网卡起口。

---

## 一、从自有原厂固件提取微码

请从您自己设备的原厂备份中提取 `rlt8226b.ko`（通常位于原厂 `kernel1` / `rootfs` 分区的 SquashFS 内，如 `/lib/modules/.../rlt8226b.ko`），然后在 Linux / macOS / Windows 主机上使用本仓库自带的纯 Python 3 脚本生成标准化微码文件：

```bash
python3 target/linux/zte/tools/extract-rtl8221b-oem-patch.py \
  /path/to/oem/rlt8226b.ko \
  -o rtl8221b-vb-cg-patch.bin
```

预期输出示例（以 F7005TV3 `V4.3.0P1N11` 原厂模块为例）：

```text
OK: rtl8221b-vb-cg-patch.bin (4076 bytes) | phy_id=0x001cc849 patch_ver=0x0018 key=0x3701 stage1=634 stage2=302 post_mmd31=75 post_mmd30=1 crc32=0xf0a36ad2
```

如需单独校验已生成的二进制文件，可执行：

```bash
python3 target/linux/zte/tools/extract-rtl8221b-oem-patch.py --verify rtl8221b-vb-cg-patch.bin
```

> [!NOTE]
> 生成的 `rtl8221b-vb-cg-patch.bin` 采用 28 字节小端文件头（Magic `RZTP` + 格式版本 `1` + 目标 PHY ID `0x001cc849` + 目标微码版本号 + 各表条目数 + 载荷 IEEE CRC32），内核在进入 Patch RAM 模式前会完整校验文件头、长度边界与 CRC32。

---

## 二、部署到 ZWRT 设备与跨升级保留

1. 将生成的固件上传至光猫的 `/lib/firmware/zte/rtl8221b-vb-cg-patch.bin`：

```bash
ssh root@192.168.1.1 "mkdir -p /lib/firmware/zte"
scp rtl8221b-vb-cg-patch.bin root@192.168.1.1:/lib/firmware/zte/rtl8221b-vb-cg-patch.bin
ssh root@192.168.1.1 "chmod 0644 /lib/firmware/zte/rtl8221b-vb-cg-patch.bin"
```

2. 将固件路径加入 `/etc/sysupgrade.conf`，确保后续 `sysupgrade` 升级时自动保留：

```bash
grep -qxF '/lib/firmware/zte/rtl8221b-vb-cg-patch.bin' /etc/sysupgrade.conf || \
  echo '/lib/firmware/zte/rtl8221b-vb-cg-patch.bin' >> /etc/sysupgrade.conf
```

3. 重启设备（或对 2.5G 网口执行一次 `ip link set lan1 down && ip link set lan1 up`）触发 `rtl822x_zte_config_init()` 加载。

---

## 三、加载结果核验

### 1. 检查内核日志

```bash
dmesg | grep -i "RTL8221B OEM PHY patch"
```

加载成功时会输出类似记录：

```text
RTL8221B-VB-CG 2.5Gbps PHY ...: ZTE RTL8221B OEM PHY patch 0x0018 loaded from zte/rtl8221b-vb-cg-patch.bin (prev=0x0006)
```

### 2. 检查协商速率与 MDIO 固件版本号读回

```bash
ethtool lan1
```

若系统已安装 `mdio` 工具，可通过 Clause-45 MDIO 读回 `31.0x801e`（将 `<bus>` 和 `<addr>` 替换为实际 MDIO 总线与 PHY 地址，如 `1`）：

```bash
# 写入内部索引寄存器 31.0xa436 = 0x801e，再读取 31.0xa438
mdio 14f01000.mdio mmd 1:31 raw 0xa436 0x801e
mdio 14f01000.mdio mmd 1:31 raw 0xa438
# 未加载外置微码时为 0x0006；加载成功后应读回 0x0018
```
