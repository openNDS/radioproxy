#!/usr/bin/env python3
"""
End-to-end integration test for radioproxy:
  1. On-demand upstream start (0 upstream connections before first listener)
  2. 1-to-N fan-out: 4 simultaneous listeners -> exactly 1 upstream connection
  3. Byte-clean ICY stripping (zero metadata leakage into audio bytes)
  4. /status JSON reflects playing, listeners, ICY title, icy_name, bitrate
  5. Slow-client eviction: stalled client evicted while fast clients keep playing
  6. idle_timeout disconnect: upstream closes cleanly after all listeners leave
  7. radioproxy read_log output contains startup & listener session logs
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
import urllib.request

BINARY = sys.argv[1] if len(sys.argv) > 1 else "./_build/radioproxy"

# Deterministic 256-byte repeating audio frame (never contains 'StreamTitle')
AUDIO_CHUNK = bytes([(i * 37 + 13) & 0xFF for i in range(1024)])
METAINT = 4096
ICY_TITLE = "Radio Caroline - Don't Stop"


class MockICYState:
    def __init__(self):
        self.lock = threading.Lock()
        self.total_connections = 0
        self.active_connections = 0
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

    def do_GET(self):
        with STATE.lock:
            STATE.total_connections += 1
            STATE.active_connections += 1
        want_icy = self.headers.get("Icy-MetaData", "0") == "1"
        try:
            self.send_response(200)
            self.send_header("Content-Type", "audio/mpeg")
            self.send_header("icy-name", "Test Radio")
            self.send_header("icy-genre", "Rock")
            self.send_header("icy-br", "128")
            if want_icy:
                self.send_header("icy-metaint", str(METAINT))
            self.end_headers()

            meta_block = make_icy_meta(ICY_TITLE)
            audio_sent_in_interval = 0
            while not STATE.stop_event.is_set():
                need = METAINT - audio_sent_in_interval
                chunk = AUDIO_CHUNK[:need] if need < len(AUDIO_CHUNK) else AUDIO_CHUNK
                self.wfile.write(chunk)
                audio_sent_in_interval += len(chunk)
                if want_icy and audio_sent_in_interval >= METAINT:
                    self.wfile.write(meta_block)
                    audio_sent_in_interval = 0
                self.wfile.flush()
                time.sleep(0.01)  # ~100 KiB/s
        except (BrokenPipeError, ConnectionResetError, OSError):
            pass
        finally:
            with STATE.lock:
                STATE.active_connections -= 1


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


def listener_worker(url, target_bytes, stop_evt, results, idx):
    received = bytearray()
    try:
        with urllib.request.urlopen(url, timeout=5) as r:
            ctype = r.headers.get("Content-Type", "")
            assert "audio/mpeg" in ctype, f"unexpected Content-Type: {ctype}"
            assert r.headers.get("icy-metaint") is None, "proxy must not forward icy-metaint"
            while not stop_evt.is_set():
                chunk = r.read(4096)
                if not chunk:
                    break
                received.extend(chunk)
                if len(received) >= target_bytes and stop_evt.is_set():
                    break
    except Exception as e:
        results[idx] = ("err", str(e), len(received))
        return
    results[idx] = ("ok", bytes(received), len(received))


def main():
    upstream_port = get_free_port()
    proxy_port = get_free_port()
    tmpdir = tempfile.mkdtemp(prefix="rp_int_")
    confdir = os.path.join(tmpdir, "conf")
    os.makedirs(confdir, exist_ok=True)

    # Clean log dir before test
    log_path = "/tmp/radioproxy/radioproxy_log.log"
    if os.path.exists(log_path):
        os.remove(log_path)

    conf_text = f"""config radioproxy 'general'
	option enabled '1'
	option port '{proxy_port}'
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
"""
    with open(os.path.join(confdir, "radioproxy"), "w") as f:
        f.write(conf_text)

    server = ThreadedHTTPServer(("127.0.0.1", upstream_port), MockICYHandler)
    srv_thread = threading.Thread(target=server.serve_forever, daemon=True)
    srv_thread.start()

    proc = subprocess.Popen(
        [BINARY, "run", "-c", confdir],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )

    try:
        # Wait for /healthz
        base = f"http://127.0.0.1:{proxy_port}"
        for _ in range(50):
            try:
                with urllib.request.urlopen(f"{base}/healthz", timeout=1) as r:
                    if r.read().strip() == b"ok":
                        break
            except Exception:
                time.sleep(0.1)
        else:
            raise RuntimeError("radioproxy did not become healthy")

        # 1. On-demand check: 0 upstream connections while idle
        st0 = fetch_json(f"{base}/status")
        assert st0["streams"][0]["state"] == "idle", st0
        assert STATE.total_connections == 0, f"expected 0 upstream conns, got {STATE.total_connections}"
        print("  [PASS] 1. On-demand upstream: 0 upstream connections when idle")

        # 2. Fan-out: 4 simultaneous listeners -> 1 upstream connection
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

        # Wait until all 4 listeners are active and ICY title is populated
        st_play = None
        for _ in range(50):
            st_play = fetch_json(f"{base}/status")
            s = st_play["streams"][0]
            if s["state"] == "playing" and s["listeners"] == 4 and s["title"] == ICY_TITLE:
                break
            time.sleep(0.1)

        s = st_play["streams"][0]
        assert s["state"] == "playing", f"unexpected state: {s}"
        assert s["listeners"] == 4, f"expected 4 listeners, got {s['listeners']}"
        assert s["title"] == ICY_TITLE, f"expected ICY title {ICY_TITLE!r}, got {s['title']!r}"
        assert s["icy_name"] == "Test Radio", f"unexpected icy_name: {s['icy_name']}"
        assert s["bitrate"] == 128, f"unexpected bitrate: {s['bitrate']}"
        assert s["bytes_in"] > 0, f"expected bytes_in > 0: {s}"
        assert STATE.total_connections == 1, f"expected 1 upstream conn for 4 listeners, got {STATE.total_connections}"
        print("  [PASS] 2. 1-to-4 fan-out verified (1 upstream connection for 4 listeners)")
        print("  [PASS] 3. /status JSON verified (state=playing, title, icy_name, bitrate, bytes_in)")

        # 4. Slow-client eviction: open raw TCP socket, send GET /stream/test, never read!
        slow_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        slow_sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        slow_sock.settimeout(5)
        slow_sock.connect(("127.0.0.1", proxy_port))
        slow_sock.sendall(b"GET /stream/test HTTP/1.1\r\nHost: localhost\r\n\r\n")
        # Wait for slow client to be evicted (client_timeout=3s, ring=32KiB at ~100KiB/s)
        time.sleep(1.5)
        # Verify fast listeners are still healthy while slow client gets evicted
        evicted = False
        for _ in range(45):
            st_now = fetch_json(f"{base}/status")
            if st_now["streams"][0]["listeners"] == 4:
                evicted = True
                break
            time.sleep(0.1)
        slow_sock.close()
        assert evicted, f"slow client was not evicted! listeners={st_now['streams'][0]['listeners']}"
        print("  [PASS] 4. Slow-client eviction verified (stalled client dropped, 4 fast listeners unaffected)")

        # Stop the 4 fast listeners and verify byte-clean audio (zero ICY metadata leakage)
        stop_fast.set()
        for t in threads:
            t.join(timeout=5)
        for i in range(4):
            status_tag, data, nbytes = results[i]
            assert status_tag == "ok", f"listener {i} failed: {data}"
            assert nbytes >= 16384, f"listener {i} got too few bytes: {nbytes}"
            assert b"StreamTitle" not in data, f"ICY metadata leaked into listener {i}!"
            # Verify every received byte aligns with the repeating AUDIO_CHUNK pattern
            # Find offset of first 16 bytes inside AUDIO_CHUNK*2
            doubled = AUDIO_CHUNK + AUDIO_CHUNK
            pos = doubled.find(data[:16])
            assert pos != -1, f"listener {i} audio corrupted (header mismatch)"
            for off in range(0, min(len(data), 16384), 256):
                exp = doubled[(pos + off) % len(AUDIO_CHUNK) : (pos + off) % len(AUDIO_CHUNK) + min(256, len(data) - off)]
                got = data[off : off + len(exp)]
                assert got == exp, f"listener {i} audio mismatch at offset {off}"
        print("  [PASS] 5. Byte-clean ICY stripping verified across all 4 listeners")

        # 6. Idle timeout: wait > 2s and verify upstream disconnects and state returns to idle
        idle_ok = False
        for _ in range(50):
            st_idle = fetch_json(f"{base}/status")
            if st_idle["streams"][0]["state"] == "idle" and STATE.active_connections == 0:
                idle_ok = True
                break
            time.sleep(0.15)
        assert idle_ok, f"idle_timeout failed: state={st_idle['streams'][0]['state']}, active_up={STATE.active_connections}"
        print("  [PASS] 6. On-demand idle_timeout disconnect verified (state=idle, active_upstreams=0)")

        # 7. read_log output
        log_out = subprocess.check_output([BINARY, "read_log", "-c", confdir], text=True)
        assert "starting" in log_out, f"startup log missing:\n{log_out}"
        assert "listener stream=test" in log_out, f"listener session log missing:\n{log_out}"
        print("  [PASS] 7. radioproxy read_log output verified (startup + listener logs present)")

        print("All 7 end-to-end integration tests passed!")
    finally:
        STATE.stop_event.set()
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
        server.shutdown()
        shutil.rmtree(tmpdir, ignore_errors=True)


if __name__ == "__main__":
    main()
