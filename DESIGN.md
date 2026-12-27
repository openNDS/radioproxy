# radioproxy & luci-app-radioproxy — Design Specification

**Status:** build baseline. Rob signed off all open decisions on 27 December 2026 (see section 11). Drafted 26 December 2026; nothing has been created or changed in any repository.
**Scope:** a standalone OpenWrt package `radioproxy` (C daemon, UCI config, procd init script, embedded web UI) and `luci-app-radioproxy`, aimed at a joint v1 release, following the conventions of `openNDS/apmond` and `openNDS/luci-app-apmond`.

---

## 1. Summary

`radioproxy` pulls each live internet radio stream **once** from its upstream and fans it out, byte for byte, to every local listener. It is a small C daemon built on `libmicrohttpd` (the same HTTP library as `apmond` and `mesh11sd`) with `libcurl` for upstream fetching. It serves its own web player, styled like the PHP Radio Player (`openNDS/radioplayer`), so a router needs neither `uhttpd` nor PHP.

Two use cases drive the design:

1. **Many listeners, limited upstream.** A venue, boat or campsite with a congested or metered uplink: ten listeners cost one upstream stream instead of ten.
2. **Community networks, village meshes and campuses with CPE routers.** Each CPE runs `radioproxy` for its own users, so duplicate streams stay off the mesh backhaul. A CPE points at the portal's `radioproxy` as its **parent**, which gives a tree: origin → portal → CPE → listeners, with one stream per link.

Agreed scope for v1:

