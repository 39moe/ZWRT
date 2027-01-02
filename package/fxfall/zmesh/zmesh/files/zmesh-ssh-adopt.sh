#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# zmesh-ssh-adopt.sh — Non-blocking SSH One-Click Controlled-Node Deployer
#                      for OpenWrt (23.05-25.12/ZWRT/QWRT) & SSH-unlocked Xiaomi MiWiFi.
#
# Invoked by zmeshd `zmesh.nodes.adopt` (proto="zmesh_ext"):
#   zmesh-ssh-adopt.sh <host> <port> <user> <al_mac> <bridge> <profile> <run_dir>
# Secrets are passed strictly via child environment variables (NEVER in argv/ps):
#   ZMESH_ADOPT_SSH_PASS — SSH password (optional when SSH key auth is active)
#   ZMESH_ADOPT_PAIR_PSK — 32-hex HMAC-SHA256 pairing PSK for ZMesh-Ext v1.2
set -eu

HOST="${1:-}"
PORT="${2:-22}"
USER_NAME="${3:-root}"
AL_MAC="${4:-}"
BRIDGE="${5:-br-lan}"
PROFILE="${6:-auto}"
RUN_DIR="${7:-/var/run/zmesh}"

[ -n "$HOST" ] || exit 2
case "$PORT" in
	''|*[!0-9]*|0) PORT=22 ;;
esac
# Defense in depth: zmeshd validates both fields, but never let a crafted
# host/user reach ssh as an option or shell token. Dropbear's ssh shim does
# not accept OpenSSH's -o flags, so the whitelist is the primary guard and
# the composed destination can never start with '-'.
case "$HOST" in
	[-]*|*[!A-Za-z0-9_.:-]*) exit 2 ;;
esac
case "$USER_NAME" in
	''|[-]*|*[!A-Za-z0-9_.-]*) exit 2 ;;
esac
[ "${#HOST}" -le 120 ] || exit 2
[ "${#USER_NAME}" -le 32 ] || exit 2
mkdir -p "$RUN_DIR"
STATE_FILE="${RUN_DIR}/adopt-${HOST}.json"

write_state() {
	_st="$1"
	_msg="$2"
	printf '{"host":"%s","al_mac":"%s","status":"%s","message":"%s"}\n' \
		"$HOST" "$AL_MAC" "$_st" "$_msg" > "${STATE_FILE}.tmp"
	mv "${STATE_FILE}.tmp" "$STATE_FILE"
}

run_ssh() {
	if [ -n "${ZMESH_ADOPT_SSH_PASS:-}" ] && command -v sshpass >/dev/null 2>&1; then
		SSHPASS="$ZMESH_ADOPT_SSH_PASS" export SSHPASS
		if command -v ssh >/dev/null 2>&1; then
			sshpass -e ssh -p "$PORT" \
				-o StrictHostKeyChecking=no \
				-o UserKnownHostsFile=/dev/null \
				-o ConnectTimeout=8 \
				"${USER_NAME}@${HOST}" "$@"
			return $?
		elif command -v dbclient >/dev/null 2>&1; then
			sshpass -e dbclient -y -p "$PORT" "${USER_NAME}@${HOST}" "$@"
			return $?
		fi
	fi
	if command -v ssh >/dev/null 2>&1; then
		ssh -p "$PORT" \
			-o BatchMode=yes \
			-o StrictHostKeyChecking=no \
			-o UserKnownHostsFile=/dev/null \
			-o ConnectTimeout=8 \
			"${USER_NAME}@${HOST}" "$@"
	elif command -v dbclient >/dev/null 2>&1; then
		dbclient -y -i /etc/dropbear/dropbear_ed25519_host_key \
			-p "$PORT" "${USER_NAME}@${HOST}" "$@"
	else
		return 127
	fi
}

write_state "probing" "probing remote OS and CPU architecture"

PROBE_OUT="$(run_ssh '
	ARCH=$(uname -m 2>/dev/null || echo unknown)
	if [ -f /etc/xiaoqiang_version ]; then
		OS=miwifi
	elif [ -f /etc/openwrt_release ]; then
		OS=openwrt
	else
		OS=linux
	fi
	ROLE=candidate
	if pgrep -x zmeshd >/dev/null 2>&1; then
		ROLE=controller
	elif [ -f /tmp/zte_fttrd.status ] && grep -q '"laser_on"[[:space:]]*:[[:space:]]*true' /tmp/zte_fttrd.status 2>/dev/null; then
		ROLE=controller
	elif [ -f /etc/xiaoqiang_version ]; then
		XQ_NM=$(uci -q get xiaoqiang.common.NETMODE 2>/dev/null || true)
		if [ "$XQ_NM" = "whc_cap" ] || [ "$XQ_NM" = "cap" ]; then
			ROLE=controller
		fi
	fi
	HAS_BIN=0
	[ -x /usr/sbin/zmesh-agent ] || [ -x /data/zmesh-agent/zmesh-agent ] && HAS_BIN=1
	printf "%s %s %s %s\n" "$OS" "$ARCH" "$ROLE" "$HAS_BIN"
' 2>/dev/null || true)"

if [ -z "$PROBE_OUT" ]; then
	write_state "ssh_failed" "SSH connection or authentication failed (FG-ZMA-21)"
	exit 1
fi

set -- $PROBE_OUT
REM_OS="${1:-unknown}"
REM_ARCH="${2:-unknown}"
REM_ROLE="${3:-candidate}"
REM_HAS_BIN="${4:-0}"

if [ "$REM_ROLE" = "controller" ]; then
	write_state "refused_controller" "remote router is already acting as an active Mesh/FTTR/CAP controller"
	exit 1
