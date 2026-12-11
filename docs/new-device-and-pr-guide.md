# ZWRT `next` 分支（v3.0）新机型适配与 Pull Request 提交标准规范

本文档定义向 ZWRT `next` 分支（**ZWRT Next v3.0**，Linux `7.3.x` + 四分区 `ZFP` 硬件加速架构 + 7 包域解耦用户态）提交 **新机型适配、驱动修复、用户态工具与 LuCI 插件 Pull Request（PR）** 的统一工程标准与验收门禁。

> [!IMPORTANT]
> **提交 PR 前请先阅读本文档全文**。凡违反下述分区保护、文件隔离、补丁 `0-offset` 或微码槽位红线的 PR 将无法直接合入。

---

## 一、PR 准入分级与目标分支规则

1. **目标分支**：所有面向新一代 `ZFP` 架构的功能、修复与新机型 PR 请统一提交至 **`next`** 分支（请勿直接将 `v3.0` 代码混提至旧 `master` 分支）。
2. **三级审核通道（Green / Yellow / Red）**：

| 通道等级 | 涉及目录范围 | 核心准入要求 |
| :--- | :--- | :--- |
| **Green 通道**<br>*（社区新机型独立准入，优先快速合入）* | 新增单板 `.dts`、`image/boards/community/<vendor>_<model>.mk`（可选附 `docs/ttl-flash-<model>.md`、`README.md`） | 构建系统自动通配加载，纯板级适配直接增加 `.dts` + `community/*.mk` 即可；**若同时需补充新外设驱动或通用功能（如新 BOSA 校准、新 PHY / SerDes 参数、通用特性等），允许按通用抽象原则同步新增或扩展公共模块**（建议将通用功能提交与单板提交分拆为独立 commit，严禁写死单板 `board_name` 硬编码）；提供原厂分区与硬件实测采集证据。 |
| **Yellow 通道**<br>*（用户态包与 LuCI 插件）* | `package/zte/*`、`package/fxfall/*`、`feeds/luci/*` | 遵守 `v3.0` 7 包独立职责边界（严禁重新耦合回单体 `zte-core`）；C11 代码开启 `-Wall -Wextra -ffunction-sections -fdata-sections -Wl,--gc-sections` 零警告编译。 |
| **Red 通道**<br>*（内核补丁、公共 `.dtsi`、`ZFP` 微码、`base-files`）* | `target/linux/zte/patches-7.3/*`、`*.dtsi`、`config-7.3`、`target/linux/zte/base-files/*`、`include/*` | 建议先提交 Issue 说明根因；全部内核补丁必须满足干净树 `patch -p1 -F0` **`100% 0-offset / 0-fuzz`**；涉及 PPU 微码必须通过四分区 `ZFP` 约束与全机型回归自检。 |

---

## 二、新机型适配前必采的 10 项原厂硬件真值

**严禁未采集原厂信息就跨机型盲抄 `mtdparts`、GPIO 或 BOSA 参数**（不同批次/运营商同外观机型的 `parameter tags` 分区大小、光路 I2C 总线、2.5G PHY 地址常有差异，盲抄极易损坏出厂光校准数据）。动手编写 `.dts` 前，请通过 TTL 串口或原厂 Shell 完整采集并留存以下 10 项真值：

1. **SoC 代际与 `product_vid`**：
   - 区分 `ZX279133`（双核 Cortex-A53）与 `ZX279132`（四核 Cortex-A53，需 64-bit FIT `fit-64bit` 与 Zone E1 SPR 清零序言）；
   - 记录原厂 `/proc/cmdline`、`dmesg | grep -i vid` 或 `/proc/device-tree/soc/bdinfo@0` 中的 `board_info_id`（`vid`）与 `board_info_name`。
2. **内存容量与 EL3 `secmon` 预留**：
   - 检查原厂 `/proc/cmdline`（如 `mem=512M`、`patch=9ff70000`）与 `/proc/iomem`；若存在 `patch=9ff70000`，必须在 `reserved-memory` 声明 `secmon_reserved: buffer@9ff70000`（`0x90000` 字节，`no-map`）。
