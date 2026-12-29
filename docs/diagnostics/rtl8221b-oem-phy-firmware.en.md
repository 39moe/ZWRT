# RTL8221B-VB-CG Optional OEM PHY Firmware Extraction & Deployment

[简体中文](rtl8221b-oem-phy-firmware.md) | **English** · [Back to Docs Index](../README.en.md)

ZTE ZX279132 / ZX279133 boards equipped with an external Realtek **RTL8221B-VB-CG** (C45 PMAPMD PHY ID `0x001cc849`) 2.5GBASE-T PHY (such as F7005TV3) hard-reset the PHY via GPIO on boot, leaving its internal SRAM at bare ROM defaults (`31.0x801e == 0x0006`). When linked at 2.5GBASE-T against NICs such as Intel I225-V / I226-V, bare ROM defaults may exhibit intermittent copper link flapping (see Issue `#600`).

To keep proprietary vendor register tables out of the kernel tree while preserving plug-and-play behavior, ZWRT loads an optional external firmware file on demand via `request_firmware_direct()` in `realtek_main.c`:

- **Deployment path**: `/lib/firmware/zte/rtl8221b-vb-cg-patch.bin`
- **Strict gating**: Only attempted on `zte,zx279132` / `zte,zx279133` machines, non-Gen1 C45 `RTL8221B-VB-CG` (`0x001cc849`), when the current `31.0x801e` SRAM version is `< 0x0018`.
- **Silent fallback**: If the file is absent, the driver silently falls back to ROM defaults with zero warning spam and no interface bring-up delay.

---

## 1. Extracting the Firmware from Your OEM Module

Extract `rlt8226b.ko` from your own device's stock firmware backup (typically inside the OEM SquashFS rootfs in `kernel1` / `rootfs`), then convert it using the standalone Python 3 tool in this repository:

```bash
python3 target/linux/zte/tools/extract-rtl8221b-oem-patch.py \
  /path/to/oem/rlt8226b.ko \
  -o rtl8221b-vb-cg-patch.bin
```

Example output (ZTE F7005TV3 `V4.3.0P1N11` OEM `rlt8226b.ko`):

```text
OK: rtl8221b-vb-cg-patch.bin (4076 bytes) | phy_id=0x001cc849 patch_ver=0x0018 key=0x3701 stage1=634 stage2=302 post_mmd31=75 post_mmd30=1 crc32=0xf0a36ad2
```

To verify an existing firmware blob:

```bash
python3 target/linux/zte/tools/extract-rtl8221b-oem-patch.py --verify rtl8221b-vb-cg-patch.bin
```

> [!NOTE]
> The generated blob uses a 28-byte little-endian header (`RZTP` magic, format version `1`, target PHY ID `0x001cc849`, target patch version, section entry counts, and payload IEEE CRC32). The kernel verifies the header, exact bounds, and CRC32 before entering PHY Patch RAM mode.

---

## 2. Deploying on ZWRT & Preserving Across Sysupgrade

1. Copy the firmware to `/lib/firmware/zte/rtl8221b-vb-cg-patch.bin`:

```bash
ssh root@192.168.1.1 "mkdir -p /lib/firmware/zte"
scp rtl8221b-vb-cg-patch.bin root@192.168.1.1:/lib/firmware/zte/rtl8221b-vb-cg-patch.bin
ssh root@192.168.1.1 "chmod 0644 /lib/firmware/zte/rtl8221b-vb-cg-patch.bin"
```

2. Persist the file across `sysupgrade`:

```bash
grep -qxF '/lib/firmware/zte/rtl8221b-vb-cg-patch.bin' /etc/sysupgrade.conf || \
  echo '/lib/firmware/zte/rtl8221b-vb-cg-patch.bin' >> /etc/sysupgrade.conf
```

3. Reboot (or cycle `ip link set lan1 down && ip link set lan1 up`) so `rtl822x_zte_config_init()` loads the patch.

---

## 3. Verification

### Kernel Log

```bash
dmesg | grep -i "RTL8221B OEM PHY patch"
```

Expected log line:

```text
RTL8221B-VB-CG 2.5Gbps PHY ...: ZTE RTL8221B OEM PHY patch 0x0018 loaded from zte/rtl8221b-vb-cg-patch.bin (prev=0x0006)
```

### Link Status & MDIO Version Readback

```bash
ethtool lan1
```

If `mdio` is installed, you can read back `31.0x801e` directly via Clause-45 MDIO (replace `<bus>` and `<addr>` with your MDIO bus and PHY address, e.g. `1`):

```bash
mdio 14f01000.mdio mmd 1:31 raw 0xa436 0x801e
mdio 14f01000.mdio mmd 1:31 raw 0xa438
# 0x0006 on bare ROM; 0x0018 after external firmware load
```