fi

LOCAL_ARCH="$(uname -m 2>/dev/null || echo unknown)"
AGENT_BIN=""
for cand in \
	"/usr/share/zmesh/agents/zmesh-agent-${REM_ARCH}" \
	"/usr/libexec/zmesh/zmesh-agent-${REM_ARCH}"; do
	if [ -f "$cand" ]; then
		AGENT_BIN="$cand"
		break
	fi
done
if [ -z "$AGENT_BIN" ] && [ "$REM_ARCH" = "$LOCAL_ARCH" ] && [ -x /usr/sbin/zmesh-agent ]; then
	AGENT_BIN="/usr/sbin/zmesh-agent"
fi

if [ -z "$AGENT_BIN" ] && [ "$REM_HAS_BIN" != "1" ]; then
	write_state "missing_binary" "no static zmesh-agent binary for ${REM_ARCH}"
	exit 1
fi

if [ "$REM_OS" = "miwifi" ]; then
	DEST_DIR="/data/zmesh-agent"
	DEST_BIN="/data/zmesh-agent/zmesh-agent"
	BACKEND="miwifi"
else
	DEST_DIR="/etc/zmesh-agent"
	DEST_BIN="/usr/sbin/zmesh-agent"
	BACKEND="openwrt"
fi
[ "$PROFILE" = "qwrt" ] && BACKEND="qwrt"

if [ -n "$AGENT_BIN" ]; then
	write_state "uploading" "streaming static zmesh-agent to ${REM_OS} (${REM_ARCH})"
	if ! run_ssh "mkdir -p '$DEST_DIR' && cat > '${DEST_BIN}.new' && chmod 0755 '${DEST_BIN}.new' && mv '${DEST_BIN}.new' '$DEST_BIN'" < "$AGENT_BIN"; then
		write_state "upload_failed" "failed to stream zmesh-agent binary"
		exit 1
	fi
fi

MIWIFI_INST=""
for cand in /usr/share/zmesh-agent/miwifi-install.sh /usr/share/zmesh/miwifi-install.sh; do
	if [ -f "$cand" ]; then
		MIWIFI_INST="$cand"
		break
	fi
done
if [ "$REM_OS" = "miwifi" ] && [ -n "$MIWIFI_INST" ]; then
	run_ssh "cat > /data/zmesh-agent/miwifi-install.sh && chmod 0755 /data/zmesh-agent/miwifi-install.sh" \
		< "$MIWIFI_INST" || true
fi

write_state "arming" "arming 120s pairing window and starting zmesh-agent"
PSK_VAL="${ZMESH_ADOPT_PAIR_PSK:-}"

if ! printf '%s' "$PSK_VAL" | run_ssh "
	umask 077
	mkdir -p '$DEST_DIR'
	PSK_FILE='${DEST_DIR}/ext.psk'
	cat > \"\$PSK_FILE\"
	if [ -s \"\$PSK_FILE\" ]; then
		chmod 0600 \"\$PSK_FILE\"
		PSK_ARG=\"--psk-file \$PSK_FILE\"
	else
		rm -f \"\$PSK_FILE\"
		PSK_ARG=''
	fi
	if [ '$REM_OS' = 'miwifi' ]; then
		WDIR='/data/zmesh-agent'
		killall zmesh-agent >/dev/null 2>&1 || true
		rm -f \"\$WDIR/zmesh-agent.pid\"
		if [ -x /data/zmesh-agent/miwifi-install.sh ]; then
			/data/zmesh-agent/miwifi-install.sh install --open-pair >/dev/null 2>&1 || true
		fi
		'$DEST_BIN' --work-dir \"\$WDIR\" --open-pair 120 >/dev/null 2>&1 || true
		if [ ! -f \"\$WDIR/zmesh-agent.pid\" ] || ! kill -0 \"\$(cat \"\$WDIR/zmesh-agent.pid\" 2>/dev/null || echo 0)\" 2>/dev/null; then
			if [ -n \"\$PSK_ARG\" ]; then
				'$DEST_BIN' --bridge '$BRIDGE' --work-dir \"\$WDIR\" --backend miwifi \
					--psk-file \"\$PSK_FILE\" --eth-wan-adopt --detach >/dev/null 2>&1
			else
				'$DEST_BIN' --bridge '$BRIDGE' --work-dir \"\$WDIR\" --backend miwifi \
					--eth-wan-adopt --detach >/dev/null 2>&1
			fi
		fi
	else
		WDIR='/tmp/zmesh-agent'
		mkdir -p \"\$WDIR\"
		'$DEST_BIN' --work-dir \"\$WDIR\" --open-pair 120 >/dev/null 2>&1 || true
		if [ -x /etc/init.d/zmesh-agent ]; then
			/etc/init.d/zmesh-agent restart >/dev/null 2>&1 || true
		else
			killall zmesh-agent >/dev/null 2>&1 || true
			if [ -n \"\$PSK_ARG\" ]; then
				'$DEST_BIN' --bridge '$BRIDGE' --work-dir \"\$WDIR\" --backend '$BACKEND' \
					--psk-file \"\$PSK_FILE\" --eth-wan-adopt --detach >/dev/null 2>&1
			else
				'$DEST_BIN' --bridge '$BRIDGE' --work-dir \"\$WDIR\" --backend '$BACKEND' \
					--eth-wan-adopt --detach >/dev/null 2>&1
			fi
		fi
	fi
"; then
	write_state "start_failed" "failed to start remote zmesh-agent"
	exit 1
fi

write_state "deployed" "remote zmesh-agent deployed and 120s pairing window opened"
exit 0
