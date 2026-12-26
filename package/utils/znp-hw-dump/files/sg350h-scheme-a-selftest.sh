#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# STAR SG350H (zx279133-star-sg350h) Scheme-A Unified Wave-1..3 Hardware Verification & Auto-Rollback Runner
# Pure POSIX / BusyBox ash compatible (zero bashisms, zero external non-base tools).
#
# Usage:
#   sg350h-scheme-a-selftest.sh [--wave 1|2|3|all]
#
# Safety Invariants (FG-49, FG-50 & FG-76):
#   1. NEVER touches lan1 (hw_port=5, 2.5G management SSH port) or SPA[62] reserved channel.
#   2. Single-file debugfs control node: /sys/kernel/debug/zx279133-znp2
#      Live JSON snapshot oracle node:  /sys/kernel/debug/zx279133-hwdump
#   3. FG-76 Host-Resident Guard: in default host-resident mode (non_idle_extension_slots > 0,
#      e.g. 1328 resident ZFP words on SG350H, full_iram=0x23d3c092), verifies cold-boot takeover
#      baseline `sg350h-oem-plugins.znp2` is safely rejected by Pre-Check A (-EBUSY, 0 SRAM writes),
#      and mounts dynamic-pool combo `probe_a17_dynamic_slot0_suite.znp2` (PC 5920 + 11328) in Slot[0].
#   4. Any abnormal exit / Ctrl-C / assertion failure triggers 1-command trap rollback:
#      `restore_lan4` -> `unload_all` -> full OEM/host microcode baseline restored in < 50 us.

set -eu

WAVE="all"
while [ "$#" -gt 0 ]; do
	case "$1" in
		--wave)
			if [ "$#" -lt 2 ]; then
				echo "ERROR: --wave requires argument 1|2|3|all" >&2
				exit 64
			fi
			WAVE="$2"
			shift 2
			;;
		--wave=*)
			WAVE="${1#--wave=}"
			shift
			;;
		-h|--help)
			echo "Usage: $0 [--wave 1|2|3|all]"
			exit 0
			;;
		*)
			echo "ERROR: unknown argument: $1 (expected --wave 1|2|3|all)" >&2
			exit 64
			;;
	esac
done

case "$WAVE" in
	1|2|3|all) ;;
	*)
		echo "ERROR: invalid --wave '$WAVE' (must be 1, 2, 3, or all)" >&2
		exit 64
		;;
esac

ZNP2_DBG="/sys/kernel/debug/zx279133-znp2"
HWDUMP_DBG="/sys/kernel/debug/zx279133-hwdump"
FW_BASE="/lib/firmware/zte"
PROBE_DIR="/lib/firmware/zte/znp2-probes"
OUT_DIR="/tmp/scheme-a-hw-results"

mkdir -p "$OUT_DIR"

rollback_all() {
	if [ -w "$ZNP2_DBG" ]; then
		echo "restore_lan4" > "$ZNP2_DBG" 2>/dev/null || true
		echo "unload_all" > "$ZNP2_DBG" 2>/dev/null || true
	fi
}
trap rollback_all EXIT INT TERM

log_step() {
	printf '[Scheme-A SG350H wave=%s] %s\n' "$WAVE" "$*"
}

extract_full_iram_crc() {
	sed -n 's/.*"full_iram"[[:space:]]*:[[:space:]]*"\(0x[0-9a-fA-F]*\)".*/\1/p' "$1" | head -n 1
}

extract_ext_slots() {
	sed -n 's/.*"non_idle_extension_slots"[[:space:]]*:[[:space:]]*\([0-9][0-9]*\).*/\1/p' "$1" | head -n 1
}

assert_iram_equals_baseline() {
	snap_file="$1"
	phase_tag="$2"
	cur_crc="$(extract_full_iram_crc "$snap_file")"
	if [ -z "$cur_crc" ] || [ "$cur_crc" != "$BASE_CRC" ]; then
		echo "ERROR: full_iram CRC32 drift at $phase_tag (baseline=$BASE_CRC vs got=$cur_crc)!" >&2
		exit 9
	fi
}

if [ ! -e "$ZNP2_DBG" ] || [ ! -e "$HWDUMP_DBG" ]; then
	echo "ERROR: debugfs nodes $ZNP2_DBG / $HWDUMP_DBG not found (mount debugfs first)." >&2
	exit 1
fi

