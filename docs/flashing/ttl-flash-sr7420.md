# ZTE ZXSLC SR7420（问天 BE7200 MAX）刷机与 TTL 说明

- **适用机型**：ZTE ZXSLC SR7420（问天 BE7200 MAX，`compatible = "zte,zx279133-sr7420", "zte,zx279133"`）
- **Target Profile**：`zte_zxslc-sr7420`
- **适配基线**：ZWRT `nnp`（NNP 开源微码栈 + 7 包解耦用户态；社区机型通配加载）
- **验证状态**：v4.0 历史回归（启动、warm reboot、10G SFP+ 建链与 iperf3 吞吐、RTL8372N DSA、ath12k 双频/MLO 热切换、overlay 持久化、LED/按键驱动、CPU 频率调节、T1 trial 时序、U-Boot 白名单、坏内核 bootfail 3 次回退与 A CLI `fw_flashing` 恢复、`zwrt-ppu-selftest --all` FAIL=0）；合并上游 `next`（Linux 7.3.9 / backports 6.18.67）后已复测启动、warm reboot、trial、10G carrier、双频 AP/MLO、selftest、LED 与 overlay；iperf3 吞吐、CPU 调频、坏内核回退等沿用合并前 v4.0 实测记录。WiFi 客户端吞吐与 2.5G 对端吞吐未测
- **硬件规格**：`ZX279133`（2× Cortex-A53 + 8 核 NPU）、1 GiB DDR、256 MiB SPI-NAND（Winbond W25N02KV）、`RTL8372N` 4× 2.5G RJ45（面板 `LAN3/LAN2/LAN1/WAN`；DSA `lan1`~`lan3` + `wan`）+ 1× 10G SFP+（`eth4`，`XMAC1` 10GBASE-R，作为 LAN）+ 2× Qualcomm QCN6224 Wi-Fi 7（`ath12k` 识别为 QCN9274 hw2.0）+ USB 3.0；前面板红/白状态灯、3 块 RGB 灯板（`PY32F030` MCU @ i2c0 `0x38`）与 reset / WPS 按键
- **引导 / 分区特点**：原厂双槽（A/B 各 80 MiB，固件版本头固定在 `slot + 0x43E0000`），`cspboot`/U-Boot 按版本头 `serial` 选槽；**ZWRT 安装在 B 槽，A 槽保留原厂固件作为回退槽**；镜像内嵌 patched8 U-Boot（必须在白名单内）

> [!NOTE]
> **v4.0 适配结构**：本机型通过社区通配准入接入，板级只新增单板设备树 `target/linux/zte/files/arch/arm64/boot/dts/zte/zx279133-zte-sr7420.dts` 与 `target/linux/zte/image/boards/community/zte_sr7420.mk`；镜像由 `target/linux/zte/mkfw/sr7420-mkfw.py` 打包，**不需要**回改 `image/Config.in` 或向 `routers.mk` 堆砌单板定义。用户态遵循 v4.0 的 7 包解耦边界：双槽写入与管理由 `zte-fwslot` 原生 ELF 负责，本机型不新增机型专属包/LuCI（LED 走标准 Linux LED 子系统，MLO 走标准 `wireless` UCI），不向 `zte-core` 塞回业务代码。内核改动按 v4.0 规则归口折叠回既有宿主补丁（旧基线的 740–754 号段在 v4.0 已被占用，不再沿用）；独立新增的 **`236-of-fdt-zxic-bootargs.patch`**（每机 cmdline）和 **`437-leds-zx279133-ledboard.patch`**（RGB 灯板驱动）使用 v4.0 当前空闲号段。

> [!CAUTION]
> 本机型**不能使用原厂 Web 管理后台上传自制固件**：原厂固件在“完整性校验”阶段就会报 **“完整性校验失败”**（好包/坏包结果相同，且不写任何槽位）。首次从原厂刷入 ZWRT 必须使用原厂命令行 `/bin/fw_flashing -f`，详见下文。

---

## 一、固件产物

| 产物（`bin/targets/zte/zx279133/`） | 说明 |
| :--- | :--- |
| `zwrt-zte-zx279133-zte_zxslc-sr7420-squashfs-sysupgrade.bin` | **正式刷写包**，原厂 vendor 格式（约 68 MiB：外层 magic + 512 B 版本头 + patched U-Boot + 加密 FIT 内核 + SquashFS，按槽大小填充）。**原厂 A 槽 `fw_flashing -f` 可装，ZWRT 内 `sysupgrade` / LuCI 可装。** |
| `zwrt-zte-zx279133-zte_zxslc-sr7420-initramfs.itb` | 内存运行版（可选，按需在 `Target Images` 勾选 ramdisk 生成），供开发调试；不写入闪存。本机型已验证的安装/升级流程均使用上面的 `squashfs-sysupgrade.bin`，不依赖 TFTP。 |

