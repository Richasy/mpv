#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later

"""Prove that the byte-range cache keeps one connection per file region.

The fixture mp4 stores its subtitle samples far away from the audio samples
with the same timestamps, so the mov demuxer alternates between both regions
of the file for every subtitle sample. The fixture server answers the media
URL with a 302 to a freshly signed CDN URL, as an Emby 302 deployment does,
and delays every response, so each region switch that needs a new connection
costs a full redirect chain. The cases verify:

- default: playback is byte-exact and needs only a few redirect chains,
  because each region keeps its own connection;
- legacy: with one connection and no forward reading, the same file needs a
  redirect chain for every region switch, i.e. the fixture reproduces the
  defect the default case guards against;
- exclusive: a server that refuses a request while another response is still
  in flight still plays byte-exact, and the cache falls back to one
  connection after a bounded number of failures;
- ranged-open: an additional connection starts right at the offset it serves,
  and the open-time probe of the file end costs no request from offset 0;
- headers-only: a speculative cursor that receives headers without body
  falls back to the owner without another speculative connection;
- timeline-seek: a held response from the old timeline is closed before the
  new target request, while cached bytes remain usable;
- curl-short-range: with the libcurl backend, playback stays byte-exact when
  the server answers every open-ended range request with a shorter range,
  which libcurl reports as a clean end of the transfer;
- curl-cancel: with the libcurl backend, stopping playback promptly
  interrupts a read that waits for a held response on the stream's own
  connection after an additional connection was opened.
- curl-unknown-range: short responses with an unknown total size continue
  byte-exactly until a terminal 416, but a premature 416 that reports more
  data is a playback error.

The curl cases are skipped when libmpv has no libcurl backend.
"""

import array
import contextlib
import ctypes
import http.server
import json
import os
from pathlib import Path
import re
import select
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse

AUDIO_RATE = 48000
AUDIO_CHANNELS = 2
SECONDS = 12
CHUNK_FRAMES = AUDIO_RATE // 4
# Far beyond the forward-read limit (4 MiB) and every stream buffer.
SUBTITLE_GAP = 24 * 1024 * 1024
# Within the forward-read limit: one subtitle connection reads through.
SUBTITLE_SPACING = 512 * 1024
# Filler between the last subtitle sample and the end of mdat, which keeps
# the subtitle region out of the file tail (see TAIL_THRESHOLD).
TRAILING_FILLER = 4 * 1024 * 1024
# The reported file had a 67-byte box after mdat, so the demuxer read the
# file end while opening it.
TAIL_SIZE = 67
# The reported file was 9.2 GB, so only its last 64 MiB counted as the tail
# that the cache prefetches into. This fixture is far smaller than that
# default threshold; a small threshold keeps the prefetch confined to the
# actual end of the file as it was there.
TAIL_THRESHOLD = "1MiB"
ORIGIN_LATENCY = 0.05
CDN_LATENCY = 0.1
# How long the exclusive server waits for another response to finish before
# refusing. Covers the gap between a client closing one connection and
# opening the next.
EXCLUSIVE_GRACE = 0.05
# Longest range the short-range server returns for one request.
SHORT_RANGE = 1024 * 1024
# Audio bytes the stream's own connection delivers before its response is
# held, enough to open the file and start playback.
HOLD_AFTER = 1024 * 1024
# How quickly stopping must end a file whose read waits for a held response.
STOP_LIMIT = 2.0
# When the server releases a held response if stopping did not end the file.
HOLD_RELEASE = 5.0

MATRIX = struct.pack(">9I", 0x10000, 0, 0, 0, 0x10000, 0, 0, 0, 0x40000000)


def box(kind, *payload):
    data = b"".join(payload)
    return struct.pack(">I4s", 8 + len(data), kind) + data


def full_box(kind, version, flags, *payload):
    return box(kind, struct.pack(">I", (version << 24) | flags), *payload)


def tkhd(track_id, duration_ms, volume):
    return full_box(b"tkhd", 0, 3,
                    struct.pack(">5I", 0, 0, track_id, 0, duration_ms),
                    bytes(8), struct.pack(">4h", 0, 0, volume, 0), MATRIX,
                    struct.pack(">2I", 0, 0))


def mdhd(timescale, duration):
    return full_box(b"mdhd", 0, 0,
                    struct.pack(">4I2H", 0, 0, timescale, duration, 0x55C4, 0))


def hdlr(kind, name):
    return full_box(b"hdlr", 0, 0, struct.pack(">I4s", 0, kind), bytes(12),
                    name + b"\0")


def stco(offsets):
    return full_box(b"stco", 0, 0, struct.pack(">I", len(offsets)),
                    b"".join(struct.pack(">I", offset) for offset in offsets))


DINF = box(b"dinf", full_box(b"dref", 0, 0, struct.pack(">I", 1),
                             full_box(b"url ", 0, 1)))


