#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Offline test entry for the 802.11s SNR telemetry and coverage overlay.
set -eu

DIR="$(cd "$(dirname "$0")" && pwd)"
RES="$DIR/../htdocs/luci-static/resources/zmesh"

if ! command -v node >/dev/null 2>&1; then
	echo "SKIP: node not available; skipping zmesh IE telemetry tests"
	exit 0
fi

node --check "$RES/signal_ie.js"
node --check "$RES/coverage.js"
node --check "$RES/api.js"
node --check "$DIR/../htdocs/luci-static/resources/view/zmesh/overview.js"
node "$DIR/test_signal_ie.js"
node "$DIR/test_coverage_security.js"
node "$DIR/test_perf_regressions.js"
node "$DIR/test_security_r39.js"
