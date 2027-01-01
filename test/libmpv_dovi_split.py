#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later

"""Check P7 startup before EOF with absent, present, and late interleaved EL.

Usage: python test/libmpv_dovi_split.py path/to/libmpv-2.dll
Requires ffmpeg (libx265) and ffprobe; all pictures are synthetic.
"""

import json
from pathlib import Path
import struct
import subprocess
import sys
import threading
import time

from libmpv_network_diagnostics import FixtureServer, element, integer
from libmpv_thumbnails import Mpv


def hevc_picture(width, height):
    media = subprocess.check_output([
        "ffmpeg", "-v", "error", "-f", "lavfi", "-i", f"testsrc2=s={width}x{height}",
        "-frames:v", "1", "-c:v", "libx265", "-x265-params",
        "log-level=error:pools=none:frame-threads=1:repeat-headers=1", "-f", "matroska", "-",
    ], timeout=20)
    probe = json.loads(subprocess.check_output([
        "ffprobe", "-v", "error", "-show_data", "-show_entries",
        "packet=data:stream=extradata", "-of", "json", "-",
    ], input=media, timeout=10))

    def unpack(dump):
        return bytes.fromhex(" ".join(line.split(": ", 1)[1].split("  ")[0]
                                      for line in dump.splitlines() if line))

    return (unpack(probe["streams"][0]["extradata"]),
            unpack(probe["packets"][0]["data"]))


def fixture(config, bl, el_src, bl_width, bl_height, first_el):
    header = element("1a45dfa3", element("4282", b"matroska") + integer("4285", 2))
    info = element("1549a966", integer("2ad7b1", 1000000, 3)
                   + element("4489", struct.pack(">d", 12000)))
    mapping = element("41e4", integer("41f0", 1) + element("41e7", b"dvcC")
                      + element("41ed", bytes.fromhex("01000e3760") + bytes(19)))
    track = element("ae", integer("d7", 1) + integer("73c5", 1) + integer("83", 1)
                    + element("86", b"V_MPEGH/ISO/HEVC") + element("63a2", config)
                    + integer("23e383", 40000000, 4) + mapping
                    + element("e0", integer("b0", bl_width) + integer("ba", bl_height)))
    # A second independently decodable picture, wrapped as type-63 EL NALs.
    assert config[21] & 3 == 3
    el = bytearray()
    pos = 0
    while pos < len(el_src):
        size = int.from_bytes(el_src[pos:pos + 4], "big")
        el += struct.pack(">I", size + 2) + b"\x7e\x01" + el_src[pos + 4:pos + 4 + size]
        pos += size + 4
    assert pos == len(el_src)
    clusters = b"".join(element("1f43b675", integer("e7", i * 40, 2)
                                + element("a3", b"\x81\0\0\x80" + bl
                                          + (el if i >= first_el else b"")))
                        for i in range(300))
    padding = element("ec", bytes(2**20))
    media = header + element("18538067", info + element("1654ae6b", track)
                             + clusters + padding)
    return media, len(media) - len(padding)


def exercise(library, demuxer, media, expect_geom_warning):
    with FixtureServer() as server:
        server.media, server.tail_offset = media
        worker = threading.Thread(target=server.serve_forever)
        worker.start()
        try:
            player = Mpv(library)
            try:
                for name, value in (("demuxer", demuxer), ("pause", "no"),
                                    ("cache-pause", "no"), ("vd-lavc-threads", "1")):
                    player.command("set", name, value)
                player.command("loadfile", f"http://127.0.0.1:{server.server_port}/stall")
                decoded = 0
                geom_warnings = 0
                split = restarted = False
                deadline = time.monotonic() + 6
                while time.monotonic() < deadline:
                    event = player.event()
                    text = event.get("log", "")
                    split |= "virtual EL stream" in text
                    decoded += "Decoder format:" in text
                    geom_warnings += "disabling enhancement layer and rendering base layer only" in text
                    restarted |= event["id"] == 21
                    if restarted and (player.property("time-pos") or 0) >= 0.6:
                        break
                assert split and restarted and player.property("vo-configured"), (
                    demuxer, split, restarted, decoded)
                assert (player.property("time-pos") or 0) >= 0.6
                if expect_geom_warning:
                    assert geom_warnings == 1, geom_warnings
                else:
                    assert geom_warnings == 0, geom_warnings
                return decoded
            finally:
                server.release_stall.set()
                player.close()
        finally:
            server.shutdown()
            worker.join()


