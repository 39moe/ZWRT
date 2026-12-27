# Shanghai Telecom A+B Dual-Plane IPTV with `luci-app-zte-iptv`

This guide shows how to configure Shanghai Telecom A/B dual-plane set-top boxes (STB) using only the `luci-app-zte-iptv` LuCI page, without hand-editing `/etc/config/dhcp`, `/etc/config/network` or `/etc/config/firewall`, and without the old custom `iptv-hybrid-setup` scripts.

> Applies to ZWRT-driven ONUs/routers where one Ethernet cable to a single LAN port carries both the untagged VLAN 1 main LAN (A plane) and the 802.1Q tagged VLAN 85 IPTV network (B plane).

## 1. Topology and data flow

| Plane | Transport | Addressing / auth | Wire format on LAN port |
| :--- | :--- | :--- | :--- |
| **A plane (main LAN)** | VLAN 1 in `br-lan` | Main LAN DHCP (`192.168.1.x`), DHCP Option 125 served by the main dnsmasq | **untagged** |
| **B plane (IPTV)** | PON subinterfaces `pon.85` (unicast) and `pon.51` (multicast) → VLAN 85 domain of `br-lan` | ISP B-plane DHCP (e.g. `30.150.x.x`) | **VLAN 85 tagged** |

- The selected physical LAN port (Shanghai preset: `lan2`) **stays in `br-lan`**; it is not pulled into `br-iptv`.
- Both `pon.85` and `pon.51` join `br-lan` as untagged VLAN 85 ports, so multicast VLAN 51 is delivered on the LAN side as **VLAN 85 tagged**, just like unicast.
- An nftables bridge table `zte_iptv_hybrid_iso` drops forwarding between `pon.51` and `pon.85`.
- At runtime, `br-lan` enables `vlan_filtering=1` and disables `multicast_snooping` / `multicast_querier`. These are **runtime-only** and are **never persisted into UCI network**.

## 2. Shanghai Telecom preset values

The page **IPTV 专网 → 专网桥连 → 基础拓扑与 VLAN** provides a **“一键填入上海电信 A+B 预设”** button. Equivalent values:

| Option | UCI key (`zte_iptv.main`) | Preset |
| :--- | :--- | :--- |
| Topology mode | `mode` | `ipoe_bridge_hybrid` (A+B hybrid port bridge) |
| Upstream parent interface | `wan_dev` | `pon` |
| IPTV service VLAN ID | `vlan_id` | `85` |
| Multicast VLAN ID | `mcast_vlan` | `51` |
| Bound physical LAN port(s) | `lan_ports` | `lan2` |
| Auth type | `auth_type` | `none` |
| Bridge IGMP snooping | `bridge_igmp_snooping` | `0` (forced off in hybrid mode) |
| A-plane DHCP Option 125 | `hybrid_opt125` | `125,00:00:00:00:0c:02:06:48:47:57:2d:43:54:0b:02:00:55` |

`hybrid_opt125` accepts either the full `125,<hex>` value or only the hex payload (colons, spaces and dashes are accepted); it is normalized to `125,aa:bb:...`. Leave it empty to skip Option 125 injection.

## 3. Configuration steps (LuCI)

1. Open **Network → IPTV 专网** (`admin/network/zte-iptv`).
2. On the bridge page, set **Topology mode** to **A+B 混合口桥接**.
3. Click **一键填入上海电信 A+B 预设**, or fill in manually:
   - Upstream parent: `pon` (empty = auto-detect)
   - IPTV service VLAN ID: `85`
   - Multicast VLAN ID: `51`
   - Bound physical LAN port: `lan2` (the port wired to the STB)
   - Auth page: **IPoE no authentication (DHCP only)** (`none`)
4. Make sure **A 面认证 DHCP Option 125** holds the preset value above.
5. Click **应用专网桥连** to save and apply.

Do not hand-edit `/etc/config/dhcp`, `/etc/config/network` or `/etc/config/firewall`, and remove old custom files if present: `/usr/sbin/iptv-hybrid-setup`, `/etc/hotplug.d/iface/99-iptv-hybrid`, `/etc/iptv-hybrid-iso.nft` and the `firewall.iptv_hybrid_iso` include.

## 4. What the plugin does automatically

On apply (`zte-iptv-ctl apply`) and on boot/reload (`zte-iptv-ctl boot` / hotplug), it:

- Leaves all physical ports of `br-lan` untouched (no port is pulled).
- Creates runtime 802.1Q subinterfaces `pon.<vlan_id>` and `pon.<mcast_vlan>` on the parent, enslaves them to `br-lan`, and does not persist them into UCI `network`.
- Enables runtime `vlan_filtering=1` on `br-lan`:
  - every physical port keeps VLAN 1 PVID untagged (A plane + LAN1 management);
  - only `lan_ports` get an extra tagged `vlan_id`;
  - `pon.<vlan_id>` and `pon.<mcast_vlan>` join as `vlan_id` PVID untagged and drop VLAN 1.
- Disables `multicast_snooping` and `multicast_querier` on `br-lan`.
- Marks the multicast subinterface `pon.<mcast_vlan>` as non-learning (`bridge link set learning off flood off`, `unicast_flood=0`). The ZTE NPU L2 bridge offload only accepts a VLAN with two PON ports when the secondary (multicast) port is non-learning (`slot mode=pon ... pon=pon.85 mcast=pon.51`); otherwise it rejects the slot with `reason=multi_pon_ports` and falls back to the CPU bridge, which breaks VLAN 85 VOD/catch-up and long-running multicast.
- Only while `zte_msd.main.enabled=1`, adds the bridge CPU port to `<vlan_id> tagged self` and creates `br-lan.<vlan_id>` (default `10.254.254.2/30`) for PC live playback; without MSD no CPU copy is created. Removed automatically when MSD/IPTV is disabled or mode changes.
- Loads nftables bridge table `zte_iptv_hybrid_iso` (drops only `pon.<mcast_vlan>` ↔ `pon.<vlan_id>`).
- Writes `hybrid_opt125` into the main LAN `dhcp.lan.dhcp_option_force`:
  - keeps other existing `dhcp_option_force` entries and avoids duplicates;
  - snapshots the original list into `zte_iptv.main._hybrid_prev_force` before the first change;
  - reloads dnsmasq so `dhcp-option-force=lan,125,...` takes effect.
