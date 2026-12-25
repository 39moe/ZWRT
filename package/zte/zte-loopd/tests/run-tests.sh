#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# zte-loopd on real Linux bridges with veth cables. Needs a C compiler, ip and
# unprivileged user namespaces.
set -eu

DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)

# init <lan device>: the bridge that the init script gives to the daemon
init() (
	config_load() { :; }
	config_get_bool() { eval "$1=1"; }
	config_get() { eval "$1=$4"; }
	procd_open_instance() { :; }
	procd_set_param() { [ "$1" != command ] || echo "$4"; }
	procd_append_param() { :; }
	procd_close_instance() { :; }
	uci() { [ "$3" != network.lan.device ] || echo "$dev"; }
	dev=$1
	. "$DIR/../files/zte-loopd.init"
	start_service
)

if [ "${1:-}" != "in" ]; then
	for t in :br-lan br-lan:br-lan br-lan.1:br-lan lan1:lan1; do
		[ "$(init "${t%%:*}")" = "${t#*:}" ] || { echo "FAIL init script: $t"; exit 1; }
	done
	echo "ok   init script: bridge"
	OUT=$(mktemp -d)
	trap 'rm -rf "$OUT"' EXIT
	${CC:-cc} -std=gnu11 -Wall -Wextra -Werror -O2 -g -fsanitize=address,undefined \
		"$DIR/../src/zte_loopd.c" -o "$OUT/zte-loopd"
	unshare -rnm true 2>/dev/null || { echo "SKIP: no user namespaces"; exit 0; }
	OUT="$OUT" unshare -rnm sh "$0" in
	exit
fi

mount -t sysfs sysfs /sys
cd "$OUT"
fails=0
pids=

# cable <a> <bridge> <b> <bridge>
cable() {
	ip link add "$1" type veth peer name "$3"
	ip link set "$1" master "$2" up
	ip link set "$3" master "$4" up
}
newbr() {
	local b
	for b in "$@"; do
		ip link add "$b" type bridge
		ip link set "$b" up
	done
}
# unit <name> <options>: a daemon on bridge br-<name>
unit() {
	local n=$1
	shift
	./zte-loopd -V -v -i 300 -s "$OUT/$n" -b "br-$n" "$@" 2>>"log.$n" &
	pids="$pids $!"
	eval "pid_$n=$!"
}
clean() {
	local d
	kill $pids 2>/dev/null || true
	wait
	pids=
	for d in $(ls /sys/class/net); do
		ip link del "$d" 2>/dev/null || true
	done
	rm -f log.* a b m s
}
up() {
	case "$(cat "/sys/class/net/$1/flags")" in *[13579bdf]) return 0 ;; esac
	return 1
}
down() { ! up "$1"; }
# within <seconds> <command>
within() {
	local n=$(($1 * 10))
	shift
	while [ "$n" -gt 0 ]; do
		"$@" 2>/dev/null && return 0
		sleep 0.1
		n=$((n - 1))
	done
	return 1
}
check() {
	local what=$1
	shift
	if "$@"; then
		echo "ok   $what"
	else
		echo "FAIL $what"
		tail -n 5 log.* a b m s 2>/dev/null || true
		fails=$((fails + 1))
	fi
}
quiet() { ! grep -qi loop\ b "log.$1"; }

# Two units on one cable, clients behind a switch: nothing to find
newbr br-a br-b sw
cable a1 br-a b1 br-b
cable a2 br-a s1 sw
unit a; unit b
sleep 3
check "no loop: nothing said about a" quiet a
check "no loop: nothing said about b" quiet b
check "no loop: ports up" up a1
check "no loop: ports up" up b1
check "state file" grep -q "^port a1 ok" a
clean

# A cable from one port to another one
newbr br-a
cable a1 br-a a2 br-a
unit a -t 2
check "cable a1-a2: a2 off" within 4 down a2
check "cable a1-a2: a1 stays" up a1
check "cable a1-a2: state" grep -q "^port a2 shut, loop with a1" a
check "tried again after the time" within 4 up a2
check "and off again" within 4 down a2
clean

