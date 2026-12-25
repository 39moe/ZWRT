#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Host tests of zte-pon-tools: sh tests/run_tests.sh [CC]
set -eu

here="$(cd "$(dirname "$0")" && pwd)"
src="$here/../src"
CC="${1:-${CC:-cc}}"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT INT TERM

cat > "$tmp/hotplug-call" <<'EOF'
#!/bin/sh
leak=no
[ -e "/proc/$$/fd/77" ] && leak=yes
printf 'RUN %s\nACTION=%s\nIFNAME=%s\nPON_MODE=%s\nOLT_EQUIPMENT_ID=%s\nAUTH_STATUS=%s\nLEAK=%s\nEND\n' \
	"$1" "$ACTION" "$IFNAME" "$PON_MODE" "$OLT_EQUIPMENT_ID" "$AUTH_STATUS" "$leak" \
	>> "$(dirname "$0")/hotplug.log"
EOF
chmod 0755 "$tmp/hotplug-call"
mkdir "$tmp/hotplug.d"

"$CC" -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror -O1 -g \
	-DTEST_DIR="\"$tmp\"" \
	-DZTE_PON_FTTR_STATE_PATH="\"$tmp/zte-pon-fttr.state\"" \
	-DZTE_HOTPLUG_CALL="\"$tmp/hotplug-call\"" \
	-DZTE_HOTPLUG_DIR="\"$tmp/hotplug.d\"" \
	-I"$src" -o "$tmp/test_fttr_event" \
	"$here/test_fttr_event.c" "$src/fttr_event.c"
"$tmp/test_fttr_event"

# linux/zte_pon.h comes from zte-npu-native (Slot C) or 420-net-zx279133-pon.patch
mkdir -p "$tmp/include/linux" "$tmp/include/zte"
uapi_hdr="$here/../../../kernel/zte-npu-native/src/zte_pon_uapi.h"
if [ -r "$uapi_hdr" ]; then
	cp "$uapi_hdr" "$tmp/include/linux/zte_pon.h"
else
	awk '/^--- / { on = 0 }
		on && /^\+/ { print substr($0, 2) }
		/^\+\+\+ b\/include\/uapi\/linux\/zte_pon\.h/ { on = 1 }' \
		"$here"/../../../../target/linux/zte/patches-*/420-net-zx279133-pon.patch \
		> "$tmp/include/linux/zte_pon.h"
fi
npu_uapi_hdr="$here/../../../kernel/zte-npu-native/src/zte_npu_v2_uapi.h"
if [ -r "$npu_uapi_hdr" ]; then
	cp "$npu_uapi_hdr" "$tmp/include/zte/zte_npu_v2_uapi.h"
	for fa in "$here"/../../../../staging_dir/target-*/usr/include/linux/zte_flow_audit.h \
	          "$here"/../../../../build_dir/target-*/linux-zte_*/linux-*/include/uapi/linux/zte_flow_audit.h; do
		if [ -r "$fa" ]; then
			cp "$fa" "$tmp/include/linux/zte_flow_audit.h"
			break
		fi
	done
fi

host_os="$(uname -s)"
host_extra_inc=""
if [ "$host_os" = "Darwin" ] && [ ! -e /usr/include/linux/types.h ]; then
	mkdir -p "$tmp/darwin_inc/linux"
	host_extra_inc="-I$tmp/darwin_inc"
	cat > "$tmp/darwin_inc/linux/types.h" <<'EOF'
#ifndef _ZTE_TEST_LINUX_TYPES_H
#define _ZTE_TEST_LINUX_TYPES_H
#include <stdint.h>
typedef uint8_t  __u8;
typedef uint16_t __u16;
typedef uint32_t __u32;
typedef uint64_t __u64;
typedef int8_t   __s8;
typedef int16_t  __s16;
typedef int32_t  __s32;
typedef int64_t  __s64;
#endif
EOF
	cat > "$tmp/darwin_inc/linux/ioctl.h" <<'EOF'
