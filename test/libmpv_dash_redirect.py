#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Standard HTTP/HTTPS redirect tests for both typed DASH backends (curl & lavf)."""
import argparse
import contextlib
import ctypes
import http.server
import importlib.util
import os
from pathlib import Path
import re
import shutil
import socketserver
import ssl
import tempfile
import threading
import time
import urllib.parse

spec = importlib.util.spec_from_file_location(
    "dash_fixture", Path(__file__).with_name("libmpv_dash_source.py"))
fixture = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fixture)

REDIRECT_SECRET = "secret-dash-redirect-token-2026"


class RedirectServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, tracks, certificates=None):
        super().__init__(("127.0.0.1", 0), RedirectHandler)
        self.tracks = tracks
        self.secure = certificates is not None
        if certificates is not None:
            ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            ctx.load_cert_chain(*map(str, certificates["server"]))
            self.socket = ctx.wrap_socket(self.socket, server_side=True)
        self.lock = threading.Lock()
        self.requests = []
        self.target_requests = []
        self.forbidden_hits = 0
        self.error_body_bytes = 0
        self.redirect_roles = {}
        self.range_max_bytes = 0
        self.early_hints_before_redirect = False
        self.pollute_redirect_headers = False
        self.target_deny = {}


class RedirectHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_args):
        pass

    def _send_early_hints(self):
        self.send_response_only(103, "Early Hints")
        self.send_header("Link", "</unused>; rel=preload")
        self.send_header("Content-Encoding", "gzip")
        self.send_header("Content-Length", "1")
        self.send_header("Content-Range", "bytes 0-0/1")
        self.end_headers()
        self.wfile.flush()

    def _send_redirect(self, code, locations):
        if self.server.early_hints_before_redirect:
            self._send_early_hints()
        self.send_response(code)
        for loc in locations:
            self.send_header("Location", loc)
        if self.server.pollute_redirect_headers:
            self.send_header("Content-Encoding", "gzip")
            self.send_header("Content-Range", "bytes 0-0/1")
            self.send_header("Accept-Ranges", "none")
            if code == 307:
                self.send_header("Transfer-Encoding", "chunked")
            else:
                self.send_header("Content-Length", "999")
        else:
            self.send_header("Content-Length", "0")
        self.send_header("Connection", "close")
        self.end_headers()

    def _serve_media(self, role, is_target):
        requested = self.headers.get("Range", "")
        match = re.fullmatch(r"bytes=(\d+)-(\d*)", requested)
        if not match:
            self.send_error(416)
            return
        data = self.server.tracks[role]
        start = int(match[1])
        end = min(int(match[2]) if match[2] else len(data) - 1, len(data) - 1)
        if self.server.range_max_bytes:
            end = min(end, start + self.server.range_max_bytes - 1)
        if start > end:
            self.send_error(416)
            return

        deny = self.server.target_deny.get(role) if is_target else None
        if deny and (not deny[1] or start > 0):
            code = deny[0]
            with self.server.lock:
                self.server.target_requests.append((role, start, code, dict(self.headers)))
            self.send_response(code)
            if code == 200:
                self.send_header("Content-Type", f"{role}/mp4")
                self.send_header("Content-Length", str(len(data)))
                self.send_header("Connection", "close")
                self.end_headers()
                try:
                    self.wfile.write(data)
                except OSError:
                    pass
                return
            self.send_header("Content-Length", "64")
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.flush()
            time.sleep(0.05)
            try:
                self.wfile.write(b"X" * 64)
                self.wfile.flush()
                with self.server.lock:
                    self.server.error_body_bytes += 64
            except OSError:
                pass
            return

        chunk = data[start:end + 1]
        with self.server.lock:
            if is_target:
                self.server.target_requests.append((role, start, 206, dict(self.headers)))
        self.send_response(206)
        self.send_header("Content-Type", f"{role}/mp4")
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Content-Range", f"bytes {start}-{end}/{len(data)}")
        self.send_header("Content-Length", str(len(chunk)))
        self.send_header("Connection", "close")
        self.end_headers()
        try:
            self.wfile.write(chunk)
        except OSError:
            pass

    def do_GET(self):
        path = urllib.parse.urlsplit(self.path).path
        with self.server.lock:
            self.server.requests.append((path, self.headers.get("Range")))
        if path == "/forbidden-target":
            with self.server.lock:
                self.server.forbidden_hits += 1
            self.send_response(200)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        if path.startswith("/media/"):
            role = path.removeprefix("/media/")
            if role not in self.server.tracks:
                self.send_error(404)
                return
            self._serve_media(role, is_target=True)
            return
        if path.startswith("/hop/"):
            parts = path.split("/")
            remaining = int(parts[2])
            role = parts[3]
            spec = self.server.redirect_roles.get(role, {})
            code = spec.get("code", 302)
            scheme = "https" if self.server.secure else "http"
            origin = f"{scheme}://127.0.0.1:{self.server.server_port}"
            if remaining <= 1:
                target = f"/media/{role}?rtoken={REDIRECT_SECRET}" if spec.get("relative") else f"{origin}/media/{role}?rtoken={REDIRECT_SECRET}"
            else:
                target = f"{origin}/hop/{remaining - 1}/{role}?rtoken={REDIRECT_SECRET}"
            self._send_redirect(code, [target])
            return
        if path.startswith("/loop/"):
            role = path.removeprefix("/loop/")
            scheme = "https" if self.server.secure else "http"
            origin = f"{scheme}://127.0.0.1:{self.server.server_port}"
            self._send_redirect(302, [f"{origin}/loop/{role}?rtoken={REDIRECT_SECRET}"])
            return

        role = path.removeprefix("/")
        if role not in self.server.tracks:
            self.send_error(404)
            return
        spec = self.server.redirect_roles.get(role)
        if spec is None:
            self._serve_media(role, is_target=False)
            return
        code = spec.get("code", 302)
        if "locations" in spec:
            self._send_redirect(code, spec["locations"])
            return
        hops = spec.get("hops", 1)
        scheme = "https" if self.server.secure else "http"
        origin = f"{scheme}://127.0.0.1:{self.server.server_port}"
        if spec.get("loop"):
            target = f"{origin}/loop/{role}?rtoken={REDIRECT_SECRET}"
        elif hops > 1:
            target = f"{origin}/hop/{hops - 1}/{role}?rtoken={REDIRECT_SECRET}"
        elif spec.get("relative"):
            target = f"/media/{role}?rtoken={REDIRECT_SECRET}"
        else:
            target = f"{origin}/media/{role}?rtoken={REDIRECT_SECRET}"
        self._send_redirect(code, [target])