class Media:
    """The fixture file and the values playback must reproduce from it."""

    def __init__(self):
        frames = AUDIO_RATE * SECONDS
        # Distinct values per frame and channel make any misplaced byte range
        # visible in the decoded output.
        samples = array.array("h", (((n * 7919) % 60001) - 30000
                                    for n in range(frames * AUDIO_CHANNELS)))
        if sys.byteorder != "little":
            samples.byteswap()
        self.pcm = samples.tobytes()
        self.texts = [f"line {n}" for n in range(SECONDS)]
        subtitles = [struct.pack(">H", len(text)) + text.encode()
                     for text in self.texts]

        ftyp = box(b"ftyp", b"isom", struct.pack(">I", 512),
                   b"isom", b"iso2", b"mp41")
        chunk_bytes = CHUNK_FRAMES * AUDIO_CHANNELS * 2
        chunks = frames // CHUNK_FRAMES

        def moov(audio_offsets, subtitle_offsets):
            return box(b"moov", self._mvhd(), self._audio_trak(frames, audio_offsets),
                       self._subtitle_trak(subtitles, subtitle_offsets))

        head = len(ftyp) + len(moov([0] * chunks, [0] * len(subtitles)))
        data_start = head + 8
        audio_offsets = [data_start + n * chunk_bytes for n in range(chunks)]
        self.audio_start = data_start
        self.audio_end = data_start + len(self.pcm)
        self.subtitle_start = self.audio_end + SUBTITLE_GAP
        subtitle_offsets = [self.subtitle_start + n * SUBTITLE_SPACING
                            for n in range(len(subtitles))]
        self.subtitle_end = subtitle_offsets[-1] + len(subtitles[-1])
        self.mdat_end = self.subtitle_end + TRAILING_FILLER

        body = bytearray(b"\xa5" * (self.mdat_end - data_start))
        body[:len(self.pcm)] = self.pcm
        for offset, sample in zip(subtitle_offsets, subtitles):
            body[offset - data_start:offset - data_start + len(sample)] = sample
        header = ftyp + moov(audio_offsets, subtitle_offsets)
        if len(header) != head:
            raise RuntimeError("The moov size changed with its chunk offsets")
        self.data = (header + struct.pack(">I4s", 8 + len(body), b"mdat")
                     + bytes(body) + box(b"free", bytes(TAIL_SIZE - 8)))

    @staticmethod
    def _mvhd():
        return full_box(b"mvhd", 0, 0,
                        struct.pack(">4I", 0, 0, 1000, SECONDS * 1000),
                        struct.pack(">IH", 0x10000, 0x100), bytes(10), MATRIX,
                        bytes(24), struct.pack(">I", 3))

    @staticmethod
    def _audio_trak(frames, offsets):
        # QuickTime-style PCM: one sample per frame, fixed chunk size.
        sowt = box(b"sowt", bytes(6), struct.pack(">H", 1),
                   struct.pack(">2HI", 0, 0, 0),
                   struct.pack(">2HhH", AUDIO_CHANNELS, 16, 0, 0),
                   struct.pack(">I", AUDIO_RATE << 16))
        stbl = box(b"stbl",
                   full_box(b"stsd", 0, 0, struct.pack(">I", 1), sowt),
                   full_box(b"stts", 0, 0, struct.pack(">3I", 1, frames, 1)),
                   full_box(b"stsc", 0, 0,
                            struct.pack(">4I", 1, 1, CHUNK_FRAMES, 1)),
                   full_box(b"stsz", 0, 0,
                            struct.pack(">2I", AUDIO_CHANNELS * 2, frames)),
                   stco(offsets))
        minf = box(b"minf", full_box(b"smhd", 0, 0, struct.pack(">hH", 0, 0)),
                   DINF, stbl)
        mdia = box(b"mdia", mdhd(AUDIO_RATE, frames),
                   hdlr(b"soun", b"SoundHandler"), minf)
        return box(b"trak", tkhd(1, SECONDS * 1000, 0x100), mdia)

    @staticmethod
    def _subtitle_trak(samples, offsets):
        # 3GPP timed text; one sample per chunk so each can live anywhere.
        tx3g = box(b"tx3g", bytes(6), struct.pack(">H", 1),
                   struct.pack(">I", 0), struct.pack(">bb", 1, -1),
                   struct.pack(">I", 0), struct.pack(">4h", 0, 0, 0, 0),
                   struct.pack(">3H2BI", 0, 0, 1, 0, 18, 0xFFFFFFFF),
                   box(b"ftab", struct.pack(">2HB", 1, 1, 5), b"Serif"))
        stbl = box(b"stbl",
                   full_box(b"stsd", 0, 0, struct.pack(">I", 1), tx3g),
                   full_box(b"stts", 0, 0,
                            struct.pack(">3I", 1, len(samples), 1000)),
                   full_box(b"stsc", 0, 0, struct.pack(">4I", 1, 1, 1, 1)),
                   full_box(b"stsz", 0, 0, struct.pack(">2I", 0, len(samples)),
                            b"".join(struct.pack(">I", len(sample))
                                     for sample in samples)),
                   stco(offsets))
        minf = box(b"minf", full_box(b"nmhd", 0, 0), DINF, stbl)
        mdia = box(b"mdia", mdhd(1000, len(samples) * 1000),
                   hdlr(b"sbtl", b"SubtitleHandler"), minf)
        return box(b"trak", tkhd(2, len(samples) * 1000, 0), mdia)


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def setup(self):
        super().setup()
        self.connection.settimeout(10)
        with self.server.lock:
            self.server.connection_count += 1
            self.connection_id = self.server.connection_count

    def log_message(self, *args):
        pass

    def reply_empty(self, status, headers=()):
        self.send_response(status)
        for name, value in headers:
            self.send_header(name, value)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def do_GET(self):
        server = self.server
        if not server.admit(self.connection_id):
            self.reply_empty(503)
            return
        path = urllib.parse.urlsplit(self.path).path
        if path == "/origin/media.mp4":
            now_mono = time.monotonic()
            with server.lock:
                if server.settle_seek_triggered:
                    server.post_trigger_origins.append(now_mono)
                if (server.close_settle_s > 0
                        and server.held.is_set()
                        and server.last_close_at is not None
                        and now_mono - server.last_close_at
                        < server.close_settle_s):
                    server.settle_violations += 1
                    self.reply_empty(403)
                    return
                server.origins.append(time.time())
                signature = len(server.origins)
            time.sleep(ORIGIN_LATENCY)
            self.reply_empty(302, [("Location", f"/cdn/media.mp4?sig={signature}")])
            return
        if path != "/cdn/media.mp4":
            self.reply_empty(404)
            return

        media = server.media
        start, end = 0, len(media) - 1
        requested = self.headers.get("Range")
        if requested:
            match = re.fullmatch(r"bytes=(\d+)-(\d*)", requested)
            if not match:
                self.reply_empty(416)
                return
            start = int(match[1])
            if match[2]:
                end = min(end, int(match[2]))
            if start > end or (server.range_mode == "bad-eof" and
                               start >= SHORT_RANGE):
                total = "*" if server.range_mode == "unknown-eof" else len(media)
                with server.lock:
                    server.range_eofs.append((start, total))
                self.reply_empty(416, [("Content-Range", f"bytes */{total}")])
                return
            if server.short_range:
                end = min(end, start + server.short_range - 1)
        with server.lock:
            server.requests.append((time.time(), self.connection_id, start))
            header_hold = (server.headers_only and not server.header_stalled
                           and server.header_region[0] <= start
                           < server.header_region[1])
            conflict = server.stall_concurrent and bool(
                server.active - {self.connection_id})
            if conflict:
                server.header_conflicts += 1
                header_hold = True
            if header_hold:
                server.header_stalled = True
                server.held_start = start
        # Only a response that starts before the hold offset, i.e. the one
        # the stream's own connection reads the audio from, is held there,
        # unless hold_region targets a specific byte range (e.g. an extra cursor).
        hold_at = server.hold_at
        held, release = server.held, server.release
        if server.hold_region != (0, 0):
            hold = (hold_at is not None
                    and not server.held.is_set()
                    and server.hold_region[0] <= start < server.hold_region[1])
        else:
            hold = (hold_at is not None and start < hold_at
                    and (server.hold_initial or start > 0))
        time.sleep(CDN_LATENCY)
        self.send_response(206 if requested else 200)
        self.send_header("Content-Type", "video/mp4")
        self.send_header("Content-Length", str(end - start + 1))
        self.send_header("Accept-Ranges", "bytes")
        if requested:
            total = "*" if server.range_mode else len(media)
            self.send_header("Content-Range", f"bytes {start}-{end}/{total}")
        self.end_headers()
        server.set_active(self.connection_id, True)
        try:
            if header_hold:
                if server.header_prefix:
                    self.wfile.write(media[start:start + server.header_prefix])
                    start += server.header_prefix
                held.set()
                release.wait(60)
            view = memoryview(media)
            while start <= end:
                size = min(65536, end + 1 - start)
                if hold and start < hold_at:
                    size = min(size, hold_at - start)
                elif hold:
                    held.set()
                    deadline = time.monotonic() + 60
                    while not release.is_set() and time.monotonic() < deadline:
                        readable, _, _ = select.select([self.connection], [], [], 0.05)
                        if not readable:
                            continue
                        try:
                            disconnected = not self.connection.recv(1, socket.MSG_PEEK)
                        except (ConnectionResetError, ConnectionAbortedError):
                            disconnected = True
                        if disconnected:
                            with server.lock:
                                server.old_close_request_count = len(server.requests)
                                server.last_close_at = time.monotonic()
                            self.close_connection = True
                            return
                    hold = False
                self.wfile.write(view[start:start + size])
                start += size
        except OSError:
            # The client abandoned the response; so does this connection.
            self.close_connection = True
        finally:
            server.set_active(self.connection_id, False)


