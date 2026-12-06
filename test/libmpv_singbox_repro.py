#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later

"""Sing-Box (fake.json) reproduction harness for real libmpv-2.dll playback recovery.

Faithfully models the exact proxy/TUN failure modes observed in the user's
Sing-Box configuration (fake.json):
  1. selector switch with interrupt_exist_connections=true (abrupt TCP RST)
  2. urltest switch with interrupt_exist_connections=false (silent blackhole)
  3. egress IP change causing redirected CDN 403 -> early needs-reresolve signal
  4. Cloudflare 520/522 transient gateway errors with Rodel.Player stream-lavf-o
  5. host stream-network-changed notification forcing a fresh proxy TCP socket
"""

import array
import contextlib
import ctypes
import http.server
import json
from pathlib import Path
import select
import socket
import struct
import sys
import threading
import time
import urllib.parse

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
MPV_FORMAT_STRING = 1
MPV_FORMAT_NODE = 6
MPV_FORMAT_NODE_MAP = 8


class MpvNode(ctypes.Structure):
    pass


class MpvNodeList(ctypes.Structure):
    _fields_ = [
        ("num", ctypes.c_int),
        ("values", ctypes.POINTER(MpvNode)),
        ("keys", ctypes.POINTER(ctypes.c_char_p)),
    ]


class MpvNodeUnion(ctypes.Union):
    _fields_ = [
        ("string", ctypes.c_char_p),
        ("flag", ctypes.c_int),
        ("int64", ctypes.c_int64),
        ("double", ctypes.c_double),
        ("list", ctypes.POINTER(MpvNodeList)),
        ("ba", ctypes.c_void_p),
    ]


MpvNode._fields_ = [
    ("u", MpvNodeUnion),
    ("format", ctypes.c_int),
]


def get_property_node_map(mpv, handle, name):
    mpv.mpv_get_property.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_void_p]
    mpv.mpv_get_property.restype = ctypes.c_int
    mpv.mpv_free_node_contents.argtypes = [ctypes.POINTER(MpvNode)]
    mpv.mpv_free_node_contents.restype = None
    node = MpvNode()
    rc = mpv.mpv_get_property(handle, name.encode("utf-8"), MPV_FORMAT_NODE, ctypes.byref(node))
    if rc < 0:
        return None
    try:
        if node.format != MPV_FORMAT_NODE_MAP or not node.u.list:
            return None
        nl = node.u.list.contents
        out = {}
        for i in range(nl.num):
            k = nl.keys[i].decode("utf-8")
            v = nl.values[i]
            out[k] = v.u.string.decode("utf-8") if v.format == MPV_FORMAT_STRING and v.u.string else None
        return out
    finally:
        mpv.mpv_free_node_contents(ctypes.byref(node))


RODEL_STREAM_LAVF_O = (
    "reconnect=1,reconnect_on_network_error=1,reconnect_max_retries=5,"
    "reconnect_delay_total_max=15,"
    "reconnect_on_http_error=[429,502,503,504,520,521,522,523,524],"
    "respect_retry_after=1,reconnect_delay_max=30"
)

CASES = (
    ("curl", "selector-interrupt-rst"),
    ("lavf", "selector-interrupt-rst"),
    ("curl", "urltest-silent-blackhole"),
    ("lavf", "urltest-silent-blackhole"),
    ("curl", "egress-change-redirect-403"),
    ("lavf", "egress-change-redirect-403"),
    ("curl", "cloudflare-520-522"),
    ("lavf", "cloudflare-520-522"),
    ("curl", "stream-network-changed-proxy"),
    ("curl", "network-changed-breaks-blackhole"),
    ("curl", "network-changed-revives-error-eof"),
    ("lavf", "network-changed-revives-error-eof"),
    ("curl", "network-changed-revives-lavf-wav"),
    ("lavf", "network-changed-revives-lavf-wav"),
)


def make_pcm_media(num_samples=320000):
    samples = array.array("h", ((n * 7919) % 60001 - 30000 for n in range(num_samples)))
    if sys.byteorder != "little":
        samples.byteswap()
    return samples.tobytes()


def make_wav_media(num_samples=320000, sample_rate=8000):
    pcm = make_pcm_media(num_samples)
    data_size = len(pcm)
    header = struct.pack(
        "<4sI4s4sIHHIIHH4sI",
        b"RIFF",
        36 + data_size,
        b"WAVE",
        b"fmt ",
        16,
        1,
        1,
        sample_rate,
        sample_rate * 2,
        2,
        16,
        b"data",
        data_size,
    )
    return header + pcm


class MediaOriginHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass

    def _parse_range(self, total):
        hdr = self.headers.get("Range")
        if not hdr or not hdr.startswith("bytes="):
            return 0, total - 1, False
        spec = hdr[6:].split(",", 1)[0].strip()
        s, e = spec.split("-", 1)
        start = int(s) if s else 0
        end = int(e) if e else total - 1
        end = min(end, total - 1)
        return start, end, True

    def do_GET(self):
        srv = self.server
        mode = srv.mode
        media = srv.media
        total = len(media)
        start, end, ranged = self._parse_range(total)
        path = urllib.parse.urlsplit(self.path).path

        with srv.lock:
            srv.client_ports.append(self.client_address[1])
            if path.startswith("/origin/"):
                srv.origin_hits += 1
                ohit = srv.origin_hits
            else:
                srv.cdn_hits += 1
                chit = srv.cdn_hits
                if path.startswith("/cdn/fresh/"):
                    srv.fresh_hits += 1

        if mode == "egress-change-redirect-403" and path == "/origin/movie.pcm":
            token = "fresh" if srv.allow_fresh_token.is_set() else "old"
            self.send_response(302)
            self.send_header("Location", f"http://127.0.0.1:{srv.server_port}/cdn/{token}/movie.pcm")
            self.send_header("Content-Length", "0")
            self.send_header("Connection", "close")
            self.end_headers()
            self.close_connection = True
            return

        premature_cut = None
        if mode == "egress-change-redirect-403" and path == "/cdn/old/movie.pcm":
            if start >= 64000:
                self.send_response(403)
                self.send_header("Content-Length", "0")
                self.send_header("Connection", "close")
                self.end_headers()
                self.close_connection = True
                return
            # Deliver 64 KiB (4s of audio) under full Content-Length, then drop TCP
            # so both curl and lavf reconnect at byte 64000 and hit egress-bound 403.
            premature_cut = 64000 - start

        if mode == "cloudflare-520-522":
            if start > 0:
                with srv.lock:
                    if len(srv.cf_errors) == 0:
                        code = 520
                        srv.cf_errors.append(code)
                    elif len(srv.cf_errors) == 1:
                        code = 522
                        srv.cf_errors.append(code)
                    else:
                        code = None
                if code is not None:
                    self.send_response(code, "Cloudflare Edge Error")
                    self.send_header("Content-Length", "0")
                    self.send_header("Connection", "close")
                    self.end_headers()
                    self.close_connection = True
                    return
            elif len(srv.cf_errors) < 2:
                premature_cut = 65536

        if mode == "network-changed-revives-error-eof":
            if start >= 64000 and not srv.allow_revival.is_set():
                self.send_response(500, "Simulated Outage")
                self.send_header("Content-Length", "0")
                self.send_header("Connection", "close")
                self.end_headers()
                self.close_connection = True
                return
            if start >= 64000 and srv.allow_revival.is_set():
                with srv.lock:
                    srv.revival_hits += 1
            elif not srv.allow_revival.is_set():
                premature_cut = 64000 - start

        if mode == "network-changed-revives-lavf-wav":
            if start >= 64000 and not srv.allow_revival.is_set():
                # Reopen headers succeed (206), then body read aborts at 0 bytes:
                # leaves stream non-broken (!s->broken) with s->error != 0 and
                # exercises demux_lavf AVIO revival on stream-network-changed.
                premature_cut = 0
            elif start >= 64000 and srv.allow_revival.is_set():
                with srv.lock:
                    srv.revival_hits += 1
            elif not srv.allow_revival.is_set():
                premature_cut = 64000 - start

        if mode == "stream-network-changed-proxy":
            end = min(end, start + 65535)

        payload = media[start : end + 1]
        self.send_response(206 if ranged else 200)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Accept-Ranges", "bytes")
        if ranged:
            self.send_header("Content-Range", f"bytes {start}-{end}/{total}")
        self.send_header("Content-Length", str(len(payload)))
        self.send_header("Connection", "close" if premature_cut is not None else "keep-alive")
        self.end_headers()

        if premature_cut is not None:
            payload = payload[: max(0, premature_cut)]
            self.close_connection = True

        offset = 0
        chunk_size = 16384
        while offset < len(payload):
            try:
                self.wfile.write(payload[offset : offset + chunk_size])
                self.wfile.flush()
            except OSError:
                return
            offset += chunk_size