# Two cables to one switch; one is pulled while the port is off
newbr br-a sw
cable a1 br-a s1 sw
cable a2 br-a s2 sw
unit a -t 2
check "two cables to a switch: one off" within 4 down a2
ip link set s1 nomaster
sleep 4
check "loop removed: port back" up a2
check "loop removed: watched again" grep -q "^port a2 ok" a
clean

# A switch with a cable to itself
newbr br-a sw
cable a1 br-a s1 sw
unit a
cable x sw y sw
check "loop in a switch: its port off" within 8 down a1
kill -9 "$pid_a"
wait "$pid_a" 2>/dev/null || true
check "killed: port still off" down a1
ip link del x
unit a
check "started again: port on" within 2 up a1
clean

# SIGTERM puts everything back
newbr br-a
cable a1 br-a a2 br-a
unit a
check "before the stop: off" within 4 down a2
kill "$pid_a"
wait "$pid_a" 2>/dev/null || true
check "stopped: on" up a2
check "stopped: no state file" [ ! -e a ]
clean

# Brought up by netifd or by hand: watched again at once
newbr br-a
cable a1 br-a a2 br-a
unit a
check "off" within 4 down a2
ip link set a2 up
check "brought up: seen" within 2 grep -q "a2 was brought up again" log.a
check "brought up: off again" within 4 down a2
# Taken out of the bridge, for example as WAN port
ip link set a2 nomaster
check "out of the bridge: left up" within 2 up a2
clean

# STP and VLAN filtering: not our job
newbr br-a
ip link set br-a type bridge stp_state 1 forward_delay 200
cable a1 br-a a2 br-a
unit a
sleep 3
check "STP: a1 up" up a1
check "STP: a2 up" up a2
check "STP: state" grep -q "^bridge br-a not watched: STP" a
clean

newbr br-a
ip link set br-a type bridge vlan_filtering 1
ip link add link br-a name br-a.1 type vlan id 1
ip link set br-a.1 up
cable a1 br-a a2 br-a
unit a
sleep 3
check "VLAN filtering: a1 up" up a1
check "VLAN filtering: a2 up" up a2
check "VLAN filtering: state" grep -q "^bridge br-a not watched: VLAN" a
check "VLAN filtering: log" grep -q "br-a not watched: VLAN" log.a
clean

for dev in br-a.1 lan9 br-none; do
	newbr br-a
	ip link add link br-a name br-a.1 type vlan id 1
	ip link set br-a.1 up
	ip link add lan9 type veth peer name lan8
	unit a -b "$dev"
	check "-b $dev: said that it is not watched" within 3 grep -qE "^bridge $dev not " a
	check "-b $dev: log" quiet a
	clean
done

# Ports that lead elsewhere
newbr br-a sw
cable a1 br-a wan1 br-a
ip link add link a1 name a1.100 type vlan id 100
unit a
sleep 2
check "WAN and VLAN uplink: up" up wan1
check "WAN and VLAN uplink: up" up a1
check "VLAN uplink: state" grep -q "^port a1 not watched: VLAN" a
clean

# Isolated by zmesh-agent: these two do not make a loop
newbr br-a sw
cable a1 br-a s1 sw
cable a2 br-a s2 sw
ip link set a1 type bridge_slave isolated on
ip link set a2 type bridge_slave isolated on
unit a
sleep 2
check "isolated: up" up a1
check "isolated: up" up a2
clean

# Slave (s) on the fibre and on a cable of the master (m) at the same time
newbr br-m br-s
cable m1 br-m s1 br-s
unit m; unit s -a
cable fttr0 br-m pon br-s
sleep 3
for p in m1 s1 fttr0 pon; do
	check "fibre and cable: $p up" up "$p"
done
clean