class Server(http.server.ThreadingHTTPServer):
    daemon_threads = True
    block_on_close = False

    def __init__(self, media):
        super().__init__(("127.0.0.1", 0), Handler)
        self.media = media
        self.lock = threading.Lock()
        self.changed = threading.Condition(self.lock)
        self.exclusive = False
        self.reset()

    def reset(self, exclusive=False, short_range=0, hold_at=None, range_mode=None,
              headers_only=False, header_prefix=0, header_region=(0, 0),
              stall_concurrent=False, hold_initial=True,
              hold_region=(0, 0), close_settle_s=0.0):
        with self.lock:
            self.exclusive = exclusive
            self.short_range = short_range
            self.hold_at = hold_at
            self.hold_initial = hold_initial
            self.hold_region = hold_region
            self.close_settle_s = close_settle_s
            self.last_close_at = None
            self.settle_violations = 0
            self.settle_seek_triggered = False
            self.post_trigger_origins = []
            self.range_mode = range_mode
            self.headers_only = headers_only
            self.header_stalled = False
            self.header_prefix = header_prefix
            self.header_region = header_region
            self.held_start = None
            self.stall_concurrent = stall_concurrent
            self.header_conflicts = 0
            self.old_close_request_count = None
            self.range_eofs = []
            self.held = threading.Event()
            self.release = threading.Event()
            self.connection_count = getattr(self, "connection_count", 0)
            self.origins = []
            self.requests = []
            self.refused = 0
            self.active = set()

    def set_active(self, connection_id, active):
        with self.changed:
            if active:
                self.active.add(connection_id)
            else:
                self.active.discard(connection_id)
            self.changed.notify_all()

    def admit(self, connection_id):
        """Refuse a request while another connection's response is in flight."""
        with self.changed:
            if not self.exclusive:
                return True
            deadline = time.monotonic() + EXCLUSIVE_GRACE
            while self.active - {connection_id}:
                left = deadline - time.monotonic()
                if left <= 0:
                    self.refused += 1
                    return False
                self.changed.wait(left)
            return True


@contextlib.contextmanager
def serve(media):
    server = Server(media)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        yield server
    finally:
        server.shutdown()
        server.server_close()
        thread.join(timeout=5)


class Event(ctypes.Structure):
    _fields_ = [
        ("event_id", ctypes.c_int),
        ("error", ctypes.c_int),
        ("reply_userdata", ctypes.c_uint64),
        ("data", ctypes.c_void_p),
    ]


