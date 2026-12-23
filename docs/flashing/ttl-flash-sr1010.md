# ZTE ZXSLC SR1010 / SR1010 Max 刷机与 TTL 说明

- **适用机型**：
  - **ZTE ZXSLC SR1010**（双槽标准版，`zte_zxslc-sr1010`）— **已实测**
  - **ZTE ZXSLC SR1010 Max**（合并大空间单槽版，`zte_zxslc-sr1010-max`）— **已实测**
- **硬件规格**：`ZX279133`（双核 A53）、512 MiB DDR、128 MiB SPI-NAND、1× 2.5G WAN + 4× 2.5G LAN（`RTL8372N`）+ USB

---

## 一、固件产物

| 机型 | 内存版（救砖/调试） | 正式刷写包 |
| :--- | :--- | :--- |
| **SR1010（双槽标准版）** | `immortalwrt-zte-zx279133-zte_zxslc-sr1010-initramfs.itb` | `immortalwrt-zte-zx279133-zte_zxslc-sr1010-squashfs-sysupgrade.bin`（原厂包格式） |
| **SR1010 Max（合并单槽版）** | `immortalwrt-zte-zx279133-zte_zxslc-sr1010-max-initramfs.itb` | `immortalwrt-zte-zx279133-zte_zxslc-sr1010-max-squashfs-sysupgrade.bin`（`sysupgrade-tar`） |

---

## 二、常规免拆机刷机方式（推荐）

### 1. SR1010（双槽标准版）

`zte_zxslc-sr1010-squashfs-sysupgrade.bin` 与中兴原厂升级包逐字节格式兼容（含 512B 版本头、原厂二级 U-Boot、`AES-128-ECB(FIT)` 与明文 SquashFS），**无需拆机接 TTL**：

1. **从原厂系统首次刷入**：直接在原厂 Web 管理后台的“本地升级”页面上传 `immortalwrt-zte-zx279133-zte_zxslc-sr1010-squashfs-sysupgrade.bin` 即可写入另一槽位并切换启动。
2. **在 ZWRT 内升级或双槽切换**：
   - 使用 LuCI **系统 → 备份与升级** 或 SSH 执行 `sysupgrade` 刷入另一槽位（`firmware-slot1 @ 0x600000` / `firmware-slot2 @ 0x2f00000`，各 `41 MiB`）。
   - 借助 `Plugin/.owrt`（`0x5800000`, `40 MiB`）保留共享叠加配置，可使用 `zte-fwslot` 在 ZWRT 与原厂系统之间双槽互切。

### 2. SR1010 Max（合并大空间单槽版）

SR1010 Max 回收合并原厂 `firmware-slot1 + firmware-slot2 + Plugin = 122 MiB`，重划为：
- `kernel`：`16 MiB @ 0x00600000`
- `ubi`：`106 MiB @ 0x01600000`（动态 `ubi0:rootfs` + `ubi0:rootfs_data`）

> [!CAUTION]
> **单向布局提示**：升级至 SR1010 Max 后，`platform.sh` 会明确拒绝直接刷回双槽/原厂升级包。在切换到 Max 之前，**务必先在双槽 ZWRT 下完整备份原厂只读与双槽 MTD 分区**！

- 在已运行 SR1010 Max 的系统内，后续升级直接使用 LuCI 上传 `zte_zxslc-sr1010-max-squashfs-sysupgrade.bin` 或执行 `sysupgrade` 即可（由 `zte-fwslot flash-single` + `nand_do_upgrade` 自动完成）。

---

## 三、TTL 串口参数与现状说明

| 项目 | 说明 |
| :--- | :--- |
| **串口参数** | `115200 8N1`，流控 `None`，`3.3V`（禁接 VCC） |
| **板载 UART 焊盘参考（星云 MAX，社区实测 #74）** | 4-pin 排针从上到下依次为 `1. GND` / `2. TX` / `3. RX` / `4. VCC`（禁接 VCC）。注意社区反馈（#74）主板丝印的 `2/3` 脚与常规标法可能相反（`2` 脚接 USB-TTL 的 `TX`、`3` 脚接 USB-TTL 的 `RX` 方可通信）；如上电无回显，请优先对调 `TX`/`RX` 两线。 |
| **原厂 U-Boot 参数** | 静态分析原厂 `mtd0` 备份确认 `baudrate=115200`、`bootdelay=2`、`ethact=eth0`、`console=ttyAMA0,115200n8` |
| **原厂 U-Boot 命令现状** | **待实测确认**。原厂 `mtd0` bootloader 包含 `unlock [addr]` / X-Modem 解锁提示，静态扫描未发现明文 `tftp`/`bootm`/`help` 命令字符串；解锁后的具体 TFTP 救砖命令目前尚未收录实机验证日志。 |

> [!IMPORTANT]
> 在未取得 SR1010 原厂 U-Boot 解锁后的实际 `help` / `bdinfo` 输出前，**请勿套用其他光猫机型的 `tftpboot` / `nand` / `mtd` 擦写命令**。如遇双槽均无法启动的严重故障，建议优先使用编程器/夹具恢复事先备份的 `mtd` 镜像。

---

## 四、防变砖红线（严禁擦除的只读分区）

以下原厂关键分区必须全程保持只读保护，**严禁擦除或覆盖**：

| 分区名 | 起始偏移 | 大小 | 说明 |
| :--- | :--- | :--- | :--- |
| `bootloader` (`mtd0`) | `0x00000000` | `1 MiB` | 原厂引导程序（RO） |
| `tags` (`mtd1`) | `0x00100000` | `1 MiB` | 机身标识/MAC/参数标签（RO） |
| `usercfg` (`mtd2`) | `0x00200000` | `2 MiB` | 原厂用户配置区（RO） |
| `defcfg` (`mtd3`) | `0x00400000` | `2 MiB` | 原厂默认配置区（RO） |
