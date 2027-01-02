#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Offline backend security and ucode gate for luci-app-zmesh.
# Run from PKG root (sh tests/test_backend_sec.sh) or repo root
# (sh package/fxfall/zmesh/luci-app-zmesh/tests/test_backend_sec.sh).
set -eu

DIR="$(cd "$(dirname "$0")" && pwd)"
PKG="$(cd "$DIR/.." && pwd)"
ACL="$PKG/root/usr/share/rpcd/acl.d/luci-app-zmesh.json"
RPC="$PKG/root/usr/share/rpcd/ucode/luci.zmesh"

fail() {
	echo "FAIL: $*" >&2
	exit 1
}

pass() {
	echo "PASS $*"
}

# 1. SEC-01 orphan CGI removal and reference hygiene
[ ! -e "$PKG/root/www/cgi-bin/zmesh-fw" ] && [ ! -L "$PKG/root/www/cgi-bin/zmesh-fw" ] || \
	fail "root/www/cgi-bin/zmesh-fw must not exist"
! grep -q -e 'zmesh-fw' -e 'zmesh_fw_serve' "$PKG/Makefile" || \
	fail "Makefile still references zmesh-fw"
if grep -r -q -e 'zmesh-fw' -e 'zmesh_fw_serve' "$PKG/root" "$PKG/htdocs"; then
	fail "stale zmesh-fw / zmesh_fw_serve references in root/ or htdocs/"
fi
pass "orphan CGI zmesh-fw removed and no stale package references"

# 2. ACL JSON validity, minimal UCI write scope and method read/write grouping
if command -v python3 >/dev/null 2>&1; then
	python3 - "$ACL" "$RPC" <<'PY'
import json, re, sys

acl_path, rpc_path = sys.argv[1], sys.argv[2]
with open(acl_path, encoding='utf-8') as f:
    acl = json.load(f)['luci-app-zmesh']

src = open(rpc_path, encoding='utf-8').read()
m = re.search(r'const methods = \{(.*?)\n\};', src, re.S)
assert m, 'methods table not found in luci.zmesh'
exported = set(re.findall(r'^\t([A-Za-z0-9_]+):\s*\{', m.group(1), re.M))
assert len(exported) == 32, f'unexpected exported method count: {len(exported)}'

# sched_apply mutates bands/LEDs and is deliberately excluded from ACL (rpcd default-deny).
internal_only = {'sched_apply'}
read_expected = {
    'get_dashboard', 'get_config', 'get_roam_status', 'get_diag',
    'upgrade_status', 'roompon_query', 'get_ac_overview', 'get_topology_store', 'get_wifi_hint',
}
write_expected = {
    'save_quick', 'save_node_override', 'save_advanced', 'mesh_action',
    'rejoin', 'client_action', 'node_upgrade', 'roompon_apply',
    'roompon_call', 'roompon_result', 'save_ac_profile', 'delete_ac_profile',
    'save_ac_group', 'delete_ac_group', 'save_ac_node', 'delete_ac_node',
    'ac_reconcile', 'ac_rrm_plan', 'ac_poe_action', 'ac_wids_ack',
    'save_ac_guard', 'save_topology_store',
}

read_ubus = acl['read']['ubus']['luci.zmesh']
write_ubus = acl['write']['ubus']['luci.zmesh']
assert len(read_ubus) == len(set(read_ubus)), 'duplicate entries in read luci.zmesh ACL'
assert len(write_ubus) == len(set(write_ubus)), 'duplicate entries in write luci.zmesh ACL'
read_set, write_set = set(read_ubus), set(write_ubus)

assert not (read_set & write_set), f'methods in both read and write groups: {read_set & write_set}'
assert read_set == read_expected, f'read group mismatch: extra={read_set - read_expected}, missing={read_expected - read_set}'
assert write_set == write_expected, f'write group mismatch: extra={write_set - write_expected}, missing={write_expected - write_set}'
assert exported == (read_set | write_set | internal_only), \
    f'export coverage mismatch: {exported ^ (read_set | write_set | internal_only)}'
assert not (internal_only & (read_set | write_set)), 'internal-only method exposed in ACL'

assert acl['write']['uci'] == ['zmesh'], f"write.uci must be minimal: {acl['write']['uci']}"
file_write = acl['write'].get('file', {})
assert set(file_write) == {'/tmp/zmesh_fw_upload.bin', '/tmp/zmesh_roompon_fw.bin'}, \
    f'unexpected file write paths: {list(file_write)}'
print('PASS ACL JSON valid, write.uci minimal, all methods grouped read/write (sched_apply internal-only)')
PY
else
	fail "python3 required for JSON ACL assertions"
fi

# Locate host ucode interpreter (UCODE_BIN env overrides all discovery).
UCODE=""
if [ -n "${UCODE_BIN+x}" ]; then
	if [ ! -x "$UCODE_BIN" ]; then
		echo "SKIP: ucode interpreter not executable (UCODE_BIN=$UCODE_BIN); skipping ucode syntax and backhaul tests"
		exit 0
	fi
	UCODE="$UCODE_BIN"