class EndFile(ctypes.Structure):
    _fields_ = [("reason", ctypes.c_int), ("error", ctypes.c_int)]


class LogMessage(ctypes.Structure):
    _fields_ = [
        ("prefix", ctypes.c_char_p),
        ("level", ctypes.c_char_p),
        ("text", ctypes.c_char_p),
        ("log_level", ctypes.c_int),
    ]


EVENT_LOG_MESSAGE = 2
EVENT_END_FILE = 7
EVENT_PLAYBACK_RESTART = 21
MPV_ERROR_OPTION_NOT_FOUND = -5
CURL = {"curl-enabled": "yes"}


def load_libmpv(stack, library):
    if os.name == "nt":
        stack.enter_context(os.add_dll_directory(str(Path(library).parent)))
    mpv = ctypes.CDLL(library)
    mpv.mpv_create.restype = ctypes.c_void_p
    mpv.mpv_set_option_string.argtypes = [
        ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p,
    ]
    mpv.mpv_initialize.argtypes = [ctypes.c_void_p]
    mpv.mpv_request_log_messages.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
    mpv.mpv_command.argtypes = [
        ctypes.c_void_p, ctypes.POINTER(ctypes.c_char_p),
    ]
    mpv.mpv_get_property_string.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
    mpv.mpv_get_property_string.restype = ctypes.c_void_p
    mpv.mpv_free.argtypes = [ctypes.c_void_p]
    mpv.mpv_free.restype = None
    mpv.mpv_wait_event.argtypes = [ctypes.c_void_p, ctypes.c_double]
    mpv.mpv_wait_event.restype = ctypes.POINTER(Event)
    mpv.mpv_terminate_destroy.argtypes = [ctypes.c_void_p]
    mpv.mpv_terminate_destroy.restype = None
    return mpv


def create_client(stack, mpv, options):
    """An initialized client with options applied over the shared settings."""
    client = mpv.mpv_create()
    if not client:
        raise RuntimeError("Could not create the native client")
    stack.callback(mpv.mpv_terminate_destroy, client)
    if mpv.mpv_request_log_messages(client, b"v") < 0:
        raise RuntimeError("Native diagnostic subscription failed")
    settings = {
        "config": "no",
        "load-scripts": "no",
        "terminal": "no",
        "ytdl": "no",
        "vo": "null",
        "untimed": "yes",
        "cache": "yes",
        "demuxer-max-bytes": "256MiB",
        "demuxer-max-back-bytes": "256MiB",
        "network-timeout": "10",
        "curl-enabled": "no",
        "stream-lru-cache-tail-threshold": TAIL_THRESHOLD,
        # Deterministic failures: no reconnects inside libavformat.
        "stream-lavf-o": "reconnect=0,reconnect_on_network_error=0",
    }
    settings.update(options)
    for name, value in settings.items():
        result = mpv.mpv_set_option_string(client, name.encode(), value.encode())
        # A libmpv without libcurl has no curl options to turn off.
        if result < 0 and not (name == "curl-enabled" and value == "no" and
                               result == MPV_ERROR_OPTION_NOT_FOUND):
            raise RuntimeError(f"Native option rejected: {name}")
    if mpv.mpv_initialize(client) < 0:
        raise RuntimeError("Native initialization failed")
    return client


def run_command(mpv, client, *words):
    argv = (ctypes.c_char_p * (len(words) + 1))(*[w.encode() for w in words], None)
    if mpv.mpv_command(client, argv) < 0:
        raise RuntimeError(f"Native command failed: {words}")


def get_property(mpv, client, name):
    value = mpv.mpv_get_property_string(client, name.encode())
    if not value:
        return None
    try:
        return ctypes.string_at(value).decode("utf-8", errors="replace")
    finally:
        mpv.mpv_free(value)


def run_client(library, url, options, pcm_path, count):
    with contextlib.ExitStack() as stack:
        mpv = load_libmpv(stack, library)
        client = create_client(stack, mpv, {
            "ao": "pcm",
            "ao-pcm-file": pcm_path,
            "ao-pcm-waveheader": "no",
            "keep-open": "yes",
            "sid": "1",
            **options,
        })

        lines = []

        def command(*words):
            run_command(mpv, client, *words)

        def prop(name):
            return get_property(mpv, client, name)

        def pump(timeout, until):
            deadline = time.monotonic() + timeout
            while time.monotonic() < deadline:
                event = mpv.mpv_wait_event(client, 0.05).contents
                if event.event_id == EVENT_LOG_MESSAGE:
                    message = ctypes.cast(event.data, ctypes.POINTER(LogMessage)).contents
                    text = message.text.decode("utf-8", errors="replace")
                    if ("lru_cache:" in text or "reopen" in text
                            or text.startswith("curl_request ")):
                        lines.append(text.rstrip())
                elif event.event_id == EVENT_END_FILE:
                    end = ctypes.cast(event.data, ctypes.POINTER(EndFile)).contents
                    if until != "ended":
                        raise RuntimeError(
                            f"Unexpected end-file: reason={end.reason}, error={end.error}\n"
                            + "\n".join(lines[-20:]))
                    return None
                if until == "restart" and event.event_id == EVENT_PLAYBACK_RESTART:
                    return None
                if until == "eof" and prop("eof-reached") == "yes":
                    return time.time()
            raise TimeoutError(f"Native playback did not reach {until}\n"
                               + "\n".join(lines[-20:]))

        command("loadfile", url)
        eof_time = pump(90, "eof")
        command("set", "pause", "yes")

        texts = []
        for n in range(count):
            command("seek", f"{n + 0.5}", "absolute+exact")
            pump(10, "restart")
            deadline = time.monotonic() + 2
            text = prop("sub-text")
            while text != f"line {n}" and time.monotonic() < deadline:
                mpv.mpv_wait_event(client, 0.02)
                text = prop("sub-text")
            texts.append(text)

        # Stopping frees the stream, which logs the cache statistics.
        command("stop")
        pump(10, "ended")
        print(json.dumps({"eof_time": eof_time, "texts": texts, "log": lines}),
              flush=True)


