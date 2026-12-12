'use strict';
'require baseclass';

/*
 * Formatting helpers and the i18n message table for luci-app-zte-audit.
 *
 * Every user-visible string is addressed through a namespaced key
 * ("zte-audit.*") and resolved through gettext at call time, so the
 * message catalog stays stable even if the English text is reworded.
 * Data values (hostnames, domains, app names, MACs) are never translated.
 */

var MESSAGES = {
	/* page / tabs */
	'zte-audit.title': 'Network Behavior Audit',
	'zte-audit.subtitle': 'POL2 · SNI / Host / DNS · in-memory ring buffer',
	'zte-audit.reuse.note': 'This page shows the audit log, per-device profiles and a read-only POL2 hardware ranking sourced from SQM statistics. Full QoS management remains in the SQM page.',
	'zte-audit.reuse.profiles': 'View per-device behavior profile (SQM)',
	'zte-audit.reuse.overview': 'View hardware flow overview (SQM)',
	'zte-audit.reuse.profiles_hint': 'Open luci-app-zte-sqm → Terminal behavior profile (2nd tab)',
	'zte-audit.reuse.overview_hint': 'Open luci-app-zte-sqm → Flow control overview / OAF ranking (1st tab)',
	'zte-audit.sqm.off_title': 'SQM flow control is not enabled',
	'zte-audit.sqm.off_notice': 'SQM QoS is not enabled. Audit logging and the audit-specific statistics keep working; hardware traffic counters and the POL2 ranking are shown from the SQM statistics source in read-only mode. Open SQM to enable QoS or manage shaping.',
	'zte-audit.sqm.enable_link': 'Open SQM settings',
	'zte-audit.tab.overview': 'Overview',
	'zte-audit.tab.logs': 'Audit Log',
	'zte-audit.tab.overview.meta': 'Engine state, audit KPIs and top domains / SNI',
	'zte-audit.tab.logs.meta': 'Server-side filters, paging and CSV export',
	'zte-audit.tab.profiles': 'Device Profiles',
	'zte-audit.tab.profiles.meta': 'Per-device audit + hardware traffic (SQM read-only)',

	/* master switch (default off, opt-in) */
	'zte-audit.master.title': 'Network Behavior Audit',
	'zte-audit.master.pill.disabled': 'Disabled',
	'zte-audit.master.pill.enabled': 'Enabled',
	'zte-audit.master.pill.service_down': 'Service not running',
	'zte-audit.master.pill.demo': 'Demo data',
	'zte-audit.master.desc_off': 'Network behavior audit is disabled by default. When enabled, the router inspects only the first packet of new flows (TLS SNI, HTTP Host, DNS QNAME, QUIC metadata) and keeps the records in a local in-memory ring. Nothing is uploaded and nothing is written to flash.',
	'zte-audit.master.feature_memory': 'Records live in RAM only (ring buffer); a reboot clears them',
	'zte-audit.master.feature_zero': 'Disabled means zero collection overhead: no daemon, no kernel ring, no page polling',
	'zte-audit.master.feature_privacy': 'DoH/ECH domains cannot be resolved; all data stays on this router',
	'zte-audit.master.enable': 'Enable network behavior audit',
	'zte-audit.master.enabling': 'Enabling…',
	'zte-audit.master.disable': 'Disable',
	'zte-audit.master.disabling': 'Disabling…',
	'zte-audit.master.disable_confirm': 'Disable network behavior audit? The audit service stops and the in-memory records are cleared. Nothing is written to flash.',
	'zte-audit.master.enable_ok': 'Network behavior audit enabled',
	'zte-audit.master.disable_ok': 'Network behavior audit disabled',
	'zte-audit.master.enable_failed': 'Failed to enable audit: %s',
	'zte-audit.master.disable_failed': 'Failed to disable audit: %s',
	'zte-audit.master.enabled_hint': 'Audit is enabled. Switch it off to stop collection immediately; existing in-memory records are cleared then.',
	'zte-audit.master.service_hint': 'The master switch is on but the audit service is not running. Start the service to begin collecting records.',
	'zte-audit.master.start_service': 'Start service',
	'zte-audit.master.start_failed': 'Failed to start audit service: %s',
	'zte-audit.master.refresh_state': 'Refresh state',
	'zte-audit.master.checking': 'Checking…',
	'zte-audit.master.demo_entry': 'Show demo data only',
	'zte-audit.master.uci_unknown': 'Cannot read UCI zte-audit configuration (ACL or backend mismatch); audit is treated as disabled',
	'zte-audit.master.off_default_note': 'Default: off',

	/* service / engine state */
	'zte-audit.status.running': 'Audit engine running',
	'zte-audit.status.stopped': 'Audit engine stopped',
	'zte-audit.status.service_down': 'Audit service is not running',
	'zte-audit.status.mock': 'Demo data · service not running',
	'zte-audit.status.hw_on': 'Hardware acceleration: On',
	'zte-audit.status.hw_off': 'Hardware acceleration: Off (software sampling)',
	'zte-audit.status.hw_unknown': 'Hardware acceleration: unknown',
	'zte-audit.status.source_hw': 'Data source: NPU first-packet sampling + POL2 counters',
	'zte-audit.status.source_sw': 'Data source: software fallback (NPU acceleration unavailable)',
	'zte-audit.status.source_unknown': 'Data source: backend did not report',
	'zte-audit.status.ring': 'Ring %s / %s (%s%%)',
	'zte-audit.status.dropped': 'Dropped %s records',
	'zte-audit.status.updated': 'Updated %s',
	'zte-audit.status.pause': 'Pause auto refresh',
	'zte-audit.status.resume': 'Resume auto refresh',
	'zte-audit.status.refresh': 'Refresh',
	'zte-audit.status.settings': 'Settings',

	/* overview */
	'zte-audit.overview.engine_card': 'Engine status',
	'zte-audit.overview.engine_off': 'Hardware behavior audit engine is disabled (zero collection overhead)',
	'zte-audit.overview.engine_off_hint': 'Audit records stop growing until the engine is enabled again. Existing records stay readable.',
	'zte-audit.overview.enable_engine': 'Enable engine',
	'zte-audit.overview.kpi.records': 'Audit records',
	'zte-audit.overview.kpi.records_foot': '%s in ring · %s sampled',
	'zte-audit.overview.kpi.domains': 'Unique domains',
	'zte-audit.overview.kpi.domains_foot': 'Aggregated from device profiles',
	'zte-audit.overview.kpi.dropped': 'Dropped records',
	'zte-audit.overview.kpi.dropped_ok': 'No drop detected',
	'zte-audit.overview.kpi.domain_coverage': 'Domain coverage',
	'zte-audit.overview.kpi.coverage_foot': '%s of %s records with a visible domain/SNI',
	'zte-audit.overview.kpi.quic_decode': 'QUIC decoded',
	'zte-audit.overview.kpi.quic_foot': '%s / %s samples · %s failed',
	'zte-audit.overview.kpi.quic_none': 'No QUIC samples yet',
	'zte-audit.overview.blindspots': 'Visibility / blind spots',
	'zte-audit.overview.blindspots_hint': 'DoH/DoT/DoQ contents and the inner ECH SNI are not decrypted by design; domain coverage counts only records with a visible domain/SNI. QUIC decoded = successfully decoded Initial SNI / sampled packets; failures fall back to metadata and do not affect forwarding.',

	'zte-audit.overview.top_domains': 'Top domains / SNI',
	'zte-audit.overview.no_top': 'No aggregated data yet',
	'zte-audit.overview.rank_title': 'POL2 hardware traffic ranking',
	'zte-audit.overview.rank_top_apps': 'Top applications by bytes',
	'zte-audit.overview.rank_queues': 'Traffic by queue',
	'zte-audit.overview.rank_source_raw': 'source: %s',
	'zte-audit.overview.rank_source_tip': 'Data source reported by the daemon (read-only SQM statistics reuse)',
	'zte-audit.overview.rank_source_sqm': 'SQM read-only',
	'zte-audit.overview.rank_sqm_on': 'QoS enabled',
	'zte-audit.overview.rank_sqm_off': 'QoS disabled',
	'zte-audit.overview.rank_sqm_unknown': 'QoS state unknown',
	'zte-audit.overview.rank_sqm_off_hint': 'Statistics come from the SQM data source (read-only); QoS is not enabled. Audit logging is not affected.',
	'zte-audit.overview.rank_unavailable': 'Statistics unavailable',
	'zte-audit.overview.rank_unavailable_hint': 'The SQM statistics source is unavailable. Audit logging and the audit log are not affected.',
	'zte-audit.overview.rank_open_sqm': 'Open complete view in SQM',
	'zte-audit.overview.rank_hits': '%s hits',
	'zte-audit.overview.rank_queue_col': 'Queue',
	'zte-audit.overview.rank_app_col': 'Application',
	'zte-audit.overview.rank_queue_top': 'Top app: %s',
	'zte-audit.overview.rank_empty': 'No ranking data yet',
	'zte-audit.overview.rank_empty_hint': 'The daemon may still be collecting statistics from the SQM data source.',
	'zte-audit.overview.rank_scope': 'Scope: %s',
	'zte-audit.overview.rank_scope_tip': 'Rankings use the SQM statistics source in read-only mode',
	'zte-audit.overview.rank_scope_today': 'today cumulative',
	'zte-audit.overview.rank_scope_snapshot': 'real-time snapshot',
	'zte-audit.overview.rank_updated': 'Updated at %s',
	'zte-audit.overview.rank_active': 'active %s',
	'zte-audit.overview.rank_range_today': 'Today',
	'zte-audit.overview.rank_range_7d': 'Last 7 days',
	'zte-audit.overview.rank_range_30d': 'Last 30 days',
	'zte-audit.overview.rank_range_custom': 'Custom',
	'zte-audit.overview.rank_range_from': 'From',
	'zte-audit.overview.rank_range_to': 'To',
	'zte-audit.overview.rank_range_apply': 'Apply',
	'zte-audit.overview.rank_range_scope': 'Statistics range: %s',
	'zte-audit.overview.rank_range_scope_today': 'today cumulative',
	'zte-audit.overview.rank_range_scope_span': '%s ~ %s',
	'zte-audit.overview.rank_range_invalid': 'Invalid range: the start date must not be after the end date',
	'zte-audit.overview.rank_range_missing': 'Please choose both start and end dates',
	'zte-audit.overview.rank_loading': 'Loading statistics…',
	'zte-audit.overview.rank_legacy_hint': 'The current firmware does not support time ranges; showing default statistics.',
	'zte-audit.overview.rank_range_empty': 'No statistics for this time range',
	'zte-audit.overview.rank_range_empty_hint': 'Try a wider range or refresh.',
	'zte-audit.overview.parse_foot': 'Unresolvable traffic (DoH/ECH, undecrypted QUIC) is counted separately',
	'zte-audit.overview.ring_usage': '%s / %s records (%s%%)',
	'zte-audit.overview.ring_hint': 'Oldest records are overwritten when the ring is full',
	'zte-audit.overview.dropped_warn': 'Dropped records detected: sampling or the audit ring is overloaded',
	'zte-audit.overview.kernel_unavailable': 'Kernel audit interface is not available; the engine cannot collect records',
	'zte-audit.overview.link_logs': 'View audit log',
	'zte-audit.overview.sampled': 'Sampled',
	'zte-audit.overview.in_ring': 'In ring',
	'zte-audit.overview.top_hint': 'Click an entry to filter the audit log',

	/* audit log */
	'zte-audit.logs.search_ph': 'Search domain, application, IP, MAC or port',
	'zte-audit.logs.all_devices': 'All LAN devices',
	'zte-audit.logs.all_engines': 'All engines',
	'zte-audit.logs.all_ranges': 'All time',
	'zte-audit.logs.range_15m': 'Last 15 minutes',
	'zte-audit.logs.range_1h': 'Last hour',
	'zte-audit.logs.range_6h': 'Last 6 hours',
	'zte-audit.logs.range_today': 'Today',
	'zte-audit.logs.total': 'Total %s records',
	'zte-audit.logs.last_update': 'Last update: %s',
	'zte-audit.logs.export': 'Export CSV',
	'zte-audit.logs.export_page': 'Export current page',
	'zte-audit.logs.exporting': 'Exporting…',
	'zte-audit.logs.export_ok': 'Exported %s records',
	'zte-audit.logs.export_empty': 'No records match the current filters',
	'zte-audit.logs.export_failed': 'Export failed: %s',
	'zte-audit.logs.clear_buffer': 'Clear audit buffer',
	'zte-audit.logs.reset_filters': 'Reset filters',
	'zte-audit.logs.col.time': 'Time',
	'zte-audit.logs.col.endpoint': 'LAN endpoint',
	'zte-audit.logs.col.app': 'Application / group',
	'zte-audit.logs.col.domain': 'Domain (SNI / Host)',
	'zte-audit.logs.col.remote': 'Remote address',
	'zte-audit.logs.col.engine': 'Engine',
	'zte-audit.logs.col.flags': 'Flags',
	'zte-audit.logs.empty': 'No audit records match the current filters',
	'zte-audit.logs.empty_hint': 'Generate HTTPS, HTTP or DNS traffic and records will appear here automatically',
	'zte-audit.logs.empty_all': 'The audit ring is empty',
	'zte-audit.logs.empty_all_hint': 'The engine is running but no auditable flow has been sampled yet',
	'zte-audit.logs.loading': 'Loading audit records…',
	'zte-audit.logs.failed': 'Failed to load audit records',
	'zte-audit.logs.new_records': '%s new records',
	'zte-audit.logs.jump_newest': 'Show latest',
	'zte-audit.logs.rows_per_page': 'Rows per page',
	'zte-audit.logs.page': 'Page %s of %s',
	'zte-audit.logs.range_of': 'Records %s-%s of %s',
	'zte-audit.logs.prev': 'Previous',
	'zte-audit.logs.next': 'Next',
	'zte-audit.logs.group_unknown': 'Unknown group',
	'zte-audit.logs.app_unclassified': 'Unclassified / domain visible',
	'zte-audit.logs.remote_unknown': 'Unknown remote',
	'zte-audit.logs.remote_ipv6_unavailable': 'IPv6 remote address is not recorded in P1 audit records (IPv4 only); the flow is still audited',

	/* engines */
	'zte-audit.engine.http': 'HTTP Host',
	'zte-audit.engine.tls': 'TLS SNI',
	'zte-audit.engine.dns': 'DNS query',
	'zte-audit.engine.quic_meta': 'QUIC metadata',
	'zte-audit.engine.quic': 'QUIC SNI',
	'zte-audit.engine.none': 'Unidentified',
	'zte-audit.engine.unknown': 'Unknown',
	'zte-audit.engine.http_tip': 'Domain taken from the HTTP Host header',
	'zte-audit.engine.tls_tip': 'Domain taken from the plaintext TLS ClientHello SNI',
	'zte-audit.engine.dns_tip': 'QNAME recorded from local DNS queries (60 s dedup)',
	'zte-audit.engine.quic_meta_tip': 'QUIC Initial metadata; payload is not decrypted, domain may be unavailable',
	'zte-audit.engine.quic_tip': 'QUIC v1/v2 Initial SNI decrypted (experimental); falls back to metadata when sampling/decryption fails',
	'zte-audit.engine.none_tip': 'No plaintext feature matched this flow',
	'zte-audit.engine.unknown_tip': 'Backend did not report the engine or the value is not recognized',
	'zte-audit.logs.quic_metadata_fallback': 'Metadata (not decrypted)',
	'zte-audit.logs.quic_metadata_tip': 'QUIC Initial metadata only; SNI was not decrypted for this record',
	'zte-audit.engine.hidden_tip': 'Domain not visible (encrypted DNS / ECH / undecrypted QUIC)',

	/* record flags / actions */
	'zte-audit.flag.hw': 'HW offload',
	'zte-audit.flag.ipv6': 'IPv6 mapped',
	'zte-audit.flag.dns_dedupe': 'DNS deduped',
	'zte-audit.flag.truncated': 'Truncated',
	'zte-audit.action.forward': 'Forward',
	'zte-audit.action.audit': 'Audit',
	'zte-audit.action.drop': 'Drop',

	/* devices */
	'zte-audit.devices.unknown': 'Unknown device',
	'zte-audit.devices.filter': 'Filter by device',
	'zte-audit.devices.search_ph': 'Search name / IP / MAC',
	'zte-audit.devices.count': '%s devices',
	'zte-audit.devices.audit_count': 'Audit entries',
	'zte-audit.devices.audit_count_val': '%s entries',
	'zte-audit.devices.audit_count_foot': 'Records in the audit ring',
	'zte-audit.devices.last_seen': 'Last active',
	'zte-audit.devices.last_seen_foot': 'Last audited traffic',
	'zte-audit.devices.active': 'active',
	'zte-audit.devices.rx_bytes': 'Hardware RX',
	'zte-audit.devices.tx_bytes': 'Hardware TX',
	'zte-audit.devices.hw_rx_foot': 'SQM read-only counter',
	'zte-audit.devices.hw_tx_foot': 'SQM read-only counter',
	'zte-audit.devices.rx_tx_short': 'RX %s / TX %s',
	'zte-audit.devices.rx_tx_pkts': 'Packets: RX %s / TX %s',
	'zte-audit.devices.queue_n': 'Queue %s',
	'zte-audit.devices.top_apps': 'Top applications for this device',
	'zte-audit.devices.top_apps_hint': 'Name, hits, bytes and POL2 queue',
	'zte-audit.devices.top_domains': 'Top domains / SNI for this device',
	'zte-audit.devices.top_domains_hint': 'Click a domain to filter the audit log',
	'zte-audit.devices.top_domains_empty': 'No domains recorded for this device',
	'zte-audit.devices.hits': 'Hits',
	'zte-audit.devices.bytes': 'Bytes',
	'zte-audit.devices.view_logs': 'View audit log',
	'zte-audit.devices.rename': 'Rename',
	'zte-audit.devices.rename_title': 'Rename device',
	'zte-audit.devices.rename_label': 'Display name',
	'zte-audit.devices.rename_hint': 'The alias is stored by the audit daemon and shown in the log. Leave it empty to restore the default hostname.',
	'zte-audit.devices.rename_ph': 'e.g. Living-room TV',
	'zte-audit.devices.renamed': 'Device renamed',
	'zte-audit.devices.alias_cleared': 'Alias cleared; default hostname restored',
	'zte-audit.devices.rename_failed': 'Rename failed: %s',
	'zte-audit.devices.save': 'Save',
	'zte-audit.devices.cancel': 'Cancel',
	'zte-audit.devices.select_hint': 'Select a device to view its profile',
	'zte-audit.devices.no_match': 'No matching device',
	'zte-audit.devices.no_match_hint': 'Try a different name, IP or MAC address.',
	'zte-audit.devices.empty': 'No device statistics yet',
	'zte-audit.devices.empty_hint': 'Devices appear after the audit engine records traffic.',
	'zte-audit.devices.stats_unavailable': 'Statistics unavailable',
	'zte-audit.devices.stats_unavailable_hint': 'The SQM statistics source is unavailable (read-only reuse). The audit log and audit counters are not affected.',
	'zte-audit.devices.hw_pending': 'Waiting for hardware stats',
	'zte-audit.devices.footnote': 'Audit aggregation plus SQM read-only hardware counters; nothing is persisted by this page.',

	/* settings drawer */
	'zte-audit.settings.title': 'Audit settings',
	'zte-audit.settings.close': 'Close',
	'zte-audit.settings.engine.enabled': 'Enable hardware behavior audit engine',
	'zte-audit.settings.engine.http': 'Record HTTP Host headers',
	'zte-audit.settings.engine.tls': 'Record TLS SNI',
	'zte-audit.settings.engine.dns': 'Record DNS queries (60 s dedup)',
	'zte-audit.settings.engine.quic_meta': 'Record QUIC Initial metadata',
	'zte-audit.settings.engine.quic': 'QUIC v1/v2 Initial SNI decryption (experimental)',
	'zte-audit.settings.engine.quic_toggle_hint': 'Experimental: needs the kernel sampling ring and libcrypto; may add a small CPU/memory cost.',
	'zte-audit.settings.engine.quic_hint': 'Decrypts the first 2 UDP/443 packets of QUIC v1/v2 to extract SNI. On sampling/decryption failure it falls back to QUIC metadata (no domain); forwarding is not affected. Keep it off unless HTTP/3 domain auditing is required.',
	'zte-audit.settings.engine.quic_unsupported': 'The current firmware does not support QUIC SNI decryption; this option is hidden.',
	'zte-audit.settings.engine.readonly': 'Backend did not report this capability (read-only)',
	'zte-audit.settings.engine.off_warn': 'Hardware acceleration is disabled: software sampling may be slower and less complete',
	'zte-audit.settings.refresh': 'Refresh interval',
	'zte-audit.settings.refresh.5s': '5 seconds',
	'zte-audit.settings.refresh.10s': '10 seconds',
	'zte-audit.settings.refresh.30s': '30 seconds',
	'zte-audit.settings.refresh.manual': 'Manual only',
	'zte-audit.settings.refresh.hint': 'Applies to this browser page only',
	'zte-audit.settings.privacy': 'Privacy',
	'zte-audit.settings.privacy.mask_mac': 'Mask MAC addresses in exports',
	'zte-audit.settings.privacy.mask_ip': 'Mask IP addresses in exports',
	'zte-audit.settings.privacy.hint': 'Masking is applied by the audit service when exporting CSV',
	'zte-audit.settings.persist': 'History persistence',
	'zte-audit.settings.persist.enabled': 'Persist audit history to flash',
	'zte-audit.settings.persist.hint': 'Default off to protect NAND. When on, new audit records are appended as JSONL under /etc/zte-audit/history.',
	'zte-audit.settings.persist.retain_days': 'Retention (days)',
	'zte-audit.settings.persist.retain_hint': 'Daily files older than this are deleted (1–30 days).',
	'zte-audit.settings.persist.max_mb': 'Daily capacity (MiB)',
	'zte-audit.settings.persist.max_hint': 'Hard cap for one day before records are dropped (1–128 MiB).',
	'zte-audit.settings.persist.nand_hint': 'Append-only, one fdatasync per batch (≤1 Hz); a power cut loses at most ~1 s. Enable only if history across reboots is needed.',
	'zte-audit.settings.persist.state': 'State',
	'zte-audit.settings.persist.on': 'enabled',
	'zte-audit.settings.persist.records': 'Records written',
	'zte-audit.settings.persist.files': 'History files',
	'zte-audit.settings.persist.bytes': 'Bytes written',
	'zte-audit.settings.persist.dropped': 'Dropped (capacity)',
	'zte-audit.settings.persist.errors': 'Write errors',
	'zte-audit.settings.persist.dir': 'Directory',
	'zte-audit.settings.persist.error': 'Last persistence error',
	'zte-audit.settings.buffer': 'Ring buffer',
	'zte-audit.settings.buffer.size': 'Capacity',
	'zte-audit.settings.buffer.used': 'Used',
	'zte-audit.settings.buffer.dropped': 'Dropped',
	'zte-audit.settings.buffer.clear': 'Clear audit buffer',
	'zte-audit.settings.buffer.clear_confirm': 'Clear all audit records? This cannot be undone.',
	'zte-audit.settings.buffer.cleared': 'Audit buffer cleared',
	'zte-audit.settings.buffer.clear_failed': 'Failed to clear buffer: %s',
	'zte-audit.settings.save': 'Save',
	'zte-audit.settings.saved': 'Settings saved',
	'zte-audit.settings.save_failed': 'Failed to save settings: %s',
	'zte-audit.settings.requires_restart': 'Some options require a service restart to take effect',
	'zte-audit.settings.readonly_note': 'Audit service is not running: settings are read-only',
	'zte-audit.settings.about': 'About',
	'zte-audit.settings.about.version': 'Backend version',
	'zte-audit.settings.about.updated': 'Last update',
	'zte-audit.settings.about.data_source': 'Data source: NPU first-packet sampling + POL2 hardware counters. DoH/ECH domains cannot be resolved by design.',
	'zte-audit.settings.section_engine': 'Engine and collection',

	/* mock / common */
	'zte-audit.mock.banner': 'Audit service is not running. Built-in demo data is shown for development and screenshots only; it disappears automatically once zte-audit starts.',
	'zte-audit.mock.retry': 'Retry service',
	'zte-audit.mock.hide': 'Hide demo data',
	'zte-audit.common.retry': 'Retry',
	'zte-audit.common.refresh': 'Refresh',
	'zte-audit.common.loading': 'Loading…',
	'zte-audit.common.unknown': 'Unknown',
	'zte-audit.common.none': '—',
	'zte-audit.common.cancel': 'Cancel',
	'zte-audit.common.confirm': 'Confirm',
	'zte-audit.common.close': 'Close',
	'zte-audit.common.error': 'Error',

	/* relative time */
	'zte-audit.time.just_now': 'just now',
	'zte-audit.time.seconds_ago': '%s s ago',
	'zte-audit.time.minutes_ago': '%s min ago',
	'zte-audit.time.hours_ago': '%s h ago',
	'zte-audit.time.days_ago': '%s d ago'
};