- On disable or mode switch:
  - removes the nft table, `pon.*` subinterfaces and all bridge VLAN entries;
  - reloads network so `br-lan` returns to a normal bridge and restores the previous `multicast_snooping` value;
  - restores `dhcp.lan.dhcp_option_force` from the snapshot and reloads dnsmasq;
  - keeps `lan_ports` and `hybrid_opt125` for the next enable.

> **Important**: `vlan_filtering=1` / `bridge-vlan` are never written to `/etc/config/network`; `network.@device[0].vlan_filtering` stays `0`. Persisting them by hand can lock out the management port.

### Boot and hotplug self-healing

- `/etc/hotplug.d/iface/96-zte-iptv`: on `lan` `ifup/ifupdate`, runs `zte-iptv-ctl hybrid-sync`.
- `/etc/hotplug.d/net/96-zte-iptv`: on `pon.<vid>` `add/move`, re-syncs (ZWRT's `40-zte-mcast` turns `multicast_snooping` back on when a PON VLAN joins the bridge; this turns it off again).
- `/etc/init.d/zte-iptv`: `boot` / `start_service` runs `zte-iptv-ctl boot` and schedules one more `hybrid-sync` 5 seconds later to cover `zte-mcast` (also `START=96`).

## 5. Verification

### 5.1 Configuration

~~~sh
# bridge VLANs: lan2 has VLAN 1 untagged + VLAN 85 tagged; pon.85/pon.51 are 85 PVID untagged
bridge vlan show

# all physical ports and PON subifs are bridge members of br-lan
bridge link show

cat /sys/class/net/br-lan/bridge/vlan_filtering     # 1
cat /sys/class/net/br-lan/bridge/multicast_snooping # 0
cat /sys/class/net/br-lan/bridge/multicast_querier  # 0

nft list table bridge zte_iptv_hybrid_iso

# NPU L2 bridge offload: should show the VLAN 85 PON slot (not reject multi_pon_ports)
cat /sys/kernel/debug/zx279133-l2br
# slot[0] mode=pon l3=0 br=br-lan pon=pon.85 mcast=pon.51 ports=lan2:t(85) vf=1 br_vid=85 uni=85 wire=85 mc_vid=51

# Option 125 written by the plugin into main LAN DHCP
uci show dhcp.lan | grep dhcp_option_force
grep -n '125,' /var/etc/dnsmasq.conf.* | head

# vlan_filtering must NOT be persisted
uci show network.@device[0] | grep -E 'vlan_filtering|ports'
# vlan_filtering='0'; ports still 'lan1' 'lan2' 'lan3' 'lan4'

/usr/sbin/zte-iptv-ctl status
ubus call luci.zte-iptv status
~~~

`status` should report `active: true`, `mode: "ipoe_bridge_hybrid"`, and under `hybrid`: `vlan_filtering: 1`, `links_present` containing `pon.85`/`pon.51`, `nft_isolated: true`, `opt125_active: true`, `br_lan_snooping: 0`, `br_lan_querier: 0`.

### 5.2 Service

- **A plane**: the STB MAC gets a `192.168.1.x` lease in `/tmp/dhcp.leases` (e.g. `192.168.1.210`); the generated dnsmasq config contains `dhcp-option-force=lan,125,00:00:...`.
- **B plane**: the STB gets a `30.150.x.x` address on VLAN 85; a capture on `lan2` shows VLAN 85 tagged frames for both:
  - multicast `233.18.x.x` UDP (from `pon.51`, tagged VLAN 85 on egress);
  - unicast to `30.150.x.x` (from `pon.85`).
- `bridge fdb show` shows the same STB MAC on `lan2` in both `vlan 1` and `vlan 85`.
- Management: `lan1` remains untagged VLAN 1 in `br-lan`; SSH/LuCI and the main LAN DHCP are unaffected.

## 6. Troubleshooting

| Symptom | Cause and fix |
| :--- | :--- |
| **A-plane DHCP authentication fails**, no `192.168.1.x` | ① The mode is the old `ipoe_bridge` (pulls the LAN port into `br-iptv`, breaking A plane); ② `dhcp.lan.dhcp_option_force` lacks Option 125 or dnsmasq was not reloaded; ③ `lan2` is no longer in `br-lan`. Check `bridge link show`, `uci show zte_iptv` and `uci show dhcp.lan`. |
| **No B-plane address / VLAN 85 traffic** | Check that `bridge vlan show` has `lan2 ... 85` and `pon.85 / pon.51 ... 85`; check `/sys/class/net/br-lan/bridge/vlan_filtering` is 1; run `zte-iptv-ctl apply` or `zte-iptv-ctl hybrid-sync` to rebuild runtime state. |
| **Multicast stutters/duplicates** | Confirm `multicast_snooping=0` and `multicast_querier=0`. ZWRT's `40-zte-mcast` re-enables snooping when a PON VLAN joins; the plugin's net hotplug and init delayed sync turn it back off. Check `logread`. |
| **VOD/catch-up fails, or live stops after a while** | Check `cat /sys/kernel/debug/zx279133-l2br`: if it shows `reject ... dev=br-lan ... br_vid=85 ... reason=multi_pon_ports`, the multicast subinterface was not marked non-learning and VLAN 85 fell back to the CPU bridge (this was diagnosed and fixed on ZTE F7005TV3). Confirm `bridge link show dev pon.51` is `learning off flood off` and re-run `zte-iptv-ctl apply` (or `hybrid-sync`); the healthy state shows `slot mode=pon ... pon=pon.85 mcast=pon.51 ... br_vid=85` and VOD, catch-up and continuous live playback were confirmed working after the fix. |
| **PC `/rtp/...` gets no stream / MSD has empty mcast_iface or br-lan.85 missing** | Confirm MSD is enabled in A+B hybrid mode: with `zte_msd.main.enabled=1` the plugin must create `br-lan.<vlan_id>` and run `bridge vlan add dev br-lan vid <vlan_id> tagged self` (`self` is required, otherwise the kernel returns `RTNETLINK answers: Not supported`). Run `zte-iptv-ctl apply-msd` (or `hybrid-sync`) to repair; `/var/run/zte-iptv-msd/status.json` should show `mcast_iface: "br-lan.85"`. |
| **Management port (LAN1) unreachable** | Make sure `vlan_filtering=1` / `bridge-vlan` was not persisted into UCI network. The plugin only configures VLANs at runtime; `br-lan` self and `lan1` keep VLAN 1 PVID untagged. |
| **Leftovers after disable/mode switch** | `zte-iptv-ctl disable` (or the UI stop button) removes the nft table, `pon.*` subifs and bridge VLANs, and restores the `dhcp.lan.dhcp_option_force` snapshot; `nft list tables` should no longer show `zte_iptv_hybrid_iso`. |
| **Do not mix with old ipoe_bridge** | `ipoe_bridge` moves the LAN port into `br-iptv` and is for pure B-plane passthrough only; A+B dual plane requires `ipoe_bridge_hybrid` so the port stays in `br-lan`. |
| **Remove old custom scripts** | Old `iptv-hybrid-setup` / `99-iptv-hybrid` / `iptv-hybrid-iso.nft` fight the plugin over the same port/VLANs. Back them up, remove the `firewall.iptv_hybrid_iso` include and the old nft table before migrating. |

## 7. Hardware test record

Verified on **ZTE F7005TV3 (HW V3.1, ZWRT r0-d8a3519, Shanghai Telecom EPON + Shanghai Telecom A+B dual-plane STB)** after removing the old custom scripts and applying the configuration only through `luci-app-zte-iptv` (`mode=ipoe_bridge_hybrid`):

- the `ipoe_bridge_hybrid` preset (`pon` / VLAN 85 / multicast VLAN 51 / `lan2` / `auth_type=none` / Option 125 preset) applies on the first try, with all physical ports kept in `br-lan`;
- the A-plane STB gets a `192.168.1.x` lease; both `dhcp.lan.dhcp_option_force` and the generated dnsmasq config contain `125,...` (Option 125 active);
- `lan2` captures show VLAN 85 tagged multicast (`233.18.x.x`) and unicast (`30.150.x.x`) traffic; `pon.51` counters keep increasing;
- **NPU L2 bridge offload**: `/sys/kernel/debug/zx279133-l2br` shows `slot mode=pon l3=0 br=br-lan pon=pon.85 mcast=pon.51 ports=lan2:t(85) vf=1 br_vid=85 ...` (`active_count=2 / pon_active_count=1`); before the fix this slot was `reject ... br_vid=85 ... reason=multi_pon_ports`;
- IGMP: after an OLT query, the STB IGMPv2 report is visible on `lan2` (VLAN 85 tagged), `pon.85` and `pon.51`;
- **User-confirmed on hardware (2026-12-26): after the NPU L2 offload fix, VOD, catch-up and continuous live TV work normally**;
- **PC live playback (live-only MSD)**: with MSD enabled, `br-lan.85` (`10.254.254.2/30`) and the `br-lan` VLAN 85 self-tagged entry appear automatically; MSD status reports `mcast_iface/igmp_iface=br-lan.85`, `active_channels=1`. `curl` on `/rtp/<group>:<port>` streams MPEG-TS continuously (about 6.7–7.2 MB in 6 s; all 38530 188-byte packets start with 0x47); PotPlayer plays the same URL and the MSD client byte counter keeps increasing;
- **Shanghai Telecom EPG playlist**: configured and enabled solely through the plugin page/UCI, the built-in `zte-iptv-msd` fetcher completes the `4kLogAuth → ottauth → EPG` auth chain and generates an M3U with 217 channels (EPG names + `/rtp/...` HTTP URLs); `http://192.168.1.1:4022/playlist.m3u` and `/iptv.m3u` return `audio/x-mpegurl`, and `/` exposes the M3U and channel links; a failed refresh keeps the previous valid M3U; MSD restart, `apply-msd` and a simulated `lan` hotplug all recover it automatically;
- disable removes `pon.*`, the nft table, VLAN 85 and restores Option 125; re-apply restores everything;
- `ubus call network reload` keeps state; a simulated `pon.51` hotplug and init boot order both bring `multicast_snooping` back to 0.

> Different OLTs/regions may use different service VLAN, multicast VLAN and Option 125 values. Do not post LOID, PPPoE credentials, SN, MAC or device backups in public issues/PRs.

## 8. Watching Live TV on a PC: Live-Only Unicast Conversion (MSD)

With the A+B hybrid port enabled, `zte-iptv-msd` can join live multicast groups and convert MPEG-TS to HTTP for PC playback without the set-top box (live only; FCC fast channel change and RTSP catch-up are disabled in this preset).

### 8.1 Page preset (live-only)

Open **IPTV 专网 → 单播转换**, click **一键填入仅直播预设**, or set:

| Option | UCI key (`zte_msd.main`) | Value |
| :--- | :--- | :--- |
| Enable unicast hub | `enabled` | `1` |
| HTTP port | `port` | `4022` |
| Bind scope | `bind_scope` | `all` |
| Multicast input interface | `mcast_iface` | `auto` (resolves to `br-lan.<vlan_id>`, i.e. `br-lan.85`, in hybrid mode) |
| IGMP upstream interface | `igmp_iface` | `auto` (follows multicast interface) |
| IGMP version | `igmp_version` | `2` |
| Unicast interface | `ucast_iface` | `auto` |
| Buffer profile | `profile` | `4k_stable` |
| FCC fast channel change | `enable_fcc` | `0` (off) |
| RTSP catch-up proxy | `enable_rtsp` | `0` (off) |

On save the page commits `zte_msd` and runs `zte-iptv-ctl apply-msd`: in A+B hybrid mode the plugin runs `bridge vlan add dev br-lan vid <vlan_id> tagged self`, creates `br-lan.<vlan_id>` (`10.254.254.2/30`) and restarts MSD. No manual VLAN interface creation is needed.

### 8.2 Playback URL and M3U

- Single channel URL: `http://<main-LAN-IP>:<port>/rtp/<multicast-IP>:<port>`, e.g. `http://192.168.1.1:4022/rtp/233.18.204.79:5140`.
- Discover multicast `IP:port` with `tcpdump -i lan2 -nn vlan 85` or from the channel list; no channel address is hard-coded in the plugin.
- M3U playlist: enable the Shanghai Telecom EPG playlist fetcher under **IPTV 专网 → 单播转换 → 播放列表获取** (see section 9) to serve `http://<main-LAN-IP>:4022/playlist.m3u` directly; you can also paste an existing channel list into the **M3U 转换** section to generate `/rtp/...` URLs manually.
- FCC and RTSP are off in the live-only preset: VOD/catch-up remain on the STB or ISP app and are not proxied by MSD in this round.

### 8.3 Verification and cleanup

~~~sh
ip -4 -o addr show dev br-lan.85        # inet 10.254.254.2/30
bridge vlan show dev br-lan             # br-lan has 1 PVID untagged and 85 tagged(self)
cat /var/run/zte-iptv-msd/status.json   # mcast_iface/igmp_iface = br-lan.85, active_channels >= 1
curl -o /tmp/live.ts --max-time 6 http://192.168.1.1:4022/rtp/<multicast-IP>:<port>
~~~

- `curl` should return 188-byte aligned MPEG-TS (every packet starts with `0x47`); PotPlayer plays the same URL and the MSD status `bytes` value keeps growing.
- Stopping MSD (UI stop button or `zte-iptv-ctl stop-msd`) removes `br-lan.85` and the `br-lan` VLAN 85 self entry while keeping the A+B bridge, `pon.85/pon.51`, VLAN 1 and STB configuration; enabling again or `apply-msd` restores them.
- After `ubus call network reload` / lan hotplug, `zte-iptv-ctl hybrid-sync` recreates `br-lan.85` and restarts MSD; cleanup and recovery were verified without regressing the STB A+B bridge.

## 9. Shanghai Telecom EPG Playlist and 4022 M3U Endpoint

Playlist fetching and the 4022 web player are provided by the optional `zte-iptv-epg-shanghai` extension package (Apache-2.0), not by the GPL-2.0-only `zte-iptv-msd` core package. The core package only keeps a lightweight mount point and exposes `/playlist.m3u`, `/iptv.m3u`, `/player`, `/mpegts.min.js` and the LuCI **播放列表获取** tab when the extension files are present. The extension declares its runtime dependencies: `luci-app-zte-iptv`, `zte-iptv-msd`, `ucode`, `ucode-mod-fs`, `ucode-mod-uci`, `curl`, `openssl-util`, `ip-full`, `ip-bridge` and `kmod-macvlan`; `udhcpc` is provided by the BusyBox applet (there is no standalone udhcpc package in this tree). Install the optional extension with `apk add zte-iptv-epg-shanghai` (or `opkg install zte-iptv-epg-shanghai` on older package managers).

Once the set-top box's IPTV authentication parameters are entered on the plugin page and enabled, a background daemon completes the Shanghai Telecom EPG auth chain, resolves channel names and multicast addresses, and produces an M3U usable directly in PotPlayer / VLC / TiviMate. Every option lives under `zte_msd.main` and the LuCI page; no Python or extra manual script is needed. The STB's UserID / SN / MAC stay in local UCI only — **public presets and docs contain no real credentials**.

### 9.1 Page preset

Prerequisite: the optional `zte-iptv-epg-shanghai` package is installed, and the A+B hybrid port (section 3) and live-only MSD (section 8) are enabled. Open **IPTV 专网 → 单播转换 → 播放列表获取**:

| Option | UCI key (`zte_msd.main`) | Preset / notes |
| :--- | :--- | :--- |
| Enable playlist fetching | `playlist_enabled` | `1` (default `0`) |
| Auth host | `playlist_auth_host` | `222.68.208.73:7001` |
| Refresh interval (seconds) | `playlist_interval` | `900`; `0` = manual only, values below 60 are treated as 60 |
| STB UserID | `playlist_userid` | **Must be the real IPTV service account**; a fake value makes ottauth return `2001` user does not exist. Placeholder `12345678@etv1` (not the broadband account) |
| STB serial number | `playlist_sn` | **Must be non-empty**; tested Shanghai Telecom only requires SN to be non-empty, so a real SN/STBID or a random non-empty value works (real recommended). Placeholder `12345678901234567890` |
| STB MAC | `playlist_mac` | **Must be non-empty and valid MAC format**; a random valid MAC worked in testing, but the real MAC (label on the STB) is recommended. Placeholder `AA:BB:CC:DD:EE:FF` |

The **一键填入上海电信预设** button only fills `playlist_auth_host=222.68.208.73:7001` and `playlist_interval=900` (placeholders `222.68.208.73:7001` and `900`); it never fills real credentials. The plugin only implements Shanghai Telecom EPG auto-auth and exposes no pointless data-source selector or custom URL field. After entering the real STB UserID (required), SN and MAC (real recommended; non-empty is enough), click **启用并应用单播转换** to persist and start the background refresh; **立即刷新播放列表** saves the current MSD form and fetches once immediately.

> Don't know how to obtain UserID / SN / MAC? See section 10, "Capturing the IPTV UserID / SN / MAC".

### 9.2 Fetcher internals

- When enabled, procd adds a `playlist` instance under `zte-iptv-msd`, running `/usr/libexec/zte-iptv-playlist daemon`; those scripts come from the extension package and the core package starts the instance only when they exist. Stopping the service or disabling the playlist ends and cleans it up.
- Each refresh resolves `<bridge>.<vlan_id>` dynamically from `network.lan.device`, the UCI bridge section fallback (the same logic as `zte-iptv-ctl find_br_lan_section()`, e.g. `network.lan.device=br-lan.1` falls back to parent bridge `br-lan`) and `zte_iptv.main.vlan_id` instead of hard-coding `br-lan.85`. It creates a temporary `bp<vlan_id>` macvlan (named `bp85` for VLAN 85) and runs a one-shot `udhcpc` to obtain a B-plane `30.150.x.x` address; only Shanghai Telecom auth/EPG subnet routes are installed — **no default route** — leaving `br-lan.<vlan_id>`, the main WAN and the STB untouched. An EXIT/INT/TERM trap removes the temporary interface and temporary HTTP/cookie files after the fetch or on abnormal termination.
- The plaintext `authenticator` JSON is piped via stdin directly into `openssl enc`; it is no longer written to `/var/run/zte-iptv-msd/.playlist.aes.in`. The wrapper runs with `umask 077` and cleans `.playlist.http.body`, `.playlist.cookies` and similar temporary files on both normal and abnormal exits.
- Auth chain: `4kLogAuth.do` (GET + POST for `encrytoken`) → `ottauth` (`authenticator` is AES-128-ECB with key `MD5("123456")` over a JSON containing `Randon`/`EncryToken`/`UserID`/`SN`/`MAC`/`MagicCode`/`UpdateTime`, **without an IP field**) → EPG `index.jsp` / `funcportalauth.jsp` / `portal.jsp` → `AuthByAjax.jsp` → `epg7getChannelByAjax.jsp`.
- Channel names come from the EPG channel JSON (`name`, `mixNo`, `ID`) and are matched to `ottauth`'s `channelArray` multicast URLs using the zero-padded PID rule; 4K channels have a built-in name map. Channels absent from EPG are shown as `频道 <number>`.
- Outputs `/var/run/zte-iptv-msd/playlist.m3u` and `/var/run/zte-iptv-msd/playlist.status.json`; on failure the **previous valid M3U is kept**, with `last_error`, `last_success` and channel count recorded and a retry after about 60 s; each refresh re-authenticates rather than relying on a long-lived session. With `playlist_interval=0` the daemon never refreshes automatically, while an MSD restart keeps the last valid M3U available for manual refresh mode.

### 9.3 Why authentication is required (tested 2026-12-26)

Verified on a temporary Shanghai Telecom B-plane interface (`bp85t`, without touching the STB):

- **Direct EPG access without a session**: requests without cookies to `218.83.165.39:8084/iptvepg/frame1413/portal.jsp`, `service/auth/AuthByAjax.jsp?action=auth` and `function/ajax/epg7getChannelByAjax.jsp` (GET and POST `action=getChannelList&cateID=000406`) all return `302` to `/iptvepg/function/rebuildsessionrequest.jsp?frameurl=...`; following the redirect yields `<title>rebuildsession</title>`, which asks the STB side for `Authentication.CTCGetConfig("UserToken")` and redirects to `rebuildsessionresponse.jsp`. A random `JSESSIONID` is redirected the same way. `/iptvepg/frame1413/` and `/iptvepg/` return 404; the alternate host `218.83.165.50:8084` timed out from the B-plane in this test.
- **4kLogAuth only, without ottauth**: completing `pre4kLogAuth` GET and `r4kLogAuth` (getting `encrytoken`) leaves the cookie jar empty, with no EPG `SessionID`/UserToken; `portal.jsp`, `AuthByAjax.jsp` and the channel API with that jar still return `302` to `rebuildsessionrequest.jsp`.
- **Missing/wrong parameters** (with the client-side check bypassed for testing): missing UserID (SN/MAC only or all empty) returns error code `2023` ("智能机顶盒参数不全错误") at `pre4kLogAuth` with no form; missing SN returns error `2901` at `r4kLogAuth` with no `encrytoken`; missing MAC lets `r4kLogAuth` pass but `ottauth` returns `2006` (STB abnormal) with no `usertoken`; a fake UserID returns `2001` (user does not exist) at `ottauth`. Missing SN/MAC are rejected, but in this test random/wrong non-empty SN/MAC values with a real UserID still returned 217 channels (the operator currently validates them loosely); the plugin still recommends real STB SN/MAC and does not rely on that leniency.
- **Conclusion**: `4kLogAuth → ottauth` is required to obtain `usertoken` and the EPG `SessionID` (from `funcportalauth`'s `jsSetConfig`), after which `portal.jsp` → `AuthByAjax.jsp` → `epg7getChannelByAjax.jsp` works. The channel list cannot be pulled without authentication; UserID must be real (a fake one returns 2001), SN/MAC must be non-empty (random works in testing, real recommended). The flow only uses the local values and a temporary B-plane interface, without needing the STB online or changing its configuration.

### 9.4 4022 HTTP endpoints and M3U

- `http://<main-LAN-IP>:4022/` (`/index.html` and `/status` serve the same page): status page with prominent M3U links and asynchronously loaded channel buttons. On success the "正在加载频道列表..." placeholder is cleared; a hint is shown only when `playlist.m3u` is missing or fails to load. Clicking a channel opens `http://<main-LAN-IP>:4022/player?url=<stream-path>&name=<channel-name>`. When the extension package is not installed the playlist block is omitted, and extension paths return `404`.
- `http://<main-LAN-IP>:4022/player` (same page as `/player.html`, provided by `zte-iptv-epg-shanghai 1.0.0-r1` with core `zte-iptv-msd 1.0.0-r11`): HTML5 web player using the local self-hosted `/mpegts.min.js` (mpegts.js 1.8.0, Apache-2.0, installed under `/usr/share/zte-iptv-msd/`) + MSE to play `/rtp/<multicast-IP>:<port>`. It provides a `<video controls>` element, a back-to-channels link, the channel name and stream URL, loading/error status, a reconnect button, and PotPlayer/VLC direct-link and M3U links. Only same-origin `/rtp/...` or `/udp/...` URLs are accepted; no public CDN is needed. The URL passed to mpegts.js is absolute (`window.location.origin + streamUrl`) so the Worker fetch does not fail with NetworkError on a relative path; the error handler uses `JSON.stringify(info)` instead of printing `[object Object]`. With a token configured, the page dynamically loads `/mpegts.min.js?token=...` and propagates the token into the M3U/iptv.m3u/status links, the raw stream link and the mpegts.js stream URL.
- `http://<main-LAN-IP>:4022/mpegts.min.js`: self-hosted mpegts.js asset (`application/javascript; charset=utf-8`, cacheable for one day); `mpegts.LICENSE` is installed with the extension package.
- `http://<main-LAN-IP>:4022/playlist.m3u` (alias `http://<main-LAN-IP>:4022/iptv.m3u`): available only with the extension installed; reads the newest M3U on every request and returns `Content-Type: audio/x-mpegurl; charset=utf-8` plus `Content-Disposition: inline; filename="playlist.m3u"`. Open this URL via “Open URL” in PotPlayer / VLC to load the channel list, or download it. When `zte_msd.main.token` is set, the response dynamically appends the request's `?token=...` (`&token=` if a query string already exists) to every `/rtp/`, `/udp/` and `/fcc/` URL; the M3U file on disk never stores the token.
- Standard `#EXTM3U`: each entry has `#EXTINF:-1 tvg-id="..." tvg-chno="..." tvg-name="..." group-title="IPTV",<name>` followed by `http://<main-LAN-IP>:4022/rtp/<multicast-IP>:<port>`; no channel address is hard-coded.
- `http://192.168.1.1:4022/status.json` exposes MSD runtime state; `ubus call luci.zte-iptv status` and `zte-iptv-ctl status` expose a matching `playlist` object (`installed`, `enabled`, `m3u_url`, `status` with `ok`/`last_success`/`channel_count`/`last_error`).
- With `zte_msd.main.token` empty (default), 4022 is open on the LAN. Once a token is configured, every 4022 path (`/`, `/status`, `/playlist.m3u`, `/iptv.m3u`, `/player`, `/mpegts.min.js`, `/rtp/...`, etc.) requires `?token=<TOKEN>` (or `r2h-token=`) and otherwise returns `403`. Open `http://<main-LAN-IP>:4022/?token=<TOKEN>` and the status page propagates the token to the M3U fetch, M3U links and channel/player links; `player.html` forwards it to `mpegts.min.js` and the stream. Re-download the M3U after changing the token; for PotPlayer/VLC direct URLs append `?token=<TOKEN>`.

### 9.5 Verification (tested 2026-12-26)

Verified on the STB's F7005TV3 managed solely by `luci-app-zte-iptv` (legacy `iptv-hybrid-setup`, `99-iptv-hybrid` and the old nft include removed):

- After saving the page preset (`222.68.208.73:7001` / 900 s) plus local STB UserID / SN / MAC, `/usr/sbin/zte-iptv-ctl playlist-refresh` returned `{"ok":true}` and generated 217 channels (about 36 KB M3U);
- IP field tests (2026-12-26): `ottauth`'s `authenticator` succeeded with the **IP field omitted, empty string, `0.0.0.0`, `000.000.000.000`, the bp85 temporary DHCP address (raw or zero-padded), the real STB IP (zero-padded or raw), and arbitrary wrong IPs** — all returned the full 217-channel list, showing the auth server does not validate this field; `playlist_stb_ip` and the IP field were therefore removed completely from the UI, UCI, default config and code;
- `curl -D - http://192.168.1.1:4022/playlist.m3u` returned `200 OK` with `audio/x-mpegurl; charset=utf-8`; all entries use `http://192.168.1.1:4022/rtp/...`;
- Picking an active channel from the M3U (Shanghai Telecom multicast example `233.18.204.79:5140`, CCTV-13HD), PC `curl --max-time 6` received about 6.7 MB / 35,847 188-byte TS packets with zero sync errors; PotPlayer played the same URL while MSD status showed `active_channels=1`, client `192.168.1.100`, about 9 Mbps, and `bytes` grew from about 16.9 MB to 20.3 MB in 3 s;
- Pointing the auth host to an unreachable address made the refresh fail while the M3U MD5 stayed unchanged and the previous `last_success`/217-channel count were retained; restoring the host refreshed successfully;
- With `playlist_interval=0`, an MSD restart kept the old M3U and sent no automatic auth requests; switching back to `900` and restarting fetched automatically again;
- `zte-iptv-ctl apply-msd`, `stop-msd` + re-enable, and a simulated `lan` hotplug (delete `br-lan.85`, then `ACTION=ifupdate INTERFACE=lan`) all rebuilt `br-lan.85`, restarted MSD and refetched the playlist; the A-plane lease `192.168.1.210`, the A+B bridge and the NPU L2 slot stayed healthy.
- Authentication requirement: no cookie / 4kLogAuth only / missing parameters all failed to return the channel list, while the full `4kLogAuth → ottauth` chain returned 217 channels (see 9.3); with `zte_msd.main.token` unset, anonymous `curl http://192.168.1.1:4022/playlist.m3u` returned 200 (tested 2026-12-26); see 9.4 and the 2026-12-27 retest note for unified token auth.
- Web player / placeholder fix (2026-12-26): `GET /` returns 200; after executing the page JS in headless Edge the DOM no longer contains the "正在加载频道列表..." placeholder and channel buttons point to `/player?url=...&name=...`; `GET /player?url=%2Frtp%2F233.18.204.79%3A5140&name=CCTV-13HD` and `GET /mpegts.min.js` (273,227 bytes, `application/javascript; charset=utf-8`) both return 200; `/playlist.m3u` still returns 200 with 217 entries and `/rtp/...` streaming is unchanged. In a browser retest the CCTV-13HD page reached "正在播放：CCTV-13HD" without NetworkError; headless Edge did not finish decoding/rendering video, and page/JS logic was verified with DOM and local mock tests; real browser decoding depends on codec support (H.264 usually works, 4K HEVC may not).

- **2026-12-27 review-fix retest (split package / token / cleanup)**:
  - Split-package exposure: with the extension files temporarily moved aside to simulate a missing package, `/playlist.m3u`, `/iptv.m3u`, `/player` and `/mpegts.min.js` all returned `404`, and the `/` status page contained no `playlist`/`m3u`/`chlist` markup while still rendering the status table. After restoring the extension files, all routes returned `200` and `ubus call luci.zte-iptv status` reported `playlist.installed=true`.
  - Token auth: with a temporary test token containing `+` and `/` (used to verify URL encoding/decoding, then cleared; the token is empty in the final state), every 4022 path returned `403` without a token. With URL-encoded `?token=...`, `/`, `/status`, `/playlist.m3u`, `/iptv.m3u`, `/player`, `/mpegts.min.js` and `/status.json` all returned `200`. `/playlist.m3u` returned 217 stream entries, all dynamically carrying `?token=...`; the on-disk `/var/run/zte-iptv-msd/playlist.m3u` contains no token. Headless Edge loaded the tokenized status page, cleared the "正在加载频道列表..." placeholder and produced tokenized channel links; the player page dynamically loaded `/mpegts.min.js?token=...` and its `ch-url`, raw link and mpegts.js URL carried the token. `curl` on `/rtp/233.18.204.79:5140` with the token received 5,560,100 bytes in 5 s, 188-byte aligned with TS sync byte `0x47`. Clearing the token restored anonymous `200` on `/`.
  - Refresh and cleanup: `zte-iptv-ctl playlist-refresh` completed in about 6 s with 217 channels. During refresh `/var/run/zte-iptv-msd/` only exposed `0600` temporary files such as `.playlist.cookies` and **no `.playlist.aes.in`**; all temporary files were removed afterwards, the M3U/status files stayed `0600`, and `bp85` was deleted. Sending SIGTERM to the refresh process also removed `bp85` via the `trap ... EXIT INT TERM` handler without affecting the playlist daemon.
  - Regression checks: `zte-ponctl l2br --json` stayed at `active_count=1`; `br-lan` kept `lan1`–`lan4`, `pon.85` and `pon.51`, `lan2` kept VLAN 1 untagged + VLAN 85 tagged, `br-lan.85` (`10.254.254.2/30`) remained present, the STB A-plane lease `192.168.1.210` was unchanged, and the token was restored to empty in the final state.

### 9.6 Known limitations

- Only Shanghai Telecom EPG auto-auth is built in; there is no data-source selector or custom URL source.
- Live channel list only; FCC fast channel change and RTSP catch-up remain off, and EPG/VOD/catch-up stay on the STB or ISP app.
- Channel names and counts depend on the operator EPG response.
- The UserID must be the real STB IPTV account; SN/MAC must be non-empty (random works in current testing, real values recommended). Use this only on your own equipment and never commit these values to public repos, issues or PRs.
- 4022 is open to the LAN by default; when `zte_msd.main.token` is set all 4022 paths require `?token=...` and the status page/player/M3U propagate it, but never expose port 4022 to untrusted networks or share tokenized M3U files.
- The browser player relies on MSE/H.264; 4K HEVC or other unsupported codecs may show a black screen or error, and the page suggests PotPlayer / VLC or the M3U. There is no public CDN fallback; it uses only the self-hosted `/mpegts.min.js`.

## 10. Capturing the IPTV UserID / SN / MAC

With the Shanghai Telecom A+B hybrid port working, the STB connected to `lan2`, and SSH access to the router, the `UserID` and `SN` can be read from the STB's boot-time authentication request; the MAC is printed on the STB label or visible in its system information. Prerequisites:

- The STB is on `lan2`, the plugin's A+B hybrid port (`ipoe_bridge_hybrid`) is running, and root SSH to the router works (commands below run on the router; adjust `lan2` / `br-lan.85` to your interface names if needed).
- The STB's self-check page only shows the broadband account, **not the IPTV UserID**; the expert menu normally requires a password. The `UserID` looks like `12345678@etv1` and **must be the real IPTV service account of the STB** (a fake or unknown account makes `ottauth` return `2001` user does not exist); examples in these docs are format-only placeholders.
- `SN` must be non-empty (in current testing a random non-empty value passes `r4kLogAuth`, but the real SN is recommended); `MAC` must be non-empty and a valid MAC (a random valid MAC passed `ottauth` in testing, but the real label MAC is recommended). A missing `SN` makes `r4kLogAuth` return `2901`; a missing `MAC` makes `ottauth` return `2006`.
- Packet captures contain authentication parameters/session tokens and are sensitive: keep them in a temporary directory on the router, delete them after use, and **never commit them to public repos, issues or PRs**.

### 10.1 Normal method (when B-plane unicast is not offloaded by the NPU)

When B-plane unicast is visible on the CPU (for example no active PON slot in `zte-ponctl l2br --json`, or B-plane HTTP unicast is visible on `br-lan.85`), capture the STB boot authentication directly:

```sh
# Capture on the B-plane (adjust the interface; if tagged unicast is not seen on lan2, use br-lan.85 or add "vlan 85 and")
tcpdump -i lan2 -A -nn -s0 'tcp port 7001 or tcp port 80'
# If the bridge VLAN interface sees the traffic:
tcpdump -i br-lan.85 -A -nn -s0 'tcp port 7001 or tcp port 80'
```

1. Keep tcpdump running, power-cycle (or reboot) the STB once, and wait until it reaches the normal TV screen;
2. Look for this request in the capture output:

   ```text
   GET /iptv3a/4kLogAuth.do?Action=Login&UserID=<USERID>&SN=<SN>&Type=iptv4k&Mode=MENU.SMG-4K&FCCSupport=1
   ```

3. URL-decode `UserID` and `SN` (e.g. `%40` → `@`); the `UserID` looks like `12345678@etv1`;
4. The MAC can be read from the label on the back of the STB, its system information, or the HTTP request parameters in the capture (if present);
5. Stop tcpdump (`Ctrl+C`) and delete the temporary capture file.

### 10.2 ZWRT A+B hybrid port (NPU L2 offload active, unicast capture sees nothing)

When `zte-ponctl l2br --json` shows an active PON slot, VLAN 85 unicast bypasses the CPU via the NPU, so `br-lan.85` cannot see the B-plane HTTP traffic. Temporarily turn `pon.51` back into a learning/flood port so the NPU rejects the slot with `multi_pon_ports` and VLAN 85 falls back to the CPU bridge:

1. Record the current state first and make sure the STB works: `zte-ponctl l2br --json` (expect `active_count>=1` and a slot with `pon=pon.85 mcast=pon.51`).
2. Temporarily disable the non-learning flags on `pon.51` (forces NPU reject and CPU forwarding on VLAN 85):

   ```sh
   bridge link set dev pon.51 learning on flood on
   [ -w /sys/class/net/br-lan/brif/pon.51/learning ] && echo 1 > /sys/class/net/br-lan/brif/pon.51/learning
   [ -w /sys/class/net/br-lan/brif/pon.51/unicast_flood ] && echo 1 > /sys/class/net/br-lan/brif/pon.51/unicast_flood
   zte-ponctl l2br --json   # the PON slot should no longer be active (or active_count=0)
   ```

3. Capture B-plane unicast only (avoid multicast filling the pcap):

   ```sh
   tcpdump -i br-lan.85 -n -s0 -U -w /tmp/stb-auth.pcap 'ip and not multicast'
   # Optional: also capture VLAN 85 unicast on lan2
   # tcpdump -i lan2 -n -s0 -U -w /tmp/stb-auth-lan2.pcap 'vlan 85 and ip and not multicast'
   ```

4. Power-cycle (or reboot) the STB once, wait until it boots and normal playback works, then stop tcpdump with `Ctrl+C`;
5. **Restore hardware offload immediately**:

   ```sh
   /usr/sbin/zte-iptv-ctl hybrid-sync
   zte-ponctl l2br --json
   ```

   Confirm the PON slot is active again (`active_count>=1`, slot contains `pon=pon.85 mcast=pon.51`) and STB live/VOD/catch-up work. If it does not recover, restore manually and sync again:

   ```sh
   bridge link set dev pon.51 learning off flood off
   [ -w /sys/class/net/br-lan/brif/pon.51/learning ] && echo 0 > /sys/class/net/br-lan/brif/pon.51/learning
   [ -w /sys/class/net/br-lan/brif/pon.51/unicast_flood ] && echo 0 > /sys/class/net/br-lan/brif/pon.51/unicast_flood
   /usr/sbin/zte-iptv-ctl hybrid-sync
   zte-ponctl l2br --json
   ```

   Also check `cat /sys/class/net/br-lan/bridge/multicast_snooping` is `0` (`hybrid-sync` restores the hybrid runtime state).

6. Parse the capture:

   ```sh
   tcpdump -A -nn -s0 -r /tmp/stb-auth.pcap 'tcp port 7001' | grep -E '4kLogAuth|UserID=|SN='
   ```

   Find `GET /iptv3a/4kLogAuth.do?Action=Login&UserID=<USERID>&SN=<SN>&Type=iptv4k&Mode=MENU.SMG-4K&FCCSupport=1`, URL-decode it, and take `UserID` and `SN`. You can also copy the pcap to a PC and inspect it with Wireshark/string or regex parsing. The MAC can be read from the back label, STB system info, or capture request parameters (missing MAC causes `ottauth 2006`, missing SN causes `r4kLogAuth 2901`, a fake UserID causes `ottauth 2001`).
7. Capturing with offload disabled may briefly interrupt STB live/VOD/catch-up; always verify hardware offload is restored afterwards, then remove temporary captures:

   ```sh
   rm -f /tmp/stb-auth.pcap /tmp/stb-auth-lan2.pcap
   ```

> If you only need the parameters, keep just the minimal output containing `4kLogAuth.do`; never upload a full pcap, UserID, SN or MAC to public repos, issues or PRs.