def run_stop_client(library, url, options):
    """Play url until a line on stdin asks to stop, then report how long
    stopping took to end the file."""
    with contextlib.ExitStack() as stack:
        mpv = load_libmpv(stack, library)
        client = create_client(stack, mpv, {"ao": "null", "sid": "no", **options})
        asked = threading.Event()
        threading.Thread(target=lambda: (sys.stdin.readline(), asked.set()),
                         daemon=True).start()
        run_command(mpv, client, "loadfile", url)
        opened = 0
        stopped = None
        while True:
            event = mpv.mpv_wait_event(client, 0.05).contents
            if event.event_id == EVENT_LOG_MESSAGE:
                message = ctypes.cast(event.data, ctypes.POINTER(LogMessage)).contents
                text = message.text.decode("utf-8", errors="replace")
                if stopped is None and "lru_cache: opened connection" in text:
                    opened += 1
            elif event.event_id == EVENT_END_FILE:
                if stopped is None:
                    raise RuntimeError("The file ended before playback was stopped")
                latency = time.monotonic() - stopped
                break
            if stopped is None and asked.is_set():
                stopped = time.monotonic()
                run_command(mpv, client, "stop")
        print(json.dumps({"latency": latency, "opened": opened}), flush=True)


def run_range_client(library, url, pcm_path):
    with contextlib.ExitStack() as stack:
        mpv = load_libmpv(stack, library)
        client = create_client(stack, mpv, {
            **CURL,
            "ao": "pcm",
            "ao-pcm-file": pcm_path,
            "ao-pcm-waveheader": "no",
            "audio-format": "s16",
            "audio-samplerate": str(AUDIO_RATE),
            "audio-channels": "stereo",
            "keep-open": "no",
            "sid": "no",
            "cache": "no",
            "stream-lru-cache": "0",
            "demuxer": "rawaudio",
            "demuxer-rawaudio-rate": str(AUDIO_RATE),
            "demuxer-rawaudio-channels": "stereo",
            "demuxer-rawaudio-format": "s16le",
        })
        run_command(mpv, client, "loadfile", url)
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            event = mpv.mpv_wait_event(client, 0.05).contents
            if event.event_id == EVENT_END_FILE:
                end = ctypes.cast(event.data, ctypes.POINTER(EndFile)).contents
                print(json.dumps({"reason": end.reason, "error": end.error}),
                      flush=True)
                return
        raise TimeoutError("Unknown-size range playback did not finish")


def run_seek_client(library, url, options):
    with contextlib.ExitStack() as stack:
        mpv = load_libmpv(stack, library)
        client = create_client(stack, mpv, {
            "ao": "null",
            "pause": "yes",
            "untimed": "no",
            "cache-pause": "no",
            "demuxer-max-bytes": "64KiB",
            "demuxer-max-back-bytes": "0",
            "demuxer-readahead-secs": "0",
            "stream-buffer-size": "64KiB",
            "demuxer": "rawaudio",
            "demuxer-rawaudio-rate": str(AUDIO_RATE),
            "demuxer-rawaudio-channels": "stereo",
            "demuxer-rawaudio-format": "s16le",
            **options,
        })
        run_command(mpv, client, "loadfile", url)
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            if mpv.mpv_wait_event(client, 0.05).contents.event_id == 8:
                break
        else:
            raise TimeoutError("The paused seek fixture did not load")
        if sys.stdin.readline() != "seek\n":
            raise RuntimeError("The seek fixture was not admitted by its held-response gate")
        run_command(mpv, client, "seek", "60", "absolute+exact")
        run_command(mpv, client, "set", "pause", "no")
        started = time.monotonic()
        confirmed = None
        while time.monotonic() - started < 6:
            mpv.mpv_wait_event(client, 0.05)
            position = get_property(mpv, client, "time-pos")
            if (position is not None and 60 <= float(position) < 61
                    and get_property(mpv, client, "seeking") == "no"
                    and get_property(mpv, client, "paused-for-cache") == "no"):
                confirmed = time.monotonic() - started
                break
        run_command(mpv, client, "stop")
        print(json.dumps({"confirmedSeconds": confirmed}), flush=True)


def run_case(library, server, media, name, options, **server_modes):
    server.reset(**server_modes)
    url = f"http://127.0.0.1:{server.server_port}/origin/media.mp4"
    with tempfile.TemporaryDirectory(prefix="mpv-network-cursors-") as directory:
        pcm_path = str(Path(directory, "audio.pcm"))
        try:
            result = subprocess.run(
                [sys.executable, str(Path(__file__).resolve()), "--child",
                 library, url, json.dumps(options), pcm_path, str(len(media.texts))],
                capture_output=True, text=True, timeout=180,
            )
        finally:
            server.release.set()
        if result.returncode:
            raise RuntimeError(f"{name}: {result.stdout}{result.stderr}")
        report = json.loads(result.stdout.strip().splitlines()[-1])
        pcm = Path(pcm_path).read_bytes()

    if pcm != media.pcm:
        size = min(len(pcm), len(media.pcm))
        first = next((n for n in range(size) if pcm[n] != media.pcm[n]), size)
        raise RuntimeError(f"{name}: decoded audio differs at byte {first} "
                           f"({len(pcm)} of {len(media.pcm)} bytes)")
    if report["texts"] != media.texts:
        raise RuntimeError(f"{name}: subtitles {report['texts']} != {media.texts}")

    with server.lock:
        until = report["eof_time"]
        origins = [t for t in server.origins if t <= until]
        requests = [r for r in server.requests if r[0] <= until]
        refused = server.refused
    return report["log"], origins, requests, refused