3. **闪存控制器与完整分区表（最高红线）**：
   - 记录原厂 `cat /proc/mtd` 每一分区的精确起始偏移与长度、SPI-NAND（`&spifc`）还是并行 NAND（`&nand`）、擦除块大小；
   - **特别核对 `parameter tags` 是 `2 MiB`（`0x200000`）还是 `4 MiB`（`0x400000`，如电信版 `F7005TV3`），以及闪存末尾是否预留 `1 MiB` `bbt_reserved`**。所有原厂引导、校准与配置分区（`u-boot`/`boot`、`others`、`parameter tags`、`GN25L95_datas`、`wlan`、`usercfg`、`middle`/`middleware`、`dbus`、`bbt_reserved`）必须原样标注 `read-only;`！
4. **U-Boot 引导机制与 FIT 配置名**：
   - 在 U-Boot 下执行 `printenv` 与 `iminfo`，确认原厂采用 `zxboot`（`0x99999999` 头部包装 `kernel1` 纯 FIT 槽，配置名如 `conf@00080002` / `conf@133` / `conf@00180491`）还是标准裸 FIT `kernel` 分区（`config-1` 或 `conf@132SG`）。
5. **2.5G 网口硬件拓扑二分**：
   - **架构 A（SoC `XMAC1` / `UNI SerDes` 直连 2.5G PHY）**：如 `F7005MV3/TV3`、`SG350H`、`SK-D840N`、`G7615`——直接绑定 `&nppt { label = "lan1"; phy-handle = <&phy2g5>; };`；
   - **架构 B（`ZX279201` 伴随交换桥经 `SSP0` + `10GBASE-R` `UNI57` 承载 2.5G 口）**：如 `G7615AV5`、`G7615V2`、`F7615UV3b`、`G7715V5`——需声明 `&ssp0 { zx279201: ethernet-switch@0 ... }` 与 `&nppt { label = "eth0"; zte,companion-port; zte,companion-lan = <&zx201_lan>; phy-mode = "10gbase-r"; ... }`（自动激活 `zfp-x2g5` 硬件卸载）；
   - 通过 U-Boot `mii info` / `45read` 或原厂日志确认 2.5G PHY 型号（`RTL8221B`、`RTL8226B`、`YT8821`、`GPY211C` 等）、所在 MDIO 总线（`&mdio0` 或 `&mdio1`）、PHY 地址及复位 GPIO（`reset-gpios`）。
6. **1G 千兆网口映射**：
   - 确认内置 `ZX279051` GE PHY（`port@0..3`）与外壳丝印 `LAN1..LAN4` 的对应关系，在 `&direct_ge_ports` 中仅启用真实引出的物理端口并设置 `label = "lanX"`。
7. **PON 光口总线、Pad 驱动与 BOSA 校准源**：
   - 确认光模块 DDM `0x50/0x51` 所在的软件/硬件 I2C 引脚（`&pon_i2c` `scl-gpios` / `sda-gpios`）、原厂 `S45BSP_power_and_driver_cap` 对应 `vid` 的 `&pinctrl { zte,pad-cfg = <...>; }`、激光器供电/关断引脚 `&pon_port { txp-gpios = <...>; }` 极性，以及 BOSA 型号（`GN28L95/96/97`、`UX3360/61` 或 EEPROM 自加载）和校准文件所在分区。
8. **Wi-Fi 无线芯片与校准数据**：
   - **无 Wi-Fi 机型**：不启用 `&pcie0/1` 与 `&woe`（`next` v3.0 自动识别为 `0-WOE`，黄金槽与扩展槽 WOE 区 100% 保持 `IDLE`）；
   - **MT7916 Wi-Fi 6 机型**：预留 `32 MiB` `woe_ddr_reserved: buffer@93000000` 并启用 `&pcie0/1`、`&msi0/1`、`&woe`（16B 描述符，**切勿**设置 `zte,woe-ext-desc-32b`），镜像包选装原生 `kmod-mt7915e` + `kmod-mt7916-firmware` + `wpad-openssl` + `zte-wlan-caldata`；
   - **QCN9224 Wi-Fi 7 机型**：在 `&woe` / `&nppt` 按规范声明 `zte,woe-ext-desc-32b`（激活 `zfp-woe-qca` 32B 描述符互斥覆盖区）与 `kmod-ath12k`。
