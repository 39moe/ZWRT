#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# udhcpc hook for the temporary EPG B-plane macvlan interface (bp<vlan_id>).
# Configures the DHCP address and routes to operator EPG/auth networks only;
# never installs a default route.

mask2prefix() {
	local IFS=. o n=0
	for o in $1; do
		case "$o" in
			255) n=$((n + 8)) ;;
			254) n=$((n + 7)) ;;
			252) n=$((n + 6)) ;;
			248) n=$((n + 5)) ;;
			240) n=$((n + 4)) ;;
			224) n=$((n + 3)) ;;
			192) n=$((n + 2)) ;;
			128) n=$((n + 1)) ;;
			0) ;;
			*) return 1 ;;
		esac
	done
	echo "$n"
}

case "${1:-}" in
	bound|renew)
		gw="${router%% *}"
		case "${subnet:-}" in
			''|*[!0-9]*) prefix="$(mask2prefix "${subnet:-255.255.255.0}")" || prefix=24 ;;
			*) prefix="$subnet" ;;
		esac
		[ -n "$prefix" ] || prefix=24
		ip link set dev "$interface" up 2>/dev/null || true
		ip addr flush dev "$interface" 2>/dev/null || true
		ip addr add "$ip/$prefix" dev "$interface" 2>/dev/null || true
		for net in 222.68.0.0/16 218.83.0.0/16 124.75.0.0/16 222.73.0.0/16 180.169.0.0/16 30.170.0.0/16; do
			[ -n "$gw" ] && ip route replace "$net" via "$gw" dev "$interface" 2>/dev/null || true
		done
		;;
esac
exit 0