> [!NOTE]
> 包体本身已包含 U-Boot（写入槽起始 `0x000000`），版本头 `0x98` 记录其 CRC32，`cspboot`/刷写器都会校验。**不要单独刷写或替换 U-Boot**，详见 §六。镜像由 `target/linux/zte/mkfw/sr7420-mkfw.py` 生成，目标机型由 `community/zte_sr7420.mk` 自动加载。

---

## 二、从原厂 A 槽刷到 ZWRT（首次，命令行）

### 2.1 前置条件与注意事项

- **原厂登录方式**：原厂系统提供 telnet（23 端口，`root` 用户），请优先使用 LAN 口或 SFP+ 口连接。串口（`ttyAMA0`，`115200 8N1`，`3.3V`）可用于观察 bootROM / U-Boot / 内核日志；原厂系统 cmdline 带 `serial=close`，运行时通常不会出现串口 shell。
- **原厂 BusyBox 精简**：没有 `head` / `tail` / `dd` / `sort` / `du` 等命令，但具备 `hexdump` / `wget` / `tftp` / `fw_flashing`。请勿套用其他机型或通用 Linux 的 `dd` / `mtd` 命令。
- **存放位置**：原厂 `/tmp` 仅 20 MB，`/var` 为 87 MB tmpfs，68 MB 的固件包请放在 **`/var/tmp/`**（重启后清空）。
- **原厂 Web 不可用**：原厂 Web 管理后台上传 ZWRT 包会报“完整性校验失败”，不写槽；原厂 Web 上传接口没有槽位参数，`fw_flashing` 同样没有选槽参数，恒写非活动槽（A 运行时即 B 槽）。
- **U-Boot 白名单**：打包器与 `zte-fwslot check` 都要求镜像内嵌 U-Boot 的 CRC 为已知可用版本（`patched7` / `patched8`），非白名单 U-Boot 会被拒绝；这是为了防止“包内自洽但 U-Boot 本身有问题”导致刷完起不来。
- **外部打包文件（项目非开箱即用）**：仓库不包含 `sr7420-uboot.bin` / `sr7420-header.bin`；构建前必须自行准备并校验 SHA256：`sr7420-header.bin` `761b54a24178986ab8a84d26ea11e65caa0425da8023dd03bed4a997623c83d3`；`sr7420-uboot.bin`（patched8）`7210909f446a72b5644ada338a3f6fa8d879dda8db357cdf91d20bf08fca4797`。获取地址与构建方法见 [`sr7420.md`](sr7420.md)“一·补”节；通过 `SR7420_UBOOT_BIN` / `SR7420_HEADER_BIN` 传入，缺失时自动跳过 `sysupgrade.bin` 产出。
- **网络与默认管理地址**：原厂地址以设备当前配置为准；ZWRT 默认使用标准路由模式：面板 WAN 口（DSA `wan`）运行 `network.wan`（DHCP + `wan6`），`br-lan` 包含 `eth4`（10G SFP+ LAN）与 `lan1`–`lan3`（Wi-Fi AP 起来后也会加入 `br-lan`），LAN 为 `192.168.1.1/24` 并启用 DHCP 服务器，默认管理地址为 `http://192.168.1.1`。旧 AP/桥接默认且 LAN 地址已自定义的安装保持原样。LuCI 默认 `root` 空密码可直接登录；dropbear SSH 会拒绝空密码登录，远程 SSH 前需先通过串口 console 或 LuCI 设置 root 密码（或预置 `/etc/dropbear/authorized_keys`）。
- **默认无线配置**：v4.0 的 `wifi-scripts` 会按频段生成默认 SSID `ZWRT-2G` / `ZWRT-5G`（默认不预置 WPA 密钥，请首次登录 LuCI 后立即设置加密）；MLO 默认关闭，通过标准 `wireless` UCI 的 `mlo` 选项开启并 `wifi reload`。
- 下文统一使用 `192.168.1.x` 示例（电脑 `192.168.1.100`、设备 `192.168.1.1`），操作时请替换为设备实际地址。

### 2.2 操作步骤

1. **在电脑上准备下载服务**：把 `zwrt-zte-zx279133-zte_zxslc-sr7420-squashfs-sysupgrade.bin` 放入 HTTP 或 TFTP 服务目录（示例：`http://192.168.1.100/`）。
2. **登录原厂命令行**：

   ```sh
   telnet <设备地址>
   # root 登录后先核对分区（原厂编号与 ZWRT 不同，只用于确认）
   cat /proc/mtd
   ```

