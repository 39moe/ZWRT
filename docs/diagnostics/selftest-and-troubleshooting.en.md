# ZWRT Hardware Self-Test, Diagnostics & Issue Reporting Guide

[简体中文](selftest-and-troubleshooting.md) | **English** · [Back to Project Root](../../README.en.md) · [Documentation](../README.en.md)

Every `ZX279133` / `ZX279132` ZWRT `nnp` image ships with the onboard **NNP hardware verifier `/usr/sbin/zwrt-ppu-selftest`** alongside decoupled domain CLI utilities. **Before opening any bug report, run the self-test and diagnostic commands below over SSH and attach their text output.**

---

## 1. Primary One-Command Verifier: `zwrt-ppu-selftest`

`zwrt-ppu-selftest` automatically fingerprints the active board (`ZX279133 / ZX279132`, `DSA / direct ONU / ZX279201 companion`, `0-WOE / mt76 / ath12k`, `PON`, `USB`, `BTTL SEC`) and evaluates 10 NNP hardware acceleration domains (`PASS / FAIL / SKIP`):

```bash
# 1. Full hardware verification suite (recommended first step for bug reports)
zwrt-ppu-selftest --all

# 2. Single-line machine-readable JSON summary (required in GitHub Issue form!)
zwrt-ppu-selftest --all --json

# 3. 3-tier direct-FT gate (6 checks: L1.1/L1.2/L2.1/L2.2/L3.1/L4.1; expects PASS=6 FAIL=0 with WED, or PASS=5 SKIP=1 without WED)
/usr/sbin/nnp_direct_ft_selftest.sh

# 4. Specialized modes:
zwrt-ppu-selftest --quick         # Non-intrusive read-only check (no probe packets, no SQM reload)
zwrt-ppu-selftest --json          # Read-only quick check formatted as JSON
zwrt-ppu-selftest --live-traffic  # Active gateway probe & BMU free-pool (steady-state delta == 0) zero-leak audit
zwrt-ppu-selftest --toggle-test   # Exercise SQM policy reload when sqm-npu is enabled
```

### Understanding the 10 `zwrt-ppu-selftest` Domains

| Domain | Verification Scope & Expected Outcome |
| :--- | :--- |
| **`1.nnp-core-cdev`** | Verifies `nnp` kernel module, `/dev/nnp`, all 17 `/sys/kernel/debug/nnp/` nodes, `nnp-ctl` readability, and `nnp.bin` readiness (`fw_loaded=1`, `hw_ready=1`, `chip`, `end_pc`, `feat`) |
| **`2.v2-wifi-woe`** | Verifies `/sys/kernel/debug/nnp/woe`: `0-WOE` non-Wi-Fi boards assert `ops=none`, `enabled=0`, `hw_stas=0`; `mt76` / `ath12k` boards verify `kmod-zte-nnp-wed` callbacks and active STA count |
| **`3.v2-wanid-encaplimit`** | Verifies `/sys/kernel/debug/nnp/wanid` WAN port mask, PPPoE/ACL gates, and `4in6` tunnel `encaplimit ignore` |
| **`4.v2-bmu-tm-flows`** | Verifies `/sys/kernel/debug/nnp/{tm,flows,hw_snapshot,me_stats}` DDR/ZCAM hardware flowtables and BMU free pool (`bmu_free >= 7968` and steady-state `delta == 0`) |
| **`5.v2-pon-omci-serdes`** | Verifies `/dev/zte-pon`, `/sys/kernel/debug/nnp/{pon_status,pon_hw_regs}`, SerDes status, and zero OMCI FIFO stalls (`SKIP` on pure Ethernet routers) |
| **`6.v2-l2br-fttr-ports`** | Verifies `RTL8372N` DSA bridge offload or direct GE + `/sys/kernel/debug/nnp/{l2br,fttr_fdb}` L2 FDB and FTTR nodes |
| **`7.v2-sqm-qos-userland`** | Verifies `/sys/kernel/debug/nnp/{qos,sqm}`, `SDT 26` PLCR/DSCP state, and 6 standalone userspace ELFs (including standalone `/usr/sbin/zte-client-limits`) |
| **`8.v2-ext-hooks-tun`** | Verifies `/sys/kernel/debug/nnp/ext_hooks` (`ready=1`, `pool=[4096..8176)`, `free_slots/4080`, `active`) plus `wiretap`, `vxlan`, and `fakeip` offload state |
| **`9.v2-usb-sec-periph`** | Verifies `/sys/kernel/debug/nnp/usb`, `/dev/zx279133-sec`, `/proc/crypto` BTTL SEC engine, and `/dev/peripheral` |
| **`10.flowtable-hw-share`** | Cross-checks `/sys/kernel/debug/nnp/ft_stats` and `/proc/net/nf_flowtable_summary` for hardware offload share and zero quarantined entries (`quarantined > 0` fails; idle/no active HW flows auto-`SKIP`) |

