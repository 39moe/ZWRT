# ZWRT 标准编译指南（ImmortalWrt 25.12 / Linux 7.3.10）

**简体中文** | [English](build-guide.en.md) · [返回项目首页](../../README.md) · [文档目录](../README.md)

ZWRT 严格遵循标准 ImmortalWrt 目录与构建规范，**无需任何外部构建包装脚本或私有 `*.defconfig`**，直接通过 `make menuconfig` 或 3 行最小 `.config` 即可编译全部支持机型（当前 `nnp` 分支仍处于测试状态，日常稳定使用请克隆 `next` 分支）。

---

## 一、宿主机环境准备（Debian / Ubuntu Linux）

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

> **ARM64 Linux 宿主机提示**（如 Debian Trixie `arm64` / Apple Silicon 容器）：可省略 `gcc-multilib`、`g++-multilib`、`lib32gcc-s1`、`libc6-dev-i386` 四个 x86 32 位交叉兼容包。

---

## 二、克隆仓库并安装 Feeds

```bash
# 克隆当前 NNP 测试分支（如需日常稳定主线，请将 -b nnp 改为 -b next）
git clone -b nnp https://github.com/fxfall/ZWRT.git
cd ZWRT

./scripts/feeds update -a
./scripts/feeds install -a
```

---

## 三、选择机型并编译

### 1. 三大 Target 架构说明

| Target System | Subtarget | 对应 `.config` 前缀 | 适用 SoC 与机型范围 |
| :--- | :--- | :--- | :--- |
| **`ZTE SoCs`** | **`ZX279133 based boards`** | `CONFIG_TARGET_zte_zx279133_DEVICE_<slug>=y` | **`ZX279133`（双核 A53）** 与 **`ZX279132`（四核 A53）** 全部 NPU 硬件加速路由与光猫（33 款实体硬件 / 57 个 `.mk` Profile，含 `-nowifi` 变体） |
| **`ZTE ZX279131`** | **`Generic ZX279131 boards`** | `CONFIG_TARGET_zx279131_generic_DEVICE_<slug>=y` | **`ZX279131`** 独立 PP/SW + TC flower 硬件流卸载光猫（如 `ruijie_t60g`） |
| **`ZTE ZX279128`** | **`Generic ZX279128 boards`** | `CONFIG_TARGET_zx279128_generic_DEVICE_<slug>=y` | **`ZX279128S`**（ARMv7 双核 A9）独立 PPE + TC flower 硬件流卸载路由器（如 `zte_zxhn-z500`） |

### 2. 方式 A：交互式 `make menuconfig`（推荐）

```bash
make menuconfig
# 选择对应 Target System -> Subtarget -> Target Profile
# 按需在 LuCI -> Applications 中勾选可选插件（见 packages-matrix.md）

make download -j$(nproc)
make -j$(nproc)
```

### 3. 方式 B：3 行最小 `.config` 快速单板构建

**示例 1：`ZX279133` / `ZX279132` 主线机型（以 `star_sg350h` 为例）**

```bash
cat > .config <<'EOF'
CONFIG_TARGET_zte=y
CONFIG_TARGET_zte_zx279133=y
CONFIG_TARGET_zte_zx279133_DEVICE_star_sg350h=y
EOF
make defconfig
make download -j$(nproc)
make -j$(nproc)
```

> 可将 `star_sg350h` 替换为任一已入库 Profile（完整列表见主 [`README.md`](../../README.md) 机型总表）；构建产物输出至 `bin/targets/zte/zx279133/`。

**示例 2：`ZX279131` 架构机型（`ruijie_t60g`）**

```bash
cat > .config <<'EOF'
CONFIG_TARGET_zx279131=y
CONFIG_TARGET_zx279131_generic=y
CONFIG_TARGET_zx279131_generic_DEVICE_ruijie_t60g=y
EOF
make defconfig
make download -j$(nproc)
make -j$(nproc)
```

> 构建产物输出至 `bin/targets/zx279131/generic/`。

---

## 四、特殊机型构建说明

1. **`ZTE ZXSLC SR7420`（问天 BE7200 MAX）外部二进制传入**：
   - 仓库不随附 `sr7420-uboot.bin`（patched8）与 `sr7420-header.bin`。未传入两个环境变量时，构建会自动跳过生成 `squashfs-sysupgrade.bin`（避免破坏多机型 / CI 构建）。
   - 生成可刷写固件包时，请先按 [`../flashing/sr7420.md`](../flashing/sr7420.md) 与 [`../flashing/ttl-flash-sr7420.md`](../flashing/ttl-flash-sr7420.md) 校验两个文件的 SHA256，再执行：
     ```bash
     SR7420_UBOOT_BIN=/path/to/sr7420-uboot.bin \
     SR7420_HEADER_BIN=/path/to/sr7420-header.bin \
     make -j$(nproc)
     ```
2. **`Skyworth SK-D849N CU` 按需开启 MT7916 Wi-Fi 6**：
   - 该机型底层已预留 PCIe RC、`32 MiB woe_ddr_reserved` 与只读 `"wlan"` 分区，若本机配备 MT7916 无线子卡，可在 `.config` 追加以下配置后执行 `make defconfig`：
     ```text
     CONFIG_PACKAGE_kmod-mt7915e=y
     CONFIG_PACKAGE_kmod-mt7916-firmware=y
     CONFIG_PACKAGE_wpad-openssl=y
     CONFIG_PACKAGE_zte-wlan-caldata=y
     ```
3. **`IMAGES :=` 仅内存版机型说明**：
   - `star_sg659hz`、`zte_g100s-17n3`、`zte_g7611v2` 及 `ruijie_t60g` 因尚待完成实机持久化升级、回退及 `zwrt-ppu-selftest` 闭环验收，`.mk` 中显式设置了 `IMAGES :=`，默认编译**仅输出 `*-initramfs.itb` 内存引导包**（不生成 `squashfs-sysupgrade.bin` 属正常设计）。
   - [DCMG150](../flashing/ttl-flash-dcmg150.md) 的 185 MiB UBI 方案同时生成 `*-initramfs.itb` 和 `*-squashfs-sysupgrade.bin`。禁止从第二段起于 `0x04c00000` 的旧布局直接升级。
