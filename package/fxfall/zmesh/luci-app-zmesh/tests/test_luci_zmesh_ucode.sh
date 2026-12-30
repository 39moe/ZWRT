#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# ucode unit tests for luci.zmesh: UTF-8 byte-level bidi filtering and
# negative noise caching (requires ucode, e.g. on the router or OpenWrt SDK).
set -eu

DIR="$(cd "$(dirname "$0")" && pwd)"
SRC="$DIR/../root/usr/share/rpcd/ucode/luci.zmesh"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

if ! command -v ucode >/dev/null 2>&1; then
	echo "SKIP: ucode not available"
	exit 0
fi

# Extract the two standalone helper groups from the RPC handler.
awk '/^\/\* ucode ord\(str, i\)/ { p=1 } /^function gen_random_hex16\(/ { p=0 } p' "$SRC" > "$TMP/helpers.uc"
awk '/^const NOISE_CACHE_TTL = / { p=1 } /^function calc_snr_db\(/ { p=0 } p' "$SRC" > "$TMP/noise.uc"

{
	echo "import { popen, readfile } from 'fs';"
	cat "$TMP/helpers.uc" "$TMP/noise.uc"
} > "$TMP/test.uc"
cat >> "$TMP/test.uc" <<'EOF'
/* 1. ord() returns a UTF-8 byte, not a code point. */
if (ord("\u200b", 0) != 0xe2 || length("\u200b") != 3)
	die('ucode byte semantics unexpected');

/* 2. bidi / zero-width format characters are stripped as byte sequences. */
if (clean_text('a\u200b\u200c\u200d\u200e\u200fb', 64) != 'ab')
	die('clean_text U+200B..U+200F not stripped');
if (clean_text('a\u202a\u202b\u202c\u202d\u202eb', 64) != 'ab')
	die('clean_text U+202A..U+202E not stripped');
if (clean_text('a\u2066\u2067\u2068\u2069\ufeffb', 64) != 'ab')
	die('clean_text U+2066..U+2069 / U+FEFF not stripped');
if (clean_text('  客厅\u202e  ', 64) != '客厅')
	die('clean_text CJK with bidi override');
if (strip_bidi_format('拓扑') != '拓扑')
	die('strip_bidi_format preserved valid UTF-8');

/* 3. Negative noise caching: two lookups without survey data fork iw once. */
if (read_wifi_noise_dbm('wlan0') != null)
	die('expected null noise for stub iw');
if (read_wifi_noise_dbm('wlan0') != null)
	die('expected cached null noise for stub iw');
print('UCODE_TESTS_PASS');
EOF

mkdir -p "$TMP/bin"
cat > "$TMP/bin/iw" <<'EOF'
#!/bin/sh
echo x >> "$ZMESH_IW_CALLS"
EOF
chmod +x "$TMP/bin/iw"

ZMESH_IW_CALLS="$TMP/iw_calls" PATH="$TMP/bin:$PATH" ucode "$TMP/test.uc" > "$TMP/out"
grep -q 'UCODE_TESTS_PASS' "$TMP/out"
calls="$(wc -l < "$TMP/iw_calls" | tr -d ' ')"
if [ "$calls" != "1" ]; then
	echo "FAIL: negative cache iw forks=$calls (expected 1)"
	exit 1
fi
grep -q "(k == 'zmesh.fp.custom.v1') ? 3500000 : 60000" "$SRC"
grep -q "value_error != null" "$SRC"
echo "ucode unit tests: 5 passed (bidi byte filtering + negative noise cache, iw forks=1); topology limit aligned to 3500000"