9. **USB 控制器状态（关联 `zfp-usb` 槽位门控）**：
   - `next` v3.0 会根据设备树中是否存在 `status = "okay"` 的 xHCI 节点动态决定是否装载 `zfp-usb` 微码。**无物理 USB 接口的机型必须在 `.dts` 中显式将 `&usb2` 与 `&usb3` 设为 `status = "disabled"`**，避免白占指令槽。
10. **前面板 LED 与按键 GPIO**：
    - 区分 GPIO 直驱（`compatible = "gpio-leds"`）与串行移位寄存器（`compatible = "zte,zx279133-led-sr"`）；尚未在实机逐一点亮核实的候选引脚必须在注释中明确标注 `Candidate`，严禁伪造“已实机验证”注释。

---

## 三、`next` 分支新机型通配准入与通用功能扩展写法

构建系统对 `target/linux/zte/files/arch/arm64/boot/dts/zte/*.dts` 与 `target/linux/zte/image/boards/community/*.mk` 采用自动通配加载：常规纯板级适配直接增加这两个独立文件即可生效，无需触碰 `image/Config.in` 或共享 `.mk`。若新机型同时涉及新型外设或通用功能提交（例如新增 BOSA 光芯片校准、新型 2.5G PHY / PON SerDes 参数、通用驱动或用户态功能增强），**允许按通用硬件抽象与设备树属性驱动原则同步新增或扩展公共模块**（建议将“通用功能/驱动提交”与“新机型板级提交”分拆为独立 commit）。

### 3.1 `next` v3.0 去型号化标准节点速查（严禁使用旧名）

`next` 分支已彻底清除早期围绕单一机型命名的 `sg351` 共用前缀，编写新 `.dts` 与脚本时请严格使用右侧新规范名：

| 废弃旧写法（严禁在新 PR 中出现） | `next` v3.0 标准写法 | 说明 |
| :--- | :--- | :--- |
| `&sg351_ge` / `"zte,zx279133-sg351-ge-ports"` | **`&direct_ge_ports`** | 公共 `.dtsi` 已统一提供，驱动为 `zx279133-ge.ko` |
| `"zte,zx279133-sg351-pon"` | **`&pon_port`**（`"zte,zx279133-pon"` / `"zte,zx279132-pon"`） | 继承自 `zx27913{3,2}-xgpon-onu.dtsi` |
| 在 `02_network` / `01_leds` 中加 `case "$board"` | 在 `.dts` 端口写 **`label = "lanX"`**、在 `aliases` 绑 `led-*` | `02_network` 与 `zte-wan-ports` 全自动按 DT 发现拓扑 |
| 将 `.dts` 塞进 `target/linux/zte/patches-7.3/*.patch` | 直接新建 **`target/linux/zte/files/arch/arm64/boot/dts/zte/<soc>-<vendor>-<model>.dts`** | `dts/zte/Makefile` 自动通配编译，零冲突 |
| 修改 `image/Config.in` 或往 `pon-onus.mk` 堆砌社区机型 | 直接新建 **`target/linux/zte/image/boards/community/<vendor>_<model>.mk`** | `image/Makefile` 自动 `-include` 加载，零公共文件冲突 |

### 3.2 文件 1：标准设备树模板（`target/linux/zte/files/arch/arm64/boot/dts/zte/zx279133-<vendor>-<model>.dts`）

以下为 **直连 2.5G + 3×1G 无 Wi-Fi 光猫** 最小标准骨架（若为 `ZX279201` 伴随桥 + `MT7916` Wi-Fi 6 主网关，请直接参考同目录下已实测通过的 `zx279133-zte-g7615av5.dts` 增补 `woe_ddr_reserved @ 0x93000000`、`&ssp0`/`zx279201` 与 `&pcie`/`&woe` 节点）：

