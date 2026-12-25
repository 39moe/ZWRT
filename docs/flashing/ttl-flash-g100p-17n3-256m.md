# ZTE ZXEN G100P-17N3（256 MiB SPI-NAND）刷机教程

- **适用机型**：ZTE ZXEN G100P-17N3 256 MiB SPI-NAND（`vid=10`，HeYangTek HYF2GQ4UTACAE，**已实机验证**）
- **Target Profile**：`zte_g100p-17n3-256m`
- **硬件规格**：`ZX279133`（双核 Cortex-A53），512 MiB DDR3，256 MiB SPI-NAND（2 KiB page / 128 KiB PEB / 128 B OOB）；1× 2.5G + 4× 1G，MT7993 Wi-Fi 7，GN28L95 上行 BoB + ZX279201 GPON mini-OLT（UX3326S）
- **引导方案**：`nand-ubi`（单系统；`16 MiB kernel @ 0x01700000` + `213 MiB ubi @ 0x02700000`；`compat_version 1.0`）

> [!CAUTION]
> **G100P-17N3 256M 与 G100S/G100P-17N3 512M 不能混刷！**
> 两者闪存几何、`kernel`/`ubi` 偏移、`compat_version` 都不同：256M 版是 128 KiB PEB / 2 KiB page、kernel 在 `0x01700000`、UBI 在 `0x02700000`；512M 版是 256 KiB PEB / 4 KiB page。把 512M 的镜像或分区表套到 256M 上会直接写坏其他分区。

## 一、固件文件

| 用途 | 文件名 |
| :--- | :--- |
| 内存过渡包 | `immortalwrt-zte-zx279133-zte_g100p-17n3-256m-initramfs.itb` |
| 正式持久化包 | `immortalwrt-zte-zx279133-zte_g100p-17n3-256m-squashfs-sysupgrade.bin` |

> 构建产物的实际前缀以你的构建配置为准；请核对文件名里的 `g100p-17n3-256m`，不要把 `g100s-17n3` 的文件拿过来。

## 二、分区布局与红线

原厂闪存分区顺序（仅列布局，禁止改写只读分区）：

```text
u-boot        3 MiB  @ 0x00000000    # 内含 0x00280000 的原厂 U-Boot env
others        2 MiB  @ 0x00300000
parameter tags 2 MiB @ 0x00500000
wlan          2 MiB  @ 0x00700000
usercfg       8 MiB  @ 0x00900000
preplugin     6 MiB  @ 0x01100000
kernel1      48 MiB  @ 0x01700000
kernel2      48 MiB  @ 0x04700000
framework    16 MiB  @ 0x07700000
framework1   16 MiB  @ 0x08700000
plugin_data 104 MiB  @ 0x09700000
```

适配后的 `cat /proc/mtd`：

| MTD | 标签 | 起始偏移 | 大小 | 属性 / 说明 |
| :--- | :--- | :--- | :--- | :--- |
| `mtd0` | `u-boot` | `0x00000000` | `2.5 MiB` | **只读，严禁擦写**；原厂 U-Boot 保留不动，`0x280000` 处是 U-Boot env |
| `mtd1` | `u-boot-env` | `0x00280000` | `512 KiB` | **只读**；仅首 128 KiB 为 env（与 G100S 512M 基线一致，新系统里不能 `fw_setenv`） |
| `mtd2` | `others` | `0x00300000` | `2 MiB` | **只读，严禁擦写** |
| `mtd3` | `parameter tags` | `0x00500000` | `2 MiB` | **只读，严禁擦写**（含 MAC/SN/LOID/BOSA 校准等出厂参数） |
| `mtd4` | `wlan` | `0x00700000` | `2 MiB` | **只读，严禁擦写**（Wi-Fi 校准） |
| `mtd5` | `usercfg` | `0x00900000` | `8 MiB` | **只读，严禁擦写** |
| `mtd6` | `dbus` | `0x01100000` | `6 MiB` | **只读，严禁擦写** |
| `mtd7` | `kernel` | `0x01700000` | `16 MiB` | 可写，裸 FIT（`config-1`）；U-Boot 读取 `0xf00000` 字节 |
| `mtd8` | `ubi` | `0x02700000` | `213 MiB` | 可写，动态 UBI（`rootfs` + `rootfs_data`） |

- 最后 4 MiB（`0x0fc00000` 以后）不分配，作为 BBT 保留区。
- **先做完整备份再动手**：本迁移会把原厂 `kernel1` / `kernel2` / `framework*` / `plugin_data` 覆盖成新 UBI；没有普通双系统回退。必须把原厂所有 MTD 完整备份到电脑并校验，尤其是 `u-boot`、`parameter tags`、`wlan`、`usercfg`。
- 不要刷新 U-Boot。只改 U-Boot env（`u-boot-env`）；新 DTS 已将该分区标为只读（与 G100S 512M 基线一致），首次迁移只能在原厂系统或 U-Boot 串口控制台用 `setenv`/`saveenv` 修改。写任何错误的 `mtdparts`/`bootcmd` 都可能让设备无法启动。

## 三、实机验证的刷机流程