@contextlib.contextmanager
def serve_redirect(tracks, certificates=None):
    server = RedirectServer(tracks, certificates=certificates)
    thread = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.05}, daemon=True)
    thread.start()
    try:
        yield server
    finally:
        server.shutdown()
        server.server_close()
        thread.join(5)


def make_source(server, allow_loopback=True):
    scheme = "https" if server.secure else "http"
    origin = f"{scheme}://127.0.0.1:{server.server_port}"
    tracks = []
    for role, codec, dims in (
        ("video", b"avc1.42E01E", (160, 90)),
        ("audio", b"mp4a.40.2", (0, 0)),
    ):
        tracks.append(fixture.Track(
            ctypes.sizeof(fixture.Track), 0,
            f"{origin}/{role}?ticket={fixture.MARKER.decode()}".encode(),
            f"{role}/mp4".encode(), codec, 160000, 64, *dims,
            fixture.Range(), fixture.Range(),
        ))
    flags = fixture.ALLOW_LOOPBACK if allow_loopback else 0
    return fixture.Source(
        ctypes.sizeof(fixture.Source), fixture.VERSION, flags, 0,
        *tracks, 18.0, b"mpv-dash-local", b"https://example.invalid/",
    )


def assert_no_secret_leak(mpv, handle, logs):
    fixture.assert_private(mpv, handle)
    for name in ("path", "stream-open-filename", "audio-files",
                 "track-list/0/external-filename", "rodel-dash-transfer"):
        value = fixture.prop(mpv, handle, name)
        if value and (REDIRECT_SECRET in value or fixture.MARKER.decode() in value):
            raise AssertionError(f"Property {name} leaked secret")
    for line in logs:
        if REDIRECT_SECRET in line or fixture.MARKER.decode() in line:
            raise AssertionError(f"Log leaked secret: {line!r}")