3. **把固件下载到 `/var/tmp/`**（`/var/tmp` 重启会清空，属正常）：

   ```sh
   wget http://192.168.1.100/zwrt-zte-zx279133-zte_zxslc-sr7420-squashfs-sysupgrade.bin -O /var/tmp/fw.img
   # 或使用 TFTP：
   # tftp -g -r zwrt-zte-zx279133-zte_zxslc-sr7420-squashfs-sysupgrade.bin 192.168.1.100
   # mv <下载到的文件> /var/tmp/fw.img
   ```

   下载后可用 `ls -l /var/tmp/fw.img` 确认大小与编译产物一致。

4. **写入非活动槽（B 槽）**：

   ```sh
   /bin/fw_flashing -f /var/tmp/fw.img
   ```

   成功日志关键行（示例）：

   ```text
   g_upgrade_startaddr=0x5800000
   WriteVersion head success!
   CheckFile success! Check fw_header success!
   ==========fw_flashing success==========
   ```

   - 只有看到 **`fw_flashing success`** 才可继续；若打印 `fw_flashing error`，不要重启。
   - 已知偶发 NAND 回读校验失败：`CheckFile readbuf != flashbuf ... Check vmlinuz kernel failed`。**用同一条命令重试即可**（失败那次可能把 B 槽版本头的 `serial` 写成较小值，属安全方向，下次仍会选 A 槽启动）。
   - 不要尝试指定槽位或写 A 槽：`fw_flashing -f` 固定写非活动槽。

5. **重启进入 ZWRT**：

   ```sh
   reboot
   ```

   - 重启后 U-Boot 按版本头 `serial` 选槽，应选择 B 槽（`serial` 已由 `fw_flashing` 设为最大+1）；可留意串口日志 `System will boot from 1`、`verify uboot success!!`、`verify kernel success!!`、`verify fs success!!`。
   - 若串口停在 bootROM 的 `pll init`（热重启偶发，见 §六），直接断电冷启动即可，不会损失已写入的槽。

6. **等待首次启动完成（约 1 分钟）**：
   - 从原厂 A 槽用 `fw_flashing -f` 写入的是原厂 vendor 包，版本头默认**不带 trial 标记**，因此这一次启动通常**不会**出现 trial 倒计时；但系统完整启动仍需约 1 分钟。**首次启动期间不要反复断电或复位**：连续 3 次启动失败后，第 4 次上电会被 U-Boot 的 `bootfail` 计数强制切回 A 槽（见 §五）。
   - 若本次是用 `sysupgrade`/LuCI 写入（或使用带 trial 标记的包），则首次启动为 **trial boot**：串口会先打印 `trial boot of slot 1: serial X -> Y ...` / `trial boot armed - do not reset` / `trial boot in progress; confirming in 5s`，约 **60 秒**后出现 `boot confirmed: slot 1 serial Y -> Z, trial marker cleared`。**在出现 `boot confirmed` 之前千万不要断电或复位**，否则下次启动会回退到 A 槽原厂固件。
   - 确认完成前 SSH 与串口 console 都不可用（`zte-fwslot-boot` 在 `START=18`，早于 dropbear `S19`）；确认后串口 console 可直接以 `root` 登录，SSH 需先设置 root 密码或预置公钥（见 2.1）。

7. **首次启动后核对**（在 ZWRT 内）：

   ```sh
   zte-fwslot info                         # 两槽版本/serial/运行槽/trial 状态（-j 为 JSON）
   fw_printenv bootfail bootbser           # 正常应为 bootfail=0
   devmem 0x10e10208 32                    # 应为 0x131（每次启动由 sr7420-rstctrl 写入）
   ```

   此时系统已在 B 槽 ZWRT，A 槽仍保留原厂固件，可随时按 §五回退。

---

## 三、分区布局与防变砖红线（务必先看）

### 3.1 分区表（ZWRT DTS 标签）

> 原厂系统的 `/proc/mtd` 编号与 ZWRT 不同（原厂多一个 `whole flash` 项，且 `rootfs1`/`rootfs2` 与槽区间重叠；编号整体后移）；以下为 ZWRT 下的 MTD 编号/标签，**不要跨系统混用编号**。

