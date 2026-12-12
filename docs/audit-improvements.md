# Audit follow-up improvements (section 6)

Status of the items listed as "future improvements, out of the current scope".

## 6.1 DNS interception / DoH downgrade policy

**Not implemented in the audit plugin.** The audit subsystem is read-only: it observes
first-packet metadata and never redirects or rewrites DNS/HTTPS traffic. Forcing DoH to a
local resolver is a **network policy** decision with its own risks (breaking pinned
resolvers, privacy expectations, bypass detection, captive portals) and belongs in a
separate firewall / DNS policy feature. If such a policy is added later, the audit ring can
consume the resulting plaintext DNS QNAME without kernel changes.

## 6.2 QUIC sampler beyond UDP/443

**Not implemented.** The kernel sampler currently matches `UDP peer_port == 443` only.
Extending it to DoQ (`853`) or "first UDP packet" needs a configurable port set and a
policy for the extra cost/privacy:

- kernel ABI/config extension (sample port mask or list) and per-flow budget accounting;
- explicit opt-in with a clear privacy note (UDP/853 and arbitrary UDP payloads can contain
  sensitive application data, even though only the first packet is sampled);
- CPU/memory budget: sampling every UDP first packet increases slowpath copies; keep the
  existing per-flow `quic_pkts` cap and a global ring bound.

The UI already labels the current scope as "QUIC v1/v2 Initial (UDP/443)"; any extension
must update the UI hint and the blind-spot document.

## 6.3 ECH inner SNI

**No improvement possible without keys.** ECH encrypts the inner ClientHello (including the
real SNI). The audit path can only see the outer SNI / ECH metadata. This is a protocol
property, not an implementation gap; documented in `audit-protocol-blindspots.md`.

## 6.4 IPv6 OAF/SQM statistics

**Blocked on the SQM upstream.** Audit records support IPv6 first-packet metadata today.
Per-application IPv6 byte/packet statistics depend on the SQM/NPU classification and
`mac-snap` fields; the audit UI only reuses them read-only. This needs an upstream SQM
change and is intentionally not duplicated in the audit plugin.

## 6.5 Visibility metrics (implemented)

The overview now exposes two metrics and an explicit blind-spot note:

- **Domain coverage** = records with a non-empty domain/SNI / sampled records.
  - `status.coverage.sampled`
  - `status.coverage.with_domain`
  - UI: `Domain coverage` KPI card.
- **QUIC decoded** = successfully decoded QUIC Initial SNI / sampled QUIC packets.
  - `status.quic_sampler.samples`
  - `status.quic_sampler.decoded`
  - `status.quic_sampler.failed`
  - UI: `QUIC decoded` KPI card.
- A "Visibility / blind spots" callout explains DoH/DoT/DoQ/ECH limitations and defines
  both ratios so users do not read an empty domain as "no traffic".

The counters are cumulative for the current daemon/ring generation; after a restart they
start from zero. The metric does not change the kernel ABI or the packet path.