# Two cables between two units: exactly one goes, whoever is first
for i in 1 2 3 4; do
	newbr br-a br-b
	unit a; unit b
	cable a1 br-a b2 br-b
	cable a2 br-a b1 br-b
	one_off() {
		cnt=0
		for p in a1 a2 b1 b2; do down $p && cnt=$((cnt + 1)); done
		[ $cnt -eq 1 ]
	}
	check "two units, two cables: one port off" within 6 one_off
	sleep 1
	check "two units, two cables: only one" one_off
	clean
done

# The loop is behind unit b, which is behind a: b deals with it
newbr br-a br-b sw
cable a1 br-a b1 br-b
cable b2 br-b s1 sw
unit a -i 1000; unit b -i 1000
sleep 2
cable x sw y sw
check "loop behind b: b2 off" within 15 down b2
sleep 2
check "loop behind b: b1 up" up b1
check "loop behind b: a1 up" up a1
clean

# Access point: the loop is on the side of the main router
newbr br-a sw
cable a1 br-a s1 sw
ip addr add 10.9.0.2/24 dev br-a
ip link add gw type veth peer name g1
ip link set g1 master sw up
ip link set gw up
ip route add default via 10.9.0.1
ip neigh add 10.9.0.1 lladdr "$(cat /sys/class/net/gw/address)" dev br-a
unit a
bridge fdb replace "$(cat /sys/class/net/gw/address)" dev a1 master static
check "uplink known" within 6 grep -q "^uplink a1" a
cable x sw y sw
check "loop at the main router: told" within 8 grep -q "left on, it leads" log.a
check "loop at the main router: port stays" up a1
clean

# The same without a known gateway
newbr br-a sw
cable a1 br-a s1 sw
unit a -a
cable x sw y sw
check "access point, no gateway: told" within 8 grep -q "left on, it may lead" log.a
check "access point, no gateway: port stays" up a1
clean

# A default route on the LAN, but the gateway has not answered yet; no -a
newbr br-a sw
cable a1 br-a s1 sw
ip addr add 10.9.0.2/24 dev br-a
ip route add default via 10.9.0.1
cable x sw y sw
unit a
check "gateway not resolved: told" within 8 grep -q "left on, it may lead" log.a
check "gateway not resolved: port stays" up a1
clean

# Slave with a looped switch of its own; main router behind the port $1. The
# loop is there first. pon: known by its link. fttr9: only by the bridge table.
slave() {
	newbr br-s br-m sw
	cable s1 br-s x1 sw
	cable "$1" br-s m1 br-m
}
gateway() {
	ip addr add 10.9.0.2/24 dev br-s
	ip route add default via 10.9.0.1
	ip neigh add 10.9.0.1 lladdr 02:00:00:00:09:01 dev br-s
	bridge fdb replace 02:00:00:00:09:01 dev "$1" master static
}
for port in pon fttr9; do
	slave $port
	gateway $port
	cable x sw y sw
	unit s -a
	check "slave, $port, loop at the start: s1 off" within 8 down s1
	check "slave, $port: uplink" grep -qE "^uplink (other|pon)" s
	kill "$pid_s"
	wait "$pid_s" 2>/dev/null || true
	check "slave, $port, stopped: s1 on" up s1
	unit s -a
	check "slave, $port, started again: s1 off" within 8 down s1
	check "slave, $port: up" up $port
	clean
done

# No default route, no lease: the link of the fibre is enough
slave pon
cable x sw y sw
unit s -a
check "slave, no gateway: s1 off" within 8 down s1
clean

# Fibre unplugged: s1 may be the cable to the main router
slave pon
ip link set m1 down
cable x sw y sw
unit s -a
check "slave, no fibre: told" within 8 grep -q "left on, it may lead" log.s
sleep 2
check "slave, no fibre: s1 stays" up s1
clean

# Loop on the cable to the main router from the start, gateway in the table
# there: that proves nothing, so nothing is shut
slave fttr9
gateway s1
cable x sw y sw
unit s -a
check "loop on the uplink at the start: told" within 8 grep -q "left on, it may lead" log.s
sleep 2
check "loop on the uplink at the start: s1 stays" up s1
clean

[ "$fails" -eq 0 ] && echo "all passed" || { echo "$fails failed"; exit 1; }
