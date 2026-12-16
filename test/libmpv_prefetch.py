#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later

"""Bound speculative HTTP work and adopt it without another mpv instance."""

import contextlib
import ctypes
import http.server
import io
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import threading
import time
import wave

from libmpv_curl_settings import options, wait_event
from libmpv_network_cursors import (
    EVENT_LOG_MESSAGE, LogMessage, create_client, get_property, load_libmpv,
    run_command,
)

BUDGET = 256 * 1024 * 1024
DEMUX_BUDGET = 64 * 1024 * 1024
PCM = bytes(range(256)) * (48000 * 2 * 2 * 120 // 256)
output = io.BytesIO()
with wave.open(output, "wb") as audio:
    audio.setparams((2, 2, 48000, 0, "NONE", "not compressed"))
    audio.writeframes(PCM)
WAV = output.getvalue()


def ebml(identifier, payload):
    width = next(n for n in range(1, 9) if len(payload) < (1 << (7 * n)) - 1)
    return (identifier.to_bytes((identifier.bit_length() + 7) // 8, "big")
            + ((1 << (7 * width)) | len(payload)).to_bytes(width, "big") + payload)


def make_mkv(tail_tags, inter_cluster_void=0, extra_track_bytes_per_sec=0,
             sparse_extra_track=False, seconds=10):
    header = ebml(0x1A45DFA3, ebml(0x4286, b"\x01") + ebml(0x42F7, b"\x01")
                  + ebml(0x42F2, b"\x04") + ebml(0x42F3, b"\x08")
                  + ebml(0x4282, b"matroska") + ebml(0x4287, b"\x04")
                  + ebml(0x4285, b"\x02"))
    info = ebml(0x1549A966, ebml(0x2AD7B1, (1000000).to_bytes(3, "big"))
                + ebml(0x4489, struct.pack(">d", seconds * 1000))
                + ebml(0x4D80, b"prefetch-test") + ebml(0x5741, b"prefetch-test"))
    audio = ebml(0xE1, ebml(0xB5, struct.pack(">d", 48000))
                 + ebml(0x9F, b"\x02") + ebml(0x6264, b"\x10"))
    track_entries = ebml(0xAE, ebml(0xD7, b"\x01")
                         + ebml(0x73C5, b"\x01") + ebml(0x83, b"\x02")
                         + ebml(0x88, b"\x01")
                         + ebml(0x86, b"A_PCM/INT/LIT") + audio)
    if extra_track_bytes_per_sec or sparse_extra_track:
        track_entries += ebml(0xAE, ebml(0xD7, b"\x02")
                              + ebml(0x73C5, b"\x02") + ebml(0x83, b"\x02")
                              + ebml(0x88, b"\x00")
                              + ebml(0x86, b"A_PCM/INT/LIT") + audio)
    tracks = ebml(0x1654AE6B, track_entries)
    prefix = header + bytes.fromhex("1853806701ffffffffffffff")
    data = prefix + info + tracks
    ends = []
    tag_offset = None
    void_pad = ebml(0xEC, bytes(inter_cluster_void)) if inter_cluster_void else b""
    extra_block = (ebml(0xA3, b"\x82\x00\x00\x80" + bytes(extra_track_bytes_per_sec))
                   if extra_track_bytes_per_sec else b"")
    sparse_block = (ebml(0xA3, b"\x82\x00\x00\x80" + bytes(4096))
                    if sparse_extra_track else b"")
    for second in range(seconds):
        if second > 0 and void_pad:
            data += void_pad
        cluster_extra = (sparse_block if second == 0 else b"") if sparse_extra_track else extra_block
        if sparse_extra_track:
            # Pad track 1 payload so 10s easily crosses a 4 MiB demuxer cap.
            data += ebml(0x1F43B675, ebml(0xE7, (second * 1000).to_bytes(2, "big"))
                         + ebml(0xA3, b"\x81\x00\x00\x80"
                                + PCM[second * 192000:(second + 1) * 192000])
                         + cluster_extra
                         + ebml(0xA3, b"\x81\x01\xf4\x80" + bytes(1400 * 1024)))
        else:
            data += ebml(0x1F43B675, ebml(0xE7, (second * 1000).to_bytes(2, "big"))
                         + ebml(0xA3, b"\x81\x00\x00\x80"
                                + PCM[second * 192000:(second + 1) * 192000])
                         + cluster_extra)
        ends.append(len(data))
    if tail_tags:
        # A SeekHead forces a trip to remote metadata and back to the cluster.
        def seek_head(offset):
            return ebml(0x114D9B74, ebml(0x4DBB,
                        ebml(0x53AB, bytes.fromhex("1254c367"))
                        + ebml(0x53AC, offset.to_bytes(8, "big"))))

        payload = data[len(prefix):] + ebml(0xEC, bytes(6 * 1024 * 1024))
        tags = ebml(0x1254C367, ebml(0x7373, ebml(0x67C8,
                    ebml(0x45A3, b"TITLE") + ebml(0x4487, b"Tail tag"))))
        head = seek_head(len(seek_head(0)) + len(payload))
        ends = [end + len(head) for end in ends]
        tag_offset = len(prefix) + len(head) + len(payload)
        data = prefix + head + payload + tags
    return data, ends, tag_offset


MKV, MKV_ENDS, _ = make_mkv(False)
SHORT_MKV, _, _ = make_mkv(False, seconds=1)
SEEK_MKV, SEEK_ENDS, TAG_OFFSET = make_mkv(True)
# Exceeds the old 8 MiB / 2 MiB-chunk caps in one continuous cluster read.
HIGH_MKV, HIGH_ENDS, HIGH_TAG_OFFSET = make_mkv(True, extra_track_bytes_per_sec=5 * 1024 * 1024)
# Exceeds the old 4-range and 4-redirect caps via >4 MiB inter-cluster seeks.
MULTI_SEEK_MKV, MULTI_SEEK_ENDS, MULTI_SEEK_TAG_OFFSET = make_mkv(True, inter_cluster_void=5 * 1024 * 1024)
# Track 2 has only a single t=0 packet, keeping min audio duration at 0 when max_bytes stops.
SPARSE_MKV, SPARSE_ENDS, _ = make_mkv(False, sparse_extra_track=True)


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def do_GET(self):
        self.connection.settimeout(3)
        self.close_connection = True
        requested = self.headers.get("Range", "")
        with self.server.lock:
            self.server.requests.append((self.path, requested))
        if self.path == "/redirect-300":
            self.send_response(300)
            self.send_header("Location", "/next")
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        if self.path == "/bad-redirect-target":
            self.send_response(302)
            self.send_header("Location", "http://[::1")
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        location = {
            "/redirect": "/next", "/loop": "/loop",
            "/seek-chain": "/seek-redirect", "/seek-redirect": "/seek.mkv",
            "/high-redirect": "/high.mkv",
            "/multi-seek-redirect": "/multi-seek.mkv",
            "/ok200-redirect": "/ok200.mkv",
        }.get(self.path)
        if location:
            self.send_response(302)
            self.send_header("Location", location)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        if self.path == "/limited":
            self.send_response(429)
            self.send_header("Retry-After", "0")
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        match = re.fullmatch(r"bytes=(\d+)-(\d*)", requested)
        media = {
            "/mkv-limited": MKV,
            "/seek.mkv": SEEK_MKV,
            "/ok200.mkv": SEEK_MKV,
            "/no-range.mkv": MKV,
            "/bad302.mkv": MKV,
            "/unknown-416.mkv": SHORT_MKV,
            "/sparse.mkv": SPARSE_MKV,
            "/high.mkv": HIGH_MKV,
            "/multi-seek.mkv": MULTI_SEEK_MKV,
        }.get(self.path, WAV)
        if match:
            start = int(match[1])
            end = min(int(match[2]) if match[2] else len(media) - 1, len(media) - 1)
        else:
            start, end = 0, len(media) - 1
        if self.path in ("/seek.mkv", "/high.mkv", "/multi-seek.mkv") and start == 0:
            # Keep the initial response short enough to require a return read.
            end = min(end, 16383)
        if self.path == "/bad302.mkv":
            if start > 0:
                # Terminal 302 without Location must fail, never masquerade as EOF.
                self.send_response(302)
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            end = min(end, MKV_ENDS[0] - 1)
        if self.path in ("/mid-limited", "/mkv-limited"):
            if start > 0:
                self.send_response(429)
                self.send_header("Retry-After", "0")
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            end = min(end, MKV_ENDS[0] - 1 if self.path == "/mkv-limited" else 256 * 1024 - 1)
        if start >= len(media):
            self.send_response(416)
            self.send_header("Content-Range", f"bytes */{len(media)}")
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        send_200 = (self.path in ("/ok200.mkv", "/no-range.mkv")) and start == 0
        self.send_response(200 if (send_200 or not match) else 206)
        self.send_header("Content-Type", "audio/wav" if media is WAV else "audio/x-matroska")
        if self.path != "/no-range.mkv":
            self.send_header("Accept-Ranges", "bytes")
        self.send_header("Content-Length", str(end - start + 1))
        if match and not send_200:
            total = "*" if self.path == "/unknown-416.mkv" else str(len(media))
            self.send_header("Content-Range", f"bytes {start}-{end}/{total}")
        self.send_header("Connection", "close")
        self.end_headers()
        try:
            offset = start
            while offset <= end:
                limit = min(offset + 16384, end + 1)
                if self.path == "/seek.mkv" and self.server.split:
                    # Stop exactly after the packet at t=2s, with no unread
                    # bytes left in the transport ring when mpv becomes ready.
                    if offset < SEEK_ENDS[2]:
                        limit = min(limit, SEEK_ENDS[2])
                    elif offset == SEEK_ENDS[2]:
                        if self.server.drop_after_ready:
                            if not self.server.drop_now.wait(10):
                                return
                            # Close the still-active socket immediately after
                            # Ready so curl completes on_done before adoption.
                            if not self.server.dropped:
                                self.server.dropped = True
                                return
                        elif not self.server.resume.wait(10):
                            return
                data = media[offset:limit]
                self.wfile.write(data)
                self.wfile.flush()
                offset = limit
                with self.server.lock:
                    self.server.sent += len(data)
        except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError, TimeoutError):
            pass


def wait_state(mpv, client, accepted):
    deadline = time.monotonic() + 8
    while time.monotonic() < deadline:
        state = int(get_property(mpv, client, "prefetch-state") or -1)
        if state in accepted:
            return state
        mpv.mpv_wait_event(client, 0.02)
    raise AssertionError(f"Prefetch did not reach {accepted}; last state={state}")


def wait_log_contains(mpv, client, needle, level=b"v", timeout=5):
    assert mpv.mpv_request_log_messages(client, level) == 0
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        event = mpv.mpv_wait_event(client, 0.05).contents
        if event.event_id == EVENT_LOG_MESSAGE:
            msg = ctypes.cast(event.data, ctypes.POINTER(LogMessage)).contents
            if all(part in msg.text for part in needle):
                mpv.mpv_request_log_messages(client, b"v")
                return
    raise AssertionError(f"Did not observe log message matching {needle!r}")


def release_after_ready(mpv, client, server):
    # Wait for the producer to actually pause, not just for the server to send.
    assert mpv.mpv_request_log_messages(client, b"trace") == 0
    server.resume.set()
    wait_log_contains(mpv, client, (b"pausing curl transfer", b"(0 bytes)"), level=b"trace")


def run_case(library, mode):
    with contextlib.ExitStack() as stack, tempfile.TemporaryDirectory() as directory:
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        server.daemon_threads = False
        server.lock = threading.Lock()
        server.requests = []
        server.sent = 0
        server.split = mode in ("seek-lru", "ready-idle-disconnect", "ready-network-change")
        server.drop_after_ready = mode == "ready-idle-disconnect"
        server.dropped = False
        server.resume = threading.Event()
        server.drop_now = threading.Event()
        worker = threading.Thread(target=server.serve_forever)
        worker.start()
        stack.callback(server.server_close)
        stack.callback(worker.join, 5)
        stack.callback(server.shutdown)
        stack.callback(server.resume.set)
        stack.callback(server.drop_now.set)
        mpv = load_libmpv(stack, library)
        current = Path(directory, "current.wav")
        current.write_bytes(WAV[:44] + PCM)
        rendered = Path(directory, "rendered.pcm")
        lru = mode in ("adopt-lru", "seek-lru", "high-bitrate-mkv",
                       "multi-seek-mkv", "multi-redirect-chain",
                       "ready-idle-disconnect", "ready-network-change",
                       "http-200-range-zero")
        client_opts = {
            "pause": "yes", "keep-open": "yes", "cache": "yes",
            "curl-enabled": "no",
            "stream-lru-cache": "64MiB" if lru else "0",
            "demuxer-readahead-secs": "2", "cache-secs": "2",
            "curl-retry-http-429": "yes", "curl-max-retries": "5",
            "ao": "pcm", "ao-pcm-file": str(rendered),
            "ao-pcm-waveheader": "no", "audio-format": "s16",
            "audio-samplerate": "48000", "audio-channels": "stereo",
        }
        if mode == "sparse-track-byte-cap":
            client_opts["demuxer-max-bytes"] = "4MiB"
            client_opts["cache-on-disk"] = "yes"
            client_opts["demuxer-cache-dir"] = directory
        with contextlib.ExitStack() as owner:
            client = create_client(owner, mpv, options(**client_opts))
            run_command(mpv, client, "loadfile", str(current))
            wait_event(mpv, client, 8, 5)
            assert server.requests == []
            endpoint = {
                "rate-limit": "limited", "redirect-loop": "loop",
                "mid-rate-limit": "mid-limited",
                "mkv-rate-limit": "mkv-limited",
                "seek-lru": "seek-redirect",
                "ready-idle-disconnect": "seek-redirect",
                "ready-network-change": "seek-redirect",
                "multi-redirect-chain": "seek-chain",
                "high-bitrate-mkv": "high-redirect",
                "multi-seek-mkv": "multi-seek-redirect",
                "http-200-range-zero": "ok200-redirect",
                "http-200-no-range": "no-range.mkv",
                "http-300-redirect": "redirect-300",
                "malformed-302-target": "bad-redirect-target",
                "terminal-302-no-location": "bad302.mkv",
                "unknown-size-416-eof": "unknown-416.mkv",
                "sparse-track-byte-cap": "sparse.mkv",
            }.get(mode, "redirect")
            url = f"http://127.0.0.1:{server.server_port}/{endpoint}"
            run_command(mpv, client, "prefetch-file", url)
            state = wait_state(mpv, client, {2, 3})
            requests = int(get_property(mpv, client, "prefetch-requests"))
            prefetch_bytes = int(get_property(mpv, client, "prefetch-bytes"))
            assert requests == len(server.requests), (requests, server.requests)
            assert prefetch_bytes <= BUDGET
            assert server.sent <= BUDGET
            failure_requests = {
                "rate-limit": 1, "redirect-loop": 17,
                "mid-rate-limit": 2, "mkv-rate-limit": 2,
                "http-200-no-range": 1, "terminal-302-no-location": 2,
                "malformed-302-target": 1,
            }
            if mode in failure_requests:
                assert state == 3, (state, server.requests)
                assert requests == failure_requests[mode], server.requests
                assert get_property(mpv, client, "prefetch-adoptions") == "0"
                assert get_property(mpv, client, "pause") == "yes"
            else:
                assert state == 2, (state, server.requests)
                before = list(server.requests)
                if mode == "seek-lru":
                    offsets = [int(value.split("=")[1].split("-")[0])
                               for path, value in before if path == "/seek.mkv"]
                    assert len(offsets) == 3 and offsets[0] == 0, before
                    assert offsets[1] == TAG_OFFSET and 0 < offsets[2] < TAG_OFFSET, before
                    assert requests == 2 * len(offsets), before
                    release_after_ready(mpv, client, server)
                elif mode == "ready-idle-disconnect":
                    # Observe curl on_done while still in prefetch Ready, before adoption.
                    assert mpv.mpv_request_log_messages(client, b"info") == 0
                    server.drop_now.set()
                    wait_log_contains(mpv, client, (b"curl_request end", b"curl_result=18"), level=b"info")
                    assert int(get_property(mpv, client, "prefetch-state")) == 2
                    assert server.requests == before, server.requests
                elif mode == "ready-network-change":
                    # Network-change signal before pause must defer, not restart speculatively.
                    run_command(mpv, client, "stream-network-changed")
                    settle_until = time.monotonic() + 0.3
                    while time.monotonic() < settle_until:
                        mpv.mpv_wait_event(client, 0.02)
                    assert int(get_property(mpv, client, "prefetch-state")) == 2
                    assert server.requests == before, server.requests
                    server.resume.set()
                elif mode == "high-bitrate-mkv":
                    offsets = [int(value.split("=")[1].split("-")[0])
                               for path, value in before if path == "/high.mkv"]
                    assert len(offsets) == 3 and offsets[0] == 0, before
                    assert offsets[1] == HIGH_TAG_OFFSET and 0 < offsets[2] < HIGH_TAG_OFFSET, before
                    assert prefetch_bytes > 10 * 1024 * 1024, prefetch_bytes
                elif mode == "multi-seek-mkv":
                    offsets = [int(value.split("=")[1].split("-")[0])
                               for path, value in before if path == "/multi-seek.mkv"]
                    assert len(offsets) >= 5 and offsets[0] == 0, before
                    assert offsets[1] == MULTI_SEEK_TAG_OFFSET, before
                    assert requests == 2 * len(offsets), (requests, before)
                elif mode == "multi-redirect-chain":
                    offsets = [int(value.split("=")[1].split("-")[0])
                               for path, value in before if path == "/seek.mkv"]
                    assert len(offsets) == 3 and requests == 3 * len(offsets), (requests, before)
                elif mode == "sparse-track-byte-cap":
                    # Disk caching is deferred until adoption so the 4 MiB demux cap
                    # stops reading well before transferring the full 15+ MiB file.
                    assert prefetch_bytes < len(SPARSE_MKV) - 4 * 1024 * 1024, (prefetch_bytes, len(SPARSE_MKV))
                elif mode == "unknown-size-416-eof":
                    assert requests == 2, before
                run_command(mpv, client, "prefetch-cancel" if mode == "cancel" else "stop")
                if mode == "cancel":
                    assert wait_state(mpv, client, {0}) == 0
                    assert get_property(mpv, client, "pause") == "yes"
                    assert server.requests == before
                else:
                    stopped = wait_event(mpv, client, "end", 5)
                    assert stopped["reason"] == 2, stopped
                    run_command(mpv, client, "loadfile", url)
                    wait_event(mpv, client, 8, 5)
                    assert get_property(mpv, client, "prefetch-adoptions") == "1"
                    # The next file starts from the prepared input, without reopening byte zero.
                    zero_ranges = sum(path in ("/next", "/seek.mkv", "/high.mkv",
                                               "/multi-seek.mkv", "/ok200.mkv",
                                               "/unknown-416.mkv", "/sparse.mkv")
                                      and value.startswith("bytes=0-")
                                      for path, value in server.requests)
                    assert zero_ranges == 1, server.requests
                    run_command(mpv, client, "set", "keep-open", "no")
                    run_command(mpv, client, "set", "pause", "no")
                    ended = wait_event(mpv, client, "end", 15)
                    assert ended["error"] >= 0, ended
                    if mode == "seek-lru":
                        # All clusters fit in the single open-ended prepared response.
                        for _, value in server.requests[len(before):]:
                            start = int(value.split("=")[1].split("-")[0])
                            assert start >= SEEK_ENDS[-1], server.requests
                    elif mode in ("ready-idle-disconnect", "ready-network-change"):
                        continued = [int(value.split("=")[1].split("-")[0])
                                     for path, value in server.requests[len(before):]
                                     if path == "/seek.mkv"]
                        assert continued and continued[0] == SEEK_ENDS[2], server.requests
        if mode in ("adopt", "adopt-lru", "seek-lru", "high-bitrate-mkv",
                    "multi-seek-mkv", "multi-redirect-chain",
                    "ready-idle-disconnect", "ready-network-change",
                    "http-200-range-zero", "http-300-redirect",
                    "unknown-size-416-eof"):
            # The outgoing paused input must not have emitted any audio.
            if mode in ("adopt", "adopt-lru", "http-300-redirect"):
                expected = PCM
            elif mode == "unknown-size-416-eof":
                expected = PCM[:192000]
            else:
                expected = PCM[:10 * 192000]
            assert rendered.read_bytes() == expected
        print(json.dumps({"case": mode, "state": state,
                          "prefetch_bytes": prefetch_bytes,
                          "prefetch_requests": requests, "requests": len(server.requests),
                          "sent": server.sent}), flush=True)


if __name__ == "__main__":
    if len(sys.argv) == 4 and sys.argv[1] == "--child":
        run_case(sys.argv[2], sys.argv[3])
    elif len(sys.argv) in (2, 3):
        cases = ("adopt", "adopt-lru", "seek-lru", "high-bitrate-mkv",
                 "multi-seek-mkv", "multi-redirect-chain",
                 "ready-idle-disconnect", "ready-network-change",
                 "http-200-range-zero", "http-200-no-range",
                 "http-300-redirect", "malformed-302-target",
                 "sparse-track-byte-cap", "terminal-302-no-location",
                 "unknown-size-416-eof", "cancel", "rate-limit",
                 "redirect-loop", "mid-rate-limit", "mkv-rate-limit")
        if len(sys.argv) == 3:
            if sys.argv[2] not in cases:
                raise SystemExit("Unknown prefetch regression case")
            cases = (sys.argv[2],)
        for case in cases:
            with tempfile.TemporaryDirectory(prefix="mpv-prefetch-") as root:
                result = subprocess.run(
                    [sys.executable, "-B", __file__, "--child", sys.argv[1], case],
                    capture_output=True, text=True, timeout=30,
                    env={**os.environ, "TEMP": root, "TMP": root})
            if result.returncode:
                raise RuntimeError(f"{case} exited with {result.returncode}\n"
                                   + result.stdout + result.stderr)
            print(result.stdout.strip(), flush=True)
    else:
        raise SystemExit("usage: libmpv_prefetch.py <libmpv library>")