def check_default(library, server, media):
    log, origins, requests, _ = run_case(library, server, media, "default", {})
    if not any("peak_connections=2" in line for line in log):
        raise RuntimeError("default: interleaved playback did not use both regions")
    if len(origins) > 4:
        raise RuntimeError(f"default: {len(origins)} redirect chains, expected at "
                           f"most 4\n" + "\n".join(log))
    print(f"PASS cursors/default ({len(origins)} redirect chains)", flush=True)

    # The first request opens the file; every later one must start where
    # the connection that issued it is needed.
    from_start = [r for r in requests if r[2] == 0]
    if len(from_start) != 1:
        raise RuntimeError(f"ranged-open: {len(from_start)} requests from offset 0 "
                           f"in {[(r[1], r[2]) for r in requests]}")
    probe = [r for r in requests if r[2] >= media.mdat_end]
    in_subtitles = [r for r in requests
                    if media.subtitle_start <= r[2] < media.subtitle_end]
    if not probe or not in_subtitles:
        raise RuntimeError(f"ranged-open: no ranged request for the file end or the "
                           f"subtitle region in {[(r[1], r[2]) for r in requests]}")
    print("PASS cursors/ranged-open", flush=True)


def check_legacy(library, server, media):
    options = {"stream-lru-cache-cursors": "1",
               "stream-lru-cache-read-through": "0"}
    log, origins, _, _ = run_case(library, server, media, "legacy", options)
    if len(origins) < len(media.texts):
        raise RuntimeError(f"legacy: {len(origins)} redirect chains; the fixture "
                           f"no longer forces a switch per subtitle sample")
    print(f"PASS cursors/legacy ({len(origins)} redirect chains)", flush=True)


def check_exclusive(library, server, media):
    log, _, _, refused = run_case(library, server, media, "exclusive", {},
                                  exclusive=True)
    failed_opens = sum("could not open connection" in line for line in log)
    if refused < 1 or failed_opens > 2 or not any(
            "continuing with one" in line for line in log):
        raise RuntimeError(f"exclusive: refused={refused} failed_opens={failed_opens}\n"
                           + "\n".join(log))
    print(f"PASS cursors/exclusive ({refused} refused requests)", flush=True)


def check_headers_only(library, server, media, options=None, prefix=0):
    name = ("prefix-stall" if prefix else "headers-only") + (
        "-curl" if options else "-lavf")
    log, _, requests, _ = run_case(
        library, server, media, name, options or {},
        headers_only=True, header_prefix=prefix,
        header_region=(media.subtitle_start, media.subtitle_end))
    failed = [line for line in log if "failed to qualify read progress" in line]
    opened = [line for line in log if "lru_cache: opened connection" in line]
    tail = [request for request in requests
            if server.held_start is not None
            and server.held_start <= request[2] <= server.held_start + prefix]
    if (len(failed) != 1 or len(opened) != 1 or len(tail) < 2
            or tail[0][2] + prefix != tail[1][2]
            or tail[1][0] - tail[0][0] >= 8):
        raise RuntimeError(
            f"{name}: failed={len(failed)} opened={len(opened)} "
            f"tail={[(request[1], request[2]) for request in tail]}\n"
            + "\n".join(log))
    summary = [line for line in log if "lru_cache: hits=" in line]
    if options and (not summary or "reconnects=0" not in summary[-1]):
        raise RuntimeError(
            f"{name}: healthy curl owner forced reconnect after extra-cursor failure\n"
            + "\n".join(log))
    print(f"PASS cursors/{name} "
          f"(owner recovered in {tail[1][0] - tail[0][0]:.3f}s)", flush=True)


def check_timeline_seek(library, server, options=None):
    server.reset(stall_concurrent=True, hold_at=128 * 1024)
    url = f"http://127.0.0.1:{server.server_port}/origin/media.mp4"
    process = subprocess.Popen(
        [sys.executable, str(Path(__file__).resolve()), "--seek-child",
         library, url, json.dumps(options or {})],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        text=True)
    try:
        if not server.held.wait(5):
            raise RuntimeError("timeline-seek: the original response was not held")
        with server.lock:
            if len(server.active) != 1:
                raise RuntimeError("timeline-seek: no exclusive active old response")
        output, error = process.communicate("seek\n", timeout=20)
    finally:
        server.release.set()
        if process.poll() is None:
            process.kill()
            process.communicate()
    if process.returncode:
        raise RuntimeError(f"timeline-seek: {output}{error}")
    report = json.loads(output.strip().splitlines()[-1])
    with server.lock:
        conflicts = server.header_conflicts
        requests = list(server.requests)
        closed_after = server.old_close_request_count
    targets = [request for request in requests
               if request[2] == 60 * AUDIO_RATE * 4]
    if (report["confirmedSeconds"] is None or report["confirmedSeconds"] >= 3
            or conflicts or not targets or closed_after is None
            or closed_after > requests.index(targets[0])):
        raise RuntimeError(f"timeline-seek: {report}, conflicts={conflicts}")
    backend = "curl" if options else "lavf"
    print(f"PASS cursors/timeline-seek-{backend} "
          f"({report['confirmedSeconds']:.3f}s, no retained response)", flush=True)


def curl_available(library):
    """Whether libmpv has the libcurl HTTP backend."""
    with contextlib.ExitStack() as stack:
        mpv = load_libmpv(stack, library)
        client = mpv.mpv_create()
        if not client:
            raise RuntimeError("Could not create the native client")
        stack.callback(mpv.mpv_terminate_destroy, client)
        result = mpv.mpv_set_option_string(client, b"curl-enabled", b"yes")
        if result not in (0, MPV_ERROR_OPTION_NOT_FOUND):
            raise RuntimeError(f"Native option rejected: curl-enabled ({result})")
        return result == 0