```dts
// SPDX-License-Identifier: GPL-2.0-only OR BSD-2-Clause
/dts-v1/;

#include <dt-bindings/input/input.h>
#include <dt-bindings/leds/common.h>
#include "zx279133-xgpon-onu.dtsi"

/ {
	model = "Vendor ModelName";
	compatible = "vendor,modelname", "zte,zx279133";

	aliases {
		led-boot = &led_power;
		led-failsafe = &led_power;
		led-running = &led_power;
		led-upgrade = &led_power;
	};

	reserved-memory {
		/* 若原厂 cmdline 含 patch=9ff70000 则必须保留；se-ddr @ 0x91000000 已由公共 dtsi 统一预留 */
		secmon_reserved: buffer@9ff70000 {
			reg = <0x0 0x9ff70000 0x0 0x00090000>;
			no-map;
		};
	};

	soc {
		bdinfo@0 {
			compatible = "zxic,zx279133-board", "zxic,zx-board";
			board_info_id = <0x00>; /* 替换为实机原厂 vid */
			board_info_name = "MODEL", "V1.0";
		};
	};

	leds {
		compatible = "gpio-leds";

		led_power: led-power {
			function = LED_FUNCTION_POWER;
			color = <LED_COLOR_ID_GREEN>;
			gpios = <&gpio2 6 GPIO_ACTIVE_LOW>;
			default-state = "on";
		};
	};

	keys {
		compatible = "gpio-keys";

		button-reset {
			label = "reset";
			gpios = <&gpio0 4 GPIO_ACTIVE_LOW>;
			linux,code = <KEY_RESTART>;
			debounce-interval = <60>;
		};
	};
};

&pinctrl {
	/* 填入原厂 S45BSP_power_and_driver_cap 对应本机 vid 的 pad 配置 */
	zte,pad-cfg = <0x6c 0x228a2890>;
};

&pon_i2c {
	scl-gpios = <&gpio0 9 (GPIO_ACTIVE_HIGH | GPIO_OPEN_DRAIN)>;
	sda-gpios = <&gpio0 10 (GPIO_ACTIVE_HIGH | GPIO_OPEN_DRAIN)>;
};

/* 无物理 USB 口时必须显式禁用，释放 zfp-usb 指令槽 */
&usb2 { status = "disabled"; };
&usb3 { status = "disabled"; };

&mdio0 {
	reset-gpios = <&gpio0 8 GPIO_ACTIVE_LOW>;
	reset-delay-us = <50000>;
	reset-post-delay-us = <300000>;

	phy2g5: ethernet-phy@1 {
		compatible = "ethernet-phy-ieee802.3-c45";
		reg = <0x1>;
	};
};

&mdio1 { status = "disabled"; };

&nppt {
	label = "lan1";
	phy-handle = <&phy2g5>;
};

&direct_ge_ports {
	port@1 { label = "lan2"; };
	port@2 { label = "lan3"; };
	port@3 { label = "lan4"; };
};

&pon_port {
	txp-gpios = <&gpio2 2 GPIO_ACTIVE_LOW>;
};

&spifc {
	status = "okay";

	flash@0 {
		compatible = "spi-nand";
		reg = <0>;
		partitions-only;
		spi-max-frequency = <50000000>;

		partitions {
			compatible = "fixed-partitions";
			#address-cells = <1>;
			#size-cells = <1>;

			/* 所有原厂引导、光校准、无线校准分区必须严格按实机 /proc/mtd 偏移标注 read-only! */
			partition@0 {
				label = "u-boot";
				reg = <0x00000000 0x00300000>;
				read-only;
			};
			/* ... 按实机 /proc/mtd 补齐全部只读分区 ... */
		};
	};
};
```

### 3.3 文件 2：独立镜像配置模板（`target/linux/zte/image/boards/community/<vendor>_<model>.mk`）

请按原厂 U-Boot 引导方案选择对应基类模板：