- Continuous HTTP audio streams only (MP3, AAC, Ogg; Icecast/SHOUTcast style). **HLS (`.m3u8`) is out of scope for v1.**
- On-demand upstream with an idle timeout, a per-stream ring buffer, slow-client eviction.
- ICY metadata stripped from the audio and published in `/status`.
- Optional per-stream fallback with probing (generalising Radio Caroline North's live/fallback behaviour).
- Cascading: `option parent` plus automatic mirroring of the parent's station list, with optional direct fallback.
- LAN or all-interface binding on a configurable port (default `2469`, one above apmond's default `2468`), optional local hostname through dnsmasq.
- `luci-app-radioproxy` released together with `radioproxy`.

Deferred: openNDS detection and walled-garden integration; HLS; ICY re-injection for standalone players.

---

## 2. Conventions verified in Rob's existing projects

Read from fresh clones of the GitHub repositories on 26 December 2026 (read-only), plus the SDKs on the box.

| Area | What apmond / luci-app-apmond do | Carried into radioproxy |
|---|---|---|
| Repository layout (apmond) | `src/apmond/`, `src/lib/`, `tests/`, `openwrt/apmond/` (`Makefile` + `files/`), `CMakeLists.txt`, `LICENSE`, `README.md`, `ChangeLog`, `RELEASE_NOTES.md`, `docs/`, `.build_commit` holding `$Format:%h$` with `.gitattributes` `export-subst` | Same layout, with `src/radioproxy/` and `openwrt/radioproxy/`, plus `www/` for the web UI |
| Repository layout (luci-app-apmond) | `htdocs/luci-static/resources/view/apmond/*.js`, `root/usr/share/luci/menu.d/luci-app-apmond.json`, `root/usr/share/rpcd/acl.d/luci-app-apmond.json`, `linux_openwrt/luci-app-apmond/Makefile`, `po/templates/apmond.pot`, `tests/` | Same, with `radioproxy` in place of `apmond` |
| Feed template | The OpenWrt/LuCI feeds carry only the Makefile, which downloads the tagged release from `https://codeload.github.com/openNDS/<repo>/tar.gz/v$(PKG_VERSION)?` with `PKG_HASH:=skip` | Same |
| Package metadata | Header "Copyright (C) 2026 Rob White <rob@blue-wave.net>"; `PKG_MAINTAINER:=Rob White <rob@blue-wave.net>`; `PKG_LICENSE:=GPL-2.0-only`; `PKG_LICENSE_FILES:=LICENSE` (full GPL v2 text) | Same |
| Beta versions | `PKG_VERSION:=2.0.1_beta` (underscore), `PKG_RELEASE` bumped per beta build; build identity `$(PKG_VERSION)-r$(PKG_RELEASE)` passed to CMake | `1.0.0_beta` to start |
| Build system | `include $(INCLUDE_DIR)/cmake.mk`; C99, `-Wall -Wextra -Werror -D_GNU_SOURCE` | Same |
| Dependencies (apmond) | `+libubox +libubus +libuci +libblobmsg-json +libmicrohttpd-no-ssl`, plus mbedTLS or OpenSSL variant | `+libubox +libubus +libuci +libmicrohttpd-no-ssl +libcurl +ca-bundle` |
| Unprivileged user | `USERID:=apmond=468:apmond=468`; procd ujail with a capabilities file, or the daemon drops privileges itself; config `root:apmond 0640` | `USERID:=radioproxy=<free uid>`, no capabilities needed |
| procd init | `#!/bin/sh /etc/rc.common`, `USE_PROCD=1`, `START=99`, `STOP=10`, honours `option enabled '0'`, `respawn 3600 5 5`, stdout/stderr to logd, `procd_add_reload_trigger`, `reload_service` = stop + start | Same pattern |
| Upgrade | `postinst` restarts the daemon when `PKG_UPGRADE=1` and it is running, and sends `kill -HUP` to ubusd so a new ubus ACL is read | Same |
| conffiles | `/etc/config/apmond` | `/etc/config/radioproxy` |
| libmicrohttpd use | Collector: `MHD_start_daemon(MHD_USE_EPOLL, ...)` with its own listen socket, `MHD_OPTION_NOTIFY_COMPLETED`, `MHD_OPTION_CONNECTION_TIMEOUT 15`, `MHD_OPTION_CONNECTION_LIMIT 32`; the epoll fd is a `uloop_fd`, and `MHD_get_timeout` drives a `uloop_timeout`. Single thread, no internal MHD thread | Same external-polling model, adding suspend/resume |
| ubus | Object `apmond` with `status`, `nodes`, ...; the CLI is a thin ubus client | Object `radioproxy` with `status`, `streams`, `listeners`; CLI `radioproxy status` |
| LuCI Makefile | Does not use `luci.mk` (source is in the tarball, not beside the Makefile); `PKG_BUILD_DEPENDS:=luci-base/host`, `PKG_CONFIG_DEPENDS:=CONFIG_LUCI_JSMIN`, jsmin when enabled, `PKGARCH:=all`, `DEPENDS:=+luci-base +apmond`, `SECTION:=luci`, `SUBMENU:=3. Applications`; postinst clears `/tmp/luci-indexcache.*` and `/tmp/luci-modulecache/` and reloads rpcd | Same |
| LuCI menu | `admin/services/apmond/<tab>` entries with `order`, parent alias to the status tab, `depends` on the ACL and `uci: { apmond: true }` | `admin/services/radioproxy/...` |
| LuCI ACL | Named group with `read`/`write`: ubus methods, `uci`, and `cgi-io` exec only for the log reader | Same shape |
| LuCI views | Client JS views (`'require view'`, `form`, `uci`, `poll`, `rpc`); shared `common.js` with `rpc.declare` calls and a version footer; defaults shown as placeholders, options written only when changed; status refreshed every 10 s | Same |
| Git | Commits as `Rob White <rob@blue-wave.net>`, `git commit -s` (Signed-off-by trailer present); `master` is the released snapshot; work on `<X.Y.Z>beta` branches; annotated tags `vX.Y.Z` | Same |
| Releases | apmond v2.0.0: per-architecture `.apk` files (both crypto variants) + `SHA256SUMS`. luci-app-apmond v2.0.1: one `luci-app-apmond-2.0.1-r1.apk` + `SHA256SUMS`. radioplayer v2.0.2: `radioplayer-2.0.2.tar.gz` + `.tar.gz.sha256` | Source tarball + `.sha256` as Rob requires, plus the `.apk` files and `SHA256SUMS` as apmond does |
| SDK on the box | `/workspace/openwrt-sdk/` holds 25.12.6 SDKs for mediatek-filogic, ramips-mt7621, ramips-mt76x8, ath79-generic, ipq806x-generic and x86-64, 25.12.7 ramips-mt7621, and snapshot SDKs. `libmicrohttpd` 1.0.2 and `curl` 8.22.0 (libcurl defaults to mbedTLS) are in the packages feed. `/workspace/apmond-multi-build.sh` shows the multi-SDK build pattern | Builds stay on the box, never on lx-15 |

Note: apmond's `master` Makefile currently reads `PKG_VERSION:=2.0.1_beta`, `PKG_RELEASE:=3`, i.e. master carries post-release beta work in the packaging metadata. radioproxy should set the release version at release time, as the release procedure describes.

---

## 3. Architecture overview

```mermaid
flowchart LR
  O["Stream origins<br/>(Icecast / SHOUTcast, HTTPS)"] -->|"1 stream per station"| P["Portal radioproxy<br/>(internet gateway)"]
  P -->|"1 stream per station<br/>over mesh backhaul"| C1["CPE radioproxy A"]
  P -->|"1 stream per station<br/>over mesh backhaul"| C2["CPE radioproxy B"]
  C1 -->|"local fan-out"| L1["Local listeners<br/>(browser UI, VLC, hardware)"]
  C2 -->|"local fan-out"| L2["Local listeners"]
  P -->|"local fan-out"| L0["Listeners near the portal"]
  P -.->|"parent unreachable:<br/>optional direct fallback"| O
```

Topology in words: each origin stream is fetched once by the topmost `radioproxy` that has listeners. Every hop below carries one copy per station, however many listeners sit behind it. A CPE with no listeners pulls nothing once its idle timeout expires.

### 3.1 Inside one daemon

| Part | Responsibility |
|---|---|
| Main thread (uloop) | `libmicrohttpd` listener driven from uloop (as apmond), HTTP routing, static UI files, `/status`, stream responses, ring-buffer readers, suspend/resume, ubus object, timers (idle, eviction, parent refresh) |
| Upstream worker thread | One `libcurl` multi handle for all upstream connections: station streams, fallback probes, parent `/status` fetches. Parses response headers, strips ICY metadata, writes pure audio into ring buffers, wakes the main thread through an eventfd |
| Ring buffer per stream | Fixed-size byte ring of pure audio, addressed by absolute byte offsets; each listener holds its own read cursor |
| Config | UCI `/etc/config/radioproxy` read with libuci at start; reload restarts (as apmond) |
| Web UI | Static HTML/CSS/JS in `/usr/share/radioproxy/www/`, rendered from `/status` |

The worker never calls libmicrohttpd. It appends to the ring under a mutex and writes one byte to the eventfd; the main thread then resumes any listener that was waiting for data. `MHD_resume_connection()` is documented as safe from another thread when ITC is enabled, but keeping all MHD calls on the main thread avoids any doubt.

---

## 4. C daemon design

### 4.1 libmicrohttpd listener

- `MHD_start_daemon(MHD_USE_EPOLL | MHD_ALLOW_SUSPEND_RESUME, port, ...)` on a listen socket opened by radioproxy, so it can bind to one address or device. `MHD_ALLOW_SUSPEND_RESUME` (libmicrohttpd 1.0.2 on OpenWrt 25.12) implies ITC, which wakes MHD when a connection is resumed.
- The MHD epoll fd is added to uloop as a `uloop_fd`; `MHD_get_timeout()` sets a `uloop_timeout`; both call `MHD_run()`. This is exactly apmond's collector loop.
- `MHD_OPTION_NOTIFY_COMPLETED` frees per-client state and decrements listener counts.
- `MHD_OPTION_CONNECTION_LIMIT` = `max_clients` + headroom for UI and status requests. `MHD_OPTION_CONNECTION_MEMORY_LIMIT` kept small (for example 8–16 KiB) because stream responses are produced from the ring, not copied into MHD buffers.
- Only `GET` and `HEAD` are answered; anything else gets 405.

### 4.2 Serving a stream without blocking

Each listener of `/stream/<id>` gets a response from `MHD_create_response_from_callback(MHD_SIZE_UNKNOWN, block, ...)`. The content reader callback:

1. If the listener's cursor is behind the ring head, copy `min(max, available)` bytes into `buf` and advance the cursor.
2. If the listener has caught up with the head, call `MHD_suspend_connection()` and return 0. libmicrohttpd documents that returning 0 makes it try again, so 0 must only be used together with suspend, otherwise it busy-waits.
3. If the stream has ended (upstream stopped and the listener has drained), return `MHD_CONTENT_READER_END_OF_STREAM`; if the listener was evicted, return `MHD_CONTENT_READER_END_WITH_ERROR`, which closes the connection.

When new audio arrives, the main thread calls `MHD_resume_connection()` for every suspended listener of that stream. A slow listener never holds back the others: each has its own cursor, and MHD only asks a listener for data when its socket can take more.

Two libmicrohttpd rules shape shutdown and eviction:

- Suspended connections do not time out, and MHD does not notice a disconnect while a connection is suspended. So a suspended listener is resumed at least every few seconds (a watchdog timer) to let MHD detect a closed socket, and a listener that has made no progress for `client_timeout` seconds is evicted.
- `MHD_stop_daemon()` must not be called while connections are suspended. On stop or reload, radioproxy resumes every suspended connection, ends each stream response, and only then stops the daemon.

### 4.3 Starting playback for a new listener

- If the stream is idle, the listener's connection is suspended until the upstream response headers arrive (or `connect_timeout` passes, then 503 with `Retry-After`).
- Once audio is flowing, a new listener starts `burst_kb` behind the head (default about 2 seconds of audio), clamped to what the ring still holds. This gives the player a small cushion without a long wait. Starting exactly at the head is also possible (`burst_kb 0`).
- Response headers: `Content-Type` from the upstream (default `audio/mpeg`), `Cache-Control: no-cache, no-store`, `Connection: close`, `icy-name` set to the station name, and no `icy-metaint` (the audio is already clean). No `Content-Length`.

### 4.4 Ring buffer

- One ring per active stream, `ring_buffer_kb` KiB (power of two not required; offsets are 64-bit absolute counters).
- Memory: `ring_buffer_kb` × number of **active** streams, allocated when the upstream starts and freed when it stops after the idle timeout. Idle streams cost nothing.
- A listener whose cursor falls more than the ring size behind the head has been overwritten; it is evicted (slow-client eviction). `client_timeout` also evicts a listener that stops reading.
- Sizing guide: at 128 kbit/s, 16 KiB/s, so 256 KiB holds about 16 s, 128 KiB about 8 s, 512 KiB about 32 s.

### 4.5 Upstream fetching (libcurl multi, worker thread)

- One worker thread owns a `CURLM` multi handle. The main thread sends commands (start stream, stop stream, probe, fetch parent status) through a pipe.
- Per connection: `CURLOPT_FOLLOWLOCATION` with a redirect limit, `CURLOPT_CONNECTTIMEOUT`, `CURLOPT_LOW_SPEED_LIMIT`/`CURLOPT_LOW_SPEED_TIME` for stalls, TLS verification on by default using the system CA bundle (`ca-bundle`), HTTP/1.1.
- Request headers: `Icy-MetaData: 1`, `User-Agent: radioproxy/<version>`, and `X-Radioproxy-Hops: <n>` when fetching from a parent (loop guard, see 4.9).
- Reconnects: on error or stall, retry with backoff 1, 2, 4, ... up to `reconnect_max` seconds while listeners remain. Listeners stay connected during a short reconnect as long as they have buffered audio; if the gap exceeds the ring, they are ended and the player reconnects.
- libcurl on OpenWrt defaults to mbedTLS, so HTTPS needs no OpenSSL.

### 4.6 ICY metadata

- If the upstream response carries `icy-metaint: N`, the body is N bytes of audio, then one length byte L, then L × 16 bytes of metadata, repeating. If there is no `icy-metaint`, the body is pure audio.
- The stripper is a small state machine that survives metadata blocks split across curl callbacks. Only audio bytes go into the ring.
- Metadata is parsed for `StreamTitle='...';` (and `StreamUrl` if present). Titles are decoded as UTF-8, falling back to Latin-1, control characters removed, capped at 512 bytes.
- The current title, `icy-name`, `icy-br`, `icy-genre` and content type are published in `/status`. The title is timestamped with the ring offset at which it arrived, so `/status` can report the title that matches the audio a listener is hearing (a listener trails the head by its own lag).
- A parent `radioproxy` sends clean audio without `icy-metaint`, so a CPE cannot strip metadata from it. Instead, when the upstream is a parent, the CPE takes titles from the parent's `/status` (fetched with the station-list refresh, or more often while listeners are present). Decided (27 December 2026): start this way and adjust after testing.

### 4.7 Fallback and probing

Each stream may have a `fallback_url`. Two fallback triggers:

| `fallback_mode` | Switches to fallback when | Needs |
|---|---|---|
| `error` (default) | The primary cannot be connected, returns an HTTP error, fails the optional `expect_name` check (the Radio Player checks `icy-name` this way), or stalls for `stall_timeout` | Nothing extra |
| `silence` | Any `error` condition, **or** the primary is connected but its audio is silent | An MP3 decoder for the level check |

The Radio Player decides "North is silent" by decoding a short sample in the browser and measuring the peak level (`NORTH_ON_AIR_PEAK = 0.01`, about −40 dBFS), re-checking every 5 minutes. To reproduce that on the router, `radioproxy` must decode MP3 itself. Decided (27 December 2026): silence detection is included in the first pass, using a small single-file decoder (minimp3, CC0) that decodes only a few seconds of each probe, which costs little CPU and about 20–30 KB of flash. If it turns out to be problematic during implementation, it can be dropped and `error` mode used instead.

Probe cycle for `silence` mode, while the fallback is playing and the stream has listeners:

1. Every `probe_interval` seconds (default 300, as the Radio Player), open the primary, read about `probe_seconds` (default 4) of audio, strip ICY, decode, compute the peak.
2. If the peak is at or above `silence_threshold`, switch back to the primary; otherwise stay on the fallback.
3. A failed probe counts as "not on air".

Switching source keeps listeners connected: the new source's audio is appended to the same ring, so the browser plays through the change. `/status` reports `source: primary | fallback`, the last probe level in dB, and the time of the last probe. With no listeners there is no probing and no upstream traffic.

### 4.8 On-demand upstream and idle timeout

- The upstream for a stream starts when its first listener connects.
- When the last listener leaves, the upstream keeps running for `idle_timeout` seconds (default 30) so a page reload or station change does not reconnect upstream, then stops and frees the ring.
- A CPE counts as one listener of its parent, so a parent stream stays up while any child proxy has listeners.

### 4.9 Cascading CPEs

- `option parent 'http://<portal-ip>:<port>'` in `setup`. The CPE fetches `<parent>/stream/<id>` for each station.
- With `parent_mirror '1'` (default when a parent is set), the CPE reads `<parent>/status` every `parent_refresh` seconds (default 60) and builds its station list from it: ids, names, tabs, banners, order. Station ids are the same on every hop, so `/stream/<id>` maps straight through.
- Local `config stream` sections on a CPE override mirrored fields (for example a banner) or add local-only stations.
- `parent_fallback 'direct'`: if the parent cannot be reached, the CPE uses the station's own `url`/`fallback_url` if configured. `parent_fallback 'none'` returns 503 instead.
- Loop guard: each proxy adds `X-Radioproxy-Hops`; a request that arrives with hops at or above `max_hops` (default 4) is refused with 508, and a proxy refuses a parent that points back to itself.
- Banners: a CPE serves banner images it has locally; for mirrored stations it may fetch the parent's `/banner/<id>` once and cache it in `/tmp/radioproxy/`.

### 4.10 Access, binding and local hostname

- `option port '2469'`; `option bind 'lan'` binds to the address of that logical interface (resolved through ubus `network.interface.lan status`, as apmond resolves its device), `bind 'all'` listens on all addresses, or a literal address.
- Default `lan`: listeners are local users; the firewall then decides whether other zones can reach the port.
- `option hostname 'radio.lan'`: the init script writes `/tmp/dnsmasq.d/radioproxy.conf` with `address=/radio.lan/<lan address>` and reloads dnsmasq, and removes it on stop. The UI is then at `http://radio.lan:2469/` (or port 80 if configured and free).
- Listeners need no login in v1.

### 4.11 Privileges

- Runs as user `radioproxy` (a free fixed uid chosen at packaging time), started by procd. It needs no capabilities: port 2469 is unprivileged, it writes only its log under `/tmp`, and the init script (root) handles dnsmasq.
- ujail is optional; with no capabilities to keep, dropping to the user is enough. Proposed: `procd_set_param user/group radioproxy` and `no_new_privs 1`.

### 4.12 Logging

- radioproxy keeps its own log file, `<log_mountpoint>/radioproxy/radioproxy_log.log` (default `/tmp/radioproxy/radioproxy_log.log`), trimmed to `max_log_entries`, exactly as `apmond`, `mesh11sd` and `opennds` do.
- `radioproxy read_log` prints that log file, and `radioproxy read_log -f` keeps following it. The LuCI Log page uses the same command.
- To keep syslog unspammed, only errors and notices go to syslog (logd) as well as the log file; info and debug (`debuglevel` 2–3) go to the log file only. Messages above `debuglevel` are dropped, and identical consecutive messages are counted rather than repeated, as in apmond. A `log_mountpoint` that is not mounted disables the log file so it cannot fill flash.
- Listener log: one line per listening session (station, client address, duration), written to radioproxy's own log file, **on by default** (`log_listeners '1'`); set `0` to turn it off.

### 4.13 RAM and flash budget (estimates, to be measured on the first SDK build)

| Item | Estimate |
|---|---|
| `radioproxy` binary | 60–120 KB (stripped) |
| Web UI files: CSS, JS, fonts (Fraunces 67 KB, IBM Plex Mono 30 KB), background | about 130 KB without station banners; Caroline banners add about 160 KB |
| `libmicrohttpd-no-ssl` | 71 KB .apk (measured, aarch64) |
| `libcurl` + TLS | libcurl itself a few hundred KB; mbedTLS (342 KB .apk) and `ca-bundle` (107 KB .apk) are usually already installed |
| RAM, idle | about 1–2 MB RSS |
| RAM, per active stream | ring buffer (128–512 KiB) + curl connection buffers (about 64–128 KiB) |
| RAM, per listener | about 8–16 KiB (MHD connection buffers) + socket buffers |

Proposed defaults by device class (chosen automatically from `MemTotal`, overridable in UCI):

| Device | RAM | `ring_buffer_kb` | `max_clients` |
|---|---|---|---|
| GL-MT300N-v2 class | 128 MB RAM, 16 MB flash | 256 | 32 |
| GL-MT3000 / MT6000 class | 512 MB / 1 GB | 512 | 128 |

Rob confirmed on 27 December 2026 that his GL-MT300N-v2 routers have 16 MB flash (ROM) and 128 MB RAM. With 128 MB RAM there is plenty of headroom for ring buffers, so RAM is not the constraint on these routers; the limit to watch is the 16 MB flash, so the package, its UI files and its dependencies are kept slim.

### 4.14 Source layout

```
radioproxy/
  LICENSE  README.md  ChangeLog  RELEASE_NOTES.md
  CMakeLists.txt  .build_commit  .gitattributes  .gitignore
  docs/PROTOCOL.md            HTTP endpoints and /status JSON contract
  src/radioproxy/
    main.c        uloop, signals, startup, CLI dispatch
    config.c      UCI parsing, defaults, validation
    http.c        MHD daemon on uloop, routing, static files
    stream_client.c  per-listener state, content reader, suspend/resume, eviction
    ring.c        ring buffer
    upstream.c    worker thread, curl multi, reconnects
    icy.c         ICY de-interleave and StreamTitle parsing
    fallback.c    fallback state machine, probes, silence check
    decode_mp3.c  optional minimp3 wrapper (silence mode)
    parent.c      parent status fetch, station mirroring
    status.c      /status JSON
    ubus.c        ubus object radioproxy
    log.c
    cli.c         radioproxy status | streams | listeners | read_log | -v
  www/            index.html, player.css, player.js, fonts/, img/
  tests/          host unit tests: ICY stripper, ring, metadata parsing, status JSON
  openwrt/radioproxy/
    Makefile
    files/radioproxy.config
    files/radioproxy.init
    files/radioproxy_acl.json     ubus ACL for user radioproxy (ubus lookups)
```

---

## 5. HTTP endpoints and /status contract

| Method | Path | Response |
|---|---|---|
| GET | `/` | The web player (`index.html`) |
| GET | `/?stream=<id>` | Same page, starting on that station (as the Radio Player) |
| GET | `/assets/...` | Static UI files; strong `ETag`, `Cache-Control: max-age` |
| GET | `/banner/<id>` | Station banner image (local file or cached from parent) |
| GET, HEAD | `/stream/<id>` | Infinite audio stream, clean audio, `Content-Type` of the source |
| GET | `/status` | JSON status of the daemon and all stations |
| GET | `/status/<id>` | JSON status of one station |
| GET | `/healthz` | `ok` (for monitoring) |
| GET | `/<id>.m3u`, `/playlist.m3u` | Optional playlist entries pointing at `/stream/<id>`, for VLC and hardware players |

Errors: 404 unknown path or station, 405 wrong method, 503 upstream unavailable (with `Retry-After`), 508 loop detected, 429 too many listeners.

### 5.1 `/status` example

```json
{
  "radioproxy": {
    "version": "1.0.0",
    "package_version": "1.0.0-r1",
    "build_commit": "abc1234",
    "uptime": 3612,
    "role": "cpe",
    "port": 2469,
    "listeners": 7,
    "max_clients": 32
  },
  "parent": {
    "url": "http://192.168.1.1:2469",
    "state": "ok",
    "mirrored": true,
    "last_sync": 1766745600
  },
  "ui": {
    "title": "Radio Caroline Player",
    "kicker": "OnboardWiFi · Live streams",
    "default_stream": "north",
    "clock_tz": "Europe/London",
    "footer": "OnboardWiFi: By BlueWave."
  },
  "streams": [
    {
      "id": "north",
      "tab": "North",
      "name": "Radio Caroline North",
      "order": 10,
      "banner": "/banner/north",
      "state": "playing",
      "source": "fallback",
      "source_label": "the Radio Caroline main channel",
      "listeners": 3,
      "content_type": "audio/mpeg",
      "bitrate": 128,
      "icy_name": "Radio Caroline",
      "title": "Example Artist - Example Track",
      "title_updated": 1766745590,
      "fallback": {
        "mode": "silence",
        "last_probe": 1766745500,
        "level_db": -62.4,
        "on_air": false
      },
      "bytes_in": 48211904,
      "reconnects": 1
    }
  ]
}
```

Field rules:

- `state`: `idle` (no upstream), `connecting`, `playing`, `reconnecting`, `unavailable`.
- `source`: `primary`, `fallback`, or `parent`.
- `title`: null when unknown.
- Upstream URLs are not published by default (`status_show_urls '0'`), so credentials in URLs never leak.
- `/status` is also what child proxies read, so fields are only added, never renamed, within a major version.

### 5.2 ubus

`ubus call radioproxy status`, `ubus call radioproxy streams`, `ubus call radioproxy listeners` return the same data for LuCI and the CLI, as apmond does. `radioproxy status` prints it as indented JSON.

---

## 6. Embedded web UI

Goal: the same look and feel as the PHP Radio Player, driven entirely by `/status`, so adding or removing a station is a UCI change.

### 6.1 What the Radio Player looks like (from openNDS/radioplayer 2.0.2)

- **"Caroline on a sea chart"**: paper background `#f2eee3` over a faded ship image with a chart grid, ink `#142235`, sea blue `#1b4f86`, Caroline red `#c8102e`, live green `#1f7a4d`. Fraunces serif for text, IBM Plex Mono for labels.
- A centred "sheet" panel with a graduated neatline border; on phones it fills the screen; on wide landscape screens the banner sits left and the controls right.
- Masthead: on-air dot, kicker "ONBOARDWIFI · LIVE STREAMS", title "Radio Caroline *Player*", compass rose.
- Station tabs as chart-style buttons (NORTH, MAIN, FLASHBACK); the current one is ink-filled with a red underline.
- Banner per station (ship picture, 2:1 frame).
- Log line: state · station · bitrate and format, for example "LIVE · FLASHBACK · 128 KBPS MP3". States: TUNING, LIVE, ON AIR, NORTH SILENT.
- Round play button, station name, subtitle line, volume slider.
- Loading bar, "Reconnecting…" line, error line, North status line ("North is silent (−62.4 dB). Playing the Radio Caroline main channel.").
- "NOW PLAYING" box with the track title.
- Hints about audio pausing when the screen turns off, UK clock, link to the official site, footer with version.
- On-air dot: green while the chosen stream plays, red while North plays the fallback, grey while tuning or paused.
- Works without JavaScript through a native `<audio controls>` element.

### 6.2 Mapping to radioproxy

| Radio Player element | radioproxy source |
|---|---|
| Station tabs | `streams[]` from `/status`, ordered by `order`; `tab` label |
| Banner | `banner` URL per stream; hidden if none |
| Title, kicker, footer | `ui` object from UCI `setup` |
| Audio source | `/stream/<id>` on the same origin |
| Log line state | `TUNING` before playback; `LIVE` when `source` is primary; `ON AIR` / `<TAB> SILENT` for streams with a fallback |
| North status line | Built from `fallback.on_air`, `level_db` and `source_label` |
| Now playing | `title` from `/status`, polled every 10–20 s |
| Reconnect handling | Kept from `player.js`, pointed at `/stream/<id>` |
| Identity check, level probe, visitor logging | Removed: the daemon checks and probes once for everyone; no PHP logging |

Other UI points:

- Station choice uses `?stream=<id>` and `history.pushState`, as the Radio Player does.
- Media Session metadata uses the station name and `title`.
- Stay-awake and screen-off hints kept.
- Decided (27 December 2026): the Radio Caroline look is the initial default, including its fonts, ship banners and the example station list. It is easy to swap or neutralise later, for example with `ui_title` and a different `www_root`.
- Total UI weight kept small; fonts are under the SIL OFL and their licence files ship with them.

---

## 7. UCI schema: `/etc/config/radioproxy`

### 7.1 `config radioproxy 'setup'`

| Option | Default | Meaning |
|---|---|---|
| `enabled` | `1` | `0`: init script does not start the daemon |
| `port` | `2469` | TCP port for UI, streams and status (one above apmond's default 2468, and clear of 8080, which is often used) |
| `bind` | `lan` | `lan`, `all`, a logical interface name, or a literal address |
| `hostname` | unset | Local name published through dnsmasq, e.g. `radio.lan` |
| `max_clients` | auto | Maximum simultaneous stream listeners |
| `idle_timeout` | `30` | Seconds to keep an upstream open after the last listener leaves |
| `ring_buffer_kb` | auto | Ring size per active stream |
| `burst_kb` | `32` | Audio sent immediately to a new listener from just before the head |
| `client_timeout` | `20` | Seconds a listener may stop reading before eviction |
| `connect_timeout` | `10` | Upstream connect timeout, seconds |
| `stall_timeout` | `15` | Seconds without upstream data before reconnect or fallback |
| `reconnect_max` | `30` | Maximum reconnect backoff, seconds |
| `tls_verify` | `1` | Verify HTTPS certificates of upstreams |
| `parent` | unset | Parent radioproxy base URL, e.g. `http://192.168.1.1:2469` |
| `parent_mirror` | `1` | Mirror the parent's station list from its `/status` |
| `parent_refresh` | `60` | Seconds between parent `/status` reads |
| `parent_fallback` | `direct` | `direct` or `none` when the parent is unreachable |
| `max_hops` | `4` | Cascade loop guard |
| `status_show_urls` | `0` | Include upstream URLs in `/status` |
| `ui_title` | `Radio Caroline Player` | Page title |
| `ui_kicker` | unset | Small label above the title |
| `ui_footer` | unset | Footer line |
| `ui_default_stream` | first | Station shown first |
| `ui_clock_tz` | unset | Show a clock in this time zone, e.g. `Europe/London` |
| `www_root` | `/usr/share/radioproxy/www` | UI files; point elsewhere for a custom UI |
| `log_listeners` | `1` | Log one line per listening session to radioproxy's own log file |
| `debuglevel` | `3` | 0 errors, 1 notices, 2 info, 3 debug (default) |
| `log_mountpoint` | `/tmp` | Log file location |
| `max_log_entries` | `500` | Log file trim length |

### 7.2 `config stream '<id>'`

The section name is the station id: lowercase letters, digits, `-` and `_`, used in `/stream/<id>`.

| Option | Default | Meaning |
|---|---|---|
| `enabled` | `1` | Offer this station |
| `name` | id | Full station name |
| `tab` | name | Short label on the station button |
| `url` | required unless mirrored | Primary upstream URL (`http` or `https`) |
| `fallback_url` | unset | Fallback upstream |
| `fallback_mode` | `error` | `error` or `silence` |
| `fallback_label` | unset | Text for "Playing …" messages |
| `probe_interval` | `300` | Seconds between probes while on fallback |
| `probe_seconds` | `4` | Length of each silence probe |
| `silence_threshold` | `-40` | Peak level in dBFS at or above which the primary counts as on air (0.01 peak) |
| `expect_name` | unset | Required `icy-name`, as the Radio Player's identity check |
| `banner` | unset | Image file name under `www/img/` or a path |
| `banner_alt` | name | Banner alternative text |
| `order` | section order | Position in the station list |

### 7.3 Example: portal

```
config radioproxy 'setup'
	option enabled '1'
	option port '2469'
	option bind 'lan'
	option hostname 'radio.lan'
	option idle_timeout '30'
	option ui_title 'Radio Caroline Player'
	option ui_kicker 'OnboardWiFi · Live streams'
	option ui_default_stream 'north'
	option ui_clock_tz 'Europe/London'

config stream 'north'
	option name 'Radio Caroline North'
	option tab 'North'
	option url 'https://stream.radiocaroline.net/north/;stream.mp3'
	option expect_name 'Radio Caroline North'
	option fallback_url 'https://stream.radiocaroline.net/rc128/;stream.mp3'
	option fallback_mode 'silence'
	option fallback_label 'the Radio Caroline main channel'
	option probe_interval '300'
	option banner 'mvcaroline'
	option order '10'

config stream 'main'
	option name 'Radio Caroline'
	option tab 'Main'
	option url 'https://stream.radiocaroline.net/rc128/;stream.mp3'
	option expect_name 'Radio Caroline'
	option banner 'ross-on-mooring'
	option order '20'

config stream 'flashback'
	option name 'Radio Caroline Flashback'
	option tab 'Flashback'
	option url 'https://stream.radiocaroline.net/fb128/;stream.mp3'
	option expect_name 'Radio Caroline Flashback'
	option banner 'flashback'
	option order '30'
```

### 7.4 Example: cascading CPE

```
config radioproxy 'setup'
	option enabled '1'
	option port '2469'
	option bind 'lan'
	option hostname 'radio.lan'
	option parent 'http://192.168.1.1:2469'
	option parent_mirror '1'
	option parent_refresh '60'
	option parent_fallback 'direct'

# Optional: direct URLs used only if the parent cannot be reached
config stream 'north'
	option url 'https://stream.radiocaroline.net/north/;stream.mp3'
	option fallback_url 'https://stream.radiocaroline.net/rc128/;stream.mp3'
```

With mirroring, the CPE needs no station list of its own. Fallback probing stays on the portal: the CPE receives whichever source the portal is playing, and reads `source` and the fallback state from the parent's `/status`.

---

## 8. luci-app-radioproxy

Follows luci-app-apmond exactly in structure.

### 8.1 Layout

```
luci-app-radioproxy/
  LICENSE  README.md  ChangeLog  RELEASE_NOTES.md
  htdocs/luci-static/resources/view/radioproxy/
    common.js      rpc.declare calls, formatting, version footer
    settings.js    general options
    streams.js     station list (GridSection)
    status.js      daemon, parent and per-station status
    log.js         radioproxy read_log
  root/usr/share/luci/menu.d/luci-app-radioproxy.json
  root/usr/share/rpcd/acl.d/luci-app-radioproxy.json
  linux_openwrt/luci-app-radioproxy/Makefile
  po/templates/radioproxy.pot
  tests/run-view-tests.js  tests/samples/*.json
```

### 8.2 Pages (Services > Radio Proxy)

| Tab | Content |
|---|---|
| Settings | `general` options in General, Cascade, Web UI and Logging tabs; defaults as placeholders; written only when changed; a link "Open the radio player" to `http://<host>:<port>/` |
| Streams | One row per `config stream`: enabled, tab, name, URL, fallback URL and mode, banner, order; mirrored stations shown read-only with their source "parent" |
| Status | `ubus call radioproxy status` every 10 s: version and build, role, parent state, listeners; a table of stations with state, source, listeners, now playing, last probe level |
| Log | `radioproxy read_log`, refreshed every 10 s |

### 8.3 Menu and ACL (proposed)

```json
{
	"admin/services/radioproxy/settings": { "title": "Settings", "order": 10,
		"action": { "type": "view", "path": "radioproxy/settings" } },
	"admin/services/radioproxy/streams": { "title": "Streams", "order": 20,
		"action": { "type": "view", "path": "radioproxy/streams" } },
	"admin/services/radioproxy/status": { "title": "Status", "order": 30,
		"action": { "type": "view", "path": "radioproxy/status" } },
	"admin/services/radioproxy/log": { "title": "Log", "order": 40,
		"action": { "type": "view", "path": "radioproxy/log" } },
	"admin/services/radioproxy": {
		"title": "Radio Proxy", "order": 61,
		"action": { "type": "alias", "path": "admin/services/radioproxy/status" },
		"depends": { "acl": [ "luci-app-radioproxy" ], "uci": { "radioproxy": true } }
	}
}
```

```json
{
	"luci-app-radioproxy": {
		"description": "Grant access to Radio Proxy settings, streams, status and log",
		"read": {
			"ubus": { "radioproxy": [ "status", "streams", "listeners" ] },
			"cgi-io": [ "exec" ],
			"file": { "/usr/sbin/radioproxy read_log": [ "exec" ] },
			"uci": [ "radioproxy" ]
		},
		"write": { "uci": [ "radioproxy" ] }
	}
}
```

---

## 9. Packaging and OpenWrt Makefile

### 9.1 `openwrt/radioproxy/Makefile` (proposed)

```make
#
# Copyright (C) 2026 Rob White <rob@blue-wave.net>
#
# This is free software, licensed under the GNU General Public License v2.
#

include $(TOPDIR)/rules.mk

PKG_NAME:=radioproxy
PKG_VERSION:=1.0.0_beta
PKG_RELEASE:=1

PKG_SOURCE:=$(PKG_NAME)-$(PKG_VERSION).tar.gz
PKG_SOURCE_URL:=https://codeload.github.com/openNDS/radioproxy/tar.gz/v$(PKG_VERSION)?
PKG_HASH:=skip

PKG_MAINTAINER:=Rob White <rob@blue-wave.net>
PKG_LICENSE:=GPL-2.0-only
PKG_LICENSE_FILES:=LICENSE

include $(INCLUDE_DIR)/package.mk
include $(INCLUDE_DIR)/cmake.mk

define Package/radioproxy
  SECTION:=net
  CATEGORY:=Network
  TITLE:=Radio stream proxy: one upstream stream fanned out to many local listeners
  URL:=https://github.com/openNDS/radioproxy
  USERID:=radioproxy=<uid>:radioproxy=<uid>
  DEPENDS:=+libubox +libubus +libuci +libmicrohttpd-no-ssl +libcurl +ca-bundle
endef

CMAKE_OPTIONS += -DRADIOPROXY_PACKAGE_VERSION=$(PKG_VERSION)-r$(PKG_RELEASE)

define Package/radioproxy/conffiles
/etc/config/radioproxy
endef

define Package/radioproxy/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/radioproxy $(1)/usr/sbin/radioproxy
	$(INSTALL_DIR) $(1)/etc/config
	$(INSTALL_CONF) ./files/radioproxy.config $(1)/etc/config/radioproxy
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/radioproxy.init $(1)/etc/init.d/radioproxy
	$(INSTALL_DIR) $(1)/usr/share/radioproxy/www
	$(CP) $(PKG_BUILD_DIR)/www/* $(1)/usr/share/radioproxy/www/
endef

$(eval $(call BuildPackage,radioproxy))
```

The `postinst` restarts a running daemon on upgrade, as apmond's does. Local SDK builds put a `git archive` tarball in the SDK `dl/` and copy `openwrt/radioproxy/*` into `package/radioproxy/`, as `/workspace/apmond-multi-build.sh` does.

### 9.2 `linux_openwrt/luci-app-radioproxy/Makefile`

A copy of luci-app-apmond's Makefile with names changed: `PKGARCH:=all`, `DEPENDS:=+luci-base +radioproxy`, `PKG_BUILD_DEPENDS:=luci-base/host`, jsmin support, install of views, menu and ACL, and the cache-clearing postinst.

### 9.3 Build and release workflow

1. As soon as coding starts, create `openNDS/radioproxy` and `openNDS/luci-app-radioproxy` as **public** GitHub repositories and clone them locally on lx-15. Then work on `1.0.0beta` in both; commits as `Rob White <rob@blue-wave.net>` with `git commit -s`.
2. Build `.apk` files on the box with the matching OpenWrt SDKs (25.12.6/25.12.7 for mediatek-filogic, ramips-mt76x8, ramips-mt7621, and others as needed), never on lx-15.
3. Test on the GL-MT300N-v2 class, MT3000 and MT6000: single proxy, portal + CPE cascade, fallback switching, many listeners.
4. PR beta → master, soak, set versions to `1.0.0`, merge.
5. Annotated tag `v1.0.0`; `git archive` source tarball + `.sha256`; GitHub Release with notes, the tarball, its `.sha256`, the `.apk` files and `SHA256SUMS`. Extra release assets, such as a bundled or optional station directory, can be considered later.
6. Branch `1.0.1beta`; sync lx-15 clones (only when Rob asks to push).

---

## 10. Phased delivery plan

| Phase | Deliverable |
|---|---|
| 0 | Signed off 27 December 2026; create the public repos `openNDS/radioproxy` and `openNDS/luci-app-radioproxy` (and lx-15 clones) when coding starts |
| 1 | Daemon skeleton: UCI, procd init, MHD on uloop, static files, one stream, ring buffer, curl worker, fan-out with suspend/resume, idle timeout, eviction |
| 2 | ICY stripping, `/status`, ubus object, CLI |
| 3 | Fallback (`error` and `silence` with the minimp3 level check), probing |
| 4 | Cascading: parent streams, station mirroring, direct fallback, loop guard |
| 5 | Embedded web UI matching the Radio Player |
| 6 | luci-app-radioproxy |
| 7 | SDK builds for target architectures, hardware tests, joint v1.0.0 release |
| Later | openNDS detection and walled-garden setup; optional HLS; optional ICY re-injection for standalone players; listener statistics |

---

## 11. Signed-off decisions

All open decisions were resolved by Rob on 27 December 2026. This spec is the build baseline.

| # | Decision | Outcome (27 Dec 2026) |
|---|---|---|
| 1 | Silence detection for fallback | Yes, in the first pass, using a small CC0 MP3 decoder (minimp3), unless it turns out to be problematic during implementation |
| 2 | LuCI data path | Same as apmond: ubus object `radioproxy`, read through rpcd |
| 3 | Parent metadata on CPEs | Initially from the parent's `/status`; adjust after testing |
| 4 | Default branding | Radio Caroline look as the initial default; easy to swap or neutralise later |
| 5 | Defaults | Default port `2469`, one above apmond's default `2468` (checked in `src/lib/apmon.h`: `APMON_DEFAULT_PORT 2468`); all other proposed defaults kept |
| 6 | Listener logging | On by default (`log_listeners '1'`) |
| 7 | Release assets | Source tarball + `.sha256` + per-architecture `.apk` files + `SHA256SUMS`; extras such as a bundled or optional station directory can be considered later |
| 8 | CLI logging | `radioproxy read_log [-f]` reads radioproxy's own log file, keeping syslog unspammed, as mesh11sd, apmond and opennds do |
| 9 | GL-MT300N-v2 hardware | 16 MB flash and 128 MB RAM: plenty of RAM headroom; keep the flash footprint slim |
| 10 | Repositories | `openNDS/radioproxy` and `openNDS/luci-app-radioproxy` created as public GitHub repos, and cloned on lx-15, as soon as coding starts |