#ifndef _ZTE_TEST_LINUX_IOCTL_H
#define _ZTE_TEST_LINUX_IOCTL_H
#include <sys/ioctl.h>
#endif
EOF
fi

if [ "$host_os" = "Linux" ]; then
	"$CC" -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Werror -O1 -g \
		-I"$tmp/include" -I"$src" -o "$tmp/test_olt_reboot" \
		"$here/test_olt_reboot.c" "$src/uci_cfg.c" "$src/omci_mib.c" \
		"$src/omci_flow.c" -lm
	"$tmp/test_olt_reboot"

	"$CC" -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Werror -O1 -g \
		-I"$tmp/include" -I"$src" -o "$tmp/test_mgmt_vlan" \
		"$here/test_mgmt_vlan.c" "$src/uci_cfg.c" "$src/omci_mib.c" \
		"$src/omci_flow.c" -lm
	"$tmp/test_mgmt_vlan"

	"$CC" -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Werror -O1 -g \
		-Wl,--wrap=ioctl \
		-DZTE_PON_FTTR_STATE_PATH="\"$tmp/zte-pon-fttr.state\"" \
		-DZTE_HOTPLUG_DIR="\"$tmp/hotplug.d\"" \
		-I"$tmp/include" -I"$src" -o "$tmp/test_epon_reset" \
		"$here/test_epon_reset.c" "$src/uci_cfg.c" "$src/omci_mib.c" \
		"$src/omci_flow.c" "$src/epon_oam.c" "$src/pon_peers.c" \
		"$src/fttr_event.c" -lm
	"$tmp/test_epon_reset"
else
	repo_root="$(cd "$here/../../../.." && pwd)"
	cross_cc=""
	for cand in "$repo_root"/staging_dir/toolchain-*/bin/aarch64-openwrt-linux-musl-gcc; do
		if [ -x "$cand" ]; then
			cross_cc="$cand"
			break
		fi
	done
	if [ -n "$cross_cc" ]; then
		STAGING_DIR="$repo_root/staging_dir" "$cross_cc" -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Werror -O1 -g \
			-I"$tmp/include" -I"$src" -o "$tmp/test_olt_reboot.aarch64" \
			"$here/test_olt_reboot.c" "$src/uci_cfg.c" "$src/omci_mib.c" \
			"$src/omci_flow.c" -lm
		STAGING_DIR="$repo_root/staging_dir" "$cross_cc" -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Werror -O1 -g \
			-I"$tmp/include" -I"$src" -o "$tmp/test_mgmt_vlan.aarch64" \
			"$here/test_mgmt_vlan.c" "$src/uci_cfg.c" "$src/omci_mib.c" \
			"$src/omci_flow.c" -lm
		STAGING_DIR="$repo_root/staging_dir" "$cross_cc" -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Werror -O1 -g \
			-Wl,--wrap=ioctl \
			-DZTE_PON_FTTR_STATE_PATH="\"$tmp/zte-pon-fttr.state\"" \
			-DZTE_HOTPLUG_DIR="\"$tmp/hotplug.d\"" \
			-I"$tmp/include" -I"$src" -o "$tmp/test_epon_reset.aarch64" \
			"$here/test_epon_reset.c" "$src/uci_cfg.c" "$src/omci_mib.c" \
			"$src/omci_flow.c" "$src/epon_oam.c" "$src/pon_peers.c" \
			"$src/fttr_event.c" -lm
		echo "PASS: cross-compile Linux-only tests (test_olt_reboot, test_mgmt_vlan, test_epon_reset)"
	else
		echo "SKIP: Linux-only tests (adjtimex / -Wl,--wrap=ioctl) on $host_os"
	fi
fi

"$CC" -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Werror -O1 -g \
	$host_extra_inc -I"$tmp/include" -I"$src" -o "$tmp/test_omci_redact" \
	"$here/test_omci_redact.c" "$src/uci_cfg.c" "$src/pon_peers.c" -lm
"$tmp/test_omci_redact"