else
	UCODE="$(command -v ucode 2>/dev/null || true)"
	if [ -z "$UCODE" ]; then
		d="$PKG"
		while [ -n "$d" ] && [ "$d" != "/" ]; do
			if [ -x "$d/staging_dir/hostpkg/bin/ucode" ]; then
				UCODE="$d/staging_dir/hostpkg/bin/ucode"
				break
			fi
			d="$(dirname "$d")"
		done
	fi
	if [ -z "$UCODE" ]; then
		for cand in /home/*/zwrt/staging_dir/hostpkg/bin/ucode; do
			if [ -x "$cand" ]; then
				UCODE="$cand"
				break
			fi
		done
	fi
fi

if [ -z "$UCODE" ] || [ ! -x "$UCODE" ]; then
	echo "SKIP: no ucode interpreter found; skipping ucode syntax and backhaul tests"
	exit 0
fi

UCODE_LIB_DIR="${UCODE_LIB:-}"
if [ -z "$UCODE_LIB_DIR" ]; then
	lib_candidate="$(cd "$(dirname "$UCODE")/../lib/ucode" 2>/dev/null && pwd || true)"
	if [ -n "$lib_candidate" ] && [ -d "$lib_candidate" ]; then
		UCODE_LIB_DIR="$lib_candidate"
	fi
fi
if [ -n "$UCODE_LIB_DIR" ]; then
	UCODE_PATH="$UCODE_LIB_DIR"
	export UCODE_PATH
fi

T="$(mktemp -d)"
trap 'rm -rf "$T"' EXIT INT TERM HUP

# 3. Syntax check of luci.zmesh with uci/ubus imports stubbed (host ucode lacks those modules)
sed -e "s|^import { connect } from 'ubus';|const connect = null;|" \
    -e "s|^import { cursor } from 'uci';|const cursor = null;|" \
    "$RPC" > "$T/luci.zmesh.stub.uc"
! grep -q -e "from 'uci'" -e "from 'ubus'" "$T/luci.zmesh.stub.uc" || \
	fail "failed to stub uci/ubus imports for syntax check"

if [ -n "$UCODE_LIB_DIR" ]; then
	"$UCODE" -L "$UCODE_LIB_DIR" -c -o "$T/luci.zmesh.out" "$T/luci.zmesh.stub.uc" || \
		fail "luci.zmesh ucode syntax check failed"
else
	"$UCODE" -c -o "$T/luci.zmesh.out" "$T/luci.zmesh.stub.uc" || \
		fail "luci.zmesh ucode syntax check failed"
fi
pass "luci.zmesh ucode syntax check (stubbed uci/ubus imports)"

# 4. mesh_backhaul_test.uc offline run (self-contained import stubs)
if [ -n "$UCODE_LIB_DIR" ]; then
	"$UCODE" -L "$UCODE_LIB_DIR" "$DIR/mesh_backhaul_test.uc" "$RPC" > "$T/backhaul.log" 2>&1 || {
		cat "$T/backhaul.log" >&2
		fail "mesh_backhaul_test.uc exited non-zero"
	}
else
	"$UCODE" "$DIR/mesh_backhaul_test.uc" "$RPC" > "$T/backhaul.log" 2>&1 || {
		cat "$T/backhaul.log" >&2
		fail "mesh_backhaul_test.uc exited non-zero"
	}
fi
cat "$T/backhaul.log"
! grep -q '^FAIL ' "$T/backhaul.log" || fail "mesh_backhaul_test.uc reported FAIL"
pass "mesh_backhaul_test.uc passed"

# 5. zmesh daemon P0 hardening:
#    - adopt login name whitelist (option injection via ssh argv)
#    - ssh helper secondary host/user validation
#    - scheduler sched_apply failures must be logged, never silent
ZPKG="$PKG/../zmesh"
[ -f "$ZPKG/src/daemon/zmesh_rpc.c" ] || fail "zmesh daemon source missing at $ZPKG"
USER_FN="$(sed -n '/static bool is_safe_adopt_user/,/^}/p' "$ZPKG/src/daemon/zmesh_rpc.c")"
[ -n "$USER_FN" ] || fail "is_safe_adopt_user() missing in zmesh_rpc.c"
printf '%s\n' "$USER_FN" | grep -q "s\[0\] == '-'" || fail "is_safe_adopt_user must reject leading '-'"
printf '%s\n' "$USER_FN" | grep -q 'i >= 32U' || fail "is_safe_adopt_user must cap username length"
grep -q 'is_safe_adopt_user(sc->user)' "$ZPKG/src/daemon/zmesh_rpc.c" || \
	fail "adopt handler must validate username before launching the helper"
grep -q 'invalid username' "$ZPKG/src/daemon/zmesh_rpc.c" || fail "adopt username rejection response missing"
pass "adopt username whitelist enforced before ssh helper"

grep -q 'case "\$USER_NAME" in' "$ZPKG/files/zmesh-ssh-adopt.sh" || \
	fail "zmesh-ssh-adopt.sh must validate USER_NAME"
grep -q 'case "\$HOST" in' "$ZPKG/files/zmesh-ssh-adopt.sh" || \
	fail "zmesh-ssh-adopt.sh must validate HOST"
grep -q "\[-\]\*" "$ZPKG/files/zmesh-ssh-adopt.sh" || \
	fail "zmesh-ssh-adopt.sh must reject leading '-' in host/user"
pass "zmesh-ssh-adopt.sh host/user whitelist guard present"

grep -q 'sched_apply %J failed' "$ZPKG/files/zmesh-sched.uc" || \
	fail "zmesh-sched.uc must log sched_apply failures"
pass "zmesh-sched.uc logs sched_apply failures instead of failing silently"