---

## 2. Per-Subsystem Diagnostic CLI & DebugFS Quick Reference

| Subsystem | Dedicated CLI Commands | Kernel DebugFS / Proc Nodes |
| :--- | :--- | :--- |
| **NNP Core / Tables / External Slots** | `zwrt-ppu-selftest --quick`<br>`nnp-ctl status` / `nnp-ctl hw-snapshot` | `/sys/kernel/debug/nnp/status`<br>`/sys/kernel/debug/nnp/tables`<br>`/sys/kernel/debug/nnp/ext_hooks`<br>`/sys/kernel/debug/nnp/me_stats` |
| **PON Registration / O5 / BOSA Calibration** | `zte-ponctl status`, `zte-ponctl status --json`<br>`zte-ponctl ddm` (RX/TX power, temp, bias)<br>`zte-ponctl datapath`, `zte-ponctl omci-dump`<br>`zte-pon-calibrate`<br>`zte-onu-diag snapshot` (**redact manually before posting!**)<br>*(`ZX279131` uses `zx279131-pon-tools`)* | `/sys/kernel/debug/nnp/pon_status`<br>`/sys/kernel/debug/nnp/pon_hw_regs`<br>`/tmp/run/zte-pon-calib.state` |
| **L2 Optical Bridge / IPTV / FTTR Companion** | `zte-ponctl l2br --json`<br>`zte-onu-bridge-test`<br>`zte-miniolt-ctl` / `zte-fttrd` | `/sys/kernel/debug/nnp/l2br`<br>`/sys/kernel/debug/nnp/fttr_fdb`<br>`/sys/bus/spi/drivers/zx279201/*` |
| **WAN/LAN Roles / Flowtable / `SE_STAT 0x1d`** | `/usr/libexec/zx279133-wan-ports` | `/sys/kernel/debug/nnp/wanid`<br>`/sys/kernel/debug/nnp/ft_stats`<br>`/sys/kernel/debug/nnp/flows`<br>`/sys/kernel/debug/nnp/tm`<br>`/proc/net/nf_flowtable_summary`<br>`/proc/net/nf_flowtable_clients` |
| **Wi-Fi 6 (`mt76`) / Wi-Fi 7 (`ath12k` / `mt7996e`) WOE** | `iw dev`, `lspci` | `/sys/kernel/debug/nnp/woe`<br>`/sys/kernel/debug/zte_nnp_wed/status`<br>`/sys/kernel/debug/zte_nnp_wed/conservation_check`<br>`/sys/kernel/debug/zte_nnp_wed/mlo_ba_table` |
| **NPU Smart SQM / Client Rate Limits** | `sqm-npu-ctl status`, `sqm-npu-ctl connections`<br>`npu-qos status`<br>`zte-client-limits list` | `/dev/nnp` control telemetry<br>`/sys/kernel/debug/nnp/qos`<br>`/sys/kernel/debug/nnp/sqm` |
| **Direct-TUN Proxy (Prism / Mihomo / Sing-box)** | `zwrt-ppu-selftest --quick` | `/sys/module/tun` (`kmod-npu-tun`)<br>`/sys/kernel/debug/nnp/xlate_flows` |
| **USB Offload & BTTL SEC Crypto** | `zx-sec-ctl` | `/sys/kernel/debug/nnp/usb`<br>`grep zx279133 /proc/crypto` |
| **Dual-Slot Status & Switching (SR1010 / SR7420)** | `zte-fwslot status` / `zte-fwslot info -j` | `/proc/mtd` |