function pad2(n) {
	var v = Math.floor(Number(n) || 0);
	return (v < 10 ? '0' : '') + v;
}

function T(key) {
	var msg = MESSAGES[key];
	if (msg == null)
		return key;
	if (typeof _ == 'function')
		return _(msg);
	return msg;
}

/* Minimal %s/%d formatter (does not depend on String.prototype.format). */
function tf(key) {
	var args = Array.prototype.slice.call(arguments, 1);
	var out = T(key);
	var idx = 0;
	return String(out).replace(/%[sd%]/g, function(m) {
		if (m === '%%')
			return '%';
		var val = args[idx++];
		if (m === '%d') {
			var num = Number(val);
			return isFinite(num) ? String(Math.round(num)) : '0';
		}
		return (val == null) ? '—' : String(val);
	});
}

function fmtInt(n) {
	var v = Number(n);
	if (!isFinite(v))
		return '—';
	var neg = v < 0;
	v = Math.abs(Math.round(v));
	var s = String(v);
	var out = '';
	while (s.length > 3) {
		out = ',' + s.slice(-3) + out;
		s = s.slice(0, -3);
	}
	return (neg ? '-' : '') + s + out;
}

function fmtNum(n) {
	var v = Number(n);
	if (!isFinite(v))
		return '—';
	var abs = Math.abs(v);
	if (abs >= 1000000000)
		return (v / 1000000000).toFixed(2) + 'B';
	if (abs >= 1000000)
		return (v / 1000000).toFixed(1) + 'M';
	if (abs >= 10000)
		return (v / 1000).toFixed(1) + 'K';
	return fmtInt(v);
}