| MTD | 标签 | 起始偏移 | 大小 | 属性与说明 |
| :--- | :--- | :--- | :--- | :--- |
| `mtd0` | `bootloader` | `0x000000` | `1 MiB` | **RO，严禁擦写**（U-Boot 位于起始；`0x80000` 起为 U-Boot 环境变量区，`fw_env.config` 实际使用前 128 KiB） |
| `mtd1` | `tags` | `0x100000` | `1 MiB` | **RO，严禁擦写**（原厂 MAC / SN / 型号等 TLV 参数） |
| `mtd2` | `wifi` | `0x200000` | `2 MiB` | **RO，严禁擦写**（原厂 Wi-Fi 校准 / BDF 数据） |
| `mtd3` | `usercfg` | `0x400000` | `2 MiB` | **RO，严禁擦写** |
| `mtd4` | `defcfg` | `0x600000` | `2 MiB` | **RO，严禁擦写** |
| `mtd5` | `firmware-slot1` | `0x800000` | `80 MiB` | 可写，**A 槽**：原厂固件，保留作回退槽（版本头 `@0x4BE0000`） |
| `mtd6` | `firmware-slot2` | `0x5800000` | `80 MiB` | 可写，**B 槽**：ZWRT（版本头 `@0x9BE0000`） |
| `mtd7` | `rootfs` | `0x6800000` | `0x33E0000` | RO，B 槽内的 SquashFS 根文件系统（映射区间与 `firmware-slot2` 重叠，不要写入） |
| `mtd8` | `DPIPlugin` | `0xB500000` | `3 MiB` | RO，原厂插件区（未使用） |
| `mtd9` | `status` | `0xBA00000` | `5 MiB` | RO，原厂状态区（未使用） |
| `mtd10` | `Plugin` | `0xC000000` | `64 MiB` | 可写，**OpenWrt overlay**（JFFS2，使用 `Plugin/.owrt`；复用 SR1010 的 shared-overlay 机制） |
| `mtd11` | `u-boot-env` | `0x80000` | `0x20000` | 可写，U-Boot 环境变量（与 `bootloader` 的 env 子区重叠，为 `bootfail`/`bootbser` 计数所必需；`fw_env.config` 仅读写其中前 128 KiB；置于 MTD 表末尾，避免改变前面各分区编号） |

### 3.2 防变砖红线

- **严禁擦写**：`bootloader`（`mtd0`，含 U-Boot 与 U-Boot env）、`tags`、`wifi`、`usercfg`、`defcfg`、`DPIPlugin`、`status` 及 `rootfs`（`mtd7`）。不要用 `mtd erase/write`、`nand erase` 或 `dd` 之类的命令手工操作这些分区。
- **不要覆盖 A 槽**：`firmware-slot1`（`mtd5`）保留原厂固件，是本机型最可靠的恢复手段。本机型已验证的升级只写当前（B）槽；原厂侧工具也只会写非活动槽（B）。不要在 ZWRT 内把 A 槽当作升级目标或手工擦写 A 槽版本头/固件体。
- **`Plugin` 只是 overlay**：配置持久化在 `Plugin/.owrt`（`upperdir=/overlay/.owrt/upper`），不是固件槽；不要把固件包、A/B 槽镜像或大文件写入 `Plugin`/`DPIPlugin`。
- **版本头固定在槽末尾**：A 槽 `0x4BE0000`（= `0x800000 + 0x43E0000`）、B 槽 `0x9BE0000`（= `0x5800000 + 0x43E0000`）。`cspboot` 不会扫描查找版本头，`serial`/各 CRC 就在这 512 B 里；手工改写极易导致槽被判定无效或启动失败。槽切换请使用 `zte-fwslot switch` / `switch-a` / `switch-b`、LuCI“系统 → 固件槽位”页面，或按本文档重刷。
- **不要随意动 U-Boot**：镜像内嵌 U-Boot 必须来自白名单（`patched7`/`patched8`）；U-Boot 的 CRC 写在版本头 `0x98`，由打包器/`fw_flashing`/`zte-fwslot` 维护。单独替换 U-Boot 或手工改 `0x98` 会破坏 `cspboot` 的跳过逻辑。
- **刷写过程中不要断电/复位**：`sysupgrade`（`zte-fwslot flash-current`）会**先擦除当前槽版本头**，再写固件体，最后写回版本头并读回校验；中途断电会让 B 槽变为无效，bootloader 会回退到 A 槽原厂（不会变砖）。`fw_flashing -f` 同理，务必等 `fw_flashing success` 后再 `reboot`。
- **首次启动别急着断电**：见 §二 2.2 第 6 步与 §五；trial 确认前复位、或 `bootfail` 连续计数到 3 次，都会自动回退到 A 槽。

> [!TIP]
> **备份建议**：第一次进入 ZWRT 后，建议把原厂只读分区（`mtd0`~`mtd4`）和 A 槽（`mtd5`，80 MiB）读回电脑留存，作为最坏情况下的恢复材料（例如通过 SSH 读取对应 `/dev/mtdX` 或 `mtdblockX` 并传回电脑）。A 槽本身不会被 ZWRT 升级改写，是日常最快的恢复手段。

---

## 四、在 ZWRT 内升级

### 4.1 命令行

```sh
wget http://192.168.1.100/zwrt-zte-zx279133-zte_zxslc-sr7420-squashfs-sysupgrade.bin -O /tmp/fw.img
sysupgrade /tmp/fw.img
```

