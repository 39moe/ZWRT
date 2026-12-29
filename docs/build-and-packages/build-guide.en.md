# ZWRT Standard Build Guide (ImmortalWrt 25.12 / Linux 7.3.10)

[简体中文](build-guide.md) | **English** · [Back to Project Root](../../README.en.md) · [Documentation](../README.en.md)

ZWRT follows the standard ImmortalWrt build layout with **zero custom wrapper scripts and zero non-standard `*.defconfig` files**. All supported board profiles build directly via `make menuconfig` or a minimal 3-line `.config` (note that the `nnp` branch remains in testing status; clone `next` for daily production use).

---

## 1. Host Prerequisites (Debian / Ubuntu Linux)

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

> **ARM64 Linux Host Note** (e.g., Debian Trixie `arm64` / Apple Silicon containers): Omit the four x86 32-bit multilib packages: `gcc-multilib`, `g++-multilib`, `lib32gcc-s1`, and `libc6-dev-i386`.

---

## 2. Clone Repository & Install Feeds

```bash
# Clone the active NNP testing branch (use -b next for the stable mainline)
git clone -b nnp https://github.com/fxfall/ZWRT.git
cd ZWRT

./scripts/feeds update -a
./scripts/feeds install -a
```

---

## 3. Select Target Board & Build

### 3.1 Three Target Families

| Target System | Subtarget | `.config` Symbol Pattern | Covered SoCs & Boards |
| :--- | :--- | :--- | :--- |
| **`ZTE SoCs`** | **`ZX279133 based boards`** | `CONFIG_TARGET_zte_zx279133_DEVICE_<slug>=y` | All NPU-accelerated **`ZX279133` (dual-core A53)** and **`ZX279132` (quad-core A53)** routers & PON ONUs (33 physical boards / 57 `.mk` profiles including `-nowifi` variants) |
| **`ZTE ZX279131`** | **`Generic ZX279131 boards`** | `CONFIG_TARGET_zx279131_generic_DEVICE_<slug>=y` | Standalone **`ZX279131`** PP/SW + TC flower hardware-offloaded PON ONUs (`ruijie_t60g`) |
| **`ZTE ZX279128`** | **`Generic ZX279128 boards`** | `CONFIG_TARGET_zx279128_generic_DEVICE_<slug>=y` | Standalone **`ZX279128S`** (ARMv7 dual-core A9) PPE + TC flower hardware-offloaded gateways (`zte_zxhn-z500`) |

### 3.2 Option A: Interactive `make menuconfig` (Recommended)

```bash
make menuconfig
# Select Target System -> Subtarget -> Target Profile
# Optionally select built-in LuCI apps (see packages-matrix.en.md)

make download -j$(nproc)
make -j$(nproc)
```

### 3.3 Option B: Minimal 3-Line `.config` Fast Single-Board Build

**Example 1: `ZX279133` / `ZX279132` Board (`star_sg350h`)**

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

> Replace `star_sg350h` with any profile slug listed in the root [`README.en.md`](../../README.en.md). Firmware images are emitted under `bin/targets/zte/zx279133/`.

**Example 2: `ZX279131` Board (`ruijie_t60g`)**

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

> Firmware images are emitted under `bin/targets/zx279131/generic/`.

---

## 4. Board-Specific Build Notes

1. **`ZTE ZXSLC SR7420` External Packaging Blobs**:
   - The repository does not bundle `sr7420-uboot.bin` (patched8) or `sr7420-header.bin`. When neither environment variable is set, the build automatically skips emitting `squashfs-sysupgrade.bin` so multi-profile/CI builds succeed cleanly.
   - To emit a flashable `squashfs-sysupgrade.bin`, verify the SHA256 hashes documented in [`../flashing/sr7420.md`](../flashing/sr7420.md) / [`../flashing/ttl-flash-sr7420.md`](../flashing/ttl-flash-sr7420.md) and pass:
     ```bash
     SR7420_UBOOT_BIN=/path/to/sr7420-uboot.bin \
     SR7420_HEADER_BIN=/path/to/sr7420-header.bin \
     make -j$(nproc)
     ```
2. **`Skyworth SK-D849N CU` Optional MT7916 Wi-Fi 6 Stack**:
   - PCIe RC, `32 MiB woe_ddr_reserved`, and the read-only `"wlan"` calibration partition are already wired in DTS. To bundle the `mt76` Wi-Fi 6 stack, append to `.config` and run `make defconfig`:
     ```text
     CONFIG_PACKAGE_kmod-mt7915e=y
     CONFIG_PACKAGE_kmod-mt7916-firmware=y
     CONFIG_PACKAGE_wpad-openssl=y
     CONFIG_PACKAGE_zte-wlan-caldata=y
     ```
3. **`IMAGES :=` RAM-Boot-Only Profiles**:
   - `star_sg659hz`, `zte_g100s-17n3`, `zte_g7611v2`, and `ruijie_t60g` intentionally set `IMAGES :=` until persistent flash/rollback and `zwrt-ppu-selftest` hardware verification are reported. Emitting **only `*-initramfs.itb`** on these profiles is expected by design.
   - The [DCMG150](../flashing/ttl-flash-dcmg150.md) profile builds both `*-initramfs.itb` and `*-squashfs-sysupgrade.bin` for the 185 MiB UBI layout. Do not upgrade from the old layout starting at `0x04c00000`.
