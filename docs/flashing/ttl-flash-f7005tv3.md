# ZTE ZXHN F7005TV3（中国电信无 Wi-Fi 万兆光猫）TTL 刷机指南

本文整理自实机拆机与实网测试（实测样本：`HW V3.1`、`vid=4`、原厂固件 `V4.3.0P1T1`、U-Boot `V4.3.0P1N16`）。

- **Target Profile**：`zte_f7005tv3`
- **硬件规格**：`ZX279133`（`133s` 安全启动，双核 Cortex-A53 1000 MHz）、`512 MiB` DDR3、`256 MiB` Winbond SPI-NAND（128 KiB 块）、`GN28L97` 光口（I2C1，`bob_GN28L96_{epon,gpon}.bin`）、1× 2.5G（`RTL8221B-VB-CG` @ MDIO0 PHY1，`0x001c:0xc849`）+ 3× 1G（无 USB、无 Wi-Fi）
- **引导方案**：**`SecBoot nand-ubi`**（`16 MiB kernel @ 0x01700000` 裸 FIT `config-1` + `216 MiB ubi @ 0x02700000` 动态 UBI），通过 U-Boot 明文环境变量修改 `mtdparts` 与 `bootcmd` 绕过 `zxboot` 验签，实测冷重启正常，已在电信 10G-EPON 线路下开启 NNP 硬件桥接卸载跑通实网。

> [!CAUTION]
> **切勿套用 F7005MV3 的 `0x00700000` 分区偏移！**
> F7005TV3 的原厂 `parameter tags` 是 **`4 MiB`**（不是 F7005MV3 的 `2 MiB`），紧接着还有 `wlan`、`usercfg`、`dbus`，原厂校准与出厂参数一直排到 **`0x01700000`（前 23 MiB）**。错用分区会擦掉光校准和机器身份。
> 同样**严禁刷写 `mtd0`（`u-boot`）**：机器已开启 `133s` 硬件安全启动，写入未签名 U-Boot 会直接无法开机。

---

## 一、原厂分区与刷机后布局对比

| MTD | 分区名 | 起始偏移 | 大小 | 刷机处理与作用 |
| :--- | :--- | :--- | :--- | :--- |
| `mtd0` | `u-boot` | `0x00000000` | `3 MiB` | **只读，严禁擦写**（含 `133s` 加密 SPL/U-Boot、`0x280000` 环境变量区） |
| `mtd1` | `others` | `0x00300000` | `2 MiB` | **只读，严禁擦写** |
| `mtd2` | `parameter tags` | `0x00500000` | `4 MiB` | **只读，严禁擦写**（实测为完整 4 MiB，含出厂 MAC/SN/LOID 与 BOSA 光校准） |
| `mtd3` | `wlan` | `0x00900000` | `4 MiB` | **只读，严禁擦写** |
| `mtd4` | `usercfg` | `0x00d00000` | `8 MiB` | **只读，严禁擦写**（含备份校准及原厂用户配置） |
| `mtd5` | `dbus` | `0x01500000` | `2 MiB` | **只读，严禁擦写** |
| `mtd6` | `kernel` | `0x01700000` | `16 MiB` | 可写，占用原厂 `kernel1` 起始区域，存放裸 FIT 内核 |
| `mtd7` | `ubi` | `0x02700000` | `216 MiB` | 可写，合并原厂 `kernel1` 尾部 + `kernel2` + `framework` + `framework1` + `plugin_data` |
| `mtd8` | `bbt_reserved` | `0x0ff00000` | `1 MiB` | **只读，严禁擦写**（SPI-NAND 尾部坏块表保留区） |

---

## 二、接线与工具准备

1. **所需固件**：
   - 内存试跑版：`immortalwrt-zte-zx279133-zte_f7005tv3-initramfs.itb`
   - 正式持久化版：`immortalwrt-zte-zx279133-zte_f7005tv3-squashfs-sysupgrade.bin`
2. **TTL 接线（板子背面二维码上方 4 针焊盘）**：
   - 使用 **`3.3V`** USB-TTL（`115200 8N1`，无流控），**只接 `TX`、`RX`、`GND`，严禁接 `VCC`**；
   - 实测板载 4 针脚位定义：靠板边方框第 1 脚为 `3.3V VCC`（悬空不接），中间两脚为 `TXD` / `RXD`（若收不到字或乱码对调即可），靠橙色贴片电容一侧的第 4 脚为 `GND`。
3. **网线与 TFTP**：
   - 电脑网口直连光猫千兆 LAN 口（先不要插 2.5G 口），网卡配置静态 IP **`192.168.1.100/24`**，开启 TFTP 服务并放行防火墙 **UDP 69** 端口。

---

## 三、刷机步骤（先内存备份，后写闪存与 env）

### 第 1 步：打断 U-Boot 并用 TFTP 内存启动

上电瞬间在串口连续敲回车打断 `bootdelay=1`，进入 `=>` 提示符后先执行（**此时不要运行 `saveenv`**）：

