# ZTE NPU SQM (LuCI)

Powerful **NPU hardware QoS / SQM** front-end for ZX279133 / ZX279132 based ZTE
boards. It exposes the `sqm-npu-policy` control plane through LuCI: traffic
shaping, eight-queue DWRR/SP scheduling, L4S ECN, H-QoS, dynamic autorate,
per-host / per-app / per-flow hardware policing, time-window MAC policies, and
external OAF rule loading.

> **Copyright / rule library policy**
>
> This package ships **no built-in application rule database and no rule
> content**. The queue split (Q0–Q7) only activates after the operator supplies
> their own OAF database (`/etc/sqm-npu/oaf.db`) or custom rules
> (`/etc/sqm-npu/custom_oaf.cfg`). The wizard and rule center only describe
> the state and loading path; they never bundle rules.

## Feature checklist

| Area | Capability |
| --- | --- |
| First-run experience | 3-step setup wizard: signed bandwidth → 94% down / 92% up recommendation → profile + rule-DB state; auto-calculation on apply; validation of shaper limits. |
| Overview | Queue split / queue composition / traffic KPIs / hardware token-bucket usage / configured WAN instances. |
| Behavior telemetry | Per-client application pie, 24h slot chart, low-wear daily history (UBIFS sparse `.zbh`), clear/export flows. |
| Scheduling policies | MAC time windows, app/category blocks and limits, VIP/queue targeting, quota/anti-evasion (`zte-audit` correlation). |
| Rule center | External `oaf.db` upload / remove, custom `.cfg` editor, import/export, hot reload and rule-DB status. |
| Live hardware | Connections, flow caps, host/app limits, one-click per-flow/group/MAC rate limit. |
| Parameters | Bandwidth, DWRR weights/presets, SP mask, L4S ECN, H-QoS PCQ CIR/PIR, DSCP trust/wash, autorate, history retention. |
| Audit & rollback | “7 · 变更审计” tab: operation history, option-level diffs, actor, confirmable rollback to the pre-change UCI snapshot (weights, bandwidth, host/app limits). |
| Alerts | “告警历史与确认” section inside the audit tab: persistent warning history (NPU unavailable, missing `oaf.db`, bucket ≥80%, etc.), active/resolved state, acknowledgement with operator name. |
| Drill replay | “8 · 演习回放” tab: local browser snapshots (max 12), compare up to 3 snapshots + current state, JSON export/import, replay captured weights after confirmation. |
| Readability / accessibility | Responsive layout, light/dark tokens, semantic tabs with keyboard activation, focus-visible outlines, `prefers-reduced-motion`, glossary of DWRR / L4S / H-QoS / PLCR / OAF terms, larger body/tab/table fonts. |
| Read-only awareness | `L.hasViewPermission() === false` shows a “只读权限” pill, hides Save/Apply, blocks rollback/ack/wizard apply and mutation controls in JS (server-side ACL still authoritative). |

## Navigation

1. **流控总览** — status, KPIs, callout for off / pending apply / missing rules, queue weights.
2. **终端行为画像** — clients, apps, time-slot usage and history.
3. **时段管控策略** — MAC time schedules and quotas.
4. **应用规则中心** — external rule DB and custom rules.
5. **实时硬件流表** — live connections and hardware rate limits.
6. **参数配置** — full UCI form.
7. **变更审计** — alert history/ack + config operation history/diff/rollback.
8. **演习回放** — local drill snapshots and comparison.

## Permissions

`root/usr/share/rpcd/acl.d/luci-app-zte-sqm.json` grants **per-subcommand**
file execution instead of a wildcard:

* Read: `status`, `metrics`, `history[ limit]`, `alerts`, `mac-snap`, `connections`, `app-limit list`, `session get`.
* Write: `apply`, `oaf-reload`, `oaf-install`, `set-weights`, `flow-limit`, `app-limit`, `host-limit`, `unlearn`, `whitelist-add/del`, `reset-stats`, `mac-clear`, `hist-flush/clear`, `sync-mac-policy`, `history-rollback`, `alerts-ack`, plus UCI commit and the exact files the UI writes.
* Mutating front-end calls pass `SQM_NPU_ACTOR` (from `session.get`) via `fs.exec` env; the backend records it in audit entries and alert acknowledgements.

Operators with LuCI access should be reviewed against this list; accounts that
only need monitoring can be limited by LuCI menu/ACL policies externally.

## Build

```sh
make package/zte/sqm-npu-policy/compile
make package/zte/luci-app-zte-sqm/compile
```

## Tests

* `tests/e2e_sqm.py` — Playwright end-to-end regression against a live router
  (configurable via `SQM_URL`, `ROUTER_USER`, `ROUTER_PASS`). It exercises
  login, wizard validation/calculation/cancel, audit tab, alerts section,
  drill capture, tab keyboard focus, mobile overflow, console errors and an
  optional reversible bandwidth change + rollback (`--mutate`). It never writes
  rule content.
* See `docs/zte-sqm-enterprise-acceptance.md` for the functional checklist,
  acceptance baseline and verification matrix, and
  `docs/testing/network-stability-stress-2026-12-24.md` for the earlier stress
  test report (base branch).

## Known boundaries

* `flow-limit` (per-flow PLCR) is hardware-only and is not persisted in UCI;
  config history rollback therefore restores persisted settings (weights,
  bandwidth, host/app limits, policy options), not transient flow caps. The
  audit trail still records the operation.
* Additional `config wan` sections are supported as extra uplink shaper /
  scheduler instances with an explicit `wan_ifname`; classification/OAF/queue
  policy remains anchored on the primary `wan` section.
* The setup wizard deliberately requires at least one non-zero bandwidth limit;
  to only enable rule scheduling with no bandwidth cap, configure manually and
  then apply.
