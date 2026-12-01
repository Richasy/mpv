#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Loopback-only repeated body interruptions against the production runtime."""
import contextlib
import ctypes
import importlib.util
import os
from pathlib import Path
import re
import shutil
import sys
import time

spec = importlib.util.spec_from_file_location(
    "dash_fixture", Path(__file__).with_name("libmpv_dash_source.py"))
fixture = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fixture)


def run_case(mpv, tracks, role, mode):
    with fixture.serve(tracks) as server:
        server.disconnect_role = role
        server.disconnect_attempts = (
            7 if mode == "progress" else 3 if mode == "spaced-progress" else 100)
        server.disconnect_bytes = (
            1048576 if mode in ("progress", "spaced-progress")
            else 65536 if mode == "spaced-tiny" else 1)
        if mode == "http-503":
            server.full_body_roles.add(role)
            server.full_body_status[role] = 503
            server.full_body_payloads[role] = tracks[role][:32768]
            server.full_body_lengths[role] = len(tracks[role])
        if mode in ("progress", "spaced-progress", "spaced-tiny"):
            server.disconnect_min_payload = 1048577
        if mode == "spaced-progress":
            server.disconnect_pace_seconds = 2.8
            server.disconnect_pace_after_first = True
        elif mode == "spaced-tiny":
            server.disconnect_pace_seconds = 1.0
            server.disconnect_pace_after_first = True
        retries = 0 if mode == "disabled" else 5
        timeout = "2" if mode in ("spaced-progress", "spaced-tiny") else "6"
        with fixture.client(mpv, {
            "pause": "no", "speed": "100", "keep-open": "no",
            "network-timeout": timeout, "curl-max-retries": str(retries),
            "demuxer-lavf-o": "use_mfra_for=0",
        }) as handle:
            source = fixture.source_for(server)
            source.duration_seconds = 450
            assert mpv.mpv_dash_source_load(handle, ctypes.byref(source)) == 0
            generation = fixture.snapshot(mpv, handle).generation
            maximum = 0.0
            recovery_events = []
            deadline = time.monotonic() + 30
            while time.monotonic() < deadline:
                event = mpv.mpv_wait_event(handle, 0.02).contents
                if event.event_id == fixture.LOG_MESSAGE:
                    message = ctypes.cast(
                        event.data, ctypes.POINTER(fixture.LogMessage)).contents
                    text = ctypes.string_at(message.text).decode("utf-8", "replace")
                    if "DASH recovery:" in text:
                        recovery_events.append(dict(re.findall(
                            r"(stream|track|phase|action|reason|curl|attempt|limit|delay_ms|remaining_ms)=(-?\d+)",
                            text)))
                position = fixture.prop(mpv, handle, "time-pos")
                if position:
                    maximum = max(maximum, float(position))
                if event.event_id != fixture.END_FILE:
                    continue
                reason = ctypes.cast(
                    event.data, ctypes.POINTER(fixture.EndFile)).contents.reason
                state = fixture.snapshot(mpv, handle)
                for _ in range(10):
                    tail = mpv.mpv_wait_event(handle, 0.01).contents
                    if tail.event_id == fixture.LOG_MESSAGE:
                        message = ctypes.cast(
                            tail.data, ctypes.POINTER(fixture.LogMessage)).contents
                        text = ctypes.string_at(message.text).decode("utf-8", "replace")
                        if "DASH recovery:" in text:
                            recovery_events.append(dict(re.findall(
                                r"(stream|track|phase|action|reason|curl|attempt|limit|delay_ms|remaining_ms)=(-?\d+)",
                                text)))
                    elif tail.event_id == 0:
                        break
                requests = server.requests_for(role)
                offsets = [request[1] for request in requests]
                assert state.generation == generation, "Recovery recreated the source"
                if mode in ("progress", "spaced-progress"):
                    expected_disconnects = 7 if mode == "progress" else 3
                    assert reason == 0 and state.failure == 0 and maximum > 440, (
                        "Progressing transfers stopped unexpectedly",
                        role, mode, reason, state.failure, maximum, offsets,
                        recovery_events,
                        fixture.prop(mpv, handle, "rodel-dash-transfer"))
                    assert len(server.disconnections) == expected_disconnects, server.disconnections
                    continuations = [start + received for start, received
                                     in server.disconnections if start > 0]
                    assert len(continuations) >= expected_disconnects - 1, server.disconnections
                    for offset in continuations:
                        assert offset in offsets, (offset, offsets)
                    if mode == "spaced-progress":
                        scheduled = [e for e in recovery_events if e.get("action") == "1"]
                        assert len(scheduled) >= 2, recovery_events
                        assert len({e["stream"] for e in scheduled}) >= 2, (
                            "Validated progress did not close the prior recovery episode",
                            scheduled)
                        assert int(scheduled[-1]["remaining_ms"]) > 500, scheduled
                elif mode == "spaced-tiny":
                    assert reason == fixture.END_ERROR, (reason, recovery_events)
                    assert state.failure == fixture.TRANSPORT, (state.failure, recovery_events)
                    assert len(offsets) < retries + 1, (
                        "Sub-threshold spaced failures refreshed the episode deadline",
                        offsets, recovery_events)
                    stops = [e for e in recovery_events if e.get("action") == "2"]
                    assert stops and stops[-1].get("reason") == "4", recovery_events
                else:
                    assert reason == fixture.END_ERROR
                    assert state.failure == fixture.TRANSPORT
                    assert offsets == ([0] if mode == "http-503" else [
                        i * server.disconnect_bytes for i in range(retries + 1)]), offsets
                settled = len(server.requests)
                for _ in range(5):
                    mpv.mpv_wait_event(handle, 0.02)
                assert len(server.requests) == settled, "Settled source kept requesting"
                fixture.assert_private(mpv, handle)
                print(f"BODY_PROGRESS role={role} mode={mode} "
                      f"requests={len(offsets)} same_generation=1 PASS", flush=True)
                return
            raise AssertionError(("Progress case did not settle", role, mode))


def main():
    runtime = Path(sys.argv[1]).resolve()
    directory = runtime / f"progress-generated-{os.getpid()}"
    directory.mkdir()
    try:
        tracks = fixture.generate_tracks(directory, duration=450)
        assert all(len(data) > 8 * 1048576 for data in tracks.values())
        with contextlib.ExitStack() as stack:
            stack.enter_context(os.add_dll_directory(str(runtime)))
            mpv = ctypes.CDLL(str(runtime / "libmpv-2.dll"))
            fixture.configure_library(mpv)
            assert not hasattr(mpv, "mpv_dash_test_control")
            for role in ("video", "audio"):
                for mode in ("progress", "spaced-progress", "spaced-tiny",
                             "tiny", "disabled", "http-503"):
                    run_case(mpv, tracks, role, mode)
            if "--positive-only" not in sys.argv:
                short = fixture.generate_tracks(directory)
                for role in ("video", "audio"):
                    for rejection in ("budget", "zero-progress", "unseekable",
                                      "wrong-range", "wrong-total", 200, 401, 403, 412):
                        with fixture.serve(short) as server:
                            fixture.test_interrupted_transfer(
                                mpv, server, role, rejection=rejection)
                        print(f"BODY_NEGATIVE role={role} "
                              f"case={rejection} PASS", flush=True)
        print("DASH_PROGRESS_RECOVERY_PASS", flush=True)
    finally:
        assert directory.parent == runtime
        assert directory.name.startswith("progress-generated-")
        shutil.rmtree(directory)


if __name__ == "__main__":
    main()
