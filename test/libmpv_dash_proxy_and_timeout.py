#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Explicit http-proxy (HTTPS CONNECT) and curl-initial-timeout tests for typed DASH."""
import argparse
import contextlib
import ctypes
import http.server
import importlib.util
import os
from pathlib import Path
import re
import select
import shutil
import socket
import socketserver
import ssl
import tempfile
import threading
import time

spec = importlib.util.spec_from_file_location(
    "dash_fixture", Path(__file__).with_name("libmpv_dash_source.py"))
fixture = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fixture)

PROXY_SECRET = "secret-dash-proxy-token-2026"
MPV_ERROR_INVALID_PARAMETER = -4


class TlsMediaServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def handle_error(self, request, client_address):
        pass

    def __init__(self, tracks, certificates):
        super().__init__(("127.0.0.1", 0), TlsMediaHandler)
        self.tracks = tracks
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(*map(str, certificates["server"]))
        self.socket = ctx.wrap_socket(self.socket, server_side=True)
        self.lock = threading.Lock()
        self.requests = []
        self.deny_role = None
        self.deny_code = 0


class TlsMediaHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_args):
        pass

    def do_GET(self):
        role = self.path.lstrip("/").split("?", 1)[0]
        if role not in self.server.tracks:
            self.send_error(404)
            return
        with self.server.lock:
            self.server.requests.append((role, self.headers.get("Range", "")))
        if self.server.deny_role == role and self.server.deny_code:
            self.send_response(self.server.deny_code)
            self.send_header("Content-Length", "0")
            self.send_header("Connection", "close")
            self.end_headers()
            return
        data = self.server.tracks[role]
        requested = self.headers.get("Range", "")
        match = re.fullmatch(r"bytes=(\d+)-(\d*)", requested)
        start = int(match[1]) if match else 0
        end = min(int(match[2]) if (match and match[2]) else len(data) - 1, len(data) - 1)
        if start > end:
            self.send_error(416)
            return
        payload = data[start:end + 1]
        self.send_response(206 if match else 200)
        self.send_header("Content-Type", f"{role}/mp4")
        self.send_header("Accept-Ranges", "bytes")
        if match:
            self.send_header("Content-Range", f"bytes {start}-{end}/{len(data)}")
        self.send_header("Content-Length", str(len(payload)))
        self.send_header("Connection", "close")
        self.end_headers()
        try:
            self.wfile.write(payload)
        except OSError:
            pass


class ConnectProxyServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def handle_error(self, request, client_address):
        pass

    def __init__(self, reject_status=0):
        super().__init__(("127.0.0.1", 0), ConnectProxyHandler)
        self.reject_status = reject_status
        self.lock = threading.Lock()
        self.connect_targets = []
        self.other_requests = 0


class ConnectProxyHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_args):
        pass

    def do_GET(self):
        with self.server.lock:
            self.server.other_requests += 1
        self.send_response(self.server.reject_status or 403)
        self.send_header("Content-Length", "0")
        self.send_header("Connection", "close")
        self.end_headers()

    def do_CONNECT(self):
        with self.server.lock:
            self.server.connect_targets.append(self.path)
        if self.server.reject_status:
            self.send_response(self.server.reject_status)
            self.send_header("Content-Length", "0")
            self.send_header("Connection", "close")
            self.end_headers()
            return
        host, _, port_str = self.path.rpartition(":")
        port = int(port_str)
        upstream = socket.create_connection((host, port), timeout=5)
        try:
            self.wfile.write(
                b"HTTP/1.1 200 Connection established\r\n"
                b"Proxy-Agent: test-connect-proxy\r\n\r\n"
            )
            self.wfile.flush()
            client_sock = self.connection
            client_sock.setblocking(False)
            upstream.setblocking(False)
            sockets = [client_sock, upstream]
            while True:
                readable, _, exceptional = select.select(sockets, [], sockets, 5.0)
                if exceptional or not readable:
                    break
                for src in readable:
                    dst = upstream if src is client_sock else client_sock
                    try:
                        chunk = src.recv(65536)
                    except BlockingIOError:
                        continue
                    except OSError:
                        return
                    if not chunk:
                        return
                    view = memoryview(chunk)
                    while view:
                        _, writable, _ = select.select([], [dst], [], 5.0)
                        if not writable:
                            return
                        try:
                            sent = dst.send(view)
                        except OSError:
                            return
                        view = view[sent:]
        finally:
            upstream.close()