function fmtBytes(b) {
	var n = Number(b) || 0;
	if (n >= 1099511627776)
		return (n / 1099511627776).toFixed(2) + ' TB';
	if (n >= 1073741824)
		return (n / 1073741824).toFixed(2) + ' GB';
	if (n >= 1048576)
		return (n / 1048576).toFixed(1) + ' MB';
	if (n >= 1024)
		return (n / 1024).toFixed(1) + ' KB';
	return Math.round(n) + ' B';
}

function fmtPct(part, total) {
	var p = Number(part) || 0;
	var t = Number(total) || 0;
	if (t <= 0)
		return '0';
	return String(Math.round(p * 1000 / t) / 10);
}

function fmtAge(sec) {
	var s = Math.floor(Number(sec));
	if (!isFinite(s) || s < 0)
		return T('zte-audit.common.unknown');
	if (s < 5)
		return T('zte-audit.time.just_now');
	if (s < 60)
		return tf('zte-audit.time.seconds_ago', s);
	if (s < 3600)
		return tf('zte-audit.time.minutes_ago', Math.floor(s / 60));
	if (s < 86400)
		return tf('zte-audit.time.hours_ago', Math.floor(s / 3600));
	return tf('zte-audit.time.days_ago', Math.floor(s / 86400));
}