```text
setenv ipaddr 192.168.1.1
setenv serverip 192.168.1.100
tftpboot 0x88000000 immortalwrt-zte-zx279133-zte_f7005tv3-initramfs.itb
bootm 0x88000000#config-1
```

*提示：该版 U-Boot 串口输入缓冲较浅，粘贴过长命令容易丢字，如果回显缺字符建议分短句或放慢粘贴字符间隔。*

### 第 2 步：在内存版核对分区并备份原厂数据

进入 ImmortalWrt 控制台（默认 IP `192.168.1.1`，`root` 无密码）后，先核对分区表：

```bash
cat /proc/mtd
```

确认出现 `mtd0`~`mtd8` 且 `mtd2` (`parameter tags`) 为 `00400000`、`mtd6` (`kernel`) 为 `01000000`、`mtd7` (`ubi`) 为 `0d800000` 后，备份全部只读分区：

```bash
mkdir -p /tmp/bak
for n in 0 1 2 3 4 5 8; do
    dd if=/dev/mtd${n} of=/tmp/bak/mtd${n}.bin bs=131072
done
```

在电脑端用 `scp -O root@192.168.1.1:/tmp/bak/*.bin ./` 拉回存档。如需保留日后退回电信原厂系统的完整固件，可在刷机前顺手再从当前偏移拼出原厂 `kernel1`（48 MiB）：

```bash
dd if=/dev/mtd6 bs=131072 > /tmp/stock_kernel1_48m.bin
dd if=/dev/mtd7 bs=131072 count=256 >> /tmp/stock_kernel1_48m.bin
```

### 第 3 步：格式化 `mtd7` 并刷入正式固件

将 `immortalwrt-zte-zx279133-zte_f7005tv3-squashfs-sysupgrade.bin` 传到光猫 `/tmp/` 后执行：

```bash
ubidetach -m 7 2>/dev/null || true
ubiformat /dev/mtd7 -y
sysupgrade -n /tmp/immortalwrt-zte-zx279133-zte_f7005tv3-squashfs-sysupgrade.bin
```

### 第 4 步：重启瞬间进 U-Boot 保存启动环境变量

`sysupgrade` 完成后会自动重启，立即在串口按键打断回到 U-Boot `=>`，执行并仔细核对回显（确认没有丢字再执行 `saveenv`）：

```text
setenv mtdparts 'mtdparts=spi-nand0:256m@0x0(whole flash),3m@0x0(u-boot),2m@0x300000(others),4m@0x500000(parameter tags),4m@0x900000(wlan),8m@0xd00000(usercfg),2m@0x1500000(dbus),16m@0x1700000(kernel),216m@0x2700000(ubi),1m@0xff00000(bbt_reserved)'
setenv bootcmd 'mtd read kernel 0x88000000; bootm 0x88000000#config-1'
printenv mtdparts bootcmd
mtd list
saveenv
reset
```

执行 `reset` 后机器会自动从闪存加载内核并挂载 `ubi0:rootfs_data`，装回外壳时注意理顺内部尾纤避免压折。

---

## 四、电信 10G-EPON 实机使用注意点

1. **LOID 账号与密码需在 LuCI 手动填写**：`zte-core r36` / `zte-pon-tools r32` 起已统一中兴/创维 `TAGH0201` 标签映射（`2180=PONLOID`、`2181=PONPASSWD`），修复早期版本将 LOID 密码误解析到 `loid` 字段的问题；出于安全策略，ZWRT 默认不会将出厂 LOID/密码自动回填到 UCI，首次上机仍需在 LuCI **PON 设置**页面手动核对并填入自己的 **LOID 账号**与 **LOID 密码**。
2. **切模式后建议重启一次**：将 PON 模式由默认的 `xgpon` 改到 `10gepon_asym`（运营商选 `CTC`）并保存后，建议直接重启一次光猫，让内核冷启动初始化 EPON SerDes 与 `bob_GN28L96_epon.bin` 校准。
3. **纯二层桥接与硬件卸载**：2.5G 口为 `lan1`，千兆口 2~4 为 `lan2`~`lan4`。在 PON 页快速绑定光桥接（例如电信宽带 VLAN `41` untagged 到 `lan1`）并让上游路由器从 `lan1` 拨号，实测可正常激活 NNP 二层桥接硬件卸载。
4. **回退原厂方法**：日后如需退回电信原厂，先恢复 `0x01700000` 起的 48 MiB 原厂 `kernel1`（`mtd0~5` 原本未动无需重写；在 ImmortalWrt 下因 `mtd6` 为 16 MiB，需将 `stock_kernel1_48m.bin` 按前 16 MiB 写回 `mtd6`、后 32 MiB 写回 `mtd7`，或先在 U-Boot 恢复原厂 `mtdparts` 后通过 U-Boot 写入），再到 U-Boot 将 `mtdparts` 恢复原厂定义并执行 `setenv bootcmd zxboot && saveenv`。