| 原厂引导与分区特征 | 继承基类 | 关键参数要求 |
| :--- | :--- | :--- |
| **原厂 `zxboot` `kernel1` 纯 FIT 槽 + 共享 `linux,ubi`**（免改 U-Boot `env`，如 `SG350H` / `SK-D840N` / `HX5`） | `$(Device/zte-xgpon-onu-zxboot-ubi)` | 指定实机 `DEVICE_DTS_CONFIG`（如 `conf@133`）与匹配的槽大小 |
| **裸 FIT `kernel` 分区 + 共享 `linux,ubi`**（如 `F7005MV3/TV3` / `G7615AV5` / `G7615V2`） | `$(Device/zte-xgpon-onu-nand-ubi)` | 显式设置 `KERNEL_SIZE`（如 `16384k`），`ubi` 分区必带 `compatible = "linux,ubi"` |
| **`ZX279132` 四核光猫**（如 `G7615`） | `$(Device/zte-xgpon-onu-nand-ubi)` | 必须将 `fit` 替换为 **`fit-64bit`**（满足 132 U-Boot 2-cell 64-bit 地址读取） |
| **尚未完成实机闪存持久化与 `sysupgrade` 验证的新机型首版 PR** | 上述对应基类 + **`IMAGES :=`** | **强制清空 `IMAGES :=`（仅产出 `initramfs.itb` 内存引导包）**，并将全部闪存分区设为 `read-only;` |

示例 `target/linux/zte/image/boards/community/vendor_modelname.mk`：

```makefile
# SPDX-License-Identifier: GPL-2.0-only

define Device/vendor_modelname
  $(Device/zte-xgpon-onu-nand-ubi)
  DEVICE_VENDOR := Vendor
  DEVICE_MODEL := ModelName
  DEVICE_DTS := zx279133-vendor-modelname
  KERNEL_SIZE := 16384k
  SUPPORTED_DEVICES += vendor,modelname
  # 若带 MT7916 Wi-Fi 6，追加原生 mt76 组件：
  # DEVICE_PACKAGES += kmod-mt7915e kmod-mt7916-firmware wpad-openssl zte-wlan-caldata
  # 若尚未在真机完成闪存刷写与回退验证，首版 PR 必须取消 sysupgrade.bin 产出：
  # IMAGES :=
endef
TARGET_DEVICES += vendor_modelname
```

---

## 四、用户态软件包、内核补丁与 `ZFP` 微码 PR 规范

1. **用户态 7 包解耦架构边界**：
   - `next` v3.0 已将用户态拆分为 `zte-core`（`libztecore.a` SDK + `execv` 兼容壳 + `zwrt-ppu-selftest`）、`zte-client-limits`、`zte-wan-ports`、`npu-qos`、`sqm-npu-policy`（`sqm-npu-autorate` 守护与 5 编译单元 `sqm-npu-ctl` 分离）、`zte-pon-tools`（`zte-pond`、`zte-ponctl`、`zte-pon-calibrate` 三进程分离）、`zte-fwslot`。
   - 修改对应功能时请直接在所属独立包内开发，**严禁跨包 `$(CP)` 拷贝源码或把业务代码重新塞回 `zte-core`**；热路径短命令与常驻守护（`zte-wan-ports`、`zte-client-limits`、`npu-qos`、`sqm-npu-autorate`、`zte-fwslot`）严禁引入不必要的大型外部动态库依赖。
2. **多厂商 2.5G PHY 与 PON SerDes HAL 扩展规范**：
   - 新增伴随桥或直连 2.5G PHY 适配应优先复用标准 Linux `phylib/phylink`（在 `mutex_lock(&phydev->lock)` 保护下访问），或在 `zx279201.c` 的 OUI 分发表中按芯片 ID 隔离扩展，严禁在公共路径无条件裸写单一厂商私有 MMD 寄存器；
   - 新增 PON SerDes 参数表请统一登记在声明式物理层文件 `zx279133-pon-serdes.c` 中，保持与 `zx279133-pon.c` 协议状态机解耦。
