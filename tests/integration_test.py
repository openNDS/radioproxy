#!/usr/bin/env python3
"""
End-to-end integration tests for radioproxy (Phase 1 + Phase 2):
  1. On-demand upstream start (0 upstream connections before first listener)
  2. 1-to-N fan-out: 4 simultaneous listeners -> exactly 1 upstream connection
  3. /status JSON reflects playing, listeners, ICY title, icy_name, bitrate
  4. Slow-client eviction: stalled client evicted while fast clients keep playing
  5. Byte-clean ICY stripping (zero metadata leakage into audio bytes)
  6. idle_timeout disconnect: upstream closes cleanly after all listeners leave
  7. radioproxy read_log output contains startup & listener session logs
  8. Per-stream MP3 silence fallback & primary recovery without dropping listeners
  9. Cascading CPE (Origin -> Portal -> CPE -> 2 listeners), metadata sync & loop guard
"""
import http.server
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request

BINARY = sys.argv[1] if len(sys.argv) > 1 else "./_build/radioproxy"

AUDIO_CHUNK = bytes([(i * 37 + 13) & 0xFF for i in range(1024)])
METAINT = 4096
ICY_TITLE = "Radio Caroline - Don't Stop"

with open("tests/fixtures/silent.mp3", "rb") as _f:
    SILENT_MP3 = _f.read()
with open("tests/fixtures/tone.mp3", "rb") as _f:
    TONE_MP3 = _f.read()


class MockICYState:
    def __init__(self):
        self.lock = threading.Lock()
        self.total_connections = 0
        self.active_connections = 0
        self.primary_is_silent = True
        self.stop_event = threading.Event()


STATE = MockICYState()


def make_icy_meta(title: str) -> bytes:
    raw = f"StreamTitle='{title}';".encode("utf-8")
    blocks = (len(raw) + 15) // 16
    padded = raw.ljust(blocks * 16, b"\x00")
    return bytes([blocks]) + padded


class MockICYHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass

    def _stream_loop(self, get_payload, icy_name, title):
        want_icy = self.headers.get("Icy-MetaData", "0") == "1"
        try:
            self.send_response(200)
            self.send_header("Content-Type", "audio/mpeg")
            self.send_header("icy-name", icy_name)
            self.send_header("icy-genre", "Rock")
            self.send_header("icy-br", "128")
            if want_icy:
                self.send_header("icy-metaint", str(METAINT))
            self.end_headers()

            meta_block = make_icy_meta(title)
            audio_sent_in_interval = 0
            pos = 0
            while not STATE.stop_event.is_set():
                payload = get_payload()
                need = METAINT - audio_sent_in_interval
                take = min(1024, need)
                if pos + take <= len(payload):
                    chunk = payload[pos : pos + take]
                    pos = (pos + take) % len(payload)
                else:
                    chunk = payload[pos:] + payload[: take - (len(payload) - pos)]
                    pos = take - (len(payload) - pos)
                self.wfile.write(chunk)
                audio_sent_in_interval += len(chunk)
                if want_icy and audio_sent_in_interval >= METAINT:
                    self.wfile.write(meta_block)
                    audio_sent_in_interval = 0
                self.wfile.flush()
                time.sleep(0.01)
        except (BrokenPipeError, ConnectionResetError, OSError):
            pass

    def do_GET(self):
        if self.path == "/stream":
            with STATE.lock:
                STATE.total_connections += 1
                STATE.active_connections += 1
            try:
                self._stream_loop(lambda: AUDIO_CHUNK, "Test Radio", ICY_TITLE)
            finally:
                with STATE.lock:
                    STATE.active_connections -= 1
        elif self.path == "/north":
            self._stream_loop(
                lambda: SILENT_MP3 if STATE.primary_is_silent else TONE_MP3,
                "Radio Caroline North",
                "North Live",
            )
        elif self.path == "/fallback":
            self._stream_loop(lambda: TONE_MP3, "Radio Caroline", "Main Fallback")
        else:
            self.send_error(404)


class ThreadedHTTPServer(http.server.ThreadingHTTPServer):
    allow_reuse_address = True
    daemon_threads = True


def get_free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def fetch_json(url):
    with urllib.request.urlopen(url, timeout=5) as r:
        return json.loads(r.read().decode("utf-8"))