log_step "Baseline clean-slate rollback & OEM znp-hw-dump-v1 snapshot..."
rollback_all
cat "$HWDUMP_DBG" > "$OUT_DIR/hwdump-00-oem-baseline.json"
grep -q '"schema"[[:space:]]*:[[:space:]]*"znp-hw-dump-v1"' "$OUT_DIR/hwdump-00-oem-baseline.json"
grep -q '"tail_80"[[:space:]]*:[[:space:]]*"0xd93c938f"' "$OUT_DIR/hwdump-00-oem-baseline.json"
BASE_CRC="$(extract_full_iram_crc "$OUT_DIR/hwdump-00-oem-baseline.json")"
BASE_EXT_SLOTS="$(extract_ext_slots "$OUT_DIR/hwdump-00-oem-baseline.json")"
if [ -z "$BASE_CRC" ] || [ -z "$BASE_EXT_SLOTS" ]; then
	echo "ERROR: failed to parse baseline full_iram / non_idle_extension_slots from $HWDUMP_DBG" >&2
	exit 1
fi
log_step "Captured SG350H baseline: full_iram=$BASE_CRC non_idle_extension_slots=$BASE_EXT_SLOTS"

run_wave1() {
	log_step "[Wave-1] Checking manifest.json & offline pure-C11 ZNP2 validation..."
	[ -r "$PROBE_DIR/manifest.json" ]
	znp-hw-dump --verify-znp2 "$FW_BASE/sg350h-oem-plugins.znp2" > "$OUT_DIR/verify-prod.json"
	for p in \
		probe_a01_ethertype_meta_echo.znp2 \
		probe_a02_se_eram_off0_off4_mux.znp2 \
		probe_a03_breg_dual_slice_and_raw_law.znp2 \
		probe_a04_direct_idm_q7_punt.znp2 \
		probe_a05_multi_overlay_coexist_slot1.znp2 \
		probe_a17_dynamic_slot0_suite.znp2; do
		znp-hw-dump --verify-znp2 "$PROBE_DIR/$p" > "$OUT_DIR/verify-$p.json"
	done
	if znp-hw-dump --verify-znp2 "$PROBE_DIR/neg_a07_sel0_inv0_uncovered_nopc_reject.znp2" >/dev/null 2>&1; then
		echo "ERROR: neg_a07 (FG-34 uncovered no_pc) was unexpectedly accepted offline!" >&2
		exit 2
	fi

	log_step "[Wave-1] Test-A12 Adversarial negative ZNP2 rejection (-ESTALE & FG-34 -EINVAL, 0 SRAM touch)..."
	if echo "load 0 zte/znp2-probes/neg_a06_stale_rom_crc_reject.znp2" > "$ZNP2_DBG" 2>/dev/null; then
		echo "ERROR: kernel failed to reject neg_a06 (-ESTALE)!" >&2
		exit 3
	fi
	if echo "load 0 zte/znp2-probes/neg_a07_sel0_inv0_uncovered_nopc_reject.znp2" > "$ZNP2_DBG" 2>/dev/null; then
		echo "ERROR: kernel failed to reject neg_a07 (-EINVAL FG-34)!" >&2
		exit 4
	fi
	cat "$HWDUMP_DBG" > "$OUT_DIR/hwdump-w1-after-neg.json"
	assert_iram_equals_baseline "$OUT_DIR/hwdump-w1-after-neg.json" "Wave-1 post-negative"

	if [ "$BASE_EXT_SLOTS" -gt 0 ]; then
		log_step "[Wave-1] FG-76 Host-resident Pre-Check A verification (reject overlapping cold-boot package with -EBUSY & 0 SRAM writes)..."
		if echo "load 0 zte/sg350h-oem-plugins.znp2" > "$ZNP2_DBG" 2>/dev/null; then
			echo "ERROR: FG-76 Pre-Check A failed to reject overlapping sg350h-oem-plugins.znp2 (-EBUSY)!" >&2
			exit 5
		fi
		cat "$HWDUMP_DBG" > "$OUT_DIR/hwdump-w1-after-fg76-guard.json"
		assert_iram_equals_baseline "$OUT_DIR/hwdump-w1-after-fg76-guard.json" "Wave-1 post-FG-76-EBUSY-guard"
		SLOT0_PKG="zte/znp2-probes/probe_a17_dynamic_slot0_suite.znp2"
	else
		SLOT0_PKG="zte/sg350h-oem-plugins.znp2"
	fi

	log_step "[Wave-1] Test-A11 & Test-A23 Slot[0] ($SLOT0_PKG) + -EBUSY duplicate collision + Slot[1] auto-restore..."
	echo "load 0 $SLOT0_PKG" > "$ZNP2_DBG"
	cat "$HWDUMP_DBG" > "$OUT_DIR/hwdump-w1-slot0-armed.json"
	if echo "load 1 $SLOT0_PKG" > "$ZNP2_DBG" 2>/dev/null; then
		echo "ERROR: duplicate section/hook collision into slot[1] was not rejected with -EBUSY!" >&2
		exit 6
	fi
	echo "load 1 zte/znp2-probes/probe_a05_multi_overlay_coexist_slot1.znp2" > "$ZNP2_DBG"
	echo "probe_lan4 11500" > "$ZNP2_DBG"
	cat "$ZNP2_DBG" > "$OUT_DIR/status-w1-slot0-slot1-lan4.txt"
	grep -q "active_packages=2" "$OUT_DIR/status-w1-slot0-slot1-lan4.txt"
	# Intentional unload without prior restore_lan4 verifies FG-49 automatic SPA[4][0] restore before IDLE scrub!
	echo "unload 1" > "$ZNP2_DBG"
	echo "unload 0" > "$ZNP2_DBG"
	cat "$HWDUMP_DBG" > "$OUT_DIR/hwdump-w1-after-unload.json"
	assert_iram_equals_baseline "$OUT_DIR/hwdump-w1-after-unload.json" "Wave-1 post-unload"

	log_step "[Wave-1] Test-A07..A10 Sequential lan4 sandbox probes (probe_a01..a04)..."
	for pair in \
		"probe_a01_ethertype_meta_echo.znp2:11400" \
		"probe_a02_se_eram_off0_off4_mux.znp2:11432" \
		"probe_a03_breg_dual_slice_and_raw_law.znp2:5760" \
		"probe_a04_direct_idm_q7_punt.znp2:11464"; do
		pf="${pair%:*}"
		ppc="${pair#*:}"
		echo "load 1 zte/znp2-probes/$pf" > "$ZNP2_DBG"
		echo "probe_lan4 $ppc" > "$ZNP2_DBG"
		cat "$ZNP2_DBG" > "$OUT_DIR/status-$pf.txt"
		echo "restore_lan4" > "$ZNP2_DBG"
		echo "unload 1" > "$ZNP2_DBG"
	done
}