3. **内核补丁 `100% 0-offset / 0-fuzz` 铁律**：
   - `target/linux/zte/patches-7.3/` 下的所有补丁在执行 `make target/linux/{clean,prepare} QUILT=` 时必须 **零 offset、零 fuzz、零 warning**（`patch -p1 -F0` 一次全过）；严禁手改补丁行却不修正 `@@ -a,b +c,d @@` 计数头。
4. **`ZFP` 四分区 PPU 微码开发硬性约束**：
   - 所有自定义加速模块统一采用 `ZFP_*` / `zfp-*` 语义化命名（严禁再新增 `D-23`、`D-24` 等数字代号）；
   - **Zone G（`PC 5272..8191`）黄金槽准入铁律**：**唯有被 13-bit `CBR`/`BREG`（主操作码 `0x0290`、`0x0298`、`0x0690`、`0x0698`）直接作为跳转目标的基本块才允许放入 Zone G**；凡可通过 16-bit `0x0108 BR/JMP`、`0x0110 CALL` 或 14-bit `SPA PORT_FLOW/PKT_TYPE` 到达的代码一律放入 **Zone E1（`8192..10799`）** 或 **Zone E2（`10800..12207`）**；
   - **流水线与寄存器安全**：每条 `LD_PKT` 读取报文头指令与其消费指令之间必须保证至少 **1 个硬件周期隔离（`NOP` 或无关指令）**；在原厂 `0x0110 CALL` 子程序上下文内（如 `PC 1893`、`PC 2216` 钩子链）严禁在未保存 `SPR[1]` 的情况下嵌套使用 `CALL`；所有新增区间边界必须补齐编译期 `static_assert`（4-word 对齐、零重叠、`< 8192` / `< 12208` 边界），且未启用状态下必须保持 100% `IDLE`（`0x0018000000000040ULL`）。

---

## 五、PR 一票否决红线（9 条硬性禁忌）

出现以下任一情况的 PR 将被直接退回修改：

1. **擦写、缩减或移除 `read-only` 原厂引导/光校准/无线校准分区**，或未经实机 `/proc/mtd` 核实盲抄其他机型的 `parameter tags` 偏移。
2. **未在真机验证闪存持久化与救砖回退路径，就在首版新机型 PR 中开放 `squashfs-sysupgrade.bin` 产出**（未验证前必须设 `IMAGES :=` 仅生成 `initramfs.itb`）。
3. **将 `.dts` / `.dtsi` 写入 `patches-7.3/*.patch`**，或为单个社区机型在 `02_network`、`01_leds`、`image/Config.in` 中硬编码单板分支（通用功能扩展请通过设备树属性或通用模块实现）。
4. **重新引入已废弃的 `sg351-ge` / `zte,zx279133-sg351-*` 共用命名**，或在 C 驱动中写 `of_machine_is_compatible("vendor,specific-board")` 硬编码特判。
5. **向 `target/linux/zte` 的 `FEATURES` 添加 `ubifs`**（会导致多机型 NAND `min I/O unit` 构建崩溃；动态 UBI 统一通过 `sysupgrade-tar` 处理）。
6. **内核补丁存在 `offset` 或 `fuzz`**（`patch -p1 -F0` 失败），或编译产生新的 `-Wall` / `-Werror` 警告。
7. **把无需 13-bit `CBR` 直跳的微码塞进 `< 8192` 黄金槽**，或未禁用无 USB 单板的 `&usb2/&usb3` 导致微码槽位浪费。
8. **在仓库中提交 `.config`、`*.defconfig`、临时日志、编译产物、密钥文件，或提交未脱敏的个人光猫 SN / LOID / 宽带密码 / MAC / 原厂固件二进制镜像**。
9. **引入任何闭源二进制 `.ko`（如旧 `mt_wifi`）、代码混淆、加密诊断包或反逆向宏**（ZWRT 坚持 100% 纯净开源可审计路线）。

---

## 六、提交 PR 前必跑验收门禁与 PR 描述模板

### 6.1 本地编译与补丁零偏移自检命令

提交前请在本地至少执行以下门禁并确认零报错：