core_src="$here/../../zte-core/src"
"$CC" -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Werror -O1 -g \
	-DZTE_CORE_MULTICALL -DZTE_CORE_UNIT_TEST \
	$host_extra_inc -I"$tmp/include" -I"$src" -I"$core_src" -o "$tmp/test_g100_pon" \
	"$here/test_g100_pon.c" "$src/uci_cfg.c" "$src/pon_calibrate.c" \
	"$src/pon_calib_bin.c" "$src/pon_calib_jffs2.c" \
	"$core_src/zte_core_common.c" -lz -lm
"$tmp/test_g100_pon"

# BUG-G100-PON-04: symmetric 10G optics capability gate (GN28L96 vs GN28L95/GN28L97)
init_script="$here/../files/zte-pond.init"
mgr_script="$here/../../luci-app-zte-pon/root/usr/sbin/zte-pon-mgr"
rpcd_script="$here/../../luci-app-zte-pon/root/usr/share/rpcd/ucode/luci.zte-pon"
mkdir -p "$tmp/dt_pon"

assert_eq() {
	if [ "$1" != "$2" ]; then
		echo "FAIL ($3): got '$1', want '$2'" >&2
		exit 1
	fi
}

# 1) zte-pond.init capability detection & sanitize_pon_uci_mode checks
(
	# shellcheck source=/dev/null
	. "$init_script"
	CALIB_STATE="$tmp/calib.state"
	ZTE_PON_DT_DIR="$tmp/dt_pon"
	uci_mode_file="$tmp/uci_mode"
	logger() { :; }
	uci() {
		[ "${1:-}" = "-q" ] && shift
		case "${1:-}" in
			get)
				if [ "${2:-}" = "pon.main.mode" ]; then
					cat "$uci_mode_file" 2>/dev/null || true
				fi
				return 0
				;;
			set)
				case "${2:-}" in
					pon.main.mode=*)
						printf '%s' "${2#pon.main.mode=}" > "$uci_mode_file"
						;;
				esac
				return 0
				;;
			commit) return 0 ;;
		esac
		return 0
	}

	printf 'calib_chip=GN28L96\n' > "$CALIB_STATE"
	has_symmetric_10g_optics || { echo "FAIL: zte-pond.init GN28L96 sym10g" >&2; exit 1; }
	assert_eq "$(detect_supported_pon_modes)" "xgpon xgspon 10gepon_asym 10gepon_sym" "init GN28L96 modes"
	assert_eq "$(clamp_supported_pon_mode xgspon)" "xgspon" "init GN28L96 clamp xgspon"
	assert_eq "$(clamp_supported_pon_mode 10gepon_sym)" "10gepon_sym" "init GN28L96 clamp 10gepon_sym"

	printf 'xgspon' > "$uci_mode_file"
	sanitize_pon_uci_mode
	assert_eq "$(cat "$uci_mode_file")" "xgspon" "init GN28L96 sanitize keeps xgspon"

	printf '10gepon_sym' > "$uci_mode_file"
	sanitize_pon_uci_mode
	assert_eq "$(cat "$uci_mode_file")" "10gepon_sym" "init GN28L96 sanitize keeps 10gepon_sym"

	for asym_chip in GN28L95 GN28L97; do
		printf 'calib_chip=%s\n' "$asym_chip" > "$CALIB_STATE"
		if has_symmetric_10g_optics; then
			echo "FAIL: zte-pond.init $asym_chip must not be sym10g" >&2
			exit 1
		fi
		assert_eq "$(detect_supported_pon_modes)" "xgpon 10gepon_asym" "init $asym_chip modes"
		assert_eq "$(clamp_supported_pon_mode xgspon)" "xgpon" "init $asym_chip clamp xgspon"
		assert_eq "$(clamp_supported_pon_mode 10gepon_sym)" "10gepon_asym" "init $asym_chip clamp 10gepon_sym"
	done
)