def fixture_with_audio(config, bl):
    header = element("1a45dfa3", element("4282", b"matroska") + integer("4285", 2))
    info = element("1549a966", integer("2ad7b1", 1000000, 3)
                   + element("4489", struct.pack(">d", 12000)))
    mapping = element("41e4", integer("41f0", 1) + element("41e7", b"dvcC")
                      + element("41ed", bytes.fromhex("01000e3760") + bytes(19)))
    video_track = element("ae", integer("d7", 1) + integer("73c5", 1) + integer("83", 1)
                          + element("86", b"V_MPEGH/ISO/HEVC") + element("63a2", config)
                          + integer("23e383", 40000000, 4) + mapping
                          + element("e0", integer("b0", 96) + integer("ba", 64)))
    audio_info = element("e1", element("b5", struct.pack(">d", 48000.0))
                         + integer("9f", 2) + integer("6264", 16))
    audio_track_1 = element("ae", integer("d7", 2) + integer("73c5", 2) + integer("83", 2)
                            + element("86", b"A_PCM/INT/LIT") + audio_info)
    audio_track_2 = element("ae", integer("d7", 3) + integer("73c5", 3) + integer("83", 2)
                            + element("86", b"A_PCM/INT/LIT") + audio_info)
    assert config[21] & 3 == 3
    el = bytearray()
    pos = 0
    while pos < len(bl):
        size = int.from_bytes(bl[pos:pos + 4], "big")
        el += struct.pack(">I", size + 2) + b"\x7e\x01" + bl[pos + 4:pos + 4 + size]
        pos += size + 4
    assert pos == len(bl)
    # 40ms of 48kHz stereo 16-bit PCM silence = 7680 bytes per block.
    pcm = bytes(48000 // 25 * 4)
    clusters = b"".join(
        element("1f43b675", integer("e7", i * 40, 2)
                + element("a3", b"\x81\0\0\x80" + bl + el)
                + element("a3", b"\x82\0\0\x80" + pcm)
                + element("a3", b"\x83\0\0\x80" + pcm))
        for i in range(150))
    padding = element("ec", bytes(2**20))
    media = header + element("18538067", info
                             + element("1654ae6b", video_track + audio_track_1 + audio_track_2)
                             + clusters + padding)
    return media, len(media) - len(padding)


def exercise_track_switch_and_cache_seek(library, media):
    with FixtureServer() as server:
        server.media, server.tail_offset = media
        worker = threading.Thread(target=server.serve_forever)
        worker.start()
        try:
            player = Mpv(library)
            try:
                for name, value in (("demuxer", "mkv"), ("ao", "null"), ("aid", "1"),
                                    ("cache", "yes"), ("demuxer-max-bytes", "32MiB"),
                                    ("stream-lru-cache", "0"),
                                    ("demuxer-cache-preserve-on-track-switch", "yes"),
                                    ("vd-lavc-threads", "1"), ("pause", "yes")):
                    player.command("set", name, value)
                # Hold the tail at /stall so the cached range stays non-EOF and
                # eligible for cache-preserving refresh seeks.
                player.command("loadfile", f"http://127.0.0.1:{server.server_port}/stall")
                logs = []
                initial_restarted = False
                deadline = time.monotonic() + 8
                while time.monotonic() < deadline:
                    event = player.event()
                    text = event.get("log", "")
                    if text:
                        logs.append(text)
                    initial_restarted |= event["id"] == 21
                    state = player.property("demuxer-cache-state") or {}
                    ranges = state.get("seekable-ranges") or []
                    if (initial_restarted and not state.get("eof-cached")
                            and ranges and ranges[0]["end"] - ranges[0]["start"] >= 4.0):
                        break
                else:
                    raise AssertionError("Initial cache/restart did not settle:\n" + "".join(logs[-30:]))

                seeks_before_switch = (player.property("demuxer-cache-state") or {}).get("debug-low-level-seeks", 0)

                # Switch audio track; EL dp->pos must keep refresh seek viable and
                # preserve the forward video cache rather than skipping refresh or wiping it.
                player.command("set", "aid", "2")
                switched = False
                preserved_logged = False
                deadline = time.monotonic() + 6
                while time.monotonic() < deadline:
                    event = player.event()
                    text = event.get("log", "")
                    if text:
                        logs.append(text)
                        switched |= "Track switched:" in text
                        preserved_logged |= "refresh seek: preserved" in text
                        assert "can't issue refresh seek" not in text, "".join(logs[-40:])
                    if switched and preserved_logged and player.property("aid") == 2:
                        break
                else:
                    raise AssertionError("Audio track switch did not admit cache-preserving refresh seek:\n"
                                         + "".join(logs[-40:]))

                # Release the held tail so the demuxer thread can complete the queued refresh seek.
                server.release_stall.set()
                deadline = time.monotonic() + 6
                while time.monotonic() < deadline:
                    event = player.event()
                    text = event.get("log", "")
                    if text:
                        logs.append(text)
                    state = player.property("demuxer-cache-state") or {}
                    ranges = state.get("seekable-ranges") or []
                    if (state.get("debug-low-level-seeks", 0) > seeks_before_switch
                            and ranges and ranges[0]["end"] >= 4.0):
                        break
                else:
                    raise AssertionError("Queued refresh seek did not complete with preserved cache:\n"
                                         + "".join(logs[-40:]))

                seeks_before_in_cache_seek = (player.property("demuxer-cache-state") or {}).get(
                    "debug-low-level-seeks", 0)

                # In-cache seek must complete with a distinct post-seek restart, zero
                # additional low-level seeks, and retained forward cache coverage.
                player.command("seek", "1.0", "absolute+exact")
                seek_restarted = False
                deadline = time.monotonic() + 6
                while time.monotonic() < deadline:
                    event = player.event()
                    text = event.get("log", "")
                    if text:
                        logs.append(text)
                    seek_restarted |= event["id"] == 21
                    pos = player.property("time-pos")
                    if seek_restarted and pos is not None and 0.9 <= pos <= 1.2:
                        break
                else:
                    raise AssertionError("In-cache seek did not reach target position:\n"
                                         + "".join(logs[-40:]))

                joined = "".join(logs)
                assert "can't issue refresh seek" not in joined, joined
                assert "discarding unseekable range" not in joined, joined
                state = player.property("demuxer-cache-state") or {}
                assert state.get("debug-low-level-seeks", -1) == seeks_before_in_cache_seek, state
                ranges = state.get("seekable-ranges") or []
                assert ranges and ranges[0]["start"] <= 0.1 and ranges[0]["end"] >= 4.0, state
            finally:
                server.release_stall.set()
                player.close()
        finally:
            server.shutdown()
            worker.join()


if __name__ == "__main__":
    library = str(Path(sys.argv[1]).resolve(strict=True))
    config, bl = hevc_picture(96, 64)
    _, el_half = hevc_picture(48, 32)
    for demuxer, first_el in (("mkv", 300), ("lavf", 300), ("mkv", 0), ("mkv", 5)):
        decoded = exercise(
            library, demuxer,
            fixture(config, bl, el_half, 96, 64, first_el),
            expect_geom_warning=False)
        assert decoded == (1 if first_el == 300 else 2), (demuxer, first_el, decoded)
        print(f"PASS {demuxer}: first EL={first_el}, active decoders={decoded}")

    # Cropped BL (96x40) paired with uncropped 1:2 EL (48x32) must warn once
    # and fall back cleanly to BL-only rendering.
    cropped_config, cropped_bl = hevc_picture(96, 40)
    decoded = exercise(
        library, "mkv",
        fixture(cropped_config, cropped_bl, el_half, 96, 40, 0),
        expect_geom_warning=True)
    assert decoded == 2, decoded
    print("PASS mkv: cropped BL (96x40) + uncropped EL (48x32) rejected once and fell back")

    exercise_track_switch_and_cache_seek(library, fixture_with_audio(config, bl))
    print("PASS mkv: P7 audio track switch and in-cache seek preserve cache")