def check_curl_short_range(library, server, media):
    log, _, requests, _ = run_case(library, server, media, "curl-short-range",
                                   CURL, short_range=SHORT_RANGE)
    starts = {request[2] for request in requests if request[2] < media.audio_end}
    if not any(start + SHORT_RANGE in starts for start in starts):
        raise RuntimeError("curl-short-range: no continuation after the first "
                           "shortened range\n" + "\n".join(log))
    print(f"PASS cursors/curl-short-range ({len(requests)} requests)", flush=True)


def check_curl_unknown_ranges(library, media):
    for mode in ("unknown", "unknown-eof", "bad-eof"):
        with serve(media.pcm) as server, \
                tempfile.TemporaryDirectory(prefix="mpv-unknown-range-") as directory:
            server.reset(short_range=SHORT_RANGE, range_mode=mode)
            pcm_path = str(Path(directory, "audio.pcm"))
            result = subprocess.run(
                [sys.executable, str(Path(__file__).resolve()), "--range-child",
                 library, f"http://127.0.0.1:{server.server_port}/cdn/media.mp4",
                 pcm_path],
                capture_output=True, text=True, timeout=30,
            )
            if result.returncode:
                raise RuntimeError(f"curl-{mode}: {result.stdout}{result.stderr}")
            report = json.loads(result.stdout.strip().splitlines()[-1])
            pcm = Path(pcm_path).read_bytes()
            with server.lock:
                terminals = list(server.range_eofs)
                starts = [request[2] for request in server.requests]
            if not terminals or starts[0] != 0:
                raise RuntimeError(f"curl-{mode}: missing range/416 coverage")
            if mode == "bad-eof":
                if report["reason"] != 4 or report["error"] >= 0:
                    raise RuntimeError(f"curl-{mode}: expected playback error, "
                                       f"got {report}")
                if any(start >= total for start, total in terminals):
                    raise RuntimeError(f"curl-{mode}: 416 was not premature")
            else:
                if report["reason"] != 0 or report["error"] != 0:
                    raise RuntimeError(f"curl-{mode}: expected normal EOF, got {report}")
                if pcm != media.pcm:
                    raise RuntimeError(f"curl-{mode}: decoded audio differs "
                                       f"({len(pcm)} of {len(media.pcm)} bytes)")
                if len(starts) < 2 or any(start != len(media.pcm)
                                          for start, _ in terminals):
                    raise RuntimeError(f"curl-{mode}: did not read through the end")
            print(f"PASS cursors/curl-{mode}", flush=True)


def run_settle_seek_client(library, url, options):
    """Open an interleaved file until a second LRU cursor is active, then seek
    to a distant uncached offset so stream_lru_cache_reset_connections closes
    the extra cursor and must wait its settle window before issuing the owner's
    new request."""
    with contextlib.ExitStack() as stack:
        mpv = load_libmpv(stack, library)
        client = create_client(stack, mpv, {
            "ao": "null",
            "sid": "1",
            "pause": "no",
            "untimed": "no",
            "cache-pause": "no",
            "demuxer-max-bytes": "64KiB",
            "demuxer-max-back-bytes": "0",
            "demuxer-readahead-secs": "0",
            "stream-buffer-size": "64KiB",
            **options,
        })
        lines = []

        def pump_until(timeout, predicate):
            deadline = time.monotonic() + timeout
            while time.monotonic() < deadline:
                event = mpv.mpv_wait_event(client, 0.05).contents
                if event.event_id == EVENT_LOG_MESSAGE:
                    message = ctypes.cast(event.data, ctypes.POINTER(LogMessage)).contents
                    text = message.text.decode("utf-8", errors="replace").rstrip()
                    if "lru_cache:" in text or "HTTP error" in text or "reopen" in text:
                        lines.append(text)
                elif event.event_id == EVENT_END_FILE:
                    end = ctypes.cast(event.data, ctypes.POINTER(EndFile)).contents
                    if predicate == "ended":
                        return end.reason
                    raise RuntimeError(
                        f"Unexpected end-file: reason={end.reason}, error={end.error}\n"
                        + "\n".join(lines[-20:]))
                if callable(predicate) and predicate(event):
                    return True
            raise TimeoutError("Timed out waiting for settle-seek stage\n"
                               + "\n".join(lines[-20:]))

        run_command(mpv, client, "loadfile", url)
        pump_until(15, lambda _ev: any(
            "lru_cache: opened connection" in line for line in lines))
        if sys.stdin.readline() != "seek\n":
            raise RuntimeError("Settle-seek fixture did not receive seek trigger")
        run_command(mpv, client, "seek", "11", "absolute+exact")
        pump_until(10, lambda _ev: (
            (pos := get_property(mpv, client, "time-pos")) is not None
            and float(pos) >= 10.5
            and get_property(mpv, client, "seeking") == "no"))
        run_command(mpv, client, "stop")
        pump_until(10, "ended")
        print(json.dumps({"log": lines}), flush=True)


