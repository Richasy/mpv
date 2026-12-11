#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later

"""Deterministic loopback regressions for multi-attempt reopen, TLS-35 recovery,
early demuxer-cache-state error exposure, broken-stream seek revival,
cache-only seek error preservation, and stream-network-changed fresh sockets."""

import array
import contextlib
import ctypes
import http.server
import json
from pathlib import Path
import re
import socket
import subprocess
import sys
import tempfile
import threading
import time

sys.dont_write_bytecode = True

from libmpv_network_cursors import (
    EndFile,
    EVENT_END_FILE,
    EVENT_LOG_MESSAGE,
    EVENT_PLAYBACK_RESTART,
    LogMessage,
    create_client,
    get_property,
    load_libmpv,
    run_command,
)

FILE_LOADED = 8
EOF = 0
ERROR = 4
CASES = (
    ("curl", "multi-reopen-transient"),
    ("lavf", "multi-reopen-transient"),
    ("curl", "curl-tls35-recovery"),
    ("curl", "early-403-cache-signal"),
    ("lavf", "early-403-cache-signal"),
    ("curl", "broken-seek-revival"),
    ("lavf", "broken-seek-revival"),
    ("curl", "cache-seek-preserves-error"),
    ("curl", "network-changed-fresh-connect"),
    ("curl", "curl-silent-stall-recovery"),
    ("curl", "curl-trickle-stall-recovery"),
    ("curl", "curl-continuation-header-stall-recovery"),
    ("curl", "curl-backpressure-resets-retry-deadline"),
    ("curl", "curl-paused-no-false-stall"),
)


def make_pcm_media(num_samples=480000):
    samples = array.array("h", ((n * 7919) % 60001 - 30000 for n in range(num_samples)))
    if sys.byteorder != "little":
        samples.byteswap()
    return samples.tobytes()


class BadTlsServer:
    """Accepts TCP connections and immediately writes non-TLS bytes so libcurl
    reports CURLE_SSL_CONNECT_ERROR (35)."""

    def __init__(self):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(16)
        self.sock.settimeout(0.2)
        self.port = self.sock.getsockname()[1]
        self.stop_event = threading.Event()
        self.hits = 0
        self.thread = threading.Thread(target=self._serve, daemon=True)

    def start(self):
        self.thread.start()

    def _serve(self):
        while not self.stop_event.is_set():
            try:
                conn, _ = self.sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            self.hits += 1
            try:
                conn.settimeout(0.5)
                try:
                    conn.recv(512)
                except OSError:
                    pass
                conn.sendall(b"HTTP/1.1 400 Bad TLS\r\n\r\n")
            except OSError:
                pass
            finally:
                conn.close()

    def close(self):
        self.stop_event.set()
        self.sock.close()
        self.thread.join(timeout=2)


class ResilienceServer(http.server.ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, mode, bad_tls_port=None):
        super().__init__(("127.0.0.1", 0), ResilienceHandler)
        self.mode = mode
        self.bad_tls_port = bad_tls_port
        self.media = make_pcm_media(480000)  # 30s at 8000Hz mono s16le (960,000 bytes)
        self.lock = threading.Lock()
        self.origin_hits = 0
        self.cdn_hits = 0
        self.client_ports = []
        self.allow_recovery = threading.Event()
        self.first_chunk_sent = threading.Event()
        self.stop_stalls = threading.Event()


class ResilienceHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def handle(self):
        try:
            super().handle()
        except (ConnectionResetError, ConnectionAbortedError, BrokenPipeError):
            pass

    def do_GET(self):
        srv = self.server
        mode = srv.mode
        peer_port = self.client_address[1]

        if self.path == "/origin":
            with srv.lock:
                srv.origin_hits += 1
                hit = srv.origin_hits
            if mode == "multi-reopen-transient":
                # Hit 1 redirects to /cdn-drop; hits 2 & 3 fail with transient 520;
                # hit 4 redirects to /cdn-good.
                if hit == 1:
                    self._redirect("/cdn-drop")
                    return
                if hit in (2, 3):
                    self._empty_status(520)
                    return
                self._redirect("/cdn-good")
                return
            if mode == "curl-tls35-recovery":
                # Hit 1 redirects to /cdn-drop; hits 2 & 3 redirect to bad TLS port
                # (CURLE_SSL_CONNECT_ERROR=35); hit 4 redirects to /cdn-good.
                if hit == 1:
                    self._redirect("/cdn-drop")
                    return
                if hit in (2, 3):
                    self._redirect(f"https://127.0.0.1:{srv.bad_tls_port}/tls-fail")
                    return
                self._redirect("/cdn-good")
                return
            if mode in ("early-403-cache-signal", "cache-seek-preserves-error"):
                if hit == 1:
                    self._redirect("/cdn-drop")
                    return
                self._empty_status(403)
                return
            if mode == "broken-seek-revival":
                if hit == 1:
                    self._redirect("/cdn-drop")
                    return
                if not srv.allow_recovery.is_set():
                    self._empty_status(403)
                    return
                self._redirect("/cdn-good")
                return

        with srv.lock:
            srv.cdn_hits += 1
            cdn_hit = srv.cdn_hits
            srv.client_ports.append(peer_port)

        media = srv.media
        start = 0
        end = len(media) - 1
        range_header = self.headers.get("Range")
        if range_header:
            match = re.fullmatch(r"bytes=(\d+)-(\d*)", range_header)
            if not match:
                self._empty_status(416)
                return
            start = int(match[1])
            if match[2]:
                end = min(end, int(match[2]))
        if start > end:
            self._empty_status(416)
            return

        if self.path == "/stall-cont-headers" and cdn_hit == 2:
            # Known-seekable continuation request accepted on TCP but never sends headers.
            deadline = time.monotonic() + 25.0
            while not srv.stop_stalls.is_set() and time.monotonic() < deadline:
                srv.stop_stalls.wait(0.1)
            self.close_connection = True
            return

        keep_alive = mode in (
            "network-changed-fresh-connect",
            "curl-silent-stall-recovery",
            "curl-trickle-stall-recovery",
            "curl-continuation-header-stall-recovery",
            "curl-backpressure-resets-retry-deadline",
        )
        self.send_response(206 if range_header else 200)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Content-Length", str(end - start + 1))
        self.send_header("Connection", "keep-alive" if keep_alive else "close")
        if range_header:
            self.send_header("Content-Range", f"bytes {start}-{end}/{len(media)}")
        self.end_headers()
        self.close_connection = not keep_alive

        if self.path == "/cdn-drop":
            # Deliver 128 KiB (~8s of audio) then abruptly sever TCP so the
            # client sees a premature drop (curl 56 / lavf EIO) while having
            # plenty of cached audio to keep playing.
            chunk = media[start:min(end + 1, start + 131072)]
            self.wfile.write(chunk)
            self.wfile.flush()
            self.close_connection = True
            return

        if self.path == "/stall-backpressure-twice" and cdn_hit in (1, 2):
            # Hit 1 stalls after 64 KiB; hit 2 bursts 256 KiB into a 32 KiB
            # ring buffer while real-time playback drains at 64 KiB/s (~4s,
            # past network-timeout=3s), forcing multiple backpressure pauses
            # before stalling silently a second time.
            chunk_len = 65536 if cdn_hit == 1 else 262144
            pos = min(end + 1, start + chunk_len)
            self.wfile.write(media[start:pos])
            self.wfile.flush()
            deadline = time.monotonic() + 25.0
            try:
                while not srv.stop_stalls.is_set() and time.monotonic() < deadline:
                    srv.stop_stalls.wait(0.1)
            except (ConnectionResetError, ConnectionAbortedError, BrokenPipeError, OSError):
                pass
            self.close_connection = True
            return

        if self.path in ("/stall-silent", "/stall-trickle") and cdn_hit == 1:
            # First request delivers an initial healthy chunk then either hangs
            # with zero bytes or drips below curl-stall-min-speed while keeping
            # the TCP socket open.
            pos = min(end + 1, start + 131072)
            self.wfile.write(media[start:pos])
            self.wfile.flush()
            srv.first_chunk_sent.set()
            deadline = time.monotonic() + 25.0
            try:
                while not srv.stop_stalls.is_set() and time.monotonic() < deadline:
                    if self.path == "/stall-trickle" and pos <= end:
                        nxt = min(end + 1, pos + 256)
                        self.wfile.write(media[pos:nxt])
                        self.wfile.flush()
                        pos = nxt
                        srv.stop_stalls.wait(0.35)
                    else:
                        srv.stop_stalls.wait(0.1)
            except (ConnectionResetError, ConnectionAbortedError, BrokenPipeError, OSError):
                pass
            self.close_connection = True
            return

        payload = media[start:end + 1]
        self.wfile.write(payload)
        self.wfile.flush()
        srv.first_chunk_sent.set()

    def _redirect(self, location):
        self.send_response(302)
        self.send_header("Location", location)
        self.send_header("Content-Length", "0")
        self.send_header("Connection", "close")
        self.end_headers()
        self.close_connection = True

    def _empty_status(self, code):
        self.send_response(code)
        self.send_header("Content-Length", "0")
        self.send_header("Connection", "close")
        self.end_headers()
        self.close_connection = True