def client_options(backend, tls_verify=None, ca_file=None, extra=None):
    opts = {"curl-enabled": "yes" if backend == "curl" else "no"}
    if tls_verify is not None:
        opts["tls-verify"] = "yes" if tls_verify else "no"
    if ca_file is not None:
        opts["tls-ca-file"] = str(ca_file)
    if extra:
        opts.update(extra)
    return opts


def wait_for_event_collecting_logs(mpv, handle, wanted, logs, timeout=12):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        event = mpv.mpv_wait_event(handle, 0.05).contents
        if event.event_id == fixture.LOG_MESSAGE:
            log = ctypes.cast(event.data, ctypes.POINTER(fixture.LogMessage)).contents
            logs.append(ctypes.string_at(log.text).decode("utf-8", "replace"))
        if event.event_id == wanted:
            return event
        if event.event_id == fixture.END_FILE and wanted != fixture.END_FILE:
            state = fixture.snapshot(mpv, handle)
            detail = fixture.failure_detail(mpv, handle)
            raise AssertionError(
                f"Unexpected END_FILE waiting for {wanted}: phase={state.phase} "
                f"failure={state.failure} origin={detail.origin} http={detail.http_status}")
    raise AssertionError(f"Timed out waiting for event {wanted}")


def assert_playback_and_seek(mpv, server, backend, tls_verify=None, ca_file=None,
                             allow_loopback=True, expect_target_roles=("video", "audio"), extra=None):
    logs = []
    with fixture.client(mpv, client_options(backend, tls_verify=tls_verify, ca_file=ca_file, extra=extra)) as handle:
        assert mpv.mpv_request_log_messages(handle, b"debug") == 0
        source = make_source(server, allow_loopback=allow_loopback)
        assert mpv.mpv_dash_source_load(handle, ctypes.byref(source)) == 0
        wait_for_event_collecting_logs(mpv, handle, fixture.FILE_LOADED, logs)
        state = fixture.snapshot(mpv, handle)
        assert state.phase == fixture.BOUND and state.failure == 0, (state.phase, state.failure)
        actual_backend = fixture.prop(mpv, handle, "rodel-dash-network-backend")
        assert actual_backend == backend, (actual_backend, backend)
        assert state.video_http_status == 206 and state.audio_http_status == 206
        ranged = fixture.range_capability(mpv, handle)
        assert ranged.video_validated_206 == 1 and ranged.audio_validated_206 == 1
        fixture.command(mpv, handle, "seek", "8", "absolute+exact")
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            event = mpv.mpv_wait_event(handle, 0.05).contents
            if event.event_id == fixture.LOG_MESSAGE:
                log = ctypes.cast(event.data, ctypes.POINTER(fixture.LogMessage)).contents
                logs.append(ctypes.string_at(log.text).decode("utf-8", "replace"))
            pos = fixture.prop(mpv, handle, "time-pos")
            if pos and abs(float(pos) - 8.0) <= 0.3:
                break
        else:
            raise AssertionError("Seek across redirect did not reach 8s")
        assert_no_secret_leak(mpv, handle, logs)
        fixture.command(mpv, handle, "stop")
        wait_for_event_collecting_logs(mpv, handle, fixture.END_FILE, logs)
    for role in expect_target_roles:
        hits = [r for r in server.target_requests if r[0] == role]
        assert hits, f"No redirected target hits for {role}"
        for _, _, _, hdrs in hits:
            assert hdrs.get("User-Agent") == "mpv-dash-local", hdrs
            assert hdrs.get("Referer") == "https://example.invalid/", hdrs
            assert "Cookie" not in hdrs, hdrs
            assert hdrs.get("Range", "").startswith("bytes="), hdrs