class TarpitServer:
    """Accepts TCP connections and silently withholds HTTP headers until closed."""

    def __init__(self):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(16)
        self.port = self.sock.getsockname()[1]
        self.stop_event = threading.Event()
        self.accepted = 0
        self.clients = []
        self.thread = threading.Thread(target=self._run, daemon=True)

    def _run(self):
        self.sock.settimeout(0.1)
        while not self.stop_event.is_set():
            try:
                conn, _ = self.sock.accept()
                self.accepted += 1
                self.clients.append(conn)
            except TimeoutError:
                continue
            except OSError:
                break

    def __enter__(self):
        self.thread.start()
        return self

    def __exit__(self, *_args):
        self.stop_event.set()
        self.sock.close()
        for conn in self.clients:
            try:
                conn.close()
            except OSError:
                pass
        self.thread.join(timeout=3)


@contextlib.contextmanager
def serve_tls(tracks, certificates):
    server = TlsMediaServer(tracks, certificates)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        yield server
    finally:
        server.shutdown()
        server.server_close()
        thread.join(timeout=3)


@contextlib.contextmanager
def serve_proxy(reject_status=0):
    server = ConnectProxyServer(reject_status=reject_status)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        yield server
    finally:
        server.shutdown()
        server.server_close()
        thread.join(timeout=3)


def tls_source_for(port, allow_loopback=False):
    video = fixture.Track(
        struct_size=ctypes.sizeof(fixture.Track), flags=0,
        url=f"https://127.0.0.1:{port}/video".encode(),
        mime_type=b"video/mp4", codec=b"avc1.640028",
        bandwidth=240000, quality=16, width=320, height=180)
    audio = fixture.Track(
        struct_size=ctypes.sizeof(fixture.Track), flags=0,
        url=f"https://127.0.0.1:{port}/audio".encode(),
        mime_type=b"audio/mp4", codec=b"mp4a.40.2",
        bandwidth=96000, quality=30232, width=0, height=0)
    return fixture.Source(
        struct_size=ctypes.sizeof(fixture.Source), api_version=1,
        flags=1 if allow_loopback else 0, reserved=0,
        video=video, audio=audio, duration_seconds=6.0,
        user_agent=b"RodelDashProxyTest/1.0",
        referer=b"https://www.bilibili.com/")


def wait_load_and_check_logs(mpv, handle, expect_success, forbidden_tokens=(), timeout=15):
    loaded = False
    end_reason = None
    messages = []
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        event = mpv.mpv_wait_event(handle, 0.05).contents
        if event.event_id == fixture.LOG_MESSAGE:
            message = ctypes.cast(event.data, ctypes.POINTER(fixture.LogMessage)).contents
            text = ctypes.string_at(message.text).decode("utf-8", "replace")
            messages.append(text)
            for token in forbidden_tokens:
                assert token not in text, f"Forbidden secret leaked in log: {text!r}"
        elif event.event_id == fixture.FILE_LOADED:
            loaded = True
            if expect_success:
                return loaded, end_reason, messages
        elif event.event_id == fixture.END_FILE:
            end_reason = ctypes.cast(event.data, ctypes.POINTER(fixture.EndFile)).contents.reason
            return loaded, end_reason, messages
    raise TimeoutError(f"Timed out waiting for load/end; messages={messages[-10:]}")


