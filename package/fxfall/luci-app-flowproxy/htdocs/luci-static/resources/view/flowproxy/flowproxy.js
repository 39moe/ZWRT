'use strict';
'require form';
'require uci';
'require rpc';
'require poll';
'require view';
'require dom';
'require fs';
'require ui';
'require network';

var callGetStatus = rpc.declare({ object: 'luci.flowproxy', method: 'get_status' });
var callGetLogs = rpc.declare({ object: 'luci.flowproxy', method: 'get_logs', params: ['lines'] });
var callClearLogs = rpc.declare({ object: 'luci.flowproxy', method: 'clear_logs' });
var callGenerateNftConfig = rpc.declare({ object: 'luci.flowproxy', method: 'generate_nft_config' });
var callGetRuntimeConfig = rpc.declare({ object: 'luci.flowproxy', method: 'get_runtime_config' });
var callRestartService = rpc.declare({ object: 'luci.flowproxy', method: 'restart_service' });
var callStartUpdate = rpc.declare({ object: 'luci.flowproxy', method: 'start_update', params: ['target', 'url', 'file_path'] });
var callGetUpdateStatus = rpc.declare({ object: 'luci.flowproxy', method: 'get_update_status' });
var callGetLanHosts = rpc.declare({ object: 'luci.flowproxy', method: 'get_lan_hosts' });
var callTestAdblock = rpc.declare({ object: 'luci.flowproxy', method: 'test_adblock', params: ['domain'] });
var callAddAdblockWhitelist = rpc.declare({ object: 'luci.flowproxy', method: 'add_adblock_whitelist', params: ['domain'] });
var callEnableNpuOffload = rpc.declare({ object: 'luci.flowproxy', method: 'enable_npu_offload' });

var callExportConfig = rpc.declare({ object: 'luci.flowproxy', method: 'export_config' });
var callBeginImport = rpc.declare({ object: 'luci.flowproxy', method: 'begin_import' });
var callUploadChunk = rpc.declare({ object: 'luci.flowproxy', method: 'upload_import_chunk', params: ['ticket', 'index', 'data'] });
var callFinishImport = rpc.declare({ object: 'luci.flowproxy', method: 'finish_import', params: ['ticket', 'size'] });
var callGetImportStatus = rpc.declare({ object: 'luci.flowproxy', method: 'get_import_status', params: ['ticket'] });

var IMPORT_LIMIT = 2097152;

function uploadImport(text, progress) {
    return callBeginImport().then(function(session) {
        if (!session || !session.result) throw new Error(session && session.error || _('Configuration import failed.'));
        var offset = 0, index = 0;
        function next() {
            if (offset >= text.length) return callFinishImport(session.ticket, new Blob([text]).size);
            var piece = text.slice(offset, offset + 4096);
            var last = piece.charCodeAt(piece.length - 1);
            if (last >= 0xd800 && last <= 0xdbff) piece = piece.slice(0, -1);
            return callUploadChunk(session.ticket, index, piece).then(function(result) {
                if (!result || !result.result) throw new Error(result && result.error || _('Configuration import failed.'));
                offset += piece.length; index++;
                progress(Math.floor(offset * 100 / text.length));
                return next();
            });
        }
        return next();
    });
}

function waitForImport(ticket, rounds) {
    return new Promise(function(resolve) { window.setTimeout(resolve, 1000); }).then(function() {
        return callGetImportStatus(ticket);
    }).then(function(result) {
        if (!result.pending) return result;
        if (rounds >= 180) throw new Error(_('Import is still running. Check the service status before retrying.'));
        return waitForImport(ticket, rounds + 1);
    });
}

function pollUpdateCompletion(rounds) {
    return new Promise(function(resolve) { window.setTimeout(resolve, 1000); }).then(function() {
        return callGetUpdateStatus();
    }).then(function(st) {
        if (st && st.phase === 'done') return st;
        if (rounds >= 90) return { phase: 'done', result: false, message: _('Update timed out; existing rules remain active.') };
        return pollUpdateCompletion(rounds + 1);
    });
}

function makeBadge(tone, text) {
    return E('span', { 'class': 'fp-badge fp-badge-' + tone }, [ text ]);
}