def assert_rejected(mpv, server, backend, expected_failure, expected_origin=None,
                    expected_http=None, tls_verify=None, ca_file=None,
                    allow_loopback=True, failed_role="video", extra=None):
    logs = []
    with fixture.client(mpv, client_options(backend, tls_verify=tls_verify, ca_file=ca_file, extra=extra)) as handle:
        assert mpv.mpv_request_log_messages(handle, b"debug") == 0
        source = make_source(server, allow_loopback=allow_loopback)
        assert mpv.mpv_dash_source_load(handle, ctypes.byref(source)) == 0
        event = wait_for_event_collecting_logs(mpv, handle, fixture.END_FILE, logs)
        result = ctypes.cast(event.data, ctypes.POINTER(fixture.EndFile)).contents
        assert result.reason == fixture.END_ERROR, result.reason
        state = fixture.snapshot(mpv, handle)
        detail = fixture.failure_detail(mpv, handle)
        assert state.phase == fixture.FAILED, state.phase
        assert state.failure == expected_failure, (state.failure, expected_failure, detail.origin, detail.http_status)
        expected_track = fixture.VIDEO if failed_role == "video" else fixture.AUDIO
        assert state.failed_track == expected_track, (state.failed_track, expected_track)
        if expected_origin is not None:
            assert detail.origin == expected_origin, (detail.origin, expected_origin)
        if expected_http is not None:
            assert detail.http_status == expected_http, (detail.http_status, expected_http)
        assert_no_secret_leak(mpv, handle, logs)
    assert server.forbidden_hits == 0, f"Forbidden target was hit {server.forbidden_hits} times"