def run_proxy_tests(mpv, tracks, certificates, backend):
    base_opts = {
        "pause": "yes",
        "keep-open": "yes",
        "network-timeout": "8",
        "curl-enabled": "yes" if backend == "curl" else "no",
        "tls-verify": "no",
        "demuxer-lavf-o": "use_mfra_for=0",
    }

    print(f"[proxy/{backend}] ambient env proxy is ignored when http-proxy is unset", flush=True)
    with serve_tls(tracks, certificates) as media, serve_proxy(reject_status=403) as env_proxy:
        env_url = f"http://127.0.0.1:{env_proxy.server_port}"
        saved = {k: os.environ.get(k) for k in ("http_proxy", "https_proxy", "all_proxy", "HTTP_PROXY", "HTTPS_PROXY", "ALL_PROXY")}
        try:
            for key in saved:
                os.environ[key] = env_url
            with fixture.client(mpv, base_opts) as handle:
                source = tls_source_for(media.server_port)
                assert mpv.mpv_dash_source_load(handle, ctypes.byref(source)) == 0
                loaded, _, _ = wait_load_and_check_logs(mpv, handle, expect_success=True)
                assert loaded
                state = fixture.snapshot(mpv, handle)
                assert state.failure == 0 and state.phase == 2, state
                assert len(env_proxy.connect_targets) == 0 and env_proxy.other_requests == 0, (
                    "Typed DASH must not inherit ambient env proxy")
        finally:
            for key, value in saved.items():
                if value is None:
                    os.environ.pop(key, None)
                else:
                    os.environ[key] = value

    print(f"[proxy/{backend}] explicit http-proxy tunnels HTTPS DASH via CONNECT without leaking proxy", flush=True)
    with serve_tls(tracks, certificates) as media, serve_proxy() as proxy:
        proxy_url = f"http://user:{PROXY_SECRET}@127.0.0.1:{proxy.server_port}"
        opts = dict(base_opts)
        opts["http-proxy"] = proxy_url
        with fixture.client(mpv, opts) as handle:
            source = tls_source_for(media.server_port)
            assert mpv.mpv_dash_source_load(handle, ctypes.byref(source)) == 0
            loaded, _, _ = wait_load_and_check_logs(
                mpv, handle, expect_success=True, forbidden_tokens=(PROXY_SECRET,))
            assert loaded
            state = fixture.snapshot(mpv, handle)
            assert state.failure == 0 and state.phase == 2, state
            assert state.video_http_status == 206 and state.audio_http_status == 206, state
            assert len(proxy.connect_targets) >= 2, proxy.connect_targets
            expected_target = f"127.0.0.1:{media.server_port}"
            assert all(t == expected_target for t in proxy.connect_targets), proxy.connect_targets
            fixture.assert_private(mpv, handle)

    for code, expected_fail in ((403, fixture.AUTH), (412, fixture.RISK)):
        print(f"[proxy/{backend}] explicit http-proxy preserves terminal HTTP {code}", flush=True)
        with serve_tls(tracks, certificates) as media, serve_proxy() as proxy:
            media.deny_role = "video"
            media.deny_code = code
            opts = dict(base_opts)
            opts["http-proxy"] = f"http://127.0.0.1:{proxy.server_port}"
            with fixture.client(mpv, opts) as handle:
                source = tls_source_for(media.server_port)
                assert mpv.mpv_dash_source_load(handle, ctypes.byref(source)) == 0
                loaded, end_reason, _ = wait_load_and_check_logs(mpv, handle, expect_success=False)
                assert not loaded and end_reason == fixture.END_ERROR
                state = fixture.snapshot(mpv, handle)
                assert state.failure == expected_fail and state.video_http_status == code, state
                assert len(proxy.connect_targets) >= 1

    print(f"[proxy/{backend}] rejecting explicit http-proxy fails closed without direct bypass", flush=True)
    with serve_tls(tracks, certificates) as media, serve_proxy(reject_status=403) as proxy:
        opts = dict(base_opts)
        opts["http-proxy"] = f"http://127.0.0.1:{proxy.server_port}"
        opts["curl-max-retries"] = "0"
        with fixture.client(mpv, opts) as handle:
            source = tls_source_for(media.server_port)
            assert mpv.mpv_dash_source_load(handle, ctypes.byref(source)) == 0
            loaded, end_reason, _ = wait_load_and_check_logs(mpv, handle, expect_success=False)
            assert not loaded and end_reason == fixture.END_ERROR
            state = fixture.snapshot(mpv, handle)
            assert state.failure == fixture.TRANSPORT, state
            assert len(proxy.connect_targets) >= 1
            assert len(media.requests) == 0, "Rejecting proxy was bypassed!"

    print(f"[proxy/{backend}] malformed http-proxy is rejected before network I/O", flush=True)
    with serve_tls(tracks, certificates) as media:
        for bad_proxy in (
            "file:///C:/Windows/win.ini",
            "ftp://127.0.0.1:21",
            "http://127.0.0.1:8080/bad space",
            "http://127.0.0.1:8080#frag",
            "http://:8080",
        ):
            opts = dict(base_opts)
            opts["http-proxy"] = bad_proxy
            with fixture.client(mpv, opts) as handle:
                source = tls_source_for(media.server_port)
                rc = mpv.mpv_dash_source_load(handle, ctypes.byref(source))
                assert rc == MPV_ERROR_INVALID_PARAMETER, (bad_proxy, rc)
        assert len(media.requests) == 0

    if backend == "curl":
        print("[proxy/curl] ambient no_proxy=* does not bypass an explicit http-proxy", flush=True)
        with serve_tls(tracks, certificates) as media, serve_proxy() as proxy:
            saved_no_proxy = {k: os.environ.get(k) for k in ("no_proxy", "NO_PROXY")}
            try:
                os.environ["no_proxy"] = "*"
                os.environ["NO_PROXY"] = "*"
                opts = dict(base_opts)
                opts["http-proxy"] = f"http://127.0.0.1:{proxy.server_port}"
                with fixture.client(mpv, opts) as handle:
                    source = tls_source_for(media.server_port)
                    assert mpv.mpv_dash_source_load(handle, ctypes.byref(source)) == 0
                    loaded, _, _ = wait_load_and_check_logs(mpv, handle, expect_success=True)
                    assert loaded
                    assert len(proxy.connect_targets) >= 2, proxy.connect_targets
            finally:
                for key, value in saved_no_proxy.items():
                    if value is None:
                        os.environ.pop(key, None)
                    else:
                        os.environ[key] = value

        print("[proxy/curl] mutating http-proxy after load does not affect the frozen active source", flush=True)
        with serve_tls(tracks, certificates) as media, serve_proxy(reject_status=403) as bad_proxy:
            with fixture.client(mpv, base_opts) as handle:
                source = tls_source_for(media.server_port)
                assert mpv.mpv_dash_source_load(handle, ctypes.byref(source)) == 0
                assert mpv.mpv_set_property_string(
                    handle, b"http-proxy",
                    f"http://127.0.0.1:{bad_proxy.server_port}".encode()) == 0
                loaded, _, _ = wait_load_and_check_logs(mpv, handle, expect_success=True)
                assert loaded
                assert len(bad_proxy.connect_targets) == 0

    print(f"DASH_PROXY_PASS {backend}", flush=True)