function fmtEpochSec(sec) {
	var t = Number(sec);
	if (!isFinite(t) || t <= 0)
		return '—';
	var d = new Date(t * 1000);
	return d.getFullYear() + '-' + pad2(d.getMonth() + 1) + '-' + pad2(d.getDate()) +
		' ' + pad2(d.getHours()) + ':' + pad2(d.getMinutes()) + ':' + pad2(d.getSeconds());
}

function fmtClockSec(sec) {
	var t = Number(sec);
	if (!isFinite(t) || t <= 0)
		return '—';
	var d = new Date(t * 1000);
	return pad2(d.getHours()) + ':' + pad2(d.getMinutes()) + ':' + pad2(d.getSeconds());
}

function fmtDateSec(sec) {
	var t = Number(sec);
	if (!isFinite(t) || t <= 0)
		return '—';
	var d = new Date(t * 1000);
	return d.getFullYear() + '-' + pad2(d.getMonth() + 1) + '-' + pad2(d.getDate());
}

function fmtTimestamp(sec) {
	var t = Number(sec);
	if (!isFinite(t) || t <= 0)
		return '—';
	return fmtDateSec(t) + ' ' + fmtClockSec(t);
}

/*
 * Engine enum mapping. Accepts the contract enum names ("http", "tls",
 * "dns", "quic_meta", "unknown"), numeric kernel values (0..4, 255) and
 * common daemon aliases ("sni", "quic", ...). Unknown input never throws,
 * it degrades to "unknown" so the UI shows a marker instead of a blank cell.
 */