> 建议**不要**追加 `-n`：本机型的配置位于 `Plugin` 分区的共享 overlay，`sysupgrade` 默认保留配置；只有确实需要干净重装时才使用 `-n`。

### 4.2 LuCI

使用 LuCI **系统 → 备份与升级**（或 **系统 → 固件槽位** 页面查看/切换槽位）上传同一个 `squashfs-sysupgrade.bin`，并保持“保留配置”。LuCI 上传与命令行走同一条 `sysupgrade` 流程（`validate_firmware_image` → `sysupgrade`），旧基线上实测行为一致。

### 4.3 升级流程与校验

- 两种入口都会进入 `platform_check_image` → `zte-fwslot check`：校验外层 magic、512 B 版本头 CRC、**U-Boot CRC（`0x98`）与白名单**、内核/根文件系统 CRC、产品名/板型等；任何一项不符都拒绝升级、不写槽。
- 与 SR1010/原厂工具“写非活动槽”不同，**SR7420 的 `sysupgrade` 会就地重写当前（B）槽**；`zte-fwslot` 会先擦除版本头（当前槽从这一刻视为无效），再写固件体，最后写回版本头并读回校验。
- 写入成功后版本头会带上 `trial` 标记：重启后首次启动为 trial boot（合并上游后实测约 52.7–53.2 秒完成 `boot confirmed`）；确认前复位/断电会回退 A 槽（见 §五）。
- 升级不会清空 `Plugin` 分区（`platform.sh` 不重置 overlay）；因为根文件系统变化，overlay 的兼容/救援逻辑由 fstools 处理。

---

## 五、A/B 回退与恢复

### 5.1 选槽规则

- `cspboot`/U-Boot 校验各槽版本头中的 U-Boot、内核、根文件系统 CRC；一个槽有效才会被选中。
- 两个槽都有效时，选 **版本头 `serial`（`0x1F4`）较大的槽**；`serial` 相等时选 **A 槽（槽 0）**。`serial` 由 `fw_flashing`（写非活动槽时设为最大+1）或 `zte-fwslot`（写入/确认时调整）维护。
- 常见日志：`System will boot from 0/1`、`verify uboot success!!`、`verify kernel success!!`、`verify fs success!!`、`pdt_getimg select = 0, serial0=..., serial1=...`。

### 5.2 Trial boot（T1，覆盖 preinit 及早期用户态失败）

- `sysupgrade`/LuCI 写入（`zte-fwslot flash-current`）会在槽头写入 `trial` 标记；也可用 `zte-fwslot trial on|off` 手工测试（仅 SR7420 支持）。
- 启动早期 `preinit` 钩子（`65_zte_fwslot_trial`）在挂载根文件系统前把运行槽的 `serial` 降到另一槽之下，并打印：
  `trial boot of slot 1: serial X -> Y; a reset before 'zte-fwslot boot-ok' starts slot 0` / `trial boot armed - do not reset the board`。
  此时若复位/断电，下次启动直接回退到 A 槽原厂固件。
- rcS 阶段 `zte-fwslot-boot`（`START=18`，早于 dropbear）等待 5 秒后执行 `zte-fwslot boot-ok`：确认槽可启动后将 `serial` 提升为最大+1、清除 trial 标记，并打印：
  `boot confirmed: slot 1 serial Y -> Z, trial marker cleared`。
- 合并上游后实测从内核启动到 `boot confirmed` 约 **53 秒**（trial 警告约 28 s、S18 约 48–50 s）；**确认完成前不要断电/复位**，SSH 与串口交互 shell 只在确认后才可用。
- 说明：**T1 只在“固件头带 trial 标记”时生效**。原厂 A 槽 `fw_flashing -f` 写入的包默认不带该标记，因此那一次启动通常是正常启动（无 trial 倒计时）；但内核起不来的情况仍由 5.3 的 U-Boot 级回退覆盖。

### 5.3 U-Boot 级回退（`bootfail` 计数，覆盖内核都起不来的情况）

- 镜像内嵌 **patched8** U-Boot 在选槽后（`select=1` 启动 B 槽时）会读取环境变量 `bootbser` 并与 B 槽版本头 `serial` 比较：
  - `bootbser` 与当前 B 槽 `serial` 不一致（刚换过 B 镜像）→ 写入 `bootbser=<B serial>`、`bootfail=1` 并 `saveenv`，正常启动 B；
  - 一致 → `bootfail<3` 则加 1 并 `saveenv`；
  - `bootfail>=3` 且 A 槽有效（`serial != 0`）→ **强制 `select=0` 启动 A 槽原厂固件**，并保持该状态（sticky，不再累加）。
