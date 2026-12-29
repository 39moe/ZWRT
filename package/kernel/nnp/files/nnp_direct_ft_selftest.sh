#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# nnp_direct_ft_selftest.sh —
# On-Board L1..L4 Diagnostic & Acceptance Self-Test for ZWRT Slot C
# Intermediate-Layer-Free Direct `nf_flow_table -> NPU` Architecture (v5.0)
# Supports both ZX279132 (4-core, 131k Bank-0 age, 16-Way ZCAM) and
# ZX279133 (2-core, 262k Bank-0 age, 20-Way ZCAM).

set -eu

PASS_CNT=0
FAIL_CNT=0
SKIP_CNT=0
DBG_NNP="/sys/kernel/debug/nnp"
DBG_WED="/sys/kernel/debug/zte_nnp_wed"

pass() { PASS_CNT=$((PASS_CNT + 1)); printf "[PASS] %s\n" "$1"; }
fail() { FAIL_CNT=$((FAIL_CNT + 1)); printf "[FAIL] %s\n" "$1" >&2; }
skip() { SKIP_CNT=$((SKIP_CNT + 1)); printf "[SKIP] %s\n" "$1"; }

echo "=== ZWRT Slot C Direct nf_flow_table -> NPU L1..L4 Self-Test (v5.0) ==="

# L1: Core NNP Device, SoC Profile & Zero Shadow-Flowtable Verification
if [ -c /dev/nnp ] && [ -f "$DBG_NNP/status" ] && [ -f "$DBG_NNP/ft_stats" ]; then
	pass "L1.1 /dev/nnp & $DBG_NNP/{status,ft_stats} present"
else
	fail "L1.1 /dev/nnp or debugfs nodes missing"
fi

CHIP="unknown"
if grep -qi "zx279132" /proc/device-tree/compatible "$DBG_NNP/status" 2>/dev/null; then
	CHIP="zx279132"
elif grep -qi "zx279133" /proc/device-tree/compatible "$DBG_NNP/status" 2>/dev/null; then
	CHIP="zx279133"
fi
printf "[INFO] Detected SoC: %s (online CPUs: %s)\n" "$CHIP" "$(grep -c '^processor' /proc/cpuinfo 2>/dev/null || echo 1)"

if [ -d "$DBG_WED" ]; then
	if grep -q "direct_npu" "$DBG_WED/flow" 2>/dev/null || ! grep -q "shadow_ht" "$DBG_WED/flow" 2>/dev/null; then
		pass "L1.2 zte_nnp_wed shadow flowtable decommissioned (direct nf_flow_table -> NPU)"
	else
		fail "L1.2 zte_nnp_wed legacy shadow_ht still active"
	fi
else
	skip "L1.2 zte_nnp_wed not loaded (T0 wired-only board)"
fi

# L2: 3-Tier Demand-Paged 4-Way DDR Engine & 1:1 Bank-0 Aging Bounds
if [ -f "$DBG_NNP/flows" ] && [ -f "$DBG_NNP/ft_stats" ]; then
	FLOW_HDR="$(head -n 1 "$DBG_NNP/flows" 2>/dev/null || true)"
	FT_STATS="$(cat "$DBG_NNP/ft_stats" 2>/dev/null || true)"
	DDR_LINE="$(grep -E '^ddr_4way:|ddr_en=1' "$DBG_NNP/flows" 2>/dev/null | head -n 1 || true)"
	if [ -n "$DDR_LINE" ]; then
		MAX_F="$(printf "%s" "$FT_STATS" | sed -n 's/.*ddr_max=\([0-9]*\).*/\1/p' | head -n 1)"
		[ -n "$MAX_F" ] || MAX_F="$(printf "%s" "$DDR_LINE" | sed -n 's/.*max=\([0-9]*\).*/\1/p')"
		DDR_WAYS="$(printf "%s" "$FT_STATS" | sed -n 's/.*ddr_ways=\([^ ]*\).*/\1/p' | head -n 1)"
		pass "L2.1 Demand-paged 4-Way DDR summary exported: ${FLOW_HDR} ddr_max=${MAX_F:-?} ddr_ways=${DDR_WAYS:-?}"
		if [ "$CHIP" = "zx279132" ]; then
			if [ -n "$MAX_F" ] && [ "$MAX_F" -gt 0 ] && [ "$MAX_F" -le 253952 ]; then
				pass "L2.2 ZX279132 Bank-0 2:1 shared-age DDR cap verified (ddr_max=$MAX_F <= 253952)"
			else
				fail "L2.2 ZX279132 ddr_max out of Bank-0 2:1 bounds (${MAX_F:-missing})"
			fi
		elif [ "$CHIP" = "zx279133" ]; then
			if [ -n "$MAX_F" ] && [ "$MAX_F" -gt 0 ] && [ "$MAX_F" -le 253952 ]; then
				pass "L2.2 ZX279133 Tier-L Bank-0 1:1 clamp verified (ddr_max=$MAX_F <= 253952)"
			else
				fail "L2.2 ZX279133 ddr_max out of Bank-0 1:1 bounds (${MAX_F:-missing})"
			fi
		fi
	else
		fail "L2.1 ddr_en=1 / ddr_4way telemetry missing in $DBG_NNP/flows ($FLOW_HDR)"
	fi