var ENGINE_META = [
	{ id: 'http', num: 1, tone: 'info', label: 'zte-audit.engine.http', tip: 'zte-audit.engine.http_tip' },
	{ id: 'tls', num: 2, tone: 'teal', label: 'zte-audit.engine.tls', tip: 'zte-audit.engine.tls_tip' },
	{ id: 'dns', num: 3, tone: 'ok', label: 'zte-audit.engine.dns', tip: 'zte-audit.engine.dns_tip' },
	{ id: 'quic_meta', num: 4, tone: 'purple', label: 'zte-audit.engine.quic_meta', tip: 'zte-audit.engine.quic_meta_tip' },
	{ id: 'quic', num: 5, tone: 'purple', label: 'zte-audit.engine.quic', tip: 'zte-audit.engine.quic_tip' },
	{ id: 'none', num: 0, tone: 'neutral', label: 'zte-audit.engine.none', tip: 'zte-audit.engine.none_tip' },
	{ id: 'unknown', num: 255, tone: 'warn', label: 'zte-audit.engine.unknown', tip: 'zte-audit.engine.unknown_tip' }
];

var ENGINE_ALIASES = {
	http: 'http', host: 'http', 'http_host': 'http',
	tls: 'tls', sni: 'tls', 'tls_sni': 'tls', https: 'tls',
	dns: 'dns', qname: 'dns',
	quic: 'quic', quic_sni: 'quic', 'quic-sni': 'quic', quic_decrypt: 'quic', quic_decrypted: 'quic',
	quic_meta: 'quic_meta', quicmeta: 'quic_meta', 'quic-meta': 'quic_meta',
	quic_undec: 'quic_meta', 'quic-undec': 'quic_meta', quic_undecrypted: 'quic_meta',
	none: 'none', unidentified: 'none', empty: 'none', '': 'none',
	unknown: 'unknown', doh: 'unknown', ech: 'unknown', doh_ech: 'unknown', other: 'unknown'
};