def run_initial_timeout_tests(mpv, tracks):
    print("[timeout/curl] curl-initial-timeout bounds pre-header open and reports CurlCode=28", flush=True)
    with TarpitServer() as tarpit, fixture.serve(tracks) as audio_server:
        with fixture.client(mpv, {
            "pause": "yes",
            "keep-open": "yes",
            "network-timeout": "30",
            "curl-connect-timeout": "5",
            "curl-initial-timeout": "1.5",
            "curl-max-retries": "5",
            "demuxer-lavf-o": "use_mfra_for=0",
        }) as handle:
            source = fixture.source_for(audio_server)
            source.video.url = f"http://127.0.0.1:{tarpit.port}/video".encode()
            started = time.monotonic()
            assert mpv.mpv_dash_source_load(handle, ctypes.byref(source)) == 0
            loaded, end_reason, _ = wait_load_and_check_logs(mpv, handle, expect_success=False, timeout=8)
            elapsed = time.monotonic() - started
            assert not loaded and end_reason == fixture.END_ERROR
            assert elapsed < 4.5, f"initial-timeout did not bound pre-header open: elapsed={elapsed:.2f}s"
            state = fixture.snapshot(mpv, handle)
            detail = fixture.failure_detail(mpv, handle)
            transfer = fixture.prop(mpv, handle, "rodel-dash-transfer")
            assert state.failure == fixture.TRANSPORT and state.failed_track == fixture.VIDEO, state
            assert detail.origin == 1 and detail.failed_track == fixture.VIDEO and detail.http_status == 0, detail
            fields = transfer.split()
            assert len(fields) == 13, transfer
            assert int(fields[2]) == fixture.VIDEO, transfer
            assert int(fields[5]) == 28, f"Expected CURLE_OPERATION_TIMEDOUT (28), got {transfer}"
            assert int(fields[11]) == 0 and int(fields[12]) == 0, transfer
            assert tarpit.accepted >= 1
            print(f"[timeout/curl] bounded initial open failed in {elapsed:.2f}s with curl=28 PASS", flush=True)

    print("[timeout/curl] curl-initial-timeout does not shorten post-open reads", flush=True)
    original_do_get = fixture.Handler.do_GET
    delayed_once = {"done": False}

    def delayed_continuation(handler):
        requested = handler.headers.get("Range", "")
        path = handler.path.split("?", 1)[0].lstrip("/")
        if path == "video" and requested and not requested.startswith("bytes=0-"):
            if not delayed_once["done"]:
                delayed_once["done"] = True
                time.sleep(1.8)
        original_do_get(handler)

    fixture.Handler.do_GET = delayed_continuation
    try:
        with fixture.serve(tracks) as server:
            with fixture.client(mpv, {
                "pause": "no",
                "speed": "100",
                "keep-open": "no",
                "network-timeout": "8",
                "curl-initial-timeout": "0.8",
                "curl-max-request-size": "8192",
                "demuxer-lavf-o": "use_mfra_for=0",
            }) as handle:
                source = fixture.source_for(server)
                assert mpv.mpv_dash_source_load(handle, ctypes.byref(source)) == 0
                deadline = time.monotonic() + 15
                while time.monotonic() < deadline:
                    event = mpv.mpv_wait_event(handle, 0.05).contents
                    if event.event_id == fixture.END_FILE:
                        reason = ctypes.cast(event.data, ctypes.POINTER(fixture.EndFile)).contents.reason
                        state = fixture.snapshot(mpv, handle)
                        assert reason == 0 and state.failure == 0, (reason, state)
                        assert delayed_once["done"], "Delayed continuation never ran"
                        print("[timeout/curl] post-open read survived 1.8s delay > 0.8s initial-timeout PASS", flush=True)
                        break
                else:
                    raise TimeoutError("Post-open playback did not finish")
    finally:
        fixture.Handler.do_GET = original_do_get

    print("DASH_INITIAL_TIMEOUT_PASS", flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("runtime")
    parser.add_argument("--backend", choices=("curl", "lavf", "both"), default="both")
    args = parser.parse_args()
    runtime = Path(args.runtime).resolve()
    directory = Path(tempfile.mkdtemp(prefix="dash-proxy-timeout-", dir=runtime))
    try:
        certificates = fixture.generate_tls_certificates(directory)
        tracks = fixture.generate_tracks(directory)
        with contextlib.ExitStack() as stack:
            stack.enter_context(os.add_dll_directory(str(runtime)))
            mpv = ctypes.CDLL(str(runtime / "libmpv-2.dll"))
            fixture.configure_library(mpv)
            mpv.mpv_set_property_string.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p]
            mpv.mpv_set_property_string.restype = ctypes.c_int
            backends = ("curl", "lavf") if args.backend == "both" else (args.backend,)
            for backend in backends:
                run_proxy_tests(mpv, tracks, certificates, backend)
            run_initial_timeout_tests(mpv, tracks)
    finally:
        shutil.rmtree(directory)


if __name__ == "__main__":
    main()