本机型此前实测走的是**原厂 Telnet shell → 一次性 `kernel2` 过渡镜像 → U-Boot env → `ubiformat` → `sysupgrade`**。本版 DTS 把 `u-boot-env` 设为只读（与 G100S 512M 基线一致），最终 env 需改在 U-Boot 串口控制台写入（见第 4 步）；**U-Boot 的 `tftpboot` 内存直启没有在本机验证**，不要直接套用通用第三节的 TFTP 命令。

### 第 1 步：原厂系统做完整备份

通过原厂固件的 Telnet/管理入口进入 shell（电脑与光猫同一网段），确认：

```sh
cat /proc/capability/flashid     # 01,25,01,25,...
cat /proc/capability/flashtype   # HYF2GQ4UTACAE
cat /proc/mtd
```

把全部原厂 MTD 分区（包括 `u-boot` 和全部校准分区）完整读出到电脑，校验大小与 SHA-256，并复制一份到别处。不要只备份 kernel/ubi。

### 第 2 步：写一次性的 `kernel2` 过渡启动

1. 把上面的 `*-initramfs.itb` 写入**当前未使用的原厂 `kernel2` 槽**（原厂 `/dev/mtd8`，物理偏移 `0x04700000`）；本机实测用严格的 NAND 写入工具逐块回读确认。镜像尾部按 `0xff` 补齐到 `0x29e0000`，并核对读回 SHA-256。
2. 在原厂系统中把原厂 env 复制成一份**一次性 env**，只覆盖 `bootcmd` 等 4 项后写回 `u-boot-env`（原厂 `/dev/mtd1` 的 `0x280000` 开始的 128 KiB 块）：

```text
zwrt_disarm = setenv bootcmd zxboot
zwrt_save   = saveenv
zwrt_load_k = nand read 0x88000000 0x4700000 0x2a00000
zwrt_boot   = bootm 0x88000000#config-1
bootcmd     = run zwrt_disarm zwrt_save zwrt_load_k zwrt_boot; zxboot
```

这一步的 `bootcmd` 会先自动把 `bootcmd` 改回 `zxboot` 并 `saveenv`，再去读过渡镜像；若一次性的 initramfs 没起来，下一次重启会回到原厂 `kernel1`。写入完成后回读确认 env 与原厂备份只差上面几项，再 `reboot`。

### 第 3 步：在内存版中格式化 UBI

启动进入 initramfs 后（管理地址和登录方式以当前构建为准，上游默认通常为 `192.168.1.1`），核对 `cat /proc/mtd` 应看到 `mtd7=kernel (16 MiB)`、`mtd8=ubi (213 MiB)`。然后：

```sh
umount /mnt/ubi0_0 2>/dev/null || true
ubidetach -m 8 2>/dev/null || true
ubiformat /dev/mtd8 -y
```

**`ubiformat /dev/mtd8` 一旦执行，原厂 rootfs 数据就被覆盖了**；确认原厂完整备份已验证后再做。

新 DTS（与 G100S 512M 基线一致）已把 `u-boot-env` 标为只读，所以**不要**在 initramfs 里用 `fw_setenv` 写 `/dev/mtd1`。完成第 4 步 `sysupgrade` 并重启时，在 U-Boot 串口控制台打断自动启动，写入最终 env 后再启动新系统：

```text
setenv zwrt_load_k 'nand read 0x88000000 0x1700000 0xf00000'
setenv zwrt_boot 'bootm 0x88000000#config-1'
setenv bootcmd 'run zwrt_load_k zwrt_boot'
printenv zwrt_load_k zwrt_boot bootcmd
saveenv
```

三个值应分别与上面一致。写错时不要启动，先核对 `printenv` 输出。

### 第 4 步：刷入正式持久化固件

把 `*-squashfs-sysupgrade.bin` 传到 `/tmp/`，先做完整性检查，再刷入（首次迁移从 initramfs 进入，需要用 `-n`）：

```sh
/sbin/sysupgrade -T -n /tmp/immortalwrt-zte-zx279133-zte_g100p-17n3-256m-squashfs-sysupgrade.bin
/sbin/sysupgrade -n /tmp/immortalwrt-zte-zx279133-zte_g100p-17n3-256m-squashfs-sysupgrade.bin
```

`sysupgrade` 会自动重启；首次重启时先在 U-Boot 串口控制台写入上面的最终 env，再启动新系统。约 1 分钟后进入新系统，`ubus call system board` 应显示 `rootfs_type=squashfs`、`board_name=zte,g100p-17n3-256m`。第一次进入后请尽快设置管理密码与 Wi‑Fi 加密。

之后已经是持久 squashfs + UBI 系统，**以后升级直接 `sysupgrade` 保留配置即可，不需要重做上面的首次迁移步骤**（也不要再写一次性 env / 再 `ubiformat`）。

## 四、失败与回退

- 若第 2 步的过渡 initramfs 起不来：一次性 env 已先自解除为 `zxboot`；直接断电重进，应回原厂 `kernel1`（此时还没执行第 3 步 `ubiformat`，原厂 rootfs 未动）。
- 一旦执行了 `ubiformat /dev/mtd8` 或 `sysupgrade -n`，原厂系统不再能从 NAND 直接启动；恢复只能依据事先校验过的完整原厂备份走底层恢复（或重新刷回原厂全分区镜像并恢复原厂 env）。
- 回退原厂从来不是普通 `sysupgrade` 的选项：刷前完整备份是本机型唯一的回退保险。