function normalizeEngineId(value) {
	if (value === null || value === undefined)
		return 'unknown';
	if (typeof value === 'number') {
		for (var i = 0; i < ENGINE_META.length; i++)
			if (ENGINE_META[i].num === value)
				return ENGINE_META[i].id;
		return 'unknown';
	}
	var s = String(value).trim().toLowerCase();
	if (/^\d+$/.test(s))
		return normalizeEngineId(parseInt(s, 10));
	if (ENGINE_ALIASES.hasOwnProperty(s))
		return ENGINE_ALIASES[s];
	return 'unknown';
}

function engineInfo(value) {
	var id = normalizeEngineId(value);
	var meta = ENGINE_META[ENGINE_META.length - 1];
	for (var i = 0; i < ENGINE_META.length; i++)
		if (ENGINE_META[i].id === id) {
			meta = ENGINE_META[i];
			break;
		}
	return {
		id: id,
		label: T(meta.label),
		tone: meta.tone,
		tip: T(meta.tip),
		degraded: (id === 'unknown' || id === 'none')
	};
}

var ACTION_META = {
	0: { id: 'forward', tone: 'neutral', label: 'zte-audit.action.forward' },
	1: { id: 'audit', tone: 'info', label: 'zte-audit.action.audit' },
	2: { id: 'drop', tone: 'err', label: 'zte-audit.action.drop' }
};