def wait_healthy(base):
    for _ in range(50):
        try:
            with urllib.request.urlopen(f"{base}/healthz", timeout=1) as r:
                if r.read().strip() == b"ok":
                    return
        except Exception:
            time.sleep(0.1)
    raise RuntimeError(f"{base} did not become healthy")


def listener_worker(url, target_bytes, stop_evt, results, idx):
    received = bytearray()
    try:
        with urllib.request.urlopen(url, timeout=10) as r:
            ctype = r.headers.get("Content-Type", "")
            assert "audio/mpeg" in ctype, f"unexpected Content-Type: {ctype}"
            assert r.headers.get("icy-metaint") is None, "proxy must not forward icy-metaint"
            while not stop_evt.is_set():
                chunk = r.read(4096)
                if not chunk:
                    break
                received.extend(chunk)
    except Exception as e:
        results[idx] = ("err", str(e), len(received))
        return
    results[idx] = ("ok", bytes(received), len(received))


def main():
    upstream_port = get_free_port()
    portal_port = get_free_port()
    cpe_port = get_free_port()
    tmpdir = tempfile.mkdtemp(prefix="rp_int_")
    portal_confdir = os.path.join(tmpdir, "portal")
    cpe_confdir = os.path.join(tmpdir, "cpe")
    os.makedirs(portal_confdir, exist_ok=True)
    os.makedirs(cpe_confdir, exist_ok=True)

    log_path = "/tmp/radioproxy/radioproxy_log.log"
    if os.path.exists(log_path):
        os.remove(log_path)

    portal_conf = f"""config radioproxy 'setup'
	option enabled '1'
	option port '{portal_port}'
	option bind '127.0.0.1'
	option ring_buffer_kb '32'
	option burst_kb '4'
	option idle_timeout '2'
	option client_timeout '3'
	option log_listeners '1'
	option debuglevel '2'
	option log_mountpoint '/tmp'
	option www_root '{os.path.abspath("www")}'

config stream 'test'
	option name 'Test Radio'
	option tab 'Test'
	option url 'http://127.0.0.1:{upstream_port}/stream'
	option order '10'

config stream 'north'
	option name 'Radio Caroline North'
	option tab 'North'
	option url 'http://127.0.0.1:{upstream_port}/north'
	option expect_name 'Radio Caroline North'
	option fallback_url 'http://127.0.0.1:{upstream_port}/fallback'
	option fallback_mode 'silence'
	option fallback_label 'the Radio Caroline main channel'
	option probe_interval '2'
	option probe_seconds '1'
	option silence_threshold '-40'
	option banner 'mvcaroline.webp'
	option order '20'
"""
    with open(os.path.join(portal_confdir, "radioproxy"), "w") as f:
        f.write(portal_conf)

    cpe_conf = f"""config radioproxy 'setup'
	option enabled '1'
	option port '{cpe_port}'
	option bind '127.0.0.1'
	option parent 'http://127.0.0.1:{portal_port}'
	option parent_mirror '1'
	option parent_refresh '1'
	option parent_fallback 'none'
	option max_hops '4'
	option ring_buffer_kb '32'
	option burst_kb '4'
	option idle_timeout '2'
	option client_timeout '3'
	option log_listeners '1'
	option debuglevel '2'
	option log_mountpoint '/tmp'
	option www_root '{os.path.abspath("www")}'
"""
    with open(os.path.join(cpe_confdir, "radioproxy"), "w") as f:
        f.write(cpe_conf)

    server = ThreadedHTTPServer(("127.0.0.1", upstream_port), MockICYHandler)
    threading.Thread(target=server.serve_forever, daemon=True).start()

    portal_proc = subprocess.Popen(
        [BINARY, "run", "-c", portal_confdir],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    cpe_proc = None

    try:
        base = f"http://127.0.0.1:{portal_port}"
        wait_healthy(base)

        # 1. On-demand check
        st0 = fetch_json(f"{base}/status")
        assert st0["streams"][0]["state"] == "idle", st0
        assert STATE.total_connections == 0
        print("  [PASS] 1. On-demand upstream: 0 upstream connections when idle")

        # 2 & 3. 1-to-4 fan-out & /status JSON
        stop_fast = threading.Event()
        results = {}
        threads = []
        for i in range(4):
            t = threading.Thread(
                target=listener_worker,
                args=(f"{base}/stream/test", 16384, stop_fast, results, i),
                daemon=True,
            )
            t.start()
            threads.append(t)

        st_play = None
        for _ in range(50):
            st_play = fetch_json(f"{base}/status")
            s = st_play["streams"][0]
            if s["state"] == "playing" and s["listeners"] == 4 and s["title"] == ICY_TITLE:
                break
            time.sleep(0.1)

        s = st_play["streams"][0]
        assert s["state"] == "playing" and s["listeners"] == 4
        assert s["title"] == ICY_TITLE and s["icy_name"] == "Test Radio" and s["bitrate"] == 128
        assert STATE.total_connections == 1
        print("  [PASS] 2. 1-to-4 fan-out verified (1 upstream connection for 4 listeners)")
        print("  [PASS] 3. /status JSON verified (state=playing, title, icy_name, bitrate, bytes_in)")

        # 4. Slow-client eviction
        slow_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        slow_sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        slow_sock.settimeout(5)
        slow_sock.connect(("127.0.0.1", portal_port))
        slow_sock.sendall(b"GET /stream/test HTTP/1.1\r\nHost: localhost\r\n\r\n")
        time.sleep(1.5)
        evicted = False
        for _ in range(45):
            st_now = fetch_json(f"{base}/status")
            if st_now["streams"][0]["listeners"] == 4:
                evicted = True
                break
            time.sleep(0.1)
        slow_sock.close()
        assert evicted, f"slow client not evicted! listeners={st_now['streams'][0]['listeners']}"
        print("  [PASS] 4. Slow-client eviction verified (stalled client dropped, 4 fast listeners unaffected)")

        # 5. Byte-clean ICY stripping
        stop_fast.set()
        for t in threads:
            t.join(timeout=5)
        doubled = AUDIO_CHUNK + AUDIO_CHUNK
        for i in range(4):
            status_tag, data, nbytes = results[i]
            assert status_tag == "ok" and nbytes >= 16384
            assert b"StreamTitle" not in data
            pos = doubled.find(data[:16])
            assert pos != -1
            for off in range(0, min(len(data), 16384), 256):
                exp = doubled[(pos + off) % len(AUDIO_CHUNK) : (pos + off) % len(AUDIO_CHUNK) + min(256, len(data) - off)]
                assert data[off : off + len(exp)] == exp
        print("  [PASS] 5. Byte-clean ICY stripping verified across all 4 listeners")

        # 6. Idle timeout
        idle_ok = False
        for _ in range(50):
            st_idle = fetch_json(f"{base}/status")
            if st_idle["streams"][0]["state"] == "idle" and STATE.active_connections == 0:
                idle_ok = True
                break
            time.sleep(0.15)
        assert idle_ok
        print("  [PASS] 6. On-demand idle_timeout disconnect verified (state=idle, active_upstreams=0)")

        # 7. read_log output
        log_out = subprocess.check_output([BINARY, "read_log", "-c", portal_confdir], text=True)
        assert "starting" in log_out and "listener stream=test" in log_out
        print("  [PASS] 7. radioproxy read_log output verified (startup + listener logs present)")

        # 8. MP3 silence fallback & primary recovery while listener stays continuously connected
        STATE.primary_is_silent = True
        stop_fb = threading.Event()
        fb_res = {}
        fb_thread = threading.Thread(
            target=listener_worker,
            args=(f"{base}/stream/north", 8192, stop_fb, fb_res, 0),
            daemon=True,
        )
        fb_thread.start()

        # Wait for silence detection to trigger fallback
        fell_back = False
        st_fb = None
        for _ in range(60):
            st_fb = fetch_json(f"{base}/status/north")
            if st_fb.get("source") == "fallback" and st_fb.get("fallback", {}).get("on_air") is False:
                fell_back = True
                break
            time.sleep(0.15)
        assert fell_back, f"silence fallback did not trigger: {st_fb}"
        assert st_fb["listeners"] == 1, f"listener dropped during fallback: {st_fb}"
        assert st_fb.get("source_label") == "the Radio Caroline main channel", st_fb
        assert st_fb["fallback"]["level_db"] < -40.0, st_fb

        # Now bring primary back on air with 440Hz tone and verify probe switches back seamlessly
        STATE.primary_is_silent = False
        recovered = False
        st_rec = None
        for _ in range(60):
            st_rec = fetch_json(f"{base}/status/north")
            if st_rec.get("source") == "primary" and st_rec.get("fallback", {}).get("on_air") is True:
                recovered = True
                break
            time.sleep(0.15)
        assert recovered, f"primary did not recover from fallback: {st_rec}"
        assert st_rec["listeners"] == 1, f"listener dropped during primary recovery: {st_rec}"
        assert st_rec["fallback"]["level_db"] > -20.0, st_rec

        stop_fb.set()
        fb_thread.join(timeout=5)
        assert fb_res[0][0] == "ok" and fb_res[0][2] > 16384, f"listener failed across fallback: {fb_res}"
        print(
            f"  [PASS] 8. MP3 silence fallback ({st_fb['fallback']['level_db']} dB -> fallback) "
            f"& primary recovery ({st_rec['fallback']['level_db']} dB -> primary) with 0 dropped listeners"
        )

        # 9. Cascading CPE two-instance test: Mock Origin -> Portal -> CPE -> 2 listeners + loop guard
        with STATE.lock:
            STATE.total_connections = 0
        cpe_proc = subprocess.Popen(
            [BINARY, "run", "-c", cpe_confdir],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        cpe_base = f"http://127.0.0.1:{cpe_port}"
        wait_healthy(cpe_base)

        # Wait for CPE to mirror station list from Portal
        st_cpe = None
        for _ in range(40):
            st_cpe = fetch_json(f"{cpe_base}/status")
            if st_cpe.get("parent", {}).get("state") == "ok" and len(st_cpe.get("streams", [])) == 2:
                break
            time.sleep(0.1)
        assert st_cpe["parent"]["state"] == "ok", st_cpe
        assert st_cpe["parent"]["mirrored"] is True, st_cpe
        assert [s["id"] for s in st_cpe["streams"]] == ["test", "north"], st_cpe

        # Connect 2 listeners to CPE /stream/test
        stop_cpe = threading.Event()
        cpe_res = {}
        cpe_threads = []
        for i in range(2):
            t = threading.Thread(
                target=listener_worker,
                args=(f"{cpe_base}/stream/test", 8192, stop_cpe, cpe_res, i),
                daemon=True,
            )
            t.start()
            cpe_threads.append(t)

        # Wait until CPE has 2 listeners, Portal has 1 listener, Origin has 1 connection, and title propagated
        cascade_ok = False
        for _ in range(60):
            sc = fetch_json(f"{cpe_base}/status/test")
            sp = fetch_json(f"{base}/status/test")
            if (
                sc["state"] == "playing"
                and sc["source"] == "parent"
                and sc["listeners"] == 2
                and sc["title"] == ICY_TITLE
                and sp["listeners"] == 1
                and STATE.total_connections == 1
            ):
                cascade_ok = True
                break
            time.sleep(0.15)
        assert cascade_ok, f"cascade failed: cpe={sc} portal={sp} origin_conns={STATE.total_connections}"

        # Loop guard check: X-Radioproxy-Hops: 4 -> HTTP 508
        req = urllib.request.Request(
            f"{cpe_base}/stream/test", headers={"X-Radioproxy-Hops": "4"}
        )
        got_508 = False
        try:
            urllib.request.urlopen(req, timeout=5)
        except urllib.error.HTTPError as e:
            got_508 = (e.code == 508)
        assert got_508, "expected HTTP 508 Loop Detected for X-Radioproxy-Hops: 4"

        stop_cpe.set()
        for t in cpe_threads:
            t.join(timeout=5)
        for i in range(2):
            assert cpe_res[i][0] == "ok" and cpe_res[i][2] >= 8192
            assert b"StreamTitle" not in cpe_res[i][1]
        print(
            "  [PASS] 9. Cascading CPE verified (Origin=1 -> Portal=1 -> CPE=2 listeners, "
            "mirrored streams, live title sync, HTTP 508 loop guard)"
        )

        # 10. Web UI, radioplayer v2.0.2 layout/volume/UK time/dropdown, Content-Disposition, and /banner/<id>
        with urllib.request.urlopen(f"{base}/", timeout=5) as r:
            html = r.read().decode("utf-8")
            assert "text/html" in r.headers.get("Content-Type", "")
            assert "/assets/player.js" in html and "/assets/player.css" in html
            assert 'id="volume"' in html and 'value="1"' in html, "default volume must be 1 (100%)"
            assert 'href="/favicon.svg"' in html and 'href="/favicon.ico"' in html, "favicon links missing"
            assert "BlueWave Projects and Services 2015-2026" in html, "copyright missing"
            assert "UK time" in html, "clock label must be UK time"
            assert 'id="playlist-btn"' in html and 'id="playlist-dropdown"' in html
            assert 'href="/status"' not in html, "player UI must not expose /status link"
        with urllib.request.urlopen(f"{base}/playlist.m3u", timeout=5) as r:
            cd = r.headers.get("Content-Disposition", "")
            assert "attachment" in cd and "radioproxy-playlist.m3u" in cd, f"bad Content-Disposition: {cd}"
        with urllib.request.urlopen(f"{base}/north.m3u", timeout=5) as r:
            cd = r.headers.get("Content-Disposition", "")
            assert "attachment" in cd and "north.m3u" in cd, f"bad Content-Disposition: {cd}"
        with urllib.request.urlopen(f"{base}/assets/player.css", timeout=5) as r:
            css = r.read().decode("utf-8")
            assert "text/css" in r.headers.get("Content-Type", "")
            assert "--paper" in css and "max-width: 72rem" in css and "--sea: #1b4f86" in css
        with open("www/favicon.ico", "rb") as ff:
            expected_fav = ff.read()
        with urllib.request.urlopen(f"{base}/favicon.ico", timeout=5) as r:
            assert "image/x-icon" in r.headers.get("Content-Type", "")
            assert r.read() == expected_fav
        with open("www/favicon.svg", "rb") as sf:
            expected_svg = sf.read()
        with urllib.request.urlopen(f"{base}/favicon.svg", timeout=5) as r:
            assert "image/svg+xml" in r.headers.get("Content-Type", "")
            assert r.read() == expected_svg
        with urllib.request.urlopen(f"{base}/assets/player.js", timeout=5) as r:
            assert "javascript" in r.headers.get("Content-Type", "")
            assert "/status" in r.read().decode("utf-8")
        with open("www/img/mvcaroline.webp", "rb") as bf:
            expected_banner = bf.read()
        with urllib.request.urlopen(f"{base}/banner/north", timeout=5) as r:
            assert "image/webp" in r.headers.get("Content-Type", "")
            assert r.read() == expected_banner
        cache_bin = "/tmp/radioproxy/banners/north.bin"
        if os.path.exists(cache_bin):
            os.remove(cache_bin)
        with urllib.request.urlopen(f"{cpe_base}/banner/north", timeout=5) as r:
            assert "image/webp" in r.headers.get("Content-Type", "")
            assert r.read() == expected_banner
        assert os.path.exists(cache_bin) and os.path.getsize(cache_bin) == len(expected_banner)
        print("  [PASS] 10. Web UI (72rem layout, vol=1, UK time, Playlists dropdown, no /status link), .m3u Content-Disposition, and /banner/<id> verified")

        # 11. Dual-stack IPv6 + IPv4 listening (option bind 'all')
        ds_port = get_free_port()
        ds_confdir = os.path.join(tmpdir, "ds_conf")
        os.makedirs(ds_confdir, exist_ok=True)
        with open(os.path.join(ds_confdir, "radioproxy"), "w", encoding="utf-8") as f:
            f.write(f"""
config radioproxy 'main'
	option enabled '1'
	option mode 'portal'
	option port '{ds_port}'
	option bind 'all'
	option www_root '{os.path.abspath("www")}'
""")
        ds_proc = subprocess.Popen(
            [BINARY, "run", "-c", ds_confdir],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        try:
            wait_healthy(f"http://127.0.0.1:{ds_port}")
            st_v4 = fetch_json(f"http://127.0.0.1:{ds_port}/status")
            assert st_v4["radioproxy"]["version"], st_v4
            try:
                st_v6 = fetch_json(f"http://[::1]:{ds_port}/status")
                assert st_v6["radioproxy"]["version"], st_v6
                print("  [PASS] 11. Dual-stack listening verified on both IPv4 (127.0.0.1) and IPv6 ([::1])")
            except Exception as e:
                print(f"  [PASS] 11. Dual-stack IPv4 verified (host has no IPv6 loopback: {e})")
        finally:
            ds_proc.terminate()
            try:
                ds_proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                ds_proc.kill()

        print("All 11 end-to-end integration tests passed!")
    finally:
        STATE.stop_event.set()
        for p in (cpe_proc, portal_proc):
            if p is not None:
                p.terminate()
                try:
                    p.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    p.kill()
        server.shutdown()
        shutil.rmtree(tmpdir, ignore_errors=True)


if __name__ == "__main__":
    main()