- ZWRT 每次正常启动都会在 `/etc/init.d/sr7420-rstctrl`（`START=10`）中执行 `fw_setenv bootfail 0` 清零；因此只要系统能进入用户态，计数就会复位。重新刷写 B 槽会改变其 `serial`，也会自动重置计数。
- 实测坏内核（FIT 翻转 1 字节）：U-Boot `bootm` 报 `Bad hash value ... can't get kernel image` 并停在 `=>` 提示符；**该路径下看门狗不会自动复位**，每次失败都需要一次**断电冷启动**。累计过程：`bootfail` 1 → 2 → 3，**第 4 次上电** `select=0` 强制启动 A 槽（旧基线实测）；v4.0 复测同样在第 4 次冷启回退 A 槽。
- 坏内核/回退路径实测汇总（v4.0 已复测 B 槽 CLI 坏内核路径；A 槽 CLI 恢复写回 B 已实测，LuCI 上传路径沿用旧基线实测）：

| 写入路径 | 写入目标 | 坏内核时的行为 |
| :--- | :--- | :--- |
| B 槽命令行 `sysupgrade` | 当前槽 B | v4.0 实测：`bootfail` 1→2→3（每次冷启）→ 第 4 次强制 A 原厂 ✅ |
| B 槽 LuCI 上传 | 当前槽 B | 同上 ✅ |
| A 槽命令行 `fw_flashing -f` | 非活动槽 B | v4.0 实测：A 原厂 `fw_flashing success` 写回 B，重启后 B 正常启动并保留 overlay 配置 ✅ |
| A 槽 Web 上传 | —（完整性校验失败，未写槽） | 不适用，不会破坏任何槽 |

### 5.4 恢复步骤

1. **回退到 A 槽原厂后**：登录原厂 telnet，按 §二 2.2 重新下载固件到 `/var/tmp/` 并执行 `/bin/fw_flashing -f /var/tmp/fw.img`、确认 `fw_flashing success` 后 `reboot`。写入 B 槽会设置新的 `serial` 并重置 `bootfail`，随后重新进入 ZWRT。
2. **trial 未确认导致回退 A 槽**：同样按上条重新写入 B 槽；重新刷写会覆盖 trial 标记。
3. **U-Boot 环境修复（可选，需串口）**：上电瞬间连按回车进入 U-Boot 命令行，可手动清除计数并重新启动：

   ```text
   setenv bootfail 0
   saveenv
   cspstart
   ```

   注意：U-Boot 环境位于 `bootloader` 分区内的 `0x80000`；不要手工擦写该区域，只用 `setenv/saveenv` 或 Linux 侧 `fw_setenv`。
4. **日常槽状态查看**：在 ZWRT 内执行 `zte-fwslot info`（或 `info -j`）；LuCI 中也有 **系统 → 固件槽位** 页面（`luci-app-zte-fwslot`，v4.0 中该页面由 `luci-app-zte-fwslot` 与 `luci-i18n-zte-fwslot-zh-cn` 提供，同时适配 SR1010 与 SR7420）。切换槽位会先校验目标槽是否可启动，并将新 `serial` 写入版本头；从原厂 A 槽返回 B 槽的已验证方法仍是重新 `fw_flashing -f`。

---

## 六、U-Boot 版本、白名单与 warm reboot 修复

### 6.1 U-Boot 版本与白名单

| U-Boot | 版本头 CRC32（`0x98`） | 状态 |
| :--- | :--- | :--- |
| 原厂 U-Boot | `0xb36e3701` | **不可用于 ZWRT 包**（缺少加载堆、控制台、看门狗等补丁，也不在白名单内） |
| patched7 | `0xd8af8fc0` | 上一版已知可用（仓库未随附；需在外部保留备份，当前不用于打包） |
| patched8 | `0x3c693052` | **当前发布版**（在 patched7 基础上增加 `bootfail`/`bootbser` 回退 hook） |

- patched 版相对原厂 U-Boot 的主要修复：扩大内核加载临时缓冲区（修复原厂 8 MiB 堆导致的 `malloc tmp_kernel failed`）、修复控制台 bootargs（`console=ttyAMA0`）、启动看门狗、放宽 `bootm` 加载大小限制；patched8 增加 `bootfail` 计数与强制 A 槽 hook。
- 白名单需要**同步维护三处**：打包器（`target/linux/zte/mkfw/sr7420-mkfw.py` 的 `ALLOWED_UBOOT`）、刷写工具（`package/zte/zte-fwslot/src/zte-fwslot.c` 的 `uboot_ok[]`）以及本文档的版本表。新增 U-Boot 版本必须同步三处并重新做坏内核回退验证；仅开发调试时可用环境变量临时绕过白名单，**不要带入发布包**。
- **回退到 patched7**：从外部备份取得 patched7 镜像，替换发布使用的 U-Boot 并重新打包即可（patched7 在白名单内）；不要单独刷写 U-Boot。保留 patched7 备份的原因：若 U-Boot 自身出现缺陷，版本头里的 `uboot_crc` 与包内 U-Boot 一致，`cspboot` 的 CRC 校验不会拒绝它。
- 安全边界：`cspboot` 每次启动校验版本头 `0x98` 与实际 U-Boot 的 CRC32；不一致则跳过该槽换另一槽。打包器会把 CRC 写一致，因此**刷写入口的白名单**是防止错误 U-Boot 进入设备的最后一道关。