```bash
# 1. 生成目标新机型的最小 3 行 .config
cat > .config <<'EOF'
CONFIG_TARGET_zte=y
CONFIG_TARGET_zte_zx279133=y
CONFIG_TARGET_zte_zx279133_DEVICE_<vendor>_<model>=y
EOF
make defconfig

# 2. 验证全量内核补丁栈 100% 0-offset / 0-fuzz 干净展开
make target/linux/clean
make target/linux/prepare QUILT= V=s 2>&1 | tee /tmp/prepare.log
grep -E "offset|fuzz|FAILED" /tmp/prepare.log && echo "FAIL: patch offset/fuzz!" || echo "PASS: 100% 0-offset"

# 3. 验证 Linux 7.3.x 内核、新机型 DTB 与关联模块编译零错误
make target/linux/compile -j$(nproc) V=s

# 4. 若修改了用户态包，验证对应包干净重编通过
make package/zte/zte-core/{clean,compile} package/zte/zte-pon-tools/{clean,compile} -j$(nproc) V=s

# 5. 提交前务必清理本地 .config，确保 git status 干净且不包含未跟踪杂项
git status
```

### 6.2 实机 `zwrt-ppu-selftest` 必跑自检（有真机 PR 必附）

将编译产出的 `*-initramfs.itb`（通过 U-Boot TFTP 内存引导）或 `*-squashfs-sysupgrade.bin` 在真机启动后，SSH 登录执行内置的一站式硬件加速自检工具：

```bash
# 完整执行 9 大 ZFP 加速域自检（含流表/BMU 零泄漏探测与 zfp-sqm 无损热切换自检）
zwrt-ppu-selftest --all

# 导出结构化单行 JSON 汇总（贴入 PR 描述；与 --all 组合获取全量探测结果）
zwrt-ppu-selftest --all --json
```

确认输出中 **`FAIL=0`**（本机不存在的硬件如非 PON 机型的 `zfp-omci`、无 Wi-Fi 机型的 `0-WOE` 会自动校验 0 槽占用或标记 `SKIP`）。

### 6.3 标准 Commit 与 PR 描述模板

Commit 标题建议采用清晰模块前缀，例如：
- 新机型适配：`zte: add support for <Vendor> <Model>`
- 内核驱动修复：`zte: zx279133: <concise root-cause summary>`
- PON 工具优化：`zte-pon-tools: <concise summary>`

发起 Pull Request 时，请在正文中附上以下核对信息：

```markdown
## 变更概述
- 变更类型：[ ] 新机型适配 (Green) / [ ] 用户态与 LuCI (Yellow) / [ ] 内核与 ZFP 微码 (Red)
- 目标机型 / 涉及模块：

## 原厂硬件真值采集（新机型 PR 必填，请注意脱敏 SN/MAC/LOID）
- SoC / RAM / Flash 型号与容量：
- 原厂 `cat /proc/mtd` 完整分区表：
- 2.5G / 1G 网口拓扑与 MDIO PHY ID（直连 `nppt` 或 `ZX279201` `UNI57`）：
- 光模块 BOSA 型号、I2C 引脚与 `txp-gpios` 极性：
- Wi-Fi / USB 硬件状态：

## 本地与实机验收核对清单
- [ ] 已完整阅读 `docs/new-device-and-pr-guide.md`，无任何硬编码与分区红线违例
- [ ] `make target/linux/{clean,prepare} QUILT=` 补丁栈 100% `0-offset / 0-fuzz`
- [ ] 目标机型内核、DTB 与固件镜像编译通过（未验证写闪存前已设 `IMAGES :=` 仅生成 `initramfs.itb`）
- [ ] 已脱敏所有个人隐私数据（SN / LOID / MAC / 密码），未提交 `.config` 或二进制杂项

### 实机验证输出（请粘贴代码块）
1. `cat /etc/os-release` 与 `cat /proc/mtd`：
2. `zwrt-ppu-selftest --all` 与 `zwrt-ppu-selftest --all --json` 输出：
3. （PON / Wi-Fi 机型选附）`zte-ponctl status`、`zte-ponctl ddm` 或 `/sys/kernel/debug/zx279133-wifi/status`：
```