function normalizeActionId(value) {
	if (value === null || value === undefined)
		return 'forward';
	if (typeof value === 'number')
		return ACTION_META[value] ? ACTION_META[value].id : 'forward';
	var s = String(value).trim().toLowerCase();
	if (s === '0' || s === 'forward' || s === 'pass')
		return 'forward';
	if (s === '1' || s === 'audit')
		return 'audit';
	if (s === '2' || s === 'drop' || s === 'block')
		return 'drop';
	return 'forward';
}

function actionInfo(value) {
	var id = normalizeActionId(value);
	var out = ACTION_META[0];
	for (var k in ACTION_META)
		if (ACTION_META.hasOwnProperty(k) && ACTION_META[k].id === id)
			out = ACTION_META[k];
	return { id: id, tone: out.tone, label: T(out.label) };
}

function deviceLabel(dev) {
	if (!dev)
		return T('zte-audit.devices.unknown');
	return dev.alias || dev.hostname || dev.ip || dev.mac || T('zte-audit.devices.unknown');
}

return baseclass.extend({
	T: T,
	tf: tf,
	messages: MESSAGES,
	ENGINE_META: ENGINE_META,
	normalizeEngineId: normalizeEngineId,
	engineInfo: engineInfo,
	normalizeActionId: normalizeActionId,
	actionInfo: actionInfo,
	deviceLabel: deviceLabel,
	fmtInt: fmtInt,
	fmtNum: fmtNum,
	fmtBytes: fmtBytes,
	fmtPct: fmtPct,
	fmtAge: fmtAge,
	fmtEpoch: fmtEpochSec,
	fmtClock: fmtClockSec,
	fmtDate: fmtDateSec,
	fmtTimestamp: fmtTimestamp,
	pad2: pad2
});