function isValidHttpUrl(value) {
    var s = String(value || '').trim();
    return s.length > 0 && s.length <= 512 && /^https?:\/\/[A-Za-z0-9._~:\/?#\[\]@!$&()*+,;=%-]+$/.test(s);
}

function collectLocalIp4Cidrs(ifaces, devices) {
    var allCidrs = [], ownIps = [];
    var pushAddr = function(raw) {
        var s = String(raw || '');
        if (!s || s.indexOf(':') !== -1) return;
        if (allCidrs.indexOf(s) === -1) allCidrs.push(s);
        var ip = s.split('/')[0];
        if (ip && ownIps.indexOf(ip) === -1) ownIps.push(ip);
    };
    (ifaces || []).forEach(function(ifc) {
        if (ifc.getName && ifc.getName() === 'loopback') return;
        (ifc.getIPAddrs ? ifc.getIPAddrs() : []).forEach(pushAddr);
    });
    (devices || []).forEach(function(dev) {
        if (dev.getName && dev.getName() === 'lo') return;
        (dev.getIPAddrs ? dev.getIPAddrs() : []).forEach(pushAddr);
    });
    return { cidrs: allCidrs, ownIps: ownIps };
}

function ip4InCidr(ipStr, cidrStr) {
    if (!cidrStr || cidrStr.indexOf(':') !== -1 || !ipStr || ipStr.indexOf(':') !== -1) return false;
    var parts = cidrStr.split('/');
    var maskBits = parseInt(parts[1] || '32', 10);
    var toNum = function(s) {
        var p = s.split('.');
        if (p.length !== 4) return 0;
        return (((parseInt(p[0], 10) << 24) | (parseInt(p[1], 10) << 16) |
                 (parseInt(p[2], 10) << 8) | parseInt(p[3], 10)) >>> 0);
    };
    if (maskBits === 0) return true;
    var mask = (0xffffffff << (32 - maskBits)) >>> 0;
    return (toNum(ipStr) & mask) === (toNum(parts[0]) & mask);
}

function showConfirmModal(title, message, confirmLabel, onConfirm) {
    ui.showModal(title || _('Confirmation'), [
        E('p', { 'style': 'line-height:1.6;' }, [ message ]),
        E('div', { 'class': 'button-row' }, [
            E('button', {
                'type': 'button',
                'class': 'btn cbi-button cbi-button-neutral',
                'click': ui.hideModal
            }, [ _('Cancel') ]),
            E('button', {
                'type': 'button',
                'class': 'btn cbi-button cbi-button-negative',
                'click': function() {
                    ui.hideModal();
                    if (typeof onConfirm === 'function')
                        onConfirm();
                }
            }, [ confirmLabel || _('Confirm') ])
        ])
    ], 'cbi-modal');
}

return view.extend({
    load: function() {
        return Promise.all([
            uci.load('flowproxy').catch(function() { return {}; }),
            network.getDevices().catch(function() { return []; }),
            callGetStatus().catch(function() { return {}; }),
            network.getNetworks().catch(function() { return []; })
        ]);
    },

    renderHighlightedNft: function(targetEl, text) {
        if (!targetEl) return;
        if (!text || text.trim() === '') {
            dom.content(targetEl, E('span', { 'class': 'fp-muted' }, _('(no content / table not loaded)')));
            return;
        }
        var frag = document.createDocumentFragment();
        var rex = /(#[^\n]*)|(@[A-Za-z0-9_]+)|(\{|\})|\b(table|chain|set|elements|type|flags|hook|priority|policy)\b|\b(ip|ip6|tcp|udp|ether|meta|nfproto|l4proto|ct|fib|dnat)\b|\b(saddr|daddr|sport|dport|mark|iifname|status|maxseg)\b|\b(return|accept|drop|reject|counter|redirect|jump|goto)\b/g;
        var last = 0, m;
        while ((m = rex.exec(text)) !== null) {
            if (m.index > last)
                frag.appendChild(document.createTextNode(text.slice(last, m.index)));
            var cls = m[1] ? 'comment' : m[2] ? 'variable' : m[3] ? 'bracket' :
                      m[4] ? 'keyword' : m[5] ? 'proto' : m[6] ? 'match' : 'action';
            frag.appendChild(E('span', { 'class': 'nft-' + cls }, m[0]));
            last = rex.lastIndex;
        }
        if (last < text.length)
            frag.appendChild(document.createTextNode(text.slice(last)));
        targetEl.textContent = '';
        targetEl.appendChild(frag);
    },

    runAsyncUpdateModal: function(map, target, url, filePath, progressText) {
        var self = this;
        var msgNode = E('p', { 'class': 'spinning' }, [ progressText || _('Downloading, validating and reloading rules...') ]);
        ui.showModal(_('Updating Rules'), [ msgNode ], 'cbi-modal');

        return callStartUpdate(target, url || '', filePath || '').then(function(res) {
            if (!res || !res.result)
                throw new Error((res && res.error) || _('Failed to start background update.'));
            return pollUpdateCompletion(0);
        }).then(function(st) {
            if (st && st.result) {
                msgNode.classList.remove('spinning');
                dom.content(msgNode, [ _('Updated and hot-reloaded successfully (%d active rules).').format(st.count || 0) ]);
                self.refreshStatus(map, document);
                window.setTimeout(ui.hideModal, 1400);
            } else {
                ui.hideModal();
                ui.addNotification(null, E('p', (st && st.message) || _('Download or validation failed; existing rules preserved.')), 'error');
                self.refreshStatus(map, document);
            }
        }).catch(function(err) {
            ui.hideModal();
            ui.addNotification(null, E('p', _('Error: %s').format(err && err.message ? err.message : String(err))), 'error');
        });
    },

    openLanHostPicker: function(map, defaultSet, onDone) {
        ui.showModal(_('Pick LAN Devices'), [
            E('p', { 'class': 'spinning' }, _('Scanning DHCP leases, ARP and IPv6 neighbor tables...'))
        ], 'cbi-modal');

        return callGetLanHosts().then(function(res) {
            var hosts = (res && Array.isArray(res.hosts)) ? res.hosts : [];
            var targetSel = E('select', { 'class': 'cbi-input-select', 'style': 'max-width:340px;' }, [
                E('option', { 'value': 'no_proxy_src_mac:mac' }, _('Direct Bypass MAC List (@no_proxy_src_mac)')),
                E('option', { 'value': 'proxy_src_mac:mac' }, _('Proxy Whitelist MAC List (@proxy_src_mac)')),
                E('option', { 'value': 'no_proxy_src_ip_v4:ip' }, _('Direct Bypass IPv4 List (@no_proxy_src_ip_v4)')),
                E('option', { 'value': 'proxy_src_ip_v4:ip' }, _('Proxy Whitelist IPv4 List (@proxy_src_ip_v4)'))
            ]);
            if (defaultSet) targetSel.value = defaultSet;

            var checks = [];
            var rows = hosts.map(function(h) {
                var cb = E('input', { 'type': 'checkbox', 'data-mac': h.mac || '', 'data-ip': h.ip || '' });
                checks.push(cb);
                return E('tr', { 'class': 'tr' }, [
                    E('td', { 'class': 'td', 'style': 'width:36px; text-align:center;' }, [ cb ]),
                    E('td', { 'class': 'td' }, [ h.hostname || '-' ]),
                    E('td', { 'class': 'td' }, [ h.ip || '-' ]),
                    E('td', { 'class': 'td' }, [ E('code', {}, h.mac || '-') ]),
                    E('td', { 'class': 'td', 'style': 'font-size:12px;' }, [ h.ipv6 || '-' ])
                ]);
            });

            var bodyNodes = [
                E('div', { 'style': 'margin-bottom:10px; display:flex; align-items:center; gap:8px; flex-wrap:wrap;' }, [
                    E('strong', {}, _('Target list:')),
                    targetSel
                ])
            ];

            if (rows.length === 0) {
                bodyNodes.push(E('p', {}, _('No active LAN hosts found in DHCP or neighbor tables.')));
            } else {
                bodyNodes.push(E('div', { 'style': 'max-height:50vh; overflow-y:auto; margin-bottom:12px;' }, [
                    E('table', { 'class': 'table' }, [
                        E('tr', { 'class': 'tr table-titles' }, [
                            E('th', { 'class': 'th', 'style': 'width:36px;' }, ''),
                            E('th', { 'class': 'th' }, _('Hostname')),
                            E('th', { 'class': 'th' }, 'IPv4'),
                            E('th', { 'class': 'th' }, 'MAC'),
                            E('th', { 'class': 'th' }, 'IPv6')
                        ])
                    ].concat(rows))
                ]));
            }

            var applyBtn = E('button', {
                'class': 'btn cbi-button cbi-button-apply',
                'type': 'button',
                'click': function() {
                    var parts = targetSel.value.split(':');
                    var setName = parts[0], fieldKind = parts[1];
                    var el = document.getElementById('cbid.flowproxy.' + setName + '.elements');
                    var cur = el ? dom.callClassMethod(el, 'getValue') : null;
                    if (cur == null) cur = uci.get('flowproxy', setName, 'elements') || [];
                    if (!Array.isArray(cur)) cur = cur ? [cur] : [];
                    var next = cur.slice();
                    var added = 0;
                    checks.forEach(function(cb) {
                        if (!cb.checked) return;
                        var v = cb.getAttribute('data-' + fieldKind) || '';
                        if (v && next.indexOf(v) === -1) {
                            next.push(v);
                            added++;
                        }
                    });
                    if (added > 0) {
                        if (!uci.get('flowproxy', setName)) {
                            uci.add('flowproxy', 'nftset', setName);
                            uci.set('flowproxy', setName, 'enabled', '1');
                            uci.set('flowproxy', setName, 'type', fieldKind === 'mac' ? 'ether_addr' : 'ipv4_addr');
                        }
                        uci.set('flowproxy', setName, 'elements', next);
                        if (el) dom.callClassMethod(el, 'setValue', next);
                    }
                    ui.hideModal();
                    if (added > 0) {
                        ui.addTimeLimitedNotification(null, E('p', _('Added %d device entries to @%s. Click "Save & Apply" to activate.').format(added, setName)), 3500, 'notice');
                        if (typeof onDone === 'function') onDone();
                    }
                }
            }, _('Add Selected'));

            bodyNodes.push(E('div', { 'class': 'button-row' }, [
                E('button', { 'class': 'btn cbi-button cbi-button-neutral', 'type': 'button', 'click': ui.hideModal }, _('Cancel')),
                applyBtn
            ]));

            ui.showModal(_('Pick LAN Devices'), bodyNodes, 'cbi-modal');
        }).catch(function(err) {
            ui.hideModal();
            ui.addNotification(null, E('p', _('Error: %s').format(err.message || String(err))), 'error');
        });
    },

    openRecentBlockedModal: function(map, recentList) {
        var self = this;
        var items = Array.isArray(recentList) ? recentList : [];
        var rows = items.map(function(it) {
            var host = it.host || '';
            var ts = it.ts ? new Date(it.ts * 1000).toLocaleTimeString() : '-';
            var wlBtn = E('button', {
                'type': 'button',
                'class': 'btn cbi-button cbi-button-apply',
                'style': 'padding: 2px 8px; font-size: 12px;',
                'click': function(ev) {
                    ev.target.disabled = true;
                    callAddAdblockWhitelist(host).then(function(res) {
                        if (res && res.result) {
                            ev.target.textContent = _('Whitelisted');
                            self.refreshStatus(map, document);
                        } else {
                            ev.target.disabled = false;
                        }
                    });
                }
            }, _('Whitelist'));
            return E('tr', { 'class': 'tr' }, [
                E('td', { 'class': 'td' }, [ ts ]),
                E('td', { 'class': 'td' }, [ E('code', {}, host) ]),
                E('td', { 'class': 'td right' }, [ wlBtn ])
            ]);
        });

        ui.showModal(_('Recent Blocked Domains'), [
            rows.length > 0
                ? E('table', { 'class': 'table' }, [
                    E('tr', { 'class': 'tr table-titles' }, [
                        E('th', { 'class': 'th' }, _('Time')),
                        E('th', { 'class': 'th' }, _('Domain')),
                        E('th', { 'class': 'th right' }, _('Action'))
                    ])
                ].concat(rows))
                : E('p', {}, _('No blocked domains recorded yet.')),
            E('div', { 'class': 'button-row' }, [
                E('button', { 'class': 'btn cbi-button cbi-button-neutral', 'type': 'button', 'click': ui.hideModal }, _('Close'))
            ])
        ], 'cbi-modal');
    },

    refreshStatus: function(map, node) {
        this._lastStatus = this._lastStatus || {};
        return callGetStatus().then(L.bind(function(status) {
            this.applyStatus(map, node, status);
        }, this));
    },

    applyStatus: function(map, node, status) {
        if (!status) return;
        this._lastStatus = status;
        var sig = JSON.stringify(status);
        if (sig === this._lastStatusSig && node === this._lastStatusNode)
            return;
        this._lastStatusSig = sig;
        this._lastStatusNode = node;
        var isRunning = (status.running == 1);
        var isDegraded = (status.degraded == 1);
        var container = node || document;
        var npu = status.npu || {};
        var ab = status.adblock || {};

            var statusEl = container.querySelector('#service-status');
            if (statusEl) {
                var content = [];
                if (isRunning && isDegraded) {
                    content.push(makeBadge('warn', _('degraded (direct fallback)')));
                    content.push(' ');
                    content.push(E('button', {
                        'type': 'button',
                        'class': 'btn cbi-button cbi-button-apply',
                        'style': 'margin-left: 8px;',
                        'click': ui.createHandlerFn(this, 'handleRestart')
                    }, [ _('Restart') ]));
                } else if (isRunning) {
                    var chains = [];
                    if (status.nft && status.nft.tcp) chains.push('TCP');
                    if (status.nft && status.nft.udp) chains.push('UDP');
                    var ip = status.proxy_server_ip_addr || '-';
                    var v6Tag = status.ipv6_mode === 'divert' ? ' · IPv4+IPv6' :
                                (status.ipv6_mode === 'aaaa_filter' ? ' · Smart Dual-Stack' : ' · IPv6 NPU Direct');
                    content.push(makeBadge('ok', _('running')));
                    content.push(' ' + ip + ' (' + (chains.join('+') || '-') + v6Tag + ') ');
                    content.push(E('button', {
                        'type': 'button',
                        'class': 'btn cbi-button cbi-button-apply',
                        'style': 'margin-left: 8px;',
                        'click': ui.createHandlerFn(this, 'handleRestart')
                    }, [ _('Restart') ]));
                } else {
                    content.push(makeBadge('err', _('stopped')));
                }
                dom.content(statusEl, content);
            }

            var npuEl = container.querySelector('#npu-accel-status');
            if (npuEl) {
                var nNodes = [];
                if (npu.npu_present) {
                    if (npu.npu_ready) {
                        nNodes.push(makeBadge('ok', _('NPU Ready (%d flows)').format(npu.total_hw_flows || 0)));
                    } else {
                        nNodes.push(makeBadge('warn', _('NPU Initializing')));
                    }
                    nNodes.push(' ');
                    if (npu.fw4_hw_offload) {
                        nNodes.push(makeBadge('info', _('fw4 Offload On')));
                    } else {
                        nNodes.push(makeBadge('warn', _('fw4 Offload Off')));
                        nNodes.push(' ');
                        nNodes.push(E('button', {
                            'type': 'button',
                            'class': 'btn cbi-button cbi-button-apply',
                            'style': 'padding: 1px 8px; font-size: 12px;',
                            'click': L.bind(function() {
                                callEnableNpuOffload().then(L.bind(function() {
                                    this.refreshStatus(map, node);
                                }, this));
                            }, this)
                        }, _('Enable HW Offload')));
                    }
                } else {
                    nNodes.push(makeBadge('muted', _('Software Fastpath')));
                }
                if (npu.prism_enabled || npu.prism_tun_active) {
                    nNodes.push(' ');
                    nNodes.push(makeBadge('err', _('Prism is also active — disable one to avoid conflicts')));
                }
                dom.content(npuEl, nNodes);
            }

            var wdEl = container.querySelector('#watchdog-status');
            if (wdEl) {
                var wcontent = [];
                if (status.fallback_enabled != 1) {
                    wcontent.push(makeBadge('muted', _('not enabled')));
                } else if (!isRunning) {
                    wcontent.push(makeBadge('err', _('stopped')));
                } else if (status.watchdog_running == 1 && isDegraded) {
                    wcontent.push(makeBadge('warn', _('running - degraded direct fallback')));
                } else if (status.watchdog_running == 1) {
                    var wip = status.proxy_server_ip_addr || '-';
                    var interval = status.health_interval || 5;
                    wcontent.push(makeBadge('ok', _('running')));
                    wcontent.push(' (' + wip + ' / ' + interval + 's)');
                } else {
                    wcontent.push(makeBadge('err', _('not running')));
                }
                dom.content(wdEl, wcontent);
            }

            var dnsEl = container.querySelector('#dns-status');
            if (dnsEl) {
                var dcontent = [];
                if (isRunning && isDegraded) {
                    dcontent.push(makeBadge('warn', _('paused (direct fallback)')));
                } else if (status.dns_running == 1) {
                    var dip = status.domain_dns_running ? _('Router DNS bridge') : (status.proxy_server_ip_addr || '-');
                    var dport = status.domain_dns_running ? '5533' : (status.proxy_server_dns_port || '53');
                    dcontent.push(makeBadge('ok', _('running')));
                    dcontent.push(' (' + dip + ':' + dport + ')');
                    if (ab.enabled) {
                        dcontent.push(' ');
                        dcontent.push(makeBadge('info', _('AdBlock: %d blocked').format(ab.hits || 0)));
                    }
                    if (status.ipv6_mode === 'aaaa_filter') {
                        dcontent.push(' ');
                        dcontent.push(makeBadge('info', _('AAAA filtered: %d').format(ab.aaaa_filtered || 0)));
                    }
                } else {
                    dcontent.push(makeBadge('muted', _('system default DNS')));
                }
                dom.content(dnsEl, dcontent);
            }

            var serviceEl = container.querySelector('#service-ip-status');
            if (serviceEl) {
                var lines = [];
                ['apple', 'microsoft'].forEach(function(vendor) {
                    var info = (status.service_ips || {})[vendor] || {};
                    var label = vendor === 'apple' ? _('Apple services') : _('Microsoft 365 services');
                    var text = label + ': ' + (info.enabled ? _('Enabled') : _('Disabled')) + ', ' +
                        _('%d IPv4 / %d IPv6 ranges').format(info.count || 0, info.count6 || 0);
                    if (info.last_success) text += ' · ' + _('Last verified') + ': ' + new Date(info.last_success * 1000).toLocaleString();
                    else text += ' · ' + (info.result === 'imported' ? _('Imported rules') : _('Bundled rules'));
                    if (info.result === 'failed') text += ' · ' + _('Update failed; keeping the last valid rules');
                    lines.push(E('div', {}, text));
                });
                dom.content(serviceEl, lines);
            }

            [
                ['chnroute_dst_ip_v4', status.chnroute || {}, 'IPv4'],
                ['chnroute_dst_ip_v6', status.chnroute6 || {}, 'IPv6']
            ].forEach(function(entry) {
                var secId = entry[0], info = entry[1], fam = entry[2];
                var cntEl = container.querySelector('#line-count-' + secId);
                if (cntEl) {
                    dom.content(cntEl, (info.count > 0) ? [ _('(%d lines)').format(info.count) ] : [ _('(not downloaded yet)') ]);
                }
                var stEl = container.querySelector('#list-status-' + secId);
                if (stEl) {
                    var txt = _('%d %s ranges').format(info.count || 0, fam);
                    if (info.last_success) txt += ' · ' + _('Last updated') + ': ' + new Date(info.last_success * 1000).toLocaleString();
                    if (info.result === 'failed') txt += ' · ' + _('Update failed; keeping the last valid rules');
                    dom.content(stEl, txt);
                }
            });

            var domainEl = container.querySelector('#domain-direct-status');
            if (domainEl) {
                dom.content(domainEl, status.domain_dns_running
                    ? _('Running (%d IPv4 / %d IPv6 cached)').format(status.domain_cached_ips || 0, status.domain_cached_ipv6 || 0)
                    : _('Inactive'));
            }

            var abEl = container.querySelector('#adblock-live-status');
            if (abEl) {
                var abNodes = [];
                var storeLabel = (ab.storage === 'tmpfs') ? _('CPU RAM') : _('Not compiled');
                abNodes.push(makeBadge(ab.enabled ? 'ok' : 'muted', ab.enabled ? _('Enabled') : _('Disabled')));
                abNodes.push(' ' + _('%d rules / %d allowed (%s)').format(ab.rules || 0, ab.allows || 0, storeLabel));
                abNodes.push(' · ' + _('Blocked: %d / %d').format(ab.hits || 0, ab.queries_total || 0));
                if (ab.last_success) {
                    abNodes.push(' · ' + _('Updated') + ': ' + new Date(ab.last_success * 1000).toLocaleString());
                }
                abNodes.push(' ');
                abNodes.push(E('button', {
                    'type': 'button',
                    'class': 'btn cbi-button',
                    'style': 'margin-left:8px; padding: 1px 8px; font-size:12px;',
                    'click': L.bind(function() {
                        this.openRecentBlockedModal(map, ab.recent_blocked || []);
                    }, this)
                }, _('Recent Blocked')));
                dom.content(abEl, abNodes);
            }

            var healthEl = container.querySelector('#health-status');
            if (healthEl) {
                var health = status.health || {};
                var labels = {
                    healthy: _('Healthy'),
                    inactive: _('Stopped'),
                    disabled: _('Fallback disabled'),
                    checking_device: _('Proxy probe failing...'),
                    checking_node: _('Internet probe failing...'),
                    paused_device: _('Proxy offline (direct fallback)'),
                    paused_node: _('Proxy internet down (direct fallback)'),
                    device_unreachable: _('Proxy offline (fallback disabled)')
                };
                var text = labels[health.state] || _('Waiting for health checks');
                if (health.checked_at) text += ' · ' + new Date(health.checked_at * 1000).toLocaleTimeString();
                dom.content(healthEl, text);
            }
    },

    refreshLogs: function() {
        return callGetLogs(500).then(L.bind(function(data) {
            var logEl = document.getElementById('log-content');
            if (logEl) {
                var logs = (data && Array.isArray(data.logs)) ? data.logs : [];
                logEl.value = logs.length > 0 ? logs.join('\n') : _('no logs available');
                if (logs.length > 0) logEl.scrollTop = logEl.scrollHeight;
            }
        }, this));
    },

    handleRestart: function() {
        ui.showModal(_('Restarting Service'), [ E('p', { 'class': 'spinning' }, _('Restarting FlowProxy service...')) ], 'cbi-modal');
        return callRestartService().then(L.bind(function(res) {
            ui.hideModal();
            if (res && res.result) {
                ui.addTimeLimitedNotification(null, E('p', _('FlowProxy service restarted successfully.')), 3000, 'notice');
                window.setTimeout(function() { location.reload(); }, 1200);
            } else {
                ui.addNotification(null, E('p', _('Failed to restart FlowProxy service.')), 'error');
            }
        }, this)).catch(function(err) {
            ui.hideModal();
            ui.addNotification(null, E('p', _('RPC error: %s').format((err && (err.message || String(err))) || 'Unknown error')), 'error');
        });
    },

    handleExportConfig: function() {
        return callExportConfig().then(function(res) {
            if (!res || !res.result) throw new Error(res && res.error || _('Configuration export failed.'));
            var blob = new Blob([JSON.stringify(res.backup, null, 2) + '\n'], { type: 'application/json' });
            var url = URL.createObjectURL(blob);
            var link = E('a', { href: url, download: 'flowproxy-' + new Date().toISOString().replace(/[:.]/g, '-') + '.json' });
            document.body.appendChild(link); link.click(); link.remove();
            window.setTimeout(function() { URL.revokeObjectURL(url); }, 1000);
        }).catch(function(err) { ui.addNotification(null, E('p', err.message), 'danger'); });
    },

    handleImportConfig: function() {
        var input = E('input', { type: 'file', accept: '.json,application/json' });
        var error = E('p', { style: 'color:var(--error-color, #c00)' });
        var button = E('button', { class: 'btn cbi-button cbi-button-apply', type: 'button' }, _('Import and apply'));
        button.addEventListener('click', function() {
            var file = input.files && input.files[0];
            if (!file || file.size > IMPORT_LIMIT) {
                dom.content(error, _('Choose a FlowProxy JSON backup smaller than 2 MiB.')); return;
            }
            button.disabled = true;
            var reader = new FileReader();
            reader.onload = function() {
                var text = String(reader.result);
                try {
                    var backup = JSON.parse(text);
                    if (backup.format !== 'flowproxy-backup' || (backup.version !== 1 && backup.version !== 2) || !Array.isArray(backup.sections))
                        throw new Error(_('Unsupported FlowProxy backup format/version.'));
                } catch (err) { dom.content(error, err.message); button.disabled = false; return; }
                dom.content(error, _('Validating and applying configuration...'));
                uploadImport(text, function(percent) {
                    dom.content(error, _('Uploading configuration: %d%%').format(percent));
                }).then(function(res) {
                    if (!res || !res.result) throw new Error(res && res.error || _('Configuration import failed.'));
                    dom.content(error, _('Validating and applying configuration...'));
                    return waitForImport(res.ticket, 0);
                }).then(function(res) {
                    if (!res || !res.result) throw new Error((res && res.error || _('Configuration import failed.')) +
                        (res && res.details ? '\n' + res.details : ''));
                    ui.hideModal();
                    ui.addTimeLimitedNotification(null, E('p', _('Configuration imported and applied successfully.')), 3000, 'notice');
                    window.setTimeout(function() { location.reload(); }, 1000);
                }).catch(function(err) { dom.content(error, err.message); button.disabled = false; });
            };
            reader.onerror = function() { dom.content(error, _('Unable to read the backup file.')); button.disabled = false; };
            reader.readAsText(file);
        });
        ui.showModal(_('Import configuration'), [
            E('p', {}, _('Replaces all saved settings, rules, and lists. Changes are validated before applying.')),
            input, error,
            E('div', { 'class': 'button-row' }, [ E('button', { 'class': 'btn cbi-button cbi-button-neutral', 'type': 'button', 'click': ui.hideModal }, _('Cancel')), button ])
        ], 'cbi-modal');
    },

    render: function(data) {
        var self = this;
        var devices = Array.isArray(data[1]) ? data[1] : [];
        var status = data[2] || {};
        var ifaces = Array.isArray(data[3]) ? data[3] : [];
        var m, s, o;

        /* Pure English brand name "FlowProxy" matching Prism & Lumen */
        m = new form.Map('flowproxy', 'FlowProxy',
            _('Transparent sidecar gateway routing with DNS diversion and AdBlock. Direct traffic uses NPU hardware offload; DNS and AdBlock run on CPU.'));

        if (!document.getElementById('flowproxy-style')) {
            document.head.appendChild(E('style', { id: 'flowproxy-style' }, [
                '#log-content { width: 100% !important; height: 56vh; min-height: 360px; font-family: ui-monospace, SFMono-Regular, Menlo, monospace; font-size: 12px; background: var(--background-color-low, rgba(127,127,127,0.08)); color: var(--text-color-high, inherit); border: 1px solid var(--border-color-medium, rgba(127,127,127,0.3)); padding: 10px; resize: vertical; border-radius: 4px; box-sizing: border-box; }',
                '.nft-code-view { background: var(--background-color-low, rgba(127,127,127,0.08)); color: var(--text-color-high, inherit); padding: 14px; font-family: ui-monospace, SFMono-Regular, Menlo, monospace; font-size: 12px; overflow-x: auto; white-space: pre-wrap; width: 100%; border: 1px solid var(--border-color-medium, rgba(127,127,127,0.3)); border-radius: 4px; box-sizing: border-box; max-height: 70vh; }',
                '.fp-muted { opacity: 0.65; }',
                '.fp-badge { display: inline-block; padding: 2px 8px; border-radius: 999px; font-size: 12px; font-weight: 600; line-height: 1.5; vertical-align: middle; }',
                '.fp-badge-ok { background: rgba(46, 160, 67, 0.16); color: #2ea043; border: 1px solid rgba(46, 160, 67, 0.35); }',
                '.fp-badge-warn { background: rgba(210, 153, 34, 0.18); color: #d29922; border: 1px solid rgba(210, 153, 34, 0.38); }',
                '.fp-badge-err { background: rgba(248, 81, 73, 0.16); color: #f85149; border: 1px solid rgba(248, 81, 73, 0.35); }',
                '.fp-badge-info { background: rgba(56, 139, 253, 0.15); color: #388bfd; border: 1px solid rgba(56, 139, 253, 0.32); }',
                '.fp-badge-muted { background: rgba(127, 127, 127, 0.14); color: inherit; opacity: 0.8; border: 1px solid rgba(127, 127, 127, 0.25); }',
                '.fp-preset-bar { display: flex; flex-wrap: wrap; gap: 5px; margin-top: 6px; align-items: center; }',
                '.fp-preset-pill { padding: 1px 8px; font-size: 12px; border-radius: 4px; cursor: pointer; border: 1px solid var(--border-color-medium, rgba(127,127,127,0.35)); background: var(--background-color-low, rgba(127,127,127,0.1)); color: inherit; }',
                '.fp-preset-pill:hover { opacity: 0.85; }',
                '.nft-comment { opacity: 0.6; font-style: italic; } .nft-keyword { color: #c678dd; font-weight: 600; } .nft-proto { color: #61afef; } .nft-match { color: #e5c07b; } .nft-action { color: #e06c75; font-weight: 600; } .nft-variable { color: #98c379; font-weight: 600; }',
                '.cbi-section-table-titles th[data-sortable-row]::after, .cbi-section-table-titles th[data-sortable-row]::before { display: none !important; }',
                '.cbi-section-table-titles th[data-sortable-row] { pointer-events: none !important; cursor: default !important; }'
            ].join('\n')));
        }

        s = m.section(form.NamedSection, 'global', 'flowproxy');
        s.tab('settings', _('Settings'));
        s.tab('policy', _('Pre-routing'));
        s.tab('rules', _('Rules'));
        s.tab('lists', _('Lists'));
        s.tab('adblock', _('AdBlock'));
        s.tab('advanced', _('Advanced'));
        s.tab('preview', _('Preview'));
        s.tab('logs', _('Logs'));

        // =====================================================================
        // 1. Settings Tab
        // =====================================================================
        o = s.taboption('settings', form.DummyValue, '_service_status', _('Current Status'));
        o.rawhtml = true;
        o.cfgvalue = function() { return '<div id="service-status"><em class="spinning">' + _('checking...') + '</em></div>'; };

        o = s.taboption('settings', form.DummyValue, '_npu_status', _('Hardware Offload'));
        o.rawhtml = true;
        o.cfgvalue = function() { return '<div id="npu-accel-status">-</div>'; };

        o = s.taboption('settings', form.DummyValue, '_dns_status', _('DNS & AdBlock'));
        o.rawhtml = true;
        o.cfgvalue = function() { return '<div id="dns-status">-</div>'; };

        o = s.taboption('settings', form.DummyValue, '_watchdog_status', _('Watchdog Status'));
        o.rawhtml = true;
        o.cfgvalue = function() { return '<div id="watchdog-status">-</div>'; };

        s.taboption('settings', form.Flag, 'enabled', _('Enable FlowProxy')).rmempty = false;
        s.taboption('settings', form.Flag, 'dns_proxy_enabled', _('Force upstream DNS to proxy server')).rmempty = false;

        o = s.taboption('settings', form.Value, 'proxy_server_ip_addr', _('Proxy server IPv4 address'));
        o.datatype = 'ip4addr'; o.rmempty = true;
        o.placeholder = '192.168.1.254';

        o = s.taboption('settings', form.Value, 'proxy_server_dns_port', _('Proxy server DNS port'));
        o.datatype = 'port'; o.default = '53'; o.rmempty = false;

        o = s.taboption('settings', form.ListValue, 'interface', _('Proxy server interface'));
        o.value('auto', _('Auto detect'));
        devices.forEach(function(d) {
            if (d && d.getName && d.getName() !== 'lo')
                o.value(d.getName(), d.getName());
        });
        o.default = 'auto'; o.rmempty = false;

        o = s.taboption('settings', form.ListValue, 'ipv6_mode', _('IPv6 mode'));
        o.value('bypass', _('Native IPv6 Direct (default)'));
        o.value('aaaa_filter', _('Smart Dual-Stack (CN IPv6 direct, filter proxy AAAA)'));
        o.value('divert', _('Full Dual-Stack (divert IPv4 + IPv6)'));
        o.default = 'bypass'; o.rmempty = false;
        o.description = _('Smart Dual-Stack keeps domestic IPv6 direct while preventing IPv6 leaks on IPv4-only gateways.');

        o = s.taboption('settings', form.Value, 'proxy_server_ipv6_addr', _('Proxy server IPv6 address'));
        o.depends('ipv6_mode', 'divert');
        o.placeholder = 'fe80::2 or fd00::2';
        o.description = _('Prefer a link-local (fe80::) or ULA (fd00::) address so WAN prefix changes do not break routing.');

        o = s.taboption('settings', form.ListValue, 'lan_filter_mode', _('LAN device mode'));
        o.value('all', _('All devices (except bypass list)'));
        o.value('blacklist', _('Blacklist (listed devices bypass)'));
        o.value('whitelist', _('Whitelist (only listed devices proxy)'));
        o.default = 'all'; o.rmempty = false;

        o = s.taboption('settings', form.Button, '_pick_lan_hosts', _('Quick device selector'));
        o.inputtitle = _('Pick from online LAN devices...');
        o.inputstyle = 'action';
        o.onclick = function() {
            var curMode = s.formvalue('global', 'lan_filter_mode') || uci.get('flowproxy', 'global', 'lan_filter_mode');
            var defTarget = (curMode === 'whitelist') ? 'proxy_src_mac:mac' : 'no_proxy_src_mac:mac';
            return self.openLanHostPicker(m, defTarget);
        };

        o = s.taboption('settings', form.ListValue, 'dport_mode', _('Destination ports'));
        o.value('all', _('All TCP & UDP ports'));
        o.value('common', _('Web ports only (80, 443, 8080, 8443)'));
        o.value('custom', _('Custom ports'));
        o.default = 'all'; o.rmempty = false;

        o = s.taboption('settings', form.DynamicList, 'proxy_dports', _('Custom proxied ports'));
        o.depends('dport_mode', 'custom');
        o.datatype = 'or(port, portrange)';
        o.placeholder = '80';

        o = s.taboption('settings', form.Flag, 'quic_drop_enabled', _('Block proxied QUIC (UDP/443)'));
        o.default = '0'; o.rmempty = false;
        o.description = _('Drops proxied UDP/443 so browsers fall back to TCP/443; direct traffic is unaffected.');

        o = s.taboption('settings', form.Flag, 'dns_hijack_enabled', _('Hijack LAN DNS (port 53)'));
        o.default = '0'; o.rmempty = false;
        o.description = _('Redirects LAN port 53 queries to router DNS (exempts the proxy gateway).');

        // =====================================================================
        // Form Save Validation (Trap-Free Pre-Flight Checks)
        // =====================================================================
        m.save = function() {
            var values = function(key) {
                var value = s.formvalue('global', key);
                if (value == null) value = uci.get('flowproxy', 'global', key);
                return Array.isArray(value) ? value : (value ? [value] : []);
            };
            var failSave = function(msg) {
                ui.addNotification(null, E('p', msg), 'danger');
                return Promise.reject(new Error(msg));
            };

            if (!values('direct_domain_suffix').every(function(value) {
                var name = String(value).toLowerCase().replace(/^(\*\.|\+\.)/, '').replace(/\.$/, '');
                return name.length <= 253 && /^[a-z0-9_-]+(?:\.[a-z0-9_-]+)*$/.test(name);
            })) return failSave(_('Enter a domain name without a URL scheme, path or port.'));

            if (!values('direct_domain_keyword').every(function(value) {
                return String(value).length <= 253 && /^[a-z0-9_.-]+$/i.test(value);
            })) return failSave(_('Use letters, digits, dots, underscores or hyphens.'));

            if (!values('node_probe_url').every(function(value) {
                return String(value).length <= 512 && /^https:\/\/[A-Za-z0-9.-]+(?::[0-9]{1,5})?(?:\/[A-Za-z0-9_~:/.?&=%+,-]*)?$/.test(value);
            }) || values('node_probe_url').length > 5) {
                return failSave(_('Use up to five HTTPS probe URLs without credentials or whitespace.'));
            }

            if (!values('adblock_urls').every(isValidHttpUrl))
                return failSave(_('Invalid AdBlock subscription URL.'));

            var urlKeys = ['github_proxy', 'apple_ip_url', 'microsoft_ip_url'];
            for (var ui_idx = 0; ui_idx < urlKeys.length; ui_idx++) {
                var rawU = s.formvalue('global', urlKeys[ui_idx]);
                if (rawU == null) rawU = uci.get('flowproxy', 'global', urlKeys[ui_idx]);
                if (rawU && String(rawU).trim() !== '' && !isValidHttpUrl(rawU))
                    return failSave(_('Invalid HTTP/HTTPS download URL.'));
            }

            var rtTable = s.formvalue('global', 'routing_table') || uci.get('flowproxy', 'global', 'routing_table') || '888';
            if (['0', '253', '254', '255'].indexOf(String(rtTable).trim()) !== -1) {
                return failSave(_('Routing Table IDs 0, 253, 254, and 255 are reserved by Linux kernel.'));
            }

            var enabled = s.formvalue('global', 'enabled');
            if (enabled == null) enabled = uci.get('flowproxy', 'global', 'enabled');
            if (enabled === '1') {
                var ipVal = s.formvalue('global', 'proxy_server_ip_addr') || uci.get('flowproxy', 'global', 'proxy_server_ip_addr');
                var ifaceVal = s.formvalue('global', 'interface') || uci.get('flowproxy', 'global', 'interface') || 'auto';
                var v6Mode = s.formvalue('global', 'ipv6_mode') || uci.get('flowproxy', 'global', 'ipv6_mode') || 'bypass';
                var ip6Val = (s.formvalue('global', 'proxy_server_ipv6_addr') || uci.get('flowproxy', 'global', 'proxy_server_ipv6_addr') || '').trim();

                if (!ipVal) return failSave(_('Proxy server IPv4 address is required when FlowProxy is enabled.'));
                if (/^127\.|^0\./.test(ipVal))
                    return failSave(_('The proxy server IP address cannot be a loopback or router local IP address.'));

                var localNet = collectLocalIp4Cidrs(ifaces, devices);
                if (localNet.ownIps.indexOf(ipVal) !== -1)
                    return failSave(_('The proxy server IP address cannot be a loopback or router local IP address.'));

                if (ifaceVal === 'auto' && localNet.cidrs.length > 0) {
                    var matchedAny = localNet.cidrs.some(function(c) { return ip4InCidr(ipVal, c); });
                    if (!matchedAny)
                        return failSave(_('The proxy server IP address must be within a local interface subnet (%s).').format(localNet.cidrs.join(', ')));
                } else if (ifaceVal !== 'auto') {
                    var targetIface = null;
                    for (var i = 0; i < ifaces.length; i++) {
                        var dev = ifaces[i].getL3Device() || ifaces[i].getDevice();
                        if ((dev && dev.getName() === ifaceVal) || ifaces[i].getName() === ifaceVal) { targetIface = ifaces[i]; break; }
                    }
                    if (!targetIface) {
                        for (var d = 0; d < devices.length; d++) {
                            if (devices[d].getName() === ifaceVal) { targetIface = devices[d]; break; }
                        }
                    }
                    var ips = (targetIface && targetIface.getIPAddrs) ? targetIface.getIPAddrs() : [];
                    if (ips.length > 0 && !ips.some(function(c) { return ip4InCidr(ipVal, c); }))
                        return failSave(_('The proxy server IP address must be within the subnet of the selected interface (%s).').format(ips.join(', ')));
                }

                if (v6Mode === 'divert') {
                    var cleanV6 = ip6Val.replace(/^\[|\]$/g, '').split('%')[0];
                    if (!cleanV6 || cleanV6.indexOf(':') === -1 || cleanV6 === '::1' || cleanV6 === '::')
                        return failSave(_('A valid non-loopback proxy server IPv6 address is required in IPv6 divert mode.'));
                }
            }
            return form.Map.prototype.save.apply(m, arguments);
        };

        // =====================================================================
        // 2. Pre-routing Tab (Custom URLs + GitHub Mirror + Domain Direct)
        // =====================================================================
        var validateOptionalUrl = function(sid, val) {
            return (!val || String(val).trim() === '' || isValidHttpUrl(val)) ? true : _('Invalid HTTP/HTTPS download URL.');
        };

        o = s.taboption('policy', form.Value, 'github_proxy', _('GitHub mirror'));
        o.placeholder = 'https://ghfast.top';
        o.description = _('Prefix for github.com and raw.githubusercontent.com rule downloads.');
        o.value('', _('Direct (disabled)'));
        o.value('https://ghfast.top', 'https://ghfast.top');
        o.value('https://gh-proxy.com', 'https://gh-proxy.com');
        o.validate = validateOptionalUrl;

        o = s.taboption('policy', form.Flag, 'apple_ip_direct_enabled', _('Direct Apple IPs'));
        o.rmempty = false;
        o.description = _('Bypass proxy for Apple IPv4/IPv6 ranges.');

        o = s.taboption('policy', form.Value, 'apple_ip_url', _('Custom Apple IP URL'));
        o.depends('apple_ip_direct_enabled', '1');
        o.placeholder = _('Leave empty for default');
        o.description = _('Supports Clash .list or plain CIDR format.');
        o.validate = validateOptionalUrl;

        o = s.taboption('policy', form.Flag, 'microsoft_ip_direct_enabled', _('Direct Microsoft 365 IPs'));
        o.rmempty = false;
        o.description = _('Bypass proxy for Microsoft 365 global and China ranges.');

        o = s.taboption('policy', form.Value, 'microsoft_ip_url', _('Custom Microsoft 365 IP URL'));
        o.depends('microsoft_ip_direct_enabled', '1');
        o.placeholder = _('Leave empty for official endpoint');
        o.description = _('Supports Microsoft JSON, Clash .list, or plain CIDR.');
        o.validate = validateOptionalUrl;

        o = s.taboption('policy', form.DummyValue, '_service_ip_status', _('Service IP rules'));
        o.rawhtml = true;
        o.cfgvalue = function() { return '<div id="service-ip-status">-</div>'; };

        o = s.taboption('policy', form.Button, '_update_service_ips', _('Update service IP rules'));
        o.inputtitle = _('Update now'); o.inputstyle = 'apply';
        o.onclick = function() {
            return self.runAsyncUpdateModal(m, 'service_ips', '', '', _('Updating Apple / Microsoft 365 IP ranges...'));
        };

        o = s.taboption('policy', form.Flag, 'domain_direct_enabled', _('Direct domains'));
        o.rmempty = false;
        o.description = _('Resolve matching domains locally and route their IPs directly.');

        o = s.taboption('policy', form.DynamicList, 'direct_domain_suffix', _('Domain suffix'));
        o.depends('domain_direct_enabled', '1'); o.placeholder = 'example.com';
        o.description = _('Matches the domain and all its subdomains.');
        o.validate = function(sid, value) {
            if (!value) return true;
            var name = value.toLowerCase().replace(/^(\*\.|\+\.)/, '').replace(/\.$/, '');
            return name.length <= 253 && /^[a-z0-9_-]+(?:\.[a-z0-9_-]+)*$/.test(name) ? true : _('Enter a domain name without a URL scheme, path or port.');
        };

        o = s.taboption('policy', form.DynamicList, 'direct_domain_keyword', _('Domain keyword'));
        o.depends('domain_direct_enabled', '1'); o.placeholder = 'tracker';
        o.validate = function(sid, value) {
            return !value || (value.length <= 253 && /^[a-z0-9_.-]+$/i.test(value)) ? true : _('Use letters, digits, dots, underscores or hyphens.');
        };

        o = s.taboption('policy', form.Value, 'direct_domain_dns', _('Direct domain DNS server'));
        o.depends('domain_direct_enabled', '1');
        o.datatype = 'ipaddr'; o.default = '223.5.5.5'; o.rmempty = false;
        o.value('223.5.5.5', '223.5.5.5 (AliDNS IPv4)');
        o.value('119.29.29.29', '119.29.29.29 (DNSPod IPv4)');
        o.value('2400:3200::1', '2400:3200::1 (AliDNS IPv6)');

        o = s.taboption('policy', form.DummyValue, '_direct_domain_status', _('Direct domain status'));
        o.rawhtml = true;
        o.cfgvalue = function() { return '<span id="domain-direct-status">-</span>'; };

        // =====================================================================
        // 3. Rules Tab (Dual-Stack IPv4 / IPv6 Deduplicated Rule Tables)
        // =====================================================================
        var nftsets = uci.sections('flowproxy', 'nftset').map(function(ss) { return '@' + ss['.name']; });

        var setupRuleTable = function(type, title, switch_opt) {
            var st = s.taboption('rules', form.SectionValue, '_tab_' + type, form.TableSection, type, title);
            var ss = st.subsection;
            ss.addremove = true; ss.anonymous = true; ss.sortable = true;

            var refreshTable = function() {
                return ss.render().then(function(newNode) {
                    var el = document.getElementById('flowproxy-table-' + type);
                    if (el && el.parentNode) el.parentNode.replaceChild(newNode, el);
                });
            };

            var createTemplateButtons = function() {
                var presets = [
                    { name: 'private v4', type: 'dst_ip', val: '@private_dst_ip_v4' },
                    { name: 'china v4', type: 'dst_ip', val: '@chnroute_dst_ip_v4' },
                    { name: 'private v6', type: 'dst_ip6', val: '@private_dst_ip_v6' },
                    { name: 'china v6', type: 'dst_ip6', val: '@chnroute_dst_ip_v6' },
                    { name: 'src ip', type: 'src_ip', val: '@no_proxy_src_ip_v4' },
                    { name: 'dst ip', type: 'dst_ip', val: '@no_proxy_dst_ip_v4' },
                    { name: 'src mac', type: 'src_mac', val: '@no_proxy_src_mac' },
                    { name: 'dst ports', type: 'dst_port', val: (type === 'tcp_rule') ? '@no_proxy_dst_tcp_ports' : '@no_proxy_dst_udp_ports' }
                ];
                var btnGroup = E('div', { 'class': 'fp-preset-bar' }, [
                    E('small', { 'class': 'fp-muted' }, _('Quick add:'))
                ]);
                presets.forEach(function(p) {
                    btnGroup.appendChild(E('button', {
                        'type': 'button',
                        'class': 'fp-preset-pill',
                        'title': p.val,
                        'click': ui.createHandlerFn(self, function() {
                            var sid = uci.add('flowproxy', type);
                            uci.set('flowproxy', sid, 'enabled', '1');
                            uci.set('flowproxy', sid, 'match_type', p.type);
                            uci.set('flowproxy', sid, 'match_value', p.val);
                            uci.set('flowproxy', sid, 'action', 'return');
                            uci.set('flowproxy', sid, 'counter', '0');
                            return m.load().then(refreshTable);
                        })
                    }, '+ ' + p.name));
                });
                return btnGroup;
            };

            ss.render = function() {
                return form.TableSection.prototype.render.apply(ss).then(function(node) {
                    node.id = 'flowproxy-table-' + type;
                    var titleEl = node.querySelector('h3');
                    if (titleEl) {
                        titleEl.style.display = 'block';
                        var val = uci.get('flowproxy', 'global', switch_opt);
                        var headerRow = E('div', { 'style': 'display: flex; align-items: center; gap: 10px;' }, [
                            E('span', {}, title),
                            E('label', { 'style': 'font-size: 0.82em; font-weight: normal; display: inline-flex; align-items: center; gap: 5px; cursor:pointer;' }, [
                                E('input', {
                                    'type': 'checkbox',
                                    'checked': (val !== '0') ? 'checked' : null,
                                    'change': function(ev) {
                                        uci.set('flowproxy', 'global', switch_opt, ev.target.checked ? '1' : '0');
                                        ui.addTimeLimitedNotification(null, E('p', _('Master switch updated.')), 2500, 'notice');
                                    }
                                }),
                                E('span', {}, _('Enable protocol'))
                            ])
                        ]);
                        dom.content(titleEl, [ headerRow, createTemplateButtons() ]);
                    }
                    return node;
                });
            };

            ss.renderSectionAdd = function(extra_class) {
                var node = form.TableSection.prototype.renderSectionAdd.apply(this, [extra_class]);
                var label = (type === 'tcp_rule') ? 'TCP' : 'UDP';
                var addBtn = node.querySelector('.cbi-button-add');
                if (addBtn) addBtn.innerText = _('Add rule');
                var resetBtn = E('button', {
                    'type': 'button',
                    'class': 'cbi-button cbi-button-reset',
                    'style': 'margin-left: 10px;',
                    'click': function() {
                        showConfirmModal(
                            _('Reset Rule Templates'),
                            _('Delete all current %s rules and restore defaults?').format(label),
                            _('Reset %s Rules').format(label),
                            function() {
                                uci.sections('flowproxy', type).forEach(function(r) { uci.remove('flowproxy', r['.name']); });
                                var defs = [
                                    { t: 'src_mac', v: '@no_proxy_src_mac' },
                                    { t: 'dst_ip', v: '@private_dst_ip_v4' },
                                    { t: 'dst_ip', v: '@chnroute_dst_ip_v4' },
                                    { t: 'dst_port', v: (type === 'tcp_rule') ? '@no_proxy_dst_tcp_ports' : '@no_proxy_dst_udp_ports' }
                                ];
                                defs.forEach(function(r) {
                                    var sid = uci.add('flowproxy', type);
                                    uci.set('flowproxy', sid, 'enabled', '1');
                                    uci.set('flowproxy', sid, 'match_type', r.t);
                                    uci.set('flowproxy', sid, 'match_value', r.v);
                                    uci.set('flowproxy', sid, 'action', 'return');
                                    uci.set('flowproxy', sid, 'counter', '0');
                                });
                                m.load().then(refreshTable);
                            }
                        );
                    }
                }, _('Reset %s Rules').format(label));
                node.appendChild(resetBtn);
                return node;
            };

            ss.option(form.Flag, 'enabled', _('Enabled')).width = '8%';
            var match_type = ss.option(form.ListValue, 'match_type', _('Match Type'));
            match_type.value('dst_ip', 'dest ipv4');
            match_type.value('src_ip', 'src ipv4');
            match_type.value('dst_ip6', 'dest ipv6');
            match_type.value('src_ip6', 'src ipv6');
            match_type.value('src_mac', 'src mac');
            match_type.value('dst_port', 'dest port');
            match_type.value('src_port', 'src port');
            match_type.value('custom', 'custom (raw)');
            match_type.default = 'dst_ip'; match_type.rmempty = false; match_type.width = '16%';

            var match_value = ss.option(form.Value, 'match_value', _('Match Value'));
            match_value.rmempty = false; match_value.width = '44%';
            nftsets.forEach(function(set) { match_value.value(set); });
            match_value.validate = function(sid, val) {
                if (!val || val === '') return _('Expecting: %s').format(_('Match Value'));
                if (/[;#\r\n]/.test(val)) return _('Unsafe characters in match expression');

                var t = match_type.formvalue(sid) || uci.get('flowproxy', sid, 'match_type') || 'dst_ip';
                if (val.charAt(0) === '@') {
                    var setName = val.substring(1);
                    var section = uci.get('flowproxy', setName);
                    var setType = (section && section['.type'] === 'nftset') ? uci.get('flowproxy', setName, 'type') : null;
                    if (!setType || t === 'custom') return true;
                    var expected = (t === 'dst_ip' || t === 'src_ip') ? 'ipv4_addr' :
                                   (t === 'dst_ip6' || t === 'src_ip6') ? 'ipv6_addr' :
                                   (t === 'src_mac') ? 'ether_addr' :
                                   (t === 'dst_port' || t === 'src_port') ? 'inet_service' : '';
                    if (expected && setType !== expected)
                        return _('Set type mismatch: expected %s, got %s').format(expected, setType);
                    return true;
                }
                if (t === 'dst_ip' || t === 'src_ip') {
                    if (!/^([0-9]{1,3}\.){3}[0-9]{1,3}(\/[0-9]{1,2})?$/.test(val)) return _('Invalid IPv4 address or CIDR');
                } else if (t === 'dst_ip6' || t === 'src_ip6') {
                    if (val.indexOf(':') === -1 || !/^[0-9a-fA-F:.]+(\/[0-9]{1,3})?$/.test(val)) return _('Invalid IPv6 address or CIDR');
                } else if (t === 'src_mac') {
                    if (!/^([0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}$/.test(val)) return _('Invalid MAC address');
                } else if (t === 'dst_port' || t === 'src_port') {
                    if (!/^[0-9]+(-[0-9]+)?$/.test(val)) return _('Invalid port or range');
                }
                return true;
            };

            ss.option(form.Flag, 'counter', _('Counter')).width = '8%';
            o = ss.option(form.ListValue, 'action', _('Action'));
            o.value('return', 'return'); o.value('proxy', 'proxy'); o.value('accept', 'accept'); o.value('drop', 'drop');
            o.default = 'return'; o.width = '12%';
        };

        setupRuleTable('tcp_rule', _('TCP Matching Rules'), 'tcp_enabled');
        setupRuleTable('udp_rule', _('UDP Matching Rules'), 'udp_enabled');

        // =====================================================================
        // 4. Lists Tab (Deduplicated Dual-Stack Managed Lists + LAN Picker)
        // =====================================================================
        o = s.taboption('lists', form.Button, '_lists_lan_picker', _('Quick LAN device import'));
        o.inputtitle = _('Pick from online LAN devices...');
        o.inputstyle = 'apply';
        o.onclick = function() {
            var cm = s.formvalue('global', 'lan_filter_mode') || uci.get('flowproxy', 'global', 'lan_filter_mode');
            return self.openLanHostPicker(m, (cm === 'whitelist') ? 'proxy_src_mac:mac' : 'no_proxy_src_mac:mac');
        };

        var predefined = [
            { id: 'no_proxy_src_mac', name: _('Bypass Source MAC'), type: 'macaddr' },
            { id: 'proxy_src_mac', name: _('Proxy Source MAC'), type: 'macaddr' },
            { id: 'no_proxy_src_ip_v4', name: _('Bypass Source IPv4'), type: 'or(ip4addr, cidr4)' },
            { id: 'proxy_src_ip_v4', name: _('Proxy Source IPv4'), type: 'or(ip4addr, cidr4)' },
            { id: 'no_proxy_dst_ip_v4', name: _('Bypass Dest IPv4'), type: 'or(ip4addr, cidr4)' },
            { id: 'no_proxy_src_ip_v6', name: _('Bypass Source IPv6'), type: 'or(ip6addr, cidr6)' },
            { id: 'proxy_src_ip_v6', name: _('Proxy Source IPv6'), type: 'or(ip6addr, cidr6)' },
            { id: 'no_proxy_dst_ip_v6', name: _('Bypass Dest IPv6'), type: 'or(ip6addr, cidr6)' },
            { id: 'no_proxy_dst_tcp_ports', name: _('Bypass TCP Ports'), type: 'or(port, portrange)' },
            { id: 'no_proxy_dst_udp_ports', name: _('Bypass UDP Ports'), type: 'or(port, portrange)' }
        ];
        predefined.forEach(function(p) {
            var sl = s.taboption('lists', form.SectionValue, '_list_' + p.id, form.NamedSection, p.id, 'nftset', p.name + ' (@' + p.id + ')');
            sl.subsection.option(form.Flag, 'enabled', _('Enabled')).default = '1';
            sl.subsection.option(form.DynamicList, 'elements', _('Elements')).datatype = p.type;
        });

        [
            { id: 'private_dst_ip_v4', label: _('Private IPv4'), dtype: 'cidr4' },
            { id: 'private_dst_ip_v6', label: _('Private IPv6'), dtype: 'cidr6' }
        ].forEach(function(priv) {
            var sp = s.taboption('lists', form.SectionValue, '_list_' + priv.id, form.NamedSection, priv.id, 'nftset', priv.label + ' (@' + priv.id + ')');
            sp.subsection.option(form.Flag, 'enabled', _('Enabled')).default = '1';
            sp.subsection.option(form.Flag, 'auto_generate', _('Auto-generate')).default = '1';
            var eo = sp.subsection.option(form.DynamicList, 'elements', _('Elements'));
            eo.datatype = priv.dtype; eo.depends('auto_generate', '0');
        });

        var addManagedFileSet = function(secId, label, defaultPath, initInfo, presetUrls) {
            var sc = s.taboption('lists', form.SectionValue, '_list_' + secId, form.NamedSection, secId, 'nftset', label + ' (@' + secId + ')');
            sc.subsection.option(form.Flag, 'enabled', _('Enabled')).default = '1';

            var fpOpt = sc.subsection.option(form.Value, 'file_path', _('File Path'));
            fpOpt.default = defaultPath;
            fpOpt.render = function() {
                return form.Value.prototype.render.apply(this, arguments).then(function(node) {
                    var initCnt = (initInfo && initInfo.count > 0) ? _('(%d lines)').format(initInfo.count) : _('(not downloaded yet)');
                    var resNode = E('span', { 'style': 'margin-left: 10px; font-weight: 600;', 'id': 'line-count-' + secId }, [ initCnt ]);
                    var input = node.querySelector('input');
                    if (input) input.parentNode.appendChild(resNode);
                    return node;
                });
            };

            var urlOpt = sc.subsection.option(form.Value, 'download_url', _('Download URL'));
            (presetUrls || []).forEach(function(u) { urlOpt.value(u[0], u[1]); });

            var auOpt = sc.subsection.option(form.Flag, 'auto_update', _('Scheduled update'));
            auOpt.default = '1'; auOpt.rmempty = false;
            auOpt.description = _('Periodically download, validate, and hot-reload the list.');

            var ivOpt = sc.subsection.option(form.ListValue, 'update_interval', _('Update interval'));
            ivOpt.value('24', _('Daily (every 24 hours)'));
            ivOpt.value('72', _('Every 3 days (72 hours)'));
            ivOpt.value('168', _('Weekly (every 7 days)'));
            ivOpt.value('720', _('Monthly (every 30 days)'));
            ivOpt.default = '168'; ivOpt.rmempty = false;
            ivOpt.depends('auto_update', '1');

            var stOpt = sc.subsection.option(form.DummyValue, '_status_' + secId, _('List status'));
            stOpt.rawhtml = true;
            stOpt.cfgvalue = function() { return '<div id="list-status-' + secId + '">-</div>'; };

            urlOpt.validate = validateOptionalUrl;

            var btnOpt = sc.subsection.option(form.Button, '_dl_' + secId, _('Update list'));
            btnOpt.inputtitle = _('Update now');
            btnOpt.inputstyle = 'apply';
            btnOpt.onclick = function(ev, sid) {
                var url = urlOpt.formvalue(sid) || uci.get('flowproxy', sid, 'download_url');
                var path = fpOpt.formvalue(sid) || uci.get('flowproxy', sid, 'file_path') || defaultPath;
                if (!url) { ui.addNotification(null, E('p', _('Please set download_url first')), 'error'); return; }
                if (!isValidHttpUrl(url)) { ui.addNotification(null, E('p', _('Invalid HTTP/HTTPS download URL.')), 'error'); return; }
                return self.runAsyncUpdateModal(m, secId, url, path, _('Updating @%s...').format(secId));
            };
        };

        addManagedFileSet('chnroute_dst_ip_v4', _('China IPv4'), '/usr/share/flowproxy/chnroute.txt', status.chnroute, [
            ['https://raw.githubusercontent.com/mayaxcn/china-ip-list/master/chnroute.txt', 'mayaxcn/china-ip-list (IPv4)'],
            ['https://raw.githubusercontent.com/17mon/china_ip_list/master/china_ip_list.txt', '17mon/china_ip_list (IPv4)'],
            ['https://ispip.clang.cn/all_cn_cidr.txt', 'ispip.clang.cn (Direct CN IPv4)']
        ]);

        addManagedFileSet('chnroute_dst_ip_v6', _('China IPv6'), '/etc/flowproxy/chnroute6.txt', status.chnroute6, [
            ['https://raw.githubusercontent.com/mayaxcn/china-ip-list/master/chnroute_v6.txt', 'mayaxcn/china-ip-list (IPv6)'],
            ['https://ispip.clang.cn/all_cn_ipv6.txt', 'ispip.clang.cn (Direct CN IPv6)']
        ]);

        var builtInIds = predefined.map(function(p) { return p.id; }).concat([
            'private_dst_ip_v4', 'private_dst_ip_v6', 'chnroute_dst_ip_v4', 'chnroute_dst_ip_v6'
        ]);
        var sg = s.taboption('lists', form.SectionValue, '_list_custom', form.GridSection, 'nftset', _('Custom nftables sets'));
        sg.subsection.addremove = true; sg.subsection.anonymous = false; sg.subsection.nodescriptions = true;
        sg.subsection.filter = function(sid) { return builtInIds.indexOf(sid) === -1; };
        sg.subsection.option(form.Flag, 'enabled', _('Enabled')).default = '1';
        o = sg.subsection.option(form.ListValue, 'type', _('Element Type'));
        o.value('ipv4_addr', 'IPv4 Address/CIDR');
        o.value('ipv6_addr', 'IPv6 Address/CIDR');
        o.value('ether_addr', 'MAC Address');
        o.value('inet_service', 'Port/Service');
        o.default = 'ipv4_addr';
        sg.subsection.option(form.DynamicList, 'elements', _('Elements'));
        var cFpOpt = sg.subsection.option(form.Value, 'file_path', _('File Path'));
        cFpOpt.placeholder = '/etc/flowproxy/custom.txt';
        var cUrlOpt = sg.subsection.option(form.Value, 'download_url', _('Download URL'));
        cUrlOpt.placeholder = 'https://...';
        cUrlOpt.validate = validateOptionalUrl;
        var cAuOpt = sg.subsection.option(form.Flag, 'auto_update', _('Scheduled update'));
        cAuOpt.default = '0'; cAuOpt.modalonly = true;
        var cIvOpt = sg.subsection.option(form.ListValue, 'update_interval', _('Update interval'));
        cIvOpt.value('24', _('Daily (every 24 hours)'));
        cIvOpt.value('72', _('Every 3 days (72 hours)'));
        cIvOpt.value('168', _('Weekly (every 7 days)'));
        cIvOpt.value('720', _('Monthly (every 30 days)'));
        cIvOpt.default = '168'; cIvOpt.modalonly = true;
        cIvOpt.depends('auto_update', '1');
        var cDlOpt = sg.subsection.option(form.Button, '_dl_custom', _('Online sync'));
        cDlOpt.inputtitle = _('Update now');
        cDlOpt.inputstyle = 'apply';
        cDlOpt.editable = true;
        cDlOpt.modalonly = false;
        cDlOpt.onclick = function(ev, sid) {
            var url = cUrlOpt.formvalue(sid) || uci.get('flowproxy', sid, 'download_url');
            var path = cFpOpt.formvalue(sid) || uci.get('flowproxy', sid, 'file_path');
            if (!url || !path) {
                ui.addNotification(null, E('p', _('Please set both File Path and Download URL first.')), 'error');
                return;
            }
            if (!isValidHttpUrl(url)) {
                ui.addNotification(null, E('p', _('Invalid HTTP/HTTPS download URL.')), 'error');
                return;
            }
            return self.runAsyncUpdateModal(m, sid, url, path, _('Updating @%s...').format(sid));
        };

        // =====================================================================
        // 5. AdBlock Tab
        // =====================================================================
        o = s.taboption('adblock', form.DummyValue, '_adblock_status', _('AdBlock Status'));
        o.rawhtml = true;
        o.cfgvalue = function() { return '<div id="adblock-live-status">-</div>'; };

        o = s.taboption('adblock', form.Flag, 'adblock_enabled', _('Enable DNS AdBlock'));
        o.default = '0'; o.rmempty = false;
        o.description = _('Blocks ad domains and CNAME trackers in CPU RAM (does not use NPU).');

        o = s.taboption('adblock', form.ListValue, 'adblock_response', _('Block response'));
        o.value('nxdomain', _('NXDOMAIN (recommended)'));
        o.value('zero_ip', _('Zero IP (0.0.0.0 / ::)'));
        o.default = 'nxdomain'; o.rmempty = false;

        o = s.taboption('adblock', form.DynamicList, 'adblock_urls', _('Subscription URLs'));
        o.placeholder = 'https://raw.githubusercontent.com/privacy-protection-tools/anti-AD/master/anti-ad-domains.txt';
        o.description = _('Supports AdGuard/ABP, hosts, dnsmasq, and plain domain lists.');
        o.value('https://raw.githubusercontent.com/privacy-protection-tools/anti-AD/master/anti-ad-domains.txt', 'anti-AD (CN/Global)');
        o.value('https://adguardteam.github.io/AdGuardSDNSFilter/Filters/filter.txt', 'AdGuard DNS Filter');
        o.value('https://raw.githubusercontent.com/StevenBlack/hosts/master/hosts', 'StevenBlack Hosts');

        o = s.taboption('adblock', form.DynamicList, 'adblock_custom_domains', _('Blocked domains'));
        o.placeholder = 'ads.example.com';

        o = s.taboption('adblock', form.DynamicList, 'adblock_whitelist', _('Whitelist domains'));
        o.placeholder = 'api.example.com';
        o.description = _('Always allowed (including subdomains), overriding subscriptions.');

        o = s.taboption('adblock', form.Flag, 'adblock_auto_update', _('Scheduled update'));
        o.default = '1'; o.rmempty = false;

        o = s.taboption('adblock', form.ListValue, 'adblock_update_interval', _('Update interval'));
        o.value('24', _('Daily (every 24 hours)'));
        o.value('72', _('Every 3 days (72 hours)'));
        o.value('168', _('Weekly (every 7 days)'));
        o.value('720', _('Monthly (every 30 days)'));
        o.default = '72'; o.rmempty = false;
        o.depends('adblock_auto_update', '1');

        o = s.taboption('adblock', form.Button, '_adblock_update_now', _('Update rules'));
        o.inputtitle = _('Update now');
        o.inputstyle = 'apply';
        o.onclick = function() {
            return self.runAsyncUpdateModal(m, 'adblock', '', '', _('Updating and compiling AdBlock rules...'));
        };

        o = s.taboption('adblock', form.DummyValue, '_adblock_tester', _('Test domain'));
        o.render = function() {
            var input = E('input', { 'type': 'text', 'class': 'cbi-input-text', 'placeholder': 'doubleclick.net', 'style': 'max-width:260px; margin-right:8px;' });
            var out = E('span', { 'style': 'margin-left:10px;' }, '');
            var btn = E('button', {
                'type': 'button',
                'class': 'btn cbi-button cbi-button-action',
                'click': function() {
                    var domStr = (input.value || '').trim();
                    if (!domStr) return;
                    callTestAdblock(domStr).then(function(res) {
                        if (!res || !res.result) {
                            dom.content(out, makeBadge('err', (res && res.error) || _('Invalid domain')));
                        } else if (res.verdict === 'block') {
                            dom.content(out, makeBadge('err', _('BLOCKED (rule: %s · %s)').format(res.matched || domStr, res.storage)));
                        } else if (res.verdict === 'allow') {
                            dom.content(out, makeBadge('ok', _('WHITELISTED (rule: %s)').format(res.matched || domStr)));
                        } else {
                            dom.content(out, makeBadge('info', _('PASS (not blocked)')));
                        }
                    });
                }
            }, _('Test'));
            return E('div', { 'class': 'cbi-value' }, [
                E('label', { 'class': 'cbi-value-title' }, _('Test domain')),
                E('div', { 'class': 'cbi-value-field' }, [ input, btn, out ])
            ]);
        };

        // =====================================================================
        // 6. Advanced Tab
        // =====================================================================
        o = s.taboption('advanced', form.Flag, 'npu_offload_assist', _('Auto-enable NPU offload'));
        o.default = '1'; o.rmempty = false;
        o.description = _('Enables fw4 hardware flow offload when ZTE NPU is available.');

        o = s.taboption('advanced', form.ListValue, 'ct_fastpath', _('Conntrack fastpath'));
        o.value('auto', _('Auto (recommended)'));
        o.value('1', _('Always on'));
        o.value('0', _('Disabled'));
        o.default = 'auto'; o.rmempty = false;

        o = s.taboption('advanced', form.Flag, 'tcp_mss_clamp', _('TCP MSS clamping'));
        o.default = '1'; o.rmempty = false;
        o.description = _('Prevents MTU issues over PPPoE or tunnel links.');

        o = s.taboption('advanced', form.Value, 'traffic_mark', _('Traffic Mark'));
        o.datatype = 'or(uinteger, hex)'; o.default = '0x666';

        o = s.taboption('advanced', form.Value, 'routing_table', _('Routing Table ID'));
        o.datatype = 'and(uinteger,range(1, 4294967295))'; o.default = '888';
        o.validate = function(sid, val) {
            if (!val) return true;
            if (['0', '253', '254', '255'].indexOf(String(val).trim()) !== -1)
                return _('Routing Table IDs 0, 253, 254, and 255 are reserved by Linux kernel.');
            return true;
        };

        o = s.taboption('advanced', form.Value, 'rule_priority', _('Rule Priority'));
        o.datatype = 'and(uinteger,range(0, 4294967295))'; o.default = '10000';

        o = s.taboption('advanced', form.Flag, 'device_fallback_enabled', _('Fallback when proxy is unreachable'));
        o.default = '1'; o.rmempty = false;
        o.description = _('Restores direct routing and router DNS if the proxy device goes offline.');

        o = s.taboption('advanced', form.ListValue, 'device_probe_mode', _('Probe method'));
        o.value('arp', _('ARP / Ping'));
        o.value('socks5', _('SOCKS5 handshake'));
        o.default = 'arp'; o.rmempty = false;
        o.depends('device_fallback_enabled', '1');

        o = s.taboption('advanced', form.Flag, 'node_fallback_enabled', _('Fallback when proxy internet fails'));
        o.default = '0'; o.rmempty = false;

        o = s.taboption('advanced', form.Value, 'health_socks_port', _('Proxy SOCKS port'));
        o.default = '7890'; o.datatype = 'port'; o.rmempty = false;
        o.depends({ device_fallback_enabled: '1', device_probe_mode: 'socks5' });
        o.depends('node_fallback_enabled', '1');

        o = s.taboption('advanced', form.DynamicList, 'node_probe_url', _('Proxy internet probe URLs'));
        o.default = ['https://www.youtube.com/generate_204']; o.depends('node_fallback_enabled', '1');
        o.validate = function(sid, value) {
            return !value || (value.length <= 512 && /^https:\/\/[A-Za-z0-9.-]+(?::[0-9]{1,5})?(?:\/[A-Za-z0-9_~:/.?&=%+,-]*)?$/.test(value)) ||
                _('Use an HTTPS URL without credentials or whitespace.');
        };

        [
            ['health_interval', _('Health check interval (seconds)'), '5', 'range(2,300)'],
            ['health_timeout', _('Probe timeout (seconds)'), '5', 'range(1,30)'],
            ['health_failures', _('Consecutive failures before fallback'), '3', 'range(1,20)'],
            ['health_successes', _('Consecutive successes before recovery'), '2', 'range(1,20)']
        ].forEach(function(item) {
            var field = s.taboption('advanced', form.Value, item[0], item[1]);
            field.default = item[2]; field.datatype = 'and(uinteger,' + item[3] + ')'; field.rmempty = false;
            field.depends('device_fallback_enabled', '1'); field.depends('node_fallback_enabled', '1');
        });

        o = s.taboption('advanced', form.DummyValue, '_health_status', _('Fallback status'));
        o.rawhtml = true; o.cfgvalue = function() { return '<span id="health-status">-</span>'; };

        o = s.taboption('advanced', form.Button, '_export_config', _('Export configuration'));
        o.inputtitle = _('Download backup'); o.inputstyle = 'action';
        o.description = _('Download a backup of all settings, rules, and lists.');
        o.onclick = L.bind(this.handleExportConfig, this);

        o = s.taboption('advanced', form.Button, '_import_config', _('Import configuration'));
        o.inputtitle = _('Choose backup and import'); o.inputstyle = 'apply';
        o.onclick = L.bind(this.handleImportConfig, this);

        // =====================================================================
        // 7. Preview & 8. Logs Tabs
        // =====================================================================
        var sp = s.taboption('preview', form.SectionValue, '_preview_section', form.NamedSection, 'global', 'flowproxy');
        sp.subsection.tab('generated', _('Generated Config'));
        sp.subsection.tab('runtime', _('Live Runtime State'));

        var genLoaded = false, genLoading = false;
        var runLoaded = false, runLoading = false;
        var logsLoaded = false, logsLoading = false;
        var loadGeneratedConfig = function(rootEl, force) {
            if (genLoading || (!force && genLoaded)) return;
            var el = (rootEl || document).querySelector('#gen-code');
            if (!el) return;
            genLoading = true;
            el.textContent = _('loading...');
            callGenerateNftConfig().then(function(res) {
                genLoaded = true;
                self.renderHighlightedNft(el, (res && res.config) || '');
            }).catch(function() {
                el.textContent = _('(failed to load)');
            }).finally(function() {
                genLoading = false;
            });
        };
        var loadRuntimeConfig = function(rootEl, force) {
            if (runLoading || (!force && runLoaded)) return;
            var el = (rootEl || document).querySelector('#run-code');
            if (!el) return;
            runLoading = true;
            el.textContent = _('loading...');
            callGetRuntimeConfig().then(function(res) {
                runLoaded = true;
                self.renderHighlightedNft(el, (res && res.runtime) || '');
            }).catch(function() {
                el.textContent = _('(failed to load)');
            }).finally(function() {
                runLoading = false;
            });
        };
        var loadLogsOnce = function(rootEl, force) {
            if (logsLoading || (!force && logsLoaded)) return;
            var logEl = (rootEl || document).querySelector('#log-content');
            if (!logEl) return;
            logsLoading = true;
            callGetLogs(500).then(function(logData) {
                logsLoaded = true;
                var logs = (logData && Array.isArray(logData.logs)) ? logData.logs : [];
                logEl.value = logs.length > 0 ? logs.join('\n') : _('no logs available');
                if (logs.length > 0) logEl.scrollTop = logEl.scrollHeight;
            }).catch(function() {}).finally(function() {
                logsLoading = false;
            });
        };

        o = sp.subsection.taboption('generated', form.DummyValue, '_preview_gen');
        o.render = function() {
            return E('div', { 'style': 'width:100%; box-sizing:border-box; margin-top: 10px;' }, [
                E('div', { 'style': 'margin-bottom: 10px' }, [
                    E('button', {
                        'type': 'button',
                        'class': 'cbi-button cbi-button-refresh',
                        'style': 'margin-right: 8px;',
                        'click': function() { loadGeneratedConfig(document, true); }
                    }, [ _('Refresh') ]),
                    E('button', {
                        'type': 'button',
                        'class': 'cbi-button cbi-button-apply',
                        'click': function() {
                            var el = document.getElementById('gen-code');
                            if (el && navigator.clipboard) {
                                navigator.clipboard.writeText(el.innerText);
                                ui.addTimeLimitedNotification(null, E('p', _('Copied')), 2000, 'notice');
                            }
                        }
                    }, [ _('Copy Config') ])
                ]),
                E('pre', { 'class': 'nft-code-view', 'id': 'gen-code' }, [ _('loading...') ])
            ]);
        };

        o = sp.subsection.taboption('runtime', form.DummyValue, '_preview_run');
        o.render = function() {
            return E('div', { 'style': 'width:100%; box-sizing:border-box; margin-top: 10px;' }, [
                E('div', { 'style': 'margin-bottom: 10px' }, [
                    E('button', {
                        'type': 'button',
                        'class': 'cbi-button cbi-button-refresh',
                        'click': function() { loadRuntimeConfig(document, true); }
                    }, [ _('Refresh') ])
                ]),
                E('pre', { 'class': 'nft-code-view', 'id': 'run-code' }, [ _('loading...') ])
            ]);
        };

        o = s.taboption('logs', form.ListValue, 'log_level', _('Log Level'));
        o.value('debug'); o.value('info'); o.value('warn'); o.value('error'); o.default = 'info';
        o = s.taboption('logs', form.Value, 'log_size', _('Log Size (KB)'));
        o.datatype = 'and(uinteger,range(64,65536))'; o.default = '1024';
        o = s.taboption('logs', form.Value, 'log_count', _('Max rotated log files'));
        o.datatype = 'and(uinteger,range(1,10))'; o.default = '3';

        o = s.taboption('logs', form.DummyValue, '_log_view');
        o.render = function() {
            return E('div', { 'style': 'width:100%; box-sizing:border-box; margin-top: 15px;' }, [
                E('div', { 'style': 'margin-bottom: 5px; text-align: left;' }, [
                    E('button', { 'type': 'button', 'class': 'cbi-button cbi-button-refresh', 'click': L.bind(self.refreshLogs, self) }, [ _('Refresh Logs') ]),
                    E('button', {
                        'type': 'button',
                        'class': 'cbi-button cbi-button-reset',
                        'style': 'margin-left: 10px;',
                        'click': L.bind(function() {
                            showConfirmModal(_('Clear Logs'), _('Clear logs?'), _('Clear Logs'), function() {
                                callClearLogs().then(L.bind(self.refreshLogs, self));
                            });
                        }, self)
                    }, [ _('Clear Logs') ])
                ]),
                E('textarea', { 'id': 'log-content', 'readonly': true }, [ _('loading logs...') ])
            ]);
        };

        return m.render().then(L.bind(function(node) {
            this.applyStatus(m, node, status);

            var previewPane = node.querySelector('div[data-tab="preview"]');
            var genPane = node.querySelector('div[data-tab="generated"]');
            var runPane = node.querySelector('div[data-tab="runtime"]');
            var logsPane = node.querySelector('div[data-tab="logs"]');

            var syncPreviewActive = function() {
                if (!previewPane || previewPane.getAttribute('data-tab-active') !== 'true')
                    return;
                if (runPane && runPane.getAttribute('data-tab-active') === 'true')
                    loadRuntimeConfig(node, false);
                else
                    loadGeneratedConfig(node, false);
            };
            if (previewPane)
                previewPane.addEventListener('cbi-tab-active', syncPreviewActive);
            if (genPane)
                genPane.addEventListener('cbi-tab-active', function() {
                    if (previewPane && previewPane.getAttribute('data-tab-active') === 'true')
                        loadGeneratedConfig(node, false);
                });
            if (runPane)
                runPane.addEventListener('cbi-tab-active', function() {
                    if (previewPane && previewPane.getAttribute('data-tab-active') === 'true')
                        loadRuntimeConfig(node, false);
                });
            if (logsPane)
                logsPane.addEventListener('cbi-tab-active', function() { loadLogsOnce(node, false); });

            syncPreviewActive();
            if (logsPane && logsPane.getAttribute('data-tab-active') === 'true')
                loadLogsOnce(node, false);

            var pollBusy = false;
            var onVisChange = L.bind(function() {
                if (!document.body.contains(node)) {
                    document.removeEventListener('visibilitychange', onVisChange);
                    return;
                }
                if (!document.hidden && !pollBusy) {
                    pollBusy = true;
                    this.refreshStatus(m, node).catch(function() {}).finally(function() { pollBusy = false; });
                }
            }, this);
            document.addEventListener('visibilitychange', onVisChange);

            poll.add(L.bind(function() {
                if (!document.body.contains(node)) {
                    document.removeEventListener('visibilitychange', onVisChange);
                    return false;
                }
                if (document.hidden || pollBusy) return;
                pollBusy = true;
                return this.refreshStatus(m, node).catch(function() {}).finally(function() { pollBusy = false; });
            }, this), 5);
            return node;
        }, this));
    }
});
