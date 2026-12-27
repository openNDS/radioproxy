# radioproxy

On-demand internet radio stream proxy for OpenWrt: pulls each live radio stream once from its upstream and fans it out to every local listener.

Status: **1.0.0beta (development).** Design specification: [DESIGN.md](DESIGN.md).

## Overview

`radioproxy` is a lightweight C daemon built on `libmicrohttpd` and `libcurl` that:

- Fans out a single upstream HTTP/HTTPS audio stream (Icecast/SHOUTcast MP3, AAC, Ogg) to many local listeners via a per-stream ring buffer.
- Supports on-demand upstream connections with configurable `idle_timeout` and slow-client eviction.
- Strips ICY metadata (`Icy-MetaData: 1`) and publishes live track titles and stream status on `/status` and `ubus`.
- Supports cascading (`origin -> portal -> CPE -> listeners`) to keep duplicate streams off mesh backhauls.
- Serves an embedded web player so a router needs neither `uhttpd` nor PHP.

## Layout

| Path | What |
|---|---|
| `src/radioproxy` | C daemon: uloop/epoll HTTP server, ring buffer, libcurl worker, ICY parser, UCI config, ubus object, CLI |
| `www` | Embedded web player static assets |
| `tests` | Host unit tests and end-to-end integration tests |
| `openwrt/radioproxy` | OpenWrt package (`Makefile`, `files/radioproxy.config`, `files/radioproxy.init`, `files/radioproxy_acl.json`) |

## License

GPL-2.0-only. See [LICENSE](LICENSE).
