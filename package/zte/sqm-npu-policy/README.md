# sqm-npu-policy

Back-end policy daemon/CLI for ZTE ZX279133 / ZX279132 NPU SQM (`sqm-npu-ctl`,
`sqm-npu-autorate`). It loads `/etc/config/sqm-npu`, programs NPU QoS
(NPU shapers, DWRR/SP schedulers, L4S ECN, H-QoS, dynamic autorate), loads
external OAF rules, and exposes a JSON status document plus observability,
configuration history and alert history.

## Commands (`sqm-npu-ctl`)

| Command | Type | Purpose |
| --- | --- | --- |
| `status` | read | Full JSON status incl. `config`, queues, clients, limits, `warnings`. |
| `metrics` | read | Prometheus text derived from the same status document. |
| `history [limit]` | read | Newest-first config/operation history (JSON, max 100, default 50). |
| `history-rollback <id>` | write | Restore the pre-change UCI snapshot for an entry and re-apply hardware policy; failure restores the previous config. |
| `alerts` | read | Persistent SQM warning history (`active`, `acked`, counts). |
| `alerts-ack <id\|all>` | write | Acknowledge one/all alerts, persisting operator (`SQM_NPU_ACTOR`). |
| `mac-snap [start end]` | read | Client behavior snapshot / history range. |
| `connections` | read | Live connection and flow-cap snapshot. |
| `apply` | write | Apply committed UCI configuration to hardware. |
| `start` / `reload` / `stop` | service | Lifecycle controls used by init/hotplug. |
| `set-weights W0..W7 [mask]` | write | Hot-update Q0–Q7 weights / strict mask, persisted to UCI. |
| `flow-limit set\|del\|clear ...` | write | Hardware per-flow/group/token-bucket limits (not persisted to UCI). |
| `app-limit set\|del\|clear\|list ...` | write/read | L7 app/category hardware limits, persisted to UCI. |
| `host-limit set\|del\|clear ...` | write | Whole-device MAC/IP hardware limits, persisted to UCI. |
| `oaf-install <staged>` / `oaf-reload` | write | Validate/install `oaf.db` or hot-reload external rules. |
| `unlearn`, `whitelist-add/del`, `reset-stats`, `mac-clear`, `hist-flush/clear`, `sync-mac-policy` | write/service | Maintenance operations. |

## Configuration history

* Storage: `/etc/sqm-npu/config-history/`
  * `index.jsonl` — newest-last JSON-lines index, capped at 60 entries.
  * `latest.cfg` — last recorded UCI snapshot (baseline for next diff).
  * `<id>.before.cfg` — full `/etc/config/sqm-npu` snapshot before a change.
* Recording happens while the global control lock is held, after mutating
  commands. `apply`/`history-rollback` etc. diff the previous snapshot against
  the current UCI file; explicit runtime operations (limits, rule reload,
  alert ack, unlearn, etc.) are recorded even without UCI changes.
* Entry fields: `id`, `ts`, `action`, `detail` (args), `actor`,
  `ok`, optional `rc`, `snapshot`, `changes[{key,before,after}]`,
  `changes_truncated`.
* `history-rollback` validates the id, atomically replaces `/etc/config/sqm-npu`
  with the snapshot, re-applies policy, records the rollback itself (making it
  undoable), and restores the previous config if apply fails.
* Actor is read from `SQM_NPU_ACTOR` (set by LuCI `fs.exec` env); fallback
  `local-admin`.

## Alert history

* Storage: `/etc/sqm-npu/alert-history.tsv` (tab-separated, max 48 entries),
  lock `/var/run/sqm-npu-alerts.lock`.
* `status` derives the current warning list and syncs it only when the set
  changes (no per-poll flash writes). Warning sources currently include:
  * NPU QoS control unavailable;
  * external `oaf.db` enabled but missing;
  * hardware flow-cap buckets ≥ 80% of `cap_buckets_max`.
* Each entry keeps first/last timestamps, active/resolved state, occurrence
  count and acknowledgement metadata. Ack state survives reloads/reboots.

## Multi-WAN and capacity

* Primary `config wan 'wan'` supplies classification/OAF/schedule policy.
* Additional `config wan '<name>'` sections with `enabled '1'` and an explicit,
  present `wan_ifname` (not `auto`/PPPoE logical alias) are applied as extra
  uplink shaper + Q0–Q7 scheduler instances with their own `upload`,
  `wan_weights` and `strict_mask` (falling back to the primary profile when
  omitted). They share the primary classification/OAF/MAC/DNS/DSCP policy.
* Before auto-resolve, the primary honours `wan_ifname auto` and hotplug
  reloads on WAN interface changes.
* Capacity: `cap_buckets` / `cap_buckets_max` are in `status`, `metrics` and
  the UI; a warning and alert-history record trigger at ≥80%.

## Persistence (`conffiles`)

`/etc/config/sqm-npu`, `/etc/sqm-npu/oaf.db`, `/etc/sqm-npu/custom_oaf.cfg`,
`/etc/sqm-npu/history`, `/etc/sqm-npu/config-history`,
`/etc/sqm-npu/alert-history.tsv`.

## Copyright / rules

No application rule DB or rule content is shipped. `oaf.db` and
`custom_oaf.cfg` are user-supplied; tests/docs must not check in third-party
rule libraries or rule lists.

## Build / test

```sh
make package/zte/sqm-npu-policy/compile
```