def run_backend(mpv, tracks, certificates, backend):
    print(f"[redirect/{backend}] 302 both tracks + seek + privacy", flush=True)
    with serve_redirect(tracks) as server:
        server.redirect_roles = {"video": {"code": 302}, "audio": {"code": 302}}
        assert_playback_and_seek(mpv, server, backend)

    for code in (301, 303, 307, 308):
        print(f"[redirect/{backend}] status {code}", flush=True)
        with serve_redirect(tracks) as server:
            server.redirect_roles = {"video": {"code": code}}
            assert_playback_and_seek(mpv, server, backend, expect_target_roles=("video",))

    print(f"[redirect/{backend}] relative Location + 103 hints + header pollution", flush=True)
    with serve_redirect(tracks) as server:
        server.early_hints_before_redirect = True
        server.pollute_redirect_headers = True
        server.redirect_roles = {"video": {"code": 302, "relative": True},
                                 "audio": {"code": 307, "relative": True}}
        assert_playback_and_seek(mpv, server, backend)

    print(f"[redirect/{backend}] short-range continuations across 302", flush=True)
    with serve_redirect(tracks) as server:
        server.range_max_bytes = 65536
        server.redirect_roles = {"video": {"code": 302}, "audio": {"code": 302}}
        assert_playback_and_seek(mpv, server, backend)
        video_starts = sorted({r[1] for r in server.target_requests if r[0] == "video"})
        assert len(video_starts) >= 3 and video_starts[0] == 0, video_starts

    print(f"[redirect/{backend}] multi-hop (6 hops) follows standard limit", flush=True)
    with serve_redirect(tracks) as server:
        server.redirect_roles = {"video": {"code": 302, "hops": 6}}
        assert_playback_and_seek(mpv, server, backend, expect_target_roles=("video",))

    print(f"[redirect/{backend}] redirect loop rejected", flush=True)
    with serve_redirect(tracks) as server:
        server.redirect_roles = {"video": {"code": 302, "loop": True}}
        assert_rejected(mpv, server, backend, fixture.HTTP_STATUS,
                        expected_origin=fixture.ORIGIN_REDIRECT, expected_http=302)

    if backend == "curl":
        print(f"[redirect/{backend}] curl-max-redirects=0 respected", flush=True)
        with serve_redirect(tracks) as server:
            server.redirect_roles = {
                "video": {"code": 302, "locations": [f"http://127.0.0.1:{server.server_port}/forbidden-target"]}
            }
            assert_rejected(mpv, server, backend, fixture.HTTP_STATUS,
                            expected_origin=fixture.ORIGIN_REDIRECT, expected_http=302,
                            extra={"curl-max-redirects": "0"})

    for code in (300, 304, 305):
        print(f"[redirect/{backend}] non-redirect {code} rejected", flush=True)
        with serve_redirect(tracks) as server:
            server.redirect_roles = {
                "video": {"code": code, "locations": [f"http://127.0.0.1:{server.server_port}/forbidden-target"]}
            }
            assert_rejected(mpv, server, backend, fixture.HTTP_STATUS,
                            expected_origin=fixture.ORIGIN_REDIRECT, expected_http=code)

    print(f"[redirect/{backend}] missing Location rejected", flush=True)
    with serve_redirect(tracks) as server:
        server.redirect_roles = {"video": {"code": 302, "locations": []}}
        assert_rejected(mpv, server, backend, fixture.HTTP_STATUS,
                        expected_origin=fixture.ORIGIN_REDIRECT, expected_http=302)

    for label, loc in (
        ("file-scheme", "file:///C:/Windows/win.ini"),
        ("ftp-scheme", "ftp://example.invalid/media.mp4"),
    ):
        print(f"[redirect/{backend}] disallowed protocol {label}", flush=True)
        with serve_redirect(tracks) as server:
            server.redirect_roles = {"video": {"code": 302, "locations": [loc]}}
            assert_rejected(mpv, server, backend, fixture.HTTP_STATUS,
                            expected_origin=fixture.ORIGIN_REDIRECT, expected_http=302)

    for code, expected_fail in ((403, fixture.AUTH), (412, fixture.RISK)):
        print(f"[redirect/{backend}] 302 -> {code} latches terminal without body", flush=True)
        with serve_redirect(tracks) as server:
            server.redirect_roles = {"video": {"code": 302}}
            server.target_deny["video"] = (code, False)
            assert_rejected(mpv, server, backend, expected_fail, expected_http=code)
            assert server.error_body_bytes == 0, f"Error body delivered after redirect: {server.error_body_bytes}"

    print(f"[redirect/{backend}] late 302 -> 200 at nonzero offset rejected", flush=True)
    with serve_redirect(tracks) as server:
        server.range_max_bytes = 65536
        server.redirect_roles = {"video": {"code": 302}}
        server.target_deny["video"] = (200, True)
        assert_rejected(mpv, server, backend, fixture.HTTP_RANGE,
                        expected_origin=fixture.ORIGIN_OFFSET, expected_http=200)

    ca_file = certificates["server"][0] if backend == "curl" else None
    tls_verify = True if backend == "curl" else False

    print(f"[redirect/{backend}] HTTPS -> HTTPS 302 succeeds (even without ALLOW_LOOPBACK)", flush=True)
    with serve_redirect(tracks, certificates=certificates) as tls_server:
        tls_server.redirect_roles = {"video": {"code": 302}, "audio": {"code": 302}}
        assert_playback_and_seek(mpv, tls_server, backend, tls_verify=tls_verify,
                                 ca_file=ca_file, allow_loopback=False)

    print(f"[redirect/{backend}] HTTPS -> HTTP downgrade rejected", flush=True)
    with serve_redirect(tracks) as http_server, serve_redirect(tracks, certificates=certificates) as tls_server:
        tls_server.redirect_roles = {
            "video": {"code": 302, "locations": [f"http://127.0.0.1:{http_server.server_port}/forbidden-target"]}
        }
        assert_rejected(mpv, tls_server, backend, fixture.HTTP_STATUS,
                        expected_origin=fixture.ORIGIN_REDIRECT, expected_http=302,
                        tls_verify=tls_verify, ca_file=ca_file, allow_loopback=False)
        assert http_server.forbidden_hits == 0

    print(f"DASH_REDIRECT_PASS {backend}", flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("runtime")
    parser.add_argument("--backend", choices=("curl", "lavf", "both"), default="both")
    args = parser.parse_args()
    runtime = Path(args.runtime).resolve()
    directory = Path(tempfile.mkdtemp(prefix="dash-redirect-", dir=runtime))
    try:
        certificates = fixture.generate_tls_certificates(directory)
        tracks = fixture.generate_tracks(directory)
        with contextlib.ExitStack() as stack:
            stack.enter_context(os.add_dll_directory(str(runtime)))
            mpv = ctypes.CDLL(str(runtime / "libmpv-2.dll"))
            fixture.configure_library(mpv)
            backends = ("curl", "lavf") if args.backend == "both" else (args.backend,)
            for backend in backends:
                run_backend(mpv, tracks, certificates, backend)
    finally:
        shutil.rmtree(directory)


if __name__ == "__main__":
    main()