### 6.2 warm reboot 卡 `pll init` 的修复

- 现象：热重启（`reboot`）偶发卡在 bootROM 的 `pll init`（轮询 PLL lock 位），只能断电冷启动恢复。
- 根因：U-Boot 的 PSCI `SYSTEM_RESET` 处理会写 `0x10e10208 |= 1`；若 bit0 原为 0（冷启动默认 `0x30`），`0→1` 边沿会复位 PLL 域，下一次 bootROM 卡在 `pll init`。把 `0x10e10208` 写成 `0x131`（bit0/bit8 已置）后该写入成为 no-op，热重启正常。
- 修复：ZWRT 的 `/etc/init.d/sr7420-rstctrl`（`START=10`）每次启动都写 `devmem 0x10e10208 32 0x131`（并清 `bootfail`）；v4.0 实测冷启/连续 `reboot` 后值均为 `0x131`，warm reboot 正常。
- 串口维护提示：若任何阶段看到启动停在 `pll init`，断电冷启即可恢复；不要反复热复位。

---

## 七、串口参数与常见问题

| 项目 | 说明 |
| :--- | :--- |
| **串口参数** | `115200 8N1`，流控 `None`，`3.3V`（仅接 `TX`/`RX`/`GND`，**严禁接 VCC**），控制台 `ttyAMA0` |
| **U-Boot 控制台** | 上电瞬间在串口连按回车可进入 U-Boot 命令行；`bootdelay` 很短 |
| **原厂系统串口** | 原厂 cmdline 带 `serial=close`，运行时通常无串口 shell（可看日志） |
| **ZWRT 串口** | trial 确认完成后才提供 root shell（`ttyAMA0`）；确认前看不到登录提示属正常 |
| **常见问题：`fw_flashing` 读回失败** | 重试同一条命令；失败那次不会破坏 A 槽，也不会让 B 槽变有效 |
| **常见问题：重启卡 `pll init`** | 断电冷启动；ZWRT 每次启动写 `0x10e10208=0x131` 已规避 |
| **常见问题：启动后回退原厂 A 槽** | 检查是否在 trial 确认前断电/复位，或 B 槽内核连续启动失败触发 `bootfail≥3`；按 §5.4 重新写入 B 槽 |
| **常见问题：`sysupgrade` 提示 U-Boot 不在白名单** | 说明包内嵌 U-Boot 不是 `patched7`/`patched8`；请使用官方构建产物，不要关闭白名单 |

---

## 八、已知限制与注意事项