def check_timeline_seek_settle(library, server, media, options=None):
    # Hold the subtitle cursor's response after its initial 256 KiB fetch so
    # startup finishes with 2 active connections, and closing the extra cursor
    # during a timeline seek records an exact server-side disconnect time;
    # reject any /origin request arriving within 80ms with HTTP 403.
    server.reset(
        hold_at=media.subtitle_start + 256 * 1024,
        hold_region=(media.subtitle_start - 64 * 1024, media.subtitle_end),
        close_settle_s=0.08,
    )
    url = f"http://127.0.0.1:{server.server_port}/origin/media.mp4"
    process = subprocess.Popen(
        [sys.executable, str(Path(__file__).resolve()), "--settle-seek-child",
         library, url, json.dumps(options or {})],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        text=True)
    try:
        if not server.held.wait(10):
            raise RuntimeError("timeline-seek-settle: extra cursor response was not held")
        with server.lock:
            server.settle_seek_triggered = True
        output, error = process.communicate("seek\n", timeout=20)
    finally:
        server.release.set()
        if process.poll() is None:
            process.kill()
            process.communicate()
    if process.returncode:
        raise RuntimeError(f"timeline-seek-settle: {output}{error}")
    report = json.loads(output.strip().splitlines()[-1])
    lines = report["log"]
    with server.lock:
        violations = server.settle_violations
        last_close_at = server.last_close_at
        post_origins = list(server.post_trigger_origins)
    if violations:
        raise RuntimeError(
            f"timeline-seek-settle: {violations} request(s) violated 80ms close settle\n"
            + "\n".join(lines))
    if last_close_at is None or not post_origins:
        raise RuntimeError(
            f"timeline-seek-settle: missing close/origin evidence "
            f"(last_close_at={last_close_at}, post_origins={post_origins})\n"
            + "\n".join(lines))
    delta = post_origins[0] - last_close_at
    if delta < 0.08:
        raise RuntimeError(
            f"timeline-seek-settle: first post-seek origin arrived {delta:.3f}s "
            f"after extra cursor close (< 0.08s)\n" + "\n".join(lines))
    if not any("timeline seek retires 2 region connections" in line for line in lines):
        raise RuntimeError("timeline-seek-settle: did not retire 2 connections\n"
                           + "\n".join(lines))
    summary = [line for line in lines if "lru_cache: hits=" in line]
    if options and (not summary or "reconnects=0" not in summary[-1]):
        raise RuntimeError("timeline-seek-settle-curl: healthy curl seek forced reconnect\n"
                           + "\n".join(lines))
    backend = "curl" if options else "lavf"
    print(f"PASS cursors/timeline-seek-settle-{backend}", flush=True)


def check_curl_cancel(library, server, media):
    server.reset(hold_at=media.audio_start + HOLD_AFTER, hold_initial=False)
    url = f"http://127.0.0.1:{server.server_port}/origin/media.mp4"
    process = subprocess.Popen(
        [sys.executable, str(Path(__file__).resolve()), "--stop-child",
         library, url, json.dumps({**CURL, "sid": "1"})],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        text=True,
    )
    released = False
    try:
        deadline = time.monotonic() + 60
        while not server.held.wait(0.1):
            if process.poll() is not None:
                out, err = process.communicate()
                raise RuntimeError("curl-cancel: the client exited before the "
                                   f"audio response was held: {out}{err}")
            if time.monotonic() > deadline:
                raise RuntimeError("curl-cancel: the audio response was never held")
        # Let the demuxer consume the delivered bytes and wait for more.
        time.sleep(1)
        process.stdin.write("stop\n")
        process.stdin.flush()
        try:
            out, err = process.communicate(timeout=HOLD_RELEASE)
        except subprocess.TimeoutExpired:
            released = True
            server.release.set()
            out, err = process.communicate(timeout=60)
    finally:
        server.release.set()
        if process.poll() is None:
            process.kill()
            process.communicate()
    if process.returncode:
        raise RuntimeError(f"curl-cancel: {out}{err}")
    report = json.loads(out.strip().splitlines()[-1])
    if not report["opened"]:
        raise RuntimeError("curl-cancel: no additional connection was open when "
                           "playback was stopped")
    if released or report["latency"] > STOP_LIMIT:
        raise RuntimeError(f"curl-cancel: stopping took {report['latency']:.2f} s"
                           + (", until the server released the held response"
                              if released else ""))
    print(f"PASS cursors/curl-cancel ({report['latency']:.2f} s)", flush=True)


def main(library):
    media = Media()
    with serve(media.data) as server:
        check_default(library, server, media)
        check_legacy(library, server, media)
        check_exclusive(library, server, media)
        check_headers_only(library, server, media)
        check_headers_only(library, server, media, prefix=1)
        check_timeline_seek(library, server)
        check_timeline_seek_settle(library, server, media)
        if curl_available(library):
            check_headers_only(library, server, media, CURL)
            check_headers_only(library, server, media, CURL, prefix=1)
            check_timeline_seek(library, server, CURL)
            check_timeline_seek_settle(library, server, media, CURL)
            check_curl_short_range(library, server, media)
            check_curl_unknown_ranges(library, media)
            check_curl_cancel(library, server, media)
        else:
            print("SKIP cursors/curl-* (libmpv has no libcurl backend)", flush=True)


if __name__ == "__main__":
    if len(sys.argv) == 7 and sys.argv[1] == "--child":
        run_client(sys.argv[2], sys.argv[3], json.loads(sys.argv[4]),
                   sys.argv[5], int(sys.argv[6]))
    elif len(sys.argv) == 5 and sys.argv[1] == "--stop-child":
        run_stop_client(sys.argv[2], sys.argv[3], json.loads(sys.argv[4]))
    elif len(sys.argv) == 5 and sys.argv[1] == "--range-child":
        run_range_client(sys.argv[2], sys.argv[3], sys.argv[4])
    elif len(sys.argv) == 5 and sys.argv[1] == "--seek-child":
        run_seek_client(sys.argv[2], sys.argv[3], json.loads(sys.argv[4]))
    elif len(sys.argv) == 5 and sys.argv[1] == "--settle-seek-child":
        run_settle_seek_client(sys.argv[2], sys.argv[3], json.loads(sys.argv[4]))
    elif len(sys.argv) == 2:
        main(str(Path(sys.argv[1]).resolve(strict=True)))
    else:
        raise SystemExit("usage: libmpv_network_cursors.py <libmpv shared library>")