class MediaOriginServer(http.server.ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def handle_error(self, request, client_address):
        exc = sys.exc_info()[1]
        if isinstance(exc, (ConnectionResetError, ConnectionAbortedError, BrokenPipeError)):
            return
        super().handle_error(request, client_address)

    def __init__(self, mode):
        super().__init__(("127.0.0.1", 0), MediaOriginHandler)
        self.mode = mode
        self.media = (
            make_wav_media(320000)
            if mode == "network-changed-revives-lavf-wav"
            else make_pcm_media(320000)  # 20s @ 8000Hz mono s16le (640,000 bytes)
        )
        self.lock = threading.Lock()
        self.origin_hits = 0
        self.cdn_hits = 0
        self.fresh_hits = 0
        self.cf_errors = []
        self.client_ports = []
        self.allow_fresh_token = threading.Event()
        self.allow_revival = threading.Event()
        self.revival_hits = 0


class SingBoxMixedProxy:
    """Minimal loopback HTTP proxy modeling Sing-Box mixed-in selector/urltest behaviors.

    - mode == 'selector-interrupt-rst': after forwarding >= 96 KiB on the first
      client TCP connection, abruptly resets (SO_LINGER 1,0) that socket to
      reproduce interrupt_exist_connections=true, then serves all later sockets cleanly.
    - mode == 'urltest-silent-blackhole': after forwarding >= 96 KiB on the first
      client TCP connection, stops forwarding (silent zombie) without closing,
      reproducing interrupt_exist_connections=false on a dead node, while later
      connections route to the healthy node cleanly.
    - other modes: clean forwarding while recording distinct client ephemeral ports.
    """

    def __init__(self, origin_port, mode):
        self.origin_port = origin_port
        self.mode = mode
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(32)
        self.sock.settimeout(0.2)
        self.port = self.sock.getsockname()[1]
        self.stop_event = threading.Event()
        self.lock = threading.Lock()
        self.client_ports = []
        self.fault_injected = False
        self.zombie_sockets = []
        self.thread = threading.Thread(target=self._accept_loop, daemon=True)

    def start(self):
        self.thread.start()

    def close(self):
        self.stop_event.set()
        try:
            self.sock.close()
        except OSError:
            pass
        with self.lock:
            for s in self.zombie_sockets:
                try:
                    s.close()
                except OSError:
                    pass
            self.zombie_sockets.clear()
        self.thread.join(timeout=2)

    def _accept_loop(self):
        while not self.stop_event.is_set():
            try:
                client, addr = self.sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            with self.lock:
                self.client_ports.append(addr[1])
                conn_index = len(self.client_ports)
            t = threading.Thread(target=self._handle_conn, args=(client, conn_index), daemon=True)
            t.start()

    def _handle_conn(self, client, conn_index):
        upstream = None
        should_close_client = True
        try:
            upstream = socket.create_connection(("127.0.0.1", self.origin_port), timeout=5)
            client.setblocking(False)
            upstream.setblocking(False)
            forwarded_down = 0
            while not self.stop_event.is_set():
                r, _, _ = select.select([client, upstream], [], [], 0.2)
                if not r:
                    continue
                if client in r:
                    data = client.recv(32768)
                    if not data:
                        break
                    # Strip absolute proxy URL prefix in HTTP request line if present.
                    if data.startswith((b"GET http://", b"HEAD http://")):
                        line_end = data.find(b"\r\n")
                        if line_end > 0:
                            req_line = data[:line_end].decode("latin1")
                            parts = req_line.split(" ", 2)
                            if len(parts) == 3:
                                parsed = urllib.parse.urlsplit(parts[1])
                                rel = parsed.path or "/"
                                if parsed.query:
                                    rel += "?" + parsed.query
                                data = f"{parts[0]} {rel} {parts[2]}".encode("latin1") + data[line_end:]
                    upstream.sendall(data)
                if upstream in r:
                    data = upstream.recv(32768)
                    if not data:
                        break
                    client.sendall(data)
                    forwarded_down += len(data)
                    if conn_index == 1 and forwarded_down >= 98304:
                        with self.lock:
                            inject = not self.fault_injected
                            if inject:
                                self.fault_injected = True
                        if inject and self.mode == "selector-interrupt-rst":
                            client.setsockopt(
                                socket.SOL_SOCKET,
                                socket.SO_LINGER,
                                struct.pack("ii", 1, 0),
                            )
                            break
                        if inject and self.mode in ("urltest-silent-blackhole", "network-changed-breaks-blackhole"):
                            # Hold client socket open without sending anything until test ends.
                            with self.lock:
                                self.zombie_sockets.append(client)
                                self.zombie_sockets.append(upstream)
                            should_close_client = False
                            return
        except OSError:
            pass
        finally:
            if should_close_client:
                try:
                    client.close()
                except OSError:
                    pass
                if upstream is not None:
                    try:
                        upstream.close()
                    except OSError:
                        pass


def run_case(mpv, backend, mode):
    origin = MediaOriginServer(mode)
    origin_thread = threading.Thread(target=origin.serve_forever, daemon=True)
    origin_thread.start()
    proxy = SingBoxMixedProxy(origin.server_port, mode)
    proxy.start()
    try:
        with contextlib.ExitStack() as stack:
            opts = {
                "vo": "null",
                "ao": "null",
                "ao-null-untimed": "yes",
                "pause": "no",
                "demuxer": "rawaudio",
                "demuxer-rawaudio-format": "s16le",
                "demuxer-rawaudio-channels": "mono",
                "demuxer-rawaudio-rate": "8000",
                "network-timeout": "2",
                "http-proxy": f"http://127.0.0.1:{proxy.port}",
                "curl-enabled": "yes" if backend == "curl" else "no",
                "curl-http-keepalive": "yes",
                "stream-lavf-o": RODEL_STREAM_LAVF_O,
                "demuxer-readahead-secs": "20",
                "demuxer-max-bytes": "4MiB",
                "stream-buffer-size": "32KiB",
                "cache": "yes",
                "keep-open": "no",
            }
            if mode == "egress-change-redirect-403":
                opts["ao-null-untimed"] = "no"
                opts["demuxer-readahead-secs"] = "4"
                opts["keep-open"] = "yes"
            if mode == "stream-network-changed-proxy":
                opts["ao-null-untimed"] = "no"
                opts["cache"] = "no"
                opts["demuxer-readahead-secs"] = "0"
                opts["curl-max-request-size"] = "65536"
                opts["pause"] = "yes"
            if mode == "network-changed-breaks-blackhole":
                # Long timeout proves stream-network-changed actively interrupts
                # the blackholed TCP transfer instead of waiting 15s for timeout.
                opts["network-timeout"] = "15"
            if mode == "network-changed-revives-error-eof":
                # Pause so the demuxer reaches error-EOF cleanly, then revive
                # strictly via stream-network-changed without issuing any seek.
                opts["pause"] = "yes"
            if mode == "network-changed-revives-lavf-wav":
                # Remove raw demuxer override so mpv uses demux_lavf (WAV container).
                opts.pop("demuxer", None)
                opts.pop("demuxer-rawaudio-format", None)
                opts.pop("demuxer-rawaudio-channels", None)
                opts.pop("demuxer-rawaudio-rate", None)
                opts["pause"] = "yes"
            case_started = time.monotonic()

            h = create_client(stack, mpv, opts)
            lavf_map = get_property_node_map(mpv, h, "stream-lavf-o")
            assert lavf_map is not None, f"{backend}/{mode}: failed to read stream-lavf-o node map"
            assert lavf_map.get("reconnect_on_http_error") == "429,502,503,504,520,521,522,523,524", (
                f"{backend}/{mode}: stream-lavf-o truncated reconnect_on_http_error: {lavf_map}"
            )
            assert lavf_map.get("respect_retry_after") == "1", (
                f"{backend}/{mode}: stream-lavf-o lost respect_retry_after: {lavf_map}"
            )
            if mode == "egress-change-redirect-403":
                path = "/origin/movie.pcm"
            elif mode == "network-changed-revives-lavf-wav":
                path = "/movie.wav"
            else:
                path = "/movie.pcm"
            url = f"http://127.0.0.1:{origin.server_port}{path}"
            run_command(mpv, h, "loadfile", url, "replace")

            deadline = time.monotonic() + 25.0
            saw_end_eof = False
            saw_early_403 = False
            sent_net_changed = False
            ports_before_change = None
            loaded = False

            while time.monotonic() < deadline:
                ev = mpv.mpv_wait_event(h, 0.1).contents
                if ev.event_id == FILE_LOADED:
                    loaded = True
                elif ev.event_id == EVENT_END_FILE:
                    ef = ctypes.cast(ev.data, ctypes.POINTER(EndFile)).contents
                    if ef.reason == EOF:
                        saw_end_eof = True
                        break
                    if ef.reason == ERROR:
                        raise AssertionError(f"Unexpected END_FILE ERROR={ef.error} in {backend}/{mode}")
                if mode == "egress-change-redirect-403":
                    raw = get_property(mpv, h, "demuxer-cache-state")
                    if raw:
                        state = json.loads(raw)
                        if (
                            state.get("network-requires-reresolve") is True
                            and state.get("network-http-status") == 403
                            and state.get("network-redirected") is True
                        ):
                            saw_early_403 = True
                            break
                if mode == "stream-network-changed-proxy" and loaded and not sent_net_changed:
                    with proxy.lock:
                        if len(proxy.client_ports) >= 1:
                            ports_before_change = set(proxy.client_ports)
                    if ports_before_change:
                        run_command(mpv, h, "stream-network-changed")
                        run_command(mpv, h, "seek", "12", "absolute+exact")
                        sent_net_changed = True
                if mode == "stream-network-changed-proxy" and sent_net_changed:
                    with proxy.lock:
                        if len(set(proxy.client_ports) - ports_before_change) >= 1:
                            break
                if mode == "network-changed-breaks-blackhole" and proxy.fault_injected and not sent_net_changed:
                    time.sleep(0.25)
                    run_command(mpv, h, "stream-network-changed")
                    sent_net_changed = True
                if mode in ("network-changed-revives-error-eof", "network-changed-revives-lavf-wav") and not sent_net_changed:
                    raw = get_property(mpv, h, "demuxer-cache-state")
                    if raw:
                        state = json.loads(raw)
                        if (
                            state.get("eof") is True
                            and state.get("stream-error") is True
                            and state.get("network-recovery-state") == "exhausted"
                        ):
                            origin.allow_revival.set()
                            run_command(mpv, h, "stream-network-changed")
                            run_command(mpv, h, "set", "pause", "no")
                            sent_net_changed = True

            if mode == "egress-change-redirect-403":
                assert saw_early_403, f"{backend}/{mode}: expected early needs-reresolve 403 in demuxer-cache-state"
                # Verify host-driven re-resolve against the fresh token recovers playback cleanly!
                origin.allow_fresh_token.set()
                run_command(mpv, h, "loadfile", url, "replace")
                re_deadline = time.monotonic() + 10.0
                reloaded = False
                while time.monotonic() < re_deadline:
                    ev = mpv.mpv_wait_event(h, 0.1).contents
                    if ev.event_id == FILE_LOADED:
                        reloaded = True
                        break
                assert reloaded, f"{backend}/{mode}: re-resolved playback failed to load"
                with origin.lock:
                    assert origin.fresh_hits >= 1, f"{backend}/{mode}: expected playback from /cdn/fresh/"
            elif mode == "stream-network-changed-proxy":
                with proxy.lock:
                    distinct = set(proxy.client_ports)
                assert sent_net_changed and len(distinct) >= 2, (
                    f"{backend}/{mode}: expected fresh proxy TCP port after stream-network-changed, got {proxy.client_ports}"
                )
            else:
                assert saw_end_eof, f"{backend}/{mode}: expected full EOF recovery after Sing-Box fault"
                if mode in ("selector-interrupt-rst", "urltest-silent-blackhole", "network-changed-breaks-blackhole"):
                    assert proxy.fault_injected, f"{backend}/{mode}: proxy fault was not triggered"
                    with proxy.lock:
                        assert len(set(proxy.client_ports)) >= 2, (
                            f"{backend}/{mode}: expected reconnect on fresh TCP port, got {proxy.client_ports}"
                        )
                if mode == "network-changed-breaks-blackhole":
                    assert sent_net_changed, "network-changed command was not sent during blackhole"
                    elapsed = time.monotonic() - case_started
                    assert elapsed < 6.0, f"stream-network-changed took too long ({elapsed:.2f}s) to break blackhole"
                if mode in ("network-changed-revives-error-eof", "network-changed-revives-lavf-wav"):
                    assert sent_net_changed, f"{backend}/{mode}: stream never reached exhausted error-EOF"
                    with origin.lock:
                        assert origin.revival_hits >= 1, (
                            f"{backend}/{mode}: expected revival read after stream-network-changed"
                        )
                if mode == "cloudflare-520-522":
                    with origin.lock:
                        assert origin.cf_errors == [520, 522], (
                            f"{backend}/{mode}: expected retries past 520 & 522, cf_errors={origin.cf_errors}"
                        )
    finally:
        proxy.close()
        origin.shutdown()
        origin.server_close()


def main():
    dll = sys.argv[1]
    with contextlib.ExitStack() as stack:
        mpv = load_libmpv(stack, dll)
        for backend, mode in CASES:
            t0 = time.monotonic()
            run_case(mpv, backend, mode)
            dt = time.monotonic() - t0
            print(f"PASS {backend:4s} {mode} ({dt:.2f}s)", flush=True)
        print(f"ALL {len(CASES)}/{len(CASES)} SING-BOX REPRO CASES PASSED", flush=True)


if __name__ == "__main__":
    main()