run_wave2() {
	log_step "[Wave-2] Checking manifest-wave2.json & offline ZNP2 validation..."
	[ -r "$PROBE_DIR/manifest-wave2.json" ]
	for p in \
		probe_a08_peephole_z3_opt_echo.znp2 \
		probe_a11_multi_stage_chain_stage1.znp2 \
		probe_a12_multi_stage_chain_stage2.znp2; do
		znp-hw-dump --verify-znp2 "$PROBE_DIR/$p" > "$OUT_DIR/verify-$p.json"
	done
	if znp-hw-dump --verify-znp2 "$PROBE_DIR/neg_a10_zx279132_tramp9016_collision.znp2" >/dev/null 2>&1; then
		echo "ERROR: neg_a10 (FG-59 PC 9016 trampoline collision) was unexpectedly accepted offline!" >&2
		exit 10
	fi

	log_step "[Wave-2] Test-A15 Kernel -EBUSY rejection of neg_a10 (ZX279132 PC 9016 trampoline guard, 0 SRAM touch)..."
	if echo "load 0 zte/znp2-probes/neg_a10_zx279132_tramp9016_collision.znp2" > "$ZNP2_DBG" 2>/dev/null; then
		echo "ERROR: kernel failed to reject neg_a10 (-EBUSY FG-59)!" >&2
		exit 11
	fi
	cat "$HWDUMP_DBG" > "$OUT_DIR/hwdump-w2-after-neg10.json"
	assert_iram_equals_baseline "$OUT_DIR/hwdump-w2-after-neg10.json" "Wave-2 post-neg_a10"

	log_step "[Wave-2] Test-A13 Z3 peephole-optimized probe_a08 (PC 11560)..."
	echo "load 1 zte/znp2-probes/probe_a08_peephole_z3_opt_echo.znp2" > "$ZNP2_DBG"
	echo "probe_lan4 11560" > "$ZNP2_DBG"
	cat "$ZNP2_DBG" > "$OUT_DIR/status-probe-a08.txt"
	echo "restore_lan4" > "$ZNP2_DBG"
	echo "unload 1" > "$ZNP2_DBG"

	if [ "$BASE_EXT_SLOTS" -gt 0 ]; then
		W2_SLOT0="zte/znp2-probes/probe_a17_dynamic_slot0_suite.znp2"
	else
		W2_SLOT0="zte/sg350h-oem-plugins.znp2"
	fi
	log_step "[Wave-2] Test-A16 & Test-A23 3-package chained multi-overlay (Slot[0] $W2_SLOT0 + Slot[1] PC 11600 -> Slot[2] PC 11616)..."
	echo "load 0 $W2_SLOT0" > "$ZNP2_DBG"
	echo "load 2 zte/znp2-probes/probe_a12_multi_stage_chain_stage2.znp2" > "$ZNP2_DBG"
	echo "load 1 zte/znp2-probes/probe_a11_multi_stage_chain_stage1.znp2" > "$ZNP2_DBG"
	echo "probe_lan4 11600" > "$ZNP2_DBG"
	cat "$ZNP2_DBG" > "$OUT_DIR/status-w2-3pkg-chain.txt"
	grep -q "active_packages=3" "$OUT_DIR/status-w2-3pkg-chain.txt"
	rollback_all
	cat "$HWDUMP_DBG" > "$OUT_DIR/hwdump-w2-after-3pkg.json"
	assert_iram_equals_baseline "$OUT_DIR/hwdump-w2-after-3pkg.json" "Wave-2 post-3pkg-chain"

	if command -v znp-oem-ctl >/dev/null 2>&1; then
		log_step "[Wave-2] Test-A17 & Test-A18 znp-oem-ctl --selftest & 344.064 MHz PLCR calibration..."
		znp-oem-ctl --selftest > "$OUT_DIR/oem-ctl-selftest.json"
		grep -q '"znp_oem_ctl_selftest":"PASS"' "$OUT_DIR/oem-ctl-selftest.json"
		znp-oem-ctl plcr 20000000 100000000 10 > "$OUT_DIR/oem-ctl-plcr.json"
		grep -q '"unit_bps":44041' "$OUT_DIR/oem-ctl-plcr.json"
		grep -q '"cir_tokens":454' "$OUT_DIR/oem-ctl-plcr.json"
		grep -q '"pir_tokens":2270' "$OUT_DIR/oem-ctl-plcr.json"
	fi
}