1. **原厂 Web 不能刷自制包**：上传 `squashfs-sysupgrade.bin` 会报“完整性校验失败”，不写任何槽；首次安装必须使用原厂命令行 `fw_flashing -f`。原厂 Web/命令行都不支持指定槽位（固定写非活动槽）。
2. **U-Boot 必须为 patched 白名单版本**：原厂 U-Boot 无法引导 ZWRT 包；U-Boot 随包写入槽起始，更新 U-Boot 需同步白名单三处并重测回退。U-Boot 自身损坏时 `cspboot` 仅比对版本头 `0x98` CRC，不能自动识别“CRC 一致但 U-Boot 有缺陷”，务必在外部保留 patched7 备份并先离线验证。
3. **U-Boot 级回退依赖冷启动**：坏内核时 U-Boot 停在 `=>`，看门狗在该路径不复位，3 次失败需要 3 次断电冷启，第 4 次上电才强制 A 槽；`bootfail` 达到阈值后保持 sticky，直到重刷 B 槽（`serial` 改变）或手工清除 `bootfail`。
4. **Trial 确认窗口**：`sysupgrade` 写入后的 trial 窗口约 53 秒（`boot confirmed` 之前）；确认后系统不再触发 T1 回退——之后的用户态/网络故障不会自动切槽，但内核起不来仍由 `bootfail` 兜底。`fw_flashing -f` 写入的包默认不带 trial 标记。
5. **A 槽长期保留原厂**：日常升级只重写 B 槽；若需要重新原厂→ZWRT，走 §二 的流程即可。请勿手工覆盖 A 槽或版本头。
6. **2.5G 电口**：4×2.5G RJ45（RTL8372N DSA：3 LAN + 1 WAN）已完成驱动、端口映射与桥接验证，但有限测试中没有 2.5G 对端，**尚未做 2.5G 线速/吞吐实测**（v4.0 记录为 1G 对端链路与 10G SFP+ 对测；2.5G 对端吞吐待补测）。
7. **10G 吞吐受 CPU 限制**：10G SFP+ 链路已实测 `10Gbps/Full`；v4.0 iperf3 实测单流 1.11 Gbps、4 流 1.60 Gbps、反向 4 流 2.22 Gbps（旧基线 1.39/1.82/1.58 Gbps），瓶颈在 CPU 终结而非链路；开启 NPU 硬件加速的转发路径需结合具体业务另行评估。
8. **双卡均 Gen3**：`pcie0`（5G）与 `pcie1`（2.4G）均使用 Gen3；早期的 `pcie1` Gen2 限制源自对 WMI unified ready 超时的误判，实际是单 MAC AMSS 固件与默认 dual-MAC WMI 端点配置不匹配，已由 `qcom,ath12k-single-mac` 将 WMI 端点上限设为 1 解决，实测双卡 Gen3 正常。
9. **MLO 为 hostapd 级开关**：默认普通双频 WiFi（v4.0 默认 SSID 为 `ZWRT-2G` / `ZWRT-5G`，请自行设置加密）；通过标准 `wireless` UCI 给 AP 设置 `option mlo=1` 并 `wifi reload`（数秒生效，无需重启）建立 `ap-mld0`/`ap-mld1`，改回 `0` 回退普通双频；`iw dev` 可查看 `ap-mld*`。驱动级回退（回到双 wiphy）不支持热切换，需改设备树/驱动后重刷。
10. **LED 与网口状态**：前面板红/白状态灯走标准 `gpio-leds`，可由原生 LuCI LED 配置管理；RGB MCU 由 437 驱动暴露标准 multicolor LED，原厂场景动画暂未适配标准 LED 框架（见待办）；4×2.5G RJ45 与 SFP+ 网口 LED 仍依赖硬件默认行为。
11. **Wi-Fi 依赖外部固件/板级数据**：`ath12k` 使用 `ath12k-firmware-qcn9274` 与按原厂 BDF 生成的 `board-2.bin`（两张卡分别为 2.4G/5G 分配 board-id）；原厂 `wifi` 分区只读保留为校准来源，v4.0 的 ath12k 校准提取 hotplug 在 `wlan` 标签缺失时回退查找 `wifi` 标签（SR7420 原厂标签为 `wifi`）。升级内核/backports/firmware 后需回归双频与 MLO（v4.0 双频/MLO 已验证）。
12. **WOE/32B 描述符**：本机型在设备树中启用 `&woe`（`woe_ddr_reserved` @ `0x93000000`，32 MiB）、在 `&nppt` 声明 `zte,woe-ext-desc-32b`、在主卡（`pcie0`，5G 卡）节点声明 `zte,woe-offload`（WOE 池单所有者，`pcie1` 不声明）；实测主卡 `pcie0` 占用 WOE 池、`zwrt-ppu-selftest --all` 通过（未做吞吐对比）。
13. **v4.0 回归状态**：启动与 warm reboot、10G SFP+ 建链与 iperf3 吞吐（单流 1.11G/4 流 1.60G/反向 2.22G）、RTL8372N DSA 端口、`ath12k` 双频/MLO 热切换、`Plugin/.owrt` 持久化、LED 与按键驱动、CPU 频率调节（`schedutil`，500 MHz–1.3 GHz OPP）、T1 trial 时序、U-Boot 白名单、坏内核 `bootfail` 3 次回退、A 原厂 `fw_flashing -f` 写回 B 及 `zwrt-ppu-selftest --all`（PASS=8/FAIL=0/SKIP=1）已在 v4.0 实机验证；WiFi 客户端吞吐与 2.5G 对端吞吐未测。

---

## 九、常用验证命令（ZWRT 内）

```sh
cat /etc/os-release
cat /proc/mtd                               # 分区表（mtd0..mtd11）
zte-fwslot info [-j]                        # 两槽版本/serial/运行槽/trial
fw_printenv bootfail bootbser               # 启动计数与上次 B serial
devmem 0x10e10208 32                        # 0x131
iw dev                                      # WiFi 接口
cat /proc/net/dev                           # 有线/无线接口
zwrt-ppu-selftest --all                    # NNP 一站式硬件自检（FAIL=0 为通过）
zwrt-ppu-selftest --all --json             # 结构化 JSON 汇总
```

---

**相关文档**：[机型简介](sr7420.md) · [文档总览](README.md)