def get_cache_state(mpv, client):
    raw = get_property(mpv, client, "demuxer-cache-state")
    if not raw:
        return {}
    return json.loads(raw)


def run_case(library, backend, mode):
    bad_tls = BadTlsServer() if mode == "curl-tls35-recovery" else None
    if bad_tls:
        bad_tls.start()
    server = ResilienceServer(mode, bad_tls.port if bad_tls else None)
    worker = threading.Thread(target=server.serve_forever, daemon=True)
    worker.start()

    try:
        with contextlib.ExitStack() as stack, \
                tempfile.TemporaryDirectory(prefix="mpv-resilience-") as tmp:
            mpv = load_libmpv(stack, library)
            pcm_path = str(Path(tmp, "out.pcm"))
            options = {
                "ao": "null",
                "keep-open": "no",
                "sid": "no",
                "demuxer": "rawaudio",
                "demuxer-rawaudio-rate": "8000",
                "demuxer-rawaudio-channels": "mono",
                "demuxer-rawaudio-format": "s16le",
                "stream-buffer-size": "4KiB",
                "stream-lru-cache": "0",
                "network-timeout": "15",
                "curl-enabled": "yes" if backend == "curl" else "no",
                "curl-max-retries": "0" if mode in (
                    "multi-reopen-transient", "curl-tls35-recovery",
                    "early-403-cache-signal", "broken-seek-revival",
                    "cache-seek-preserves-error") else "2",
                "stream-lavf-o": "reconnect=0,reconnect_on_network_error=0",
            }
            if mode in ("multi-reopen-transient", "curl-tls35-recovery"):
                options.update({
                    "ao": "pcm",
                    "ao-pcm-file": pcm_path,
                    "ao-pcm-waveheader": "no",
                    "audio-samplerate": "8000",
                    "audio-channels": "mono",
                    "audio-format": "s16",
                    "cache": "no",
                    "demuxer-readahead-secs": "0",
                })
            elif mode in ("early-403-cache-signal", "cache-seek-preserves-error"):
                options.update({
                    "cache": "yes",
                    "demuxer-readahead-secs": "30",
                    "demuxer-max-bytes": "4MiB",
                    "demuxer-max-back-bytes": "4MiB",
                    "pause": "no",
                })
            elif mode == "broken-seek-revival":
                options.update({
                    "ao-null-untimed": "yes",
                    "cache": "yes",
                    "demuxer-readahead-secs": "30",
                    "demuxer-max-bytes": "4MiB",
                    "pause": "yes",
                })
            elif mode == "network-changed-fresh-connect":
                options.update({
                    "cache": "no",
                    "demuxer-readahead-secs": "0",
                    "curl-http-keepalive": "yes",
                    "curl-max-request-size": "65536",
                    "pause": "yes",
                })
            elif mode in ("curl-silent-stall-recovery", "curl-trickle-stall-recovery"):
                options.update({
                    "ao": "pcm",
                    "ao-pcm-file": pcm_path,
                    "ao-pcm-waveheader": "no",
                    "audio-samplerate": "8000",
                    "audio-channels": "mono",
                    "audio-format": "s16",
                    "cache": "no",
                    "demuxer-readahead-secs": "0",
                    "network-timeout": "20",
                    "curl-http-keepalive": "yes",
                    "curl-stall-timeout": "1.5",
                    "curl-stall-min-speed": "4096",
                    "curl-max-retries": "2",
                })
            elif mode == "curl-continuation-header-stall-recovery":
                options.update({
                    "ao": "pcm",
                    "ao-pcm-file": pcm_path,
                    "ao-pcm-waveheader": "no",
                    "audio-samplerate": "8000",
                    "audio-channels": "mono",
                    "audio-format": "s16",
                    "cache": "no",
                    "demuxer-readahead-secs": "0",
                    "network-timeout": "20",
                    "curl-http-keepalive": "yes",
                    "curl-max-request-size": "131072",
                    "curl-stall-timeout": "1.5",
                    "curl-stall-min-speed": "4096",
                    "curl-max-retries": "2",
                })
            elif mode == "curl-backpressure-resets-retry-deadline":
                options.update({
                    "ao": "null",
                    "demuxer-rawaudio-rate": "32000",
                    "cache": "no",
                    "demuxer-readahead-secs": "0",
                    "network-timeout": "3",
                    "curl-http-keepalive": "yes",
                    "curl-buffer-size": "32KiB",
                    "curl-stall-timeout": "1.0",
                    "curl-stall-min-speed": "4096",
                    "curl-max-retries": "2",
                })
            elif mode == "curl-paused-no-false-stall":
                options.update({
                    "ao": "pcm",
                    "ao-pcm-file": pcm_path,
                    "ao-pcm-waveheader": "no",
                    "audio-samplerate": "8000",
                    "audio-channels": "mono",
                    "audio-format": "s16",
                    "cache": "no",
                    "demuxer-readahead-secs": "0",
                    "curl-buffer-size": "32KiB",
                    "curl-stall-timeout": "1.0",
                    "curl-stall-min-speed": "4096",
                    "pause": "yes",
                })

            client = create_client(stack, mpv, options)
            log_level = b"trace" if mode == "curl-backpressure-resets-retry-deadline" else b"v"
            if mpv.mpv_request_log_messages(client, log_level) < 0:
                raise RuntimeError("Failed to request verbose logs")
            lines = []
            ends = []
            loaded = [False]

            def pump(timeout, predicate):
                deadline = time.monotonic() + timeout
                while time.monotonic() < deadline:
                    ev = mpv.mpv_wait_event(client, 0.05).contents
                    if ev.event_id == EVENT_LOG_MESSAGE:
                        msg = ctypes.cast(ev.data, ctypes.POINTER(LogMessage)).contents
                        lines.append(msg.text.decode("utf-8", errors="replace").rstrip())
                    elif ev.event_id == EVENT_END_FILE:
                        ef = ctypes.cast(ev.data, ctypes.POINTER(EndFile)).contents
                        ends.append((ef.reason, ef.error))
                    elif ev.event_id == FILE_LOADED:
                        loaded[0] = True
                    if predicate():
                        return True
                return False

            path = {
                "network-changed-fresh-connect": "/media",
                "curl-silent-stall-recovery": "/stall-silent",
                "curl-trickle-stall-recovery": "/stall-trickle",
                "curl-continuation-header-stall-recovery": "/stall-cont-headers",
                "curl-backpressure-resets-retry-deadline": "/stall-backpressure-twice",
                "curl-paused-no-false-stall": "/media",
            }.get(mode, "/origin")
            started_at = time.monotonic()
            run_command(mpv, client, "loadfile",
                        f"http://127.0.0.1:{server.server_port}{path}")

            if mode in ("multi-reopen-transient", "curl-tls35-recovery"):
                ok = pump(15, lambda: bool(ends))
                if not ok or ends[-1][0] != EOF:
                    raise RuntimeError(
                        f"{backend}/{mode} did not recover to clean EOF: ends={ends}\n"
                        + "\n".join(lines[-25:]))
                pcm = Path(pcm_path).read_bytes()
                if pcm != server.media:
                    raise RuntimeError(
                        f"{backend}/{mode} PCM mismatch: got {len(pcm)} expected {len(server.media)}")
                if mode == "curl-tls35-recovery":
                    if bad_tls.hits < 2:
                        raise RuntimeError(f"Expected >=2 TLS-35 hits, got {bad_tls.hits}")
                    if not any("curl_result=35 " in l for l in lines):
                        raise RuntimeError("Expected curl_result=35 in curl logs")
                if server.origin_hits < 4:
                    raise RuntimeError(
                        f"Expected 4 origin hits (initial + 3 reopen attempts), got {server.origin_hits}")

            elif mode == "early-403-cache-signal":
                ok = pump(8, lambda: get_cache_state(mpv, client).get("stream-error") is True)
                state = get_cache_state(mpv, client)
                if not ok:
                    raise RuntimeError(f"stream-error never surfaced early: state={state}\n"
                                       + "\n".join(lines[-25:]))
                if ends:
                    raise RuntimeError(f"Playback ended before early cache signal: ends={ends}")
                if state.get("network-recovery-state") != "needs-reresolve":
                    raise RuntimeError(f"Expected needs-reresolve, got: {state}")
                if state.get("network-http-status") != 403:
                    raise RuntimeError(f"Expected http-status=403, got: {state}")
                if state.get("network-requires-reresolve") is not True:
                    raise RuntimeError(f"Expected requires-reresolve=True, got: {state}")
                if server.origin_hits > 2:
                    raise RuntimeError(f"Origin 403 was hammered: origin_hits={server.origin_hits}")

            elif mode == "cache-seek-preserves-error":
                ok = pump(8, lambda: get_cache_state(mpv, client).get("stream-error") is True)
                if not ok:
                    raise RuntimeError("Initial stream-error never surfaced")
                # Seek inside already-cached [0..8s] region.
                run_command(mpv, client, "seek", "1", "absolute+exact")
                pump(1.0, lambda: False)
                state = get_cache_state(mpv, client)
                if state.get("stream-error") is not True:
                    raise RuntimeError(f"Cache-only seek wiped stream-error: {state}")

            elif mode == "broken-seek-revival":
                ok = pump(8, lambda: any("reopen failed; marking stream broken" in l for l in lines))
                if not ok:
                    raise RuntimeError("Stream was not marked broken\n" + "\n".join(lines[-25:]))
                # Now allow recovery on the server and issue a timeline seek outside cache.
                server.allow_recovery.set()
                run_command(mpv, client, "seek", "20", "absolute+exact")
                run_command(mpv, client, "set", "pause", "no")
                ok = pump(12, lambda: bool(ends))
                if not ok or ends[-1][0] != EOF:
                    raise RuntimeError(
                        f"Broken stream failed to revive on user seek: ends={ends}\n"
                        + "\n".join(lines[-25:]))

            elif mode == "network-changed-fresh-connect":
                ok = pump(5, lambda: loaded[0] and server.cdn_hits >= 1)
                if not ok:
                    raise RuntimeError("First chunk never arrived")
                first_port = server.client_ports[0]
                run_command(mpv, client, "stream-network-changed")
                # Seek forward so a new HTTP request is issued after network change.
                run_command(mpv, client, "seek", "15", "absolute+exact")
                before_seek_hits = server.cdn_hits
                ok = pump(5, lambda: server.cdn_hits > before_seek_hits)
                if not ok:
                    raise RuntimeError("Post-network-changed request never arrived")
                second_port = server.client_ports[-1]
                if second_port == first_port:
                    raise RuntimeError(
                        f"Expected fresh TCP socket after stream-network-changed, "
                        f"reused port {first_port}: ports={server.client_ports}")
                restart_lines = [
                    l for l in lines
                    if "network changed; restarting active HTTP transfer" in l
                ]
                if len(restart_lines) > 1:
                    raise RuntimeError(
                        f"Expected at most one forced restart per stream-network-changed, "
                        f"got {len(restart_lines)}:\n" + "\n".join(restart_lines))

            elif mode in (
                "curl-silent-stall-recovery",
                "curl-trickle-stall-recovery",
                "curl-continuation-header-stall-recovery",
                "curl-backpressure-resets-retry-deadline",
            ):
                ok = pump(25, lambda: bool(ends))
                elapsed = time.monotonic() - started_at
                if not ok or ends[-1][0] != EOF:
                    raise RuntimeError(
                        f"{backend}/{mode} did not recover to clean EOF in {elapsed:.1f}s: ends={ends}\n"
                        + "\n".join(lines[-30:]))
                if mode != "curl-backpressure-resets-retry-deadline":
                    if elapsed >= 18.0:
                        raise RuntimeError(f"{backend}/{mode} took too long ({elapsed:.1f}s)")
                    pcm = Path(pcm_path).read_bytes()
                    if pcm != server.media:
                        raise RuntimeError(
                            f"{backend}/{mode} PCM mismatch: got {len(pcm)} expected {len(server.media)}")
                stall_lines = [l for l in lines if "HTTP transfer stalled" in l]
                if mode == "curl-backpressure-resets-retry-deadline":
                    if not any("pausing curl transfer, buffer full" in l for l in lines):
                        raise RuntimeError("Backpressure pause never occurred during healthy delivery:\n"
                                           + "\n".join(lines[-30:]))
                    if len(stall_lines) < 2:
                        raise RuntimeError(f"Expected >=2 stall recoveries, got {len(stall_lines)}:\n"
                                           + "\n".join(lines[-30:]))
                    if any("transfer failed" in l or "reopening source" in l for l in lines):
                        raise RuntimeError("Second stall fell through retry_deadline instead of curling fresh retry:\n"
                                           + "\n".join(lines[-30:]))
                else:
                    if not stall_lines:
                        raise RuntimeError("Expected 'HTTP transfer stalled' warning in curl logs\n"
                                           + "\n".join(lines[-25:]))
                if server.cdn_hits < 2 or len(set(server.client_ports)) < 2:
                    raise RuntimeError(
                        f"Expected fresh reconnect after stall: hits={server.cdn_hits} ports={server.client_ports}")
                if not any("curl_request headers " in l and "retry=1 " in l and "new_connections=1 " in l for l in lines):
                    raise RuntimeError("Expected fresh TCP connection (new_connections=1) on stall retry:\n"
                                       + "\n".join(lines[-25:]))

            elif mode == "curl-paused-no-false-stall":
                ok = pump(5, lambda: loaded[0] and server.cdn_hits >= 1)
                if not ok:
                    raise RuntimeError("Initial paused load did not settle")
                pump(2.4, lambda: False)
                if any("HTTP transfer stalled" in l for l in lines):
                    raise RuntimeError("Paused backpressure transfer falsely triggered stall recovery:\n"
                                       + "\n".join(lines[-25:]))
                if server.cdn_hits != 1:
                    raise RuntimeError(f"Expected 1 request while paused, got {server.cdn_hits}")
                run_command(mpv, client, "set", "pause", "no")
                ok = pump(10, lambda: bool(ends))
                if not ok or ends[-1][0] != EOF:
                    raise RuntimeError(f"Unpaused playback failed to reach EOF: ends={ends}")
                pcm = Path(pcm_path).read_bytes()
                if pcm != server.media:
                    raise RuntimeError(
                        f"Paused-then-resumed PCM mismatch: got {len(pcm)} expected {len(server.media)}")

            run_command(mpv, client, "stop")
            print(json.dumps({
                "backend": backend,
                "case": mode,
                "result": "PASS",
                "originHits": server.origin_hits,
                "cdnHits": server.cdn_hits,
            }), flush=True)
    finally:
        server.stop_stalls.set()
        server.shutdown()
        worker.join(timeout=3)
        server.server_close()
        if bad_tls:
            bad_tls.close()


if __name__ == "__main__":
    if len(sys.argv) == 5 and sys.argv[1] == "--child":
        run_case(sys.argv[2], sys.argv[3], sys.argv[4])
    elif len(sys.argv) == 2:
        for backend, mode in CASES:
            proc = subprocess.run(
                [sys.executable, "-B", __file__, "--child", sys.argv[1], backend, mode],
                capture_output=True, text=True, timeout=30)
            sys.stdout.write(proc.stdout)
            sys.stdout.flush()
            if proc.returncode != 0:
                sys.stderr.write(proc.stderr)
                raise SystemExit(proc.returncode)
    else:
        raise SystemExit("usage: libmpv_network_resilience.py <libmpv library>")
