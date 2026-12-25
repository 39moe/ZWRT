#!/bin/sh
# Render the ruleset with fullcone NAT off and on and check which zones get
# the conntrack helpers. Needs a prepared firewall4 source tree, whose own
# mocks are used; nothing on the system is changed.
#
# Example:
#   sh test-fullcone-helpers.sh /path/to/prepared/firewall4 [/path/to/ucode]

src="$1"
ucode="${2:-ucode}"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
fails=0

check() {
	if [ "$2" = "$3" ]; then
		echo "PASS $1"
	else
		echo "FAIL $1: got $2, expected $3"
		fails=$((fails + 1))
	fi
}

count() {
	grep -c -- "$1" "$work/out"
}

cd "$src" || exit 1
mkdir -p "$work/files/uci" "$work/files/fs"
echo 0x1103 > "$work/files/fs/open~_sys_class_net_testwan_flags.txt"
cat > "$work/in" <<'EOF'
{%
	include("./root/usr/share/firewall4/main.uc", {
		getenv: (varname) => varname == 'ACTION' ? 'print' : null
	})
%}
EOF

for fullcone in 0 1; do
	cat > "$work/files/uci/firewall.json" <<-EOF
	{
		"defaults": [ { "fullcone": "$fullcone", "fullcone6": "0" } ],
		"zone": [
			{ "name": "lan", "device": [ "br-lan" ] },
			{ "name": "wan", "device": [ "testwan" ], "masq": "1" }
		]
	}
	EOF
	if ! "$ucode" -S -T, -L./tests/lib -L./root/usr/share/ucode \
		-D MOCK_SEARCH_PATH='["'"$work"'/files", "./tests/mocks"]' \
		-l mocklib -l fw4 - < "$work/in" > "$work/out" 2> "$work/err"; then
		cat "$work/err"
		exit 1
	fi

	check "fullcone=$fullcone: fullcone rules" "$(count ' fullcone comment ')" "$((fullcone * 2))"
	check "fullcone=$fullcone: jump to helper_lan" "$(count 'jump helper_lan')" 1
	check "fullcone=$fullcone: ftp helper for lan" \
		"$(sed -n '/chain helper_lan/,/}/p' "$work/out" | grep -c 'tcp dport 21 ct helper set "ftp"')" 1
	check "fullcone=$fullcone: no helpers for a masqueraded zone" "$(count 'helper_wan')" 0
done

[ "$fails" = 0 ]