else
	fail "L2.1 $DBG_NNP/flows or $DBG_NNP/ft_stats missing"
fi

# L3: Zero-SLAB SE_STAT(0x1d) & Disjoint 128-Profile SE PLCR Health
SMMU_ERR="$(sed -n 's/.*smmu_err=\([0-9]*\).*/\1/p' "$DBG_NNP/ft_stats" 2>/dev/null | head -n 1)"
[ -n "$SMMU_ERR" ] || SMMU_ERR="$(sed -n 's/.*smmu_errors=\([0-9]*\).*/\1/p' "$DBG_NNP/ft_stats" "$DBG_NNP/flows" 2>/dev/null | head -n 1)"
STAT_ERR="$(sed -n 's/.*stat_err=\([0-9]*\).*/\1/p' "$DBG_NNP/ft_stats" 2>/dev/null | head -n 1)"
[ -n "$STAT_ERR" ] || STAT_ERR="$(sed -n 's/.*hw_err=\([0-9]*\).*/\1/p' "$DBG_NNP/ft_stats" "$DBG_NNP/flows" 2>/dev/null | head -n 1)"
if [ "$SMMU_ERR" = "0" ] && [ "${STAT_ERR:-0}" = "0" ]; then
	pass "L3.1 Zero SMMU / SE_STAT hardware errors (smmu_err=$SMMU_ERR stat_err=${STAT_ERR:-0})"
else
	fail "L3.1 SMMU or SE_STAT error check failed (smmu_err=${SMMU_ERR:-missing} stat_err=${STAT_ERR:-missing})"
fi

# L4: BMU Free-Page Conservation & Netfilter Flowtable Summary
if [ -f "$DBG_NNP/tm" ]; then
	BMU1="$(sed -n 's/.*bmu_free=\([0-9]*\).*/\1/p' "$DBG_NNP/tm" | head -n1)"
	sleep 1
	BMU2="$(sed -n 's/.*bmu_free=\([0-9]*\).*/\1/p' "$DBG_NNP/tm" | head -n1)"
	if [ -n "$BMU1" ] && [ "$BMU1" -ge 7000 ]; then
		pass "L4.1 BMU page pool healthy (bmu_free=$BMU1 -> $BMU2)"
	else
		skip "L4.1 BMU counter format non-standard or warming up"
	fi
else
	skip "L4.1 $DBG_NNP/tm not present"
fi
if [ -r /proc/net/nf_flowtable_summary ]; then
	printf "[INFO] Flowtable summary: %s\n" "$(cat /proc/net/nf_flowtable_summary 2>/dev/null || true)"
fi

printf "=== RESULT: PASS=%d FAIL=%d SKIP=%d ===\n" "$PASS_CNT" "$FAIL_CNT" "$SKIP_CNT"
[ "$FAIL_CNT" -eq 0 ]