---

## 3. LuCI / rpcd Runtime Failure: `RPCError ... luci/getFeatures ... -32000: Object not found`

An `RPC call to luci/getFeatures failed with error -32000: Object not found` error on the LuCI page usually means the backend `rpcd` did not register the `luci` object with `ubus`, or `rpcd` exited and fell into a procd crash loop; it is not caused by a broken LuCI frontend or theme. Check in this order:

```bash
ps w | grep '[r]pcd'                 # expect one procd-managed /sbin/rpcd instance
ubus list | grep '^luci'             # expect luci, luci-rpc and installed plugin objects
logread | grep -E 'procd.*rpcd|rpcd' | tail -n 50
ubus call luci getFeatures           # should return the features JSON
```

If multiple `/sbin/rpcd` processes are present, remove manually started instances and restart the procd-managed service:

```bash
/etc/init.d/rpcd stop
killall rpcd 2>/dev/null             # clean up leftover manual instances
/etc/init.d/rpcd start
sleep 1
ps w | grep '[r]pcd'
ubus call luci getFeatures
```

Notes:

- `rpcd` only accepts `-s <socket>` and `-t <timeout>`. Do not start it with `/sbin/rpcd -f -l 7` for debugging: that does not enable a foreground debug mode and starts an extra `rpcd` beside the procd-managed instance.
- When multiple `rpcd` processes register the same ubus object name, the log shows `Unable to register ubus object luci: Invalid argument` (`ubusd` rejects duplicate object paths with `UBUS_STATUS_INVALID_ARGUMENT`). This is a consequence of duplicate instances, not corruption of `/usr/share/rpcd/ucode/luci` or `rpcd-mod-luci`.
- If `Instance rpcd::instance1 ... in a crash loop` persists after returning to a single instance, keep the full `logread -e rpcd` output and open an Issue.

---

## 4. One-Command Issue Collector & Privacy Redaction Rules

When filing an Issue, state your **device model, firmware revision, network topology (e.g., XG-PON PPPoE routing vs. L2 bridge, whether SQM / Prism / Wi-Fi are enabled), and exact reproduction steps**, and attach the output of:

```bash
echo "=== 1. Release & Board ==="
cat /etc/os-release
. /etc/openwrt_release 2>/dev/null && echo "rev=$DISTRIB_REVISION target=$DISTRIB_TARGET"
echo "model=$(cat /tmp/sysinfo/model 2>/dev/null) board=$(cat /tmp/sysinfo/board_name 2>/dev/null)"
uname -a

echo "=== 2. NNP 9-Domain Self-Test & DebugFS ==="
if command -v zwrt-ppu-selftest >/dev/null 2>&1; then
  zwrt-ppu-selftest --all
  zwrt-ppu-selftest --all --json
fi
cat /sys/kernel/debug/nnp/status /sys/kernel/debug/nnp/ft_stats /sys/kernel/debug/nnp/ext_hooks 2>/dev/null

echo "=== 3. Kernel Alerts ==="
dmesg | grep -Ei 'zx27913|nnp|npu|ppu|pon|woe|wed|fttr|warn|bug|oops|panic' | tail -n 80
```

> [!CAUTION]
> **Mandatory Privacy Redaction**: Before posting publicly, mask your **ONU Serial Number (SN), LOID / Password, PPPoE credentials, public IPv4/IPv6 addresses, and the last 3 octets of device MAC addresses**. `zte-onu-diag snapshot` prints raw on-device text (**no automatic redaction**). **Never upload unredacted `parameter tags` partitions or raw full-flash programmer dumps to public GitHub Issues.**