# 2) zte-pon-mgr capabilities JSON & helper checks
sed "s|^CALIB_STATE=.*|CALIB_STATE=\"$tmp/calib.state\"|" "$mgr_script" > "$tmp/zte-pon-mgr.test"
chmod 0755 "$tmp/zte-pon-mgr.test"

printf 'calib_chip=GN28L96\n' > "$tmp/calib.state"
mgr_caps="$(ZTE_PON_DT_DIR="$tmp/dt_pon" sh "$tmp/zte-pon-mgr.test" capabilities)"
assert_eq "$mgr_caps" \
	'{"dual_bob":false,"symmetric_10g":true,"supported_modes":["xgpon","xgspon","10gepon_asym","10gepon_sym"]}' \
	"mgr GN28L96 capabilities"

for asym_chip in GN28L95 GN28L97; do
	printf 'calib_chip=%s\n' "$asym_chip" > "$tmp/calib.state"
	mgr_caps="$(ZTE_PON_DT_DIR="$tmp/dt_pon" sh "$tmp/zte-pon-mgr.test" capabilities)"
	assert_eq "$mgr_caps" \
		'{"dual_bob":false,"symmetric_10g":false,"supported_modes":["xgpon","10gepon_asym"]}' \
		"mgr $asym_chip capabilities"
done

# 3) luci.zte-pon ucode syntax + get_capabilities() runtime checks (when ucode is available)
ucode_bin="$(command -v ucode 2>/dev/null || true)"
if [ -z "$ucode_bin" ]; then
	repo_root="$(cd "$here/../../../.." && pwd)"
	for cand in "$repo_root"/staging_dir/host*/bin/ucode; do
		if [ -x "$cand" ]; then
			ucode_bin="$cand"
			break
		fi
	done
fi

if [ -n "$ucode_bin" ] && [ -r "$rpcd_script" ]; then
	mkdir -p "$tmp/ucode_lib"
	cat > "$tmp/ucode_lib/uci.uc" <<'EOF'
export function cursor() { return {}; };
EOF
	"$ucode_bin" -L "$tmp/ucode_lib" -c -o "$tmp/luci.zte-pon.uc" "$rpcd_script"
	sed \
		-e "s|const CALIB_STATE = '/var/run/zte-pon-calib.state';|const CALIB_STATE = '$tmp/calib.state';|" \
		-e "s|function find_pon_dt_dir() {|function find_pon_dt_dir() { return '$tmp/dt_pon';|" \
		-e "s|return { 'luci.zte-pon': methods };|return { 'luci.zte-pon': methods, _get_capabilities: get_capabilities };|" \
		"$rpcd_script" > "$tmp/luci.zte-pon.test.uc"
	cat > "$tmp/test_rpcd_caps.uc" <<EOF
'use strict';
import { writefile } from 'fs';
function check(chip, wantSym, wantModes) {
	writefile('$tmp/calib.state', 'calib_chip=' + chip + '\\n');
	const mod = loadfile('$tmp/luci.zte-pon.test.uc')();
	const caps = mod._get_capabilities();
	if (caps.symmetric_10g !== wantSym)
		die('FAIL: rpcd ' + chip + ' symmetric_10g=' + caps.symmetric_10g);
	if (join(' ', caps.supported_modes) != wantModes)
		die('FAIL: rpcd ' + chip + ' supported_modes=' + join(' ', caps.supported_modes));
}
check('GN28L96', true, 'xgpon xgspon 10gepon_asym 10gepon_sym');
check('GN28L95', false, 'xgpon 10gepon_asym');
check('GN28L97', false, 'xgpon 10gepon_asym');
print('PASS: luci.zte-pon ucode syntax + get_capabilities (GN28L96/GN28L95/GN28L97)\\n');
EOF
	"$ucode_bin" -L "$tmp/ucode_lib" "$tmp/test_rpcd_caps.uc"
else
	echo "SKIP: ucode not found; skipped luci.zte-pon syntax/runtime check"
fi

echo "PASS: BUG-G100-PON-04 symmetric 10G capability gate (GN28L96 vs GN28L95/GN28L97)"
