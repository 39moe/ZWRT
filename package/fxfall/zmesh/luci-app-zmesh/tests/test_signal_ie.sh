#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Offline test entry for 802.11s IE telemetry, coverage, floor plan, multi-floor
# merge, security and LuCI overview entry regressions (no RPC / router required).
set -eu

DIR="$(cd "$(dirname "$0")" && pwd)"
PKG="$(cd "$DIR/.." && pwd)"

if ! command -v node >/dev/null 2>&1; then
	if [ "${ZM_TEST_STRICT:-0}" = "1" ]; then
		echo "FAIL: node is required (ZM_TEST_STRICT=1)" >&2
		exit 1
	fi
	echo "SKIP: node not available; skipping zmesh IE telemetry tests"
	exit 0
fi

TMPD="$(mktemp -d)"
trap 'rm -rf "$TMPD"' EXIT
trap 'exit 1' INT TERM

# 1. Syntax-check every JS file shipped under htdocs/ (views + zmesh modules).
find "$PKG/htdocs" -name '*.js' | sort > "$TMPD/htdocs_js.txt"
SYNTAX_COUNT=0
while IFS= read -r f; do
	[ -n "$f" ] || continue
	if ! node --check "$f"; then
		echo "FAIL: node --check failed for $f" >&2
		exit 1
	fi
	SYNTAX_COUNT=$((SYNTAX_COUNT + 1))
done < "$TMPD/htdocs_js.txt"
echo "PASS node --check: $SYNTAX_COUNT htdocs JS files"

# 2. Translation catalogue syntax check when msgfmt is installed.
if command -v msgfmt >/dev/null 2>&1; then
	msgfmt -c -o /dev/null "$PKG/po/zh_Hans/zmesh.po"
	echo "PASS msgfmt -c: po/zh_Hans/zmesh.po"
fi

# 3. Offline unit / adversarial / perf / merge / entry regression suites.
#    Each suite runs in its own node process for isolation; any failure exits non-zero.
PASS_SUITES=0
TOTAL_SUITES=19

run_suite() {
	_name="$1"
	shift
	echo "=== RUN $_name ==="
	if ! node "$@"; then
		echo "FAIL suite: $_name" >&2
		exit 1
	fi
	PASS_SUITES=$((PASS_SUITES + 1))
}

run_suite test_signal_ie.js "$DIR/test_signal_ie.js"
run_suite test_coverage_security.js "$DIR/test_coverage_security.js"
run_suite test_perf_regressions.js "$DIR/test_perf_regressions.js"
run_suite test_material_propagation.js "$DIR/test_material_propagation.js"
run_suite floor_editor_iso_test.js "$DIR/floor_editor_iso_test.js"
run_suite test_security_r39.js "$DIR/test_security_r39.js"
run_suite floorplan_drag_test.js "$DIR/floorplan_drag_test.js"
run_suite test_floor_import_state.js "$DIR/test_floor_import_state.js"
run_suite test_floor_merge.js "$DIR/test_floor_merge.js"
run_suite test_overview_entry.js "$DIR/test_overview_entry.js"
run_suite roompon_ui_test.js "$DIR/roompon_ui_test.js" "$PKG/htdocs/luci-static/resources/view/zmesh/roompon.js"
run_suite test_ac_v3_m6.js "$DIR/test_ac_v3_m6.js"
run_suite test_ft_runtime.js "$DIR/test_ft_runtime.js"
run_suite client_block_test.js "$DIR/client_block_test.js"
run_suite nodes_ui_test.js "$DIR/nodes_ui_test.js"
run_suite peer_names_test.js "$DIR/peer_names_test.js"
run_suite floorplan_orbit_camera_test.js "$DIR/floorplan_orbit_camera_test.js"
run_suite floorplan_templates_test.js "$DIR/floorplan_templates_test.js"
run_suite floorplan_editor_safety_test.js "$DIR/floorplan_editor_safety_test.js"

echo "SUMMARY: $PASS_SUITES/$TOTAL_SUITES offline JS suites passed, $SYNTAX_COUNT htdocs JS files syntax-checked"