run_wave3() {
	log_step "[Wave-3] Checking manifest-wave3.json & offline ZNP2 validation..."
	[ -r "$PROBE_DIR/manifest-wave3.json" ]
	for p in \
		probe_a13_paired_gen4_zero_dirty.znp2 \
		probe_a14_encap_l2off_mtu_guard.znp2 \
		probe_a16_zfp5_wanid_faststat_echo.znp2 \
		probe_a17_dynamic_slot0_suite.znp2; do
		znp-hw-dump --verify-znp2 "$PROBE_DIR/$p" > "$OUT_DIR/verify-$p.json"
	done

	log_step "[Wave-3] Test-A19..A20, Test-A22 & Test-A23 ZFP 5.0 Zone-G / Cross-Zone lan4 probes (PC 5820, 5840, 5880, 5920->11328)..."
	for pair in \
		"probe_a13_paired_gen4_zero_dirty.znp2:5820" \
		"probe_a14_encap_l2off_mtu_guard.znp2:5840" \
		"probe_a16_zfp5_wanid_faststat_echo.znp2:5880" \
		"probe_a17_dynamic_slot0_suite.znp2:5920"; do
		pf="${pair%:*}"
		ppc="${pair#*:}"
		echo "load 0 zte/znp2-probes/$pf" > "$ZNP2_DBG"
		echo "probe_lan4 $ppc" > "$ZNP2_DBG"
		cat "$ZNP2_DBG" > "$OUT_DIR/status-$pf.txt"
		echo "restore_lan4" > "$ZNP2_DBG"
		echo "unload 0" > "$ZNP2_DBG"
	done

	if command -v znp-oem-ctl >/dev/null 2>&1; then
		log_step "[Wave-3] ZFP 5.0 encap-check & 64-bit FAST_STAT rollback guard checks..."
		znp-oem-ctl encap-check 128 1488 12 1500 > "$OUT_DIR/w3-encap-ok.json"
		grep -q '"action":"hw_encap"' "$OUT_DIR/w3-encap-ok.json"
		if znp-oem-ctl encap-check 8 1400 12 1500 >/dev/null 2>&1; then
			echo "ERROR: encap-check failed to reject L2_off=8 < delta=12!" >&2
			exit 12
		fi
		znp-oem-ctl faststat-delta 250 16000 100 4000 > "$OUT_DIR/w3-stat-ok.json"
		grep -q '"delta_pkts":150' "$OUT_DIR/w3-stat-ok.json"
		if znp-oem-ctl faststat-delta 12 1000 50000 4000 >/dev/null 2>&1; then
			echo "ERROR: faststat-delta failed to catch 64-bit soft-reset rollback (-EIO)!" >&2
			exit 13
		fi
	fi
}

case "$WAVE" in
	1) run_wave1 ;;
	2) run_wave2 ;;
	3) run_wave3 ;;
	all)
		run_wave1
		run_wave2
		run_wave3
		;;
esac

rollback_all
cat "$HWDUMP_DBG" > "$OUT_DIR/hwdump-99-final-clean.json"
assert_iram_equals_baseline "$OUT_DIR/hwdump-99-final-clean.json" "final clean rollback"

log_step "[PASS] ALL SG350H SCHEME-A SELF-TESTS PASSED (wave=$WAVE, baseline_crc=$BASE_CRC)! Results in $OUT_DIR"
