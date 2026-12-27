#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Pixel-level regression for --sub-adjust-bottom-only across ASS and PGS subtitles."""

import argparse
import ctypes
from ctypes import (
    POINTER,
    Structure,
    Union,
    byref,
    c_char_p,
    c_double,
    c_int,
    c_int64,
    c_size_t,
    c_void_p,
)
import hashlib
import os
from pathlib import Path
import struct
import tempfile
import time


class MpvNode(Structure):
    pass


class MpvNodeList(Structure):
    _fields_ = [
        ("num", c_int),
        ("values", POINTER(MpvNode)),
        ("keys", POINTER(c_char_p)),
    ]


class MpvByteArray(Structure):
    _fields_ = [("data", c_void_p), ("size", c_size_t)]


class MpvNodeUnion(Union):
    _fields_ = [
        ("string", c_char_p),
        ("flag", c_int),
        ("int64", c_int64),
        ("double_", c_double),
        ("list", POINTER(MpvNodeList)),
        ("ba", POINTER(MpvByteArray)),
    ]


MpvNode._fields_ = [("u", MpvNodeUnion), ("format", c_int)]


class MpvEvent(Structure):
    _fields_ = [
        ("event_id", c_int),
        ("error", c_int),
        ("reply_userdata", ctypes.c_uint64),
        ("data", c_void_p),
    ]


def load_libmpv(dll_path: Path):
    if os.name == "nt":
        os.add_dll_directory(str(dll_path.parent))
    mpv = ctypes.CDLL(str(dll_path))
    mpv.mpv_create.restype = c_void_p
    mpv.mpv_initialize.argtypes = [c_void_p]
    mpv.mpv_initialize.restype = c_int
    mpv.mpv_terminate_destroy.argtypes = [c_void_p]
    mpv.mpv_set_option_string.argtypes = [c_void_p, c_char_p, c_char_p]
    mpv.mpv_set_option_string.restype = c_int
    mpv.mpv_set_property_string.argtypes = [c_void_p, c_char_p, c_char_p]
    mpv.mpv_set_property_string.restype = c_int
    mpv.mpv_get_property_string.argtypes = [c_void_p, c_char_p]
    mpv.mpv_get_property_string.restype = c_void_p
    mpv.mpv_free.argtypes = [c_void_p]
    mpv.mpv_free_node_contents.argtypes = [POINTER(MpvNode)]
    mpv.mpv_command.argtypes = [c_void_p, POINTER(c_char_p)]
    mpv.mpv_command.restype = c_int
    mpv.mpv_command_ret.argtypes = [c_void_p, POINTER(c_char_p), POINTER(MpvNode)]
    mpv.mpv_command_ret.restype = c_int
    mpv.mpv_wait_event.argtypes = [c_void_p, c_double]
    mpv.mpv_wait_event.restype = POINTER(MpvEvent)
    return mpv


def check_rc(rc: int, label: str):
    if rc < 0:
        raise RuntimeError(f"{label} failed with rc={rc}")


def mpv_cmd(mpv, ctx, *args: str):
    arr = (c_char_p * (len(args) + 1))(*[a.encode("utf-8") for a in args], None)
    check_rc(mpv.mpv_command(ctx, arr), f"command {args}")


def get_prop_str(mpv, ctx, name: str):
    ptr = mpv.mpv_get_property_string(ctx, name.encode("utf-8"))
    if not ptr:
        return None
    try:
        return ctypes.cast(ptr, c_char_p).value.decode("utf-8", errors="replace")
    finally:
        mpv.mpv_free(ptr)


def screenshot_raw(mpv, ctx):
    arr = (c_char_p * 3)(b"screenshot-raw", b"subtitles", None)
    node = MpvNode()
    check_rc(mpv.mpv_command_ret(ctx, arr, byref(node)), "screenshot-raw")
    try:
        nl = node.u.list.contents
        kv = {}
        for i in range(nl.num):
            key = nl.keys[i].decode("utf-8")
            val = nl.values[i]
            if val.format == 4:
                kv[key] = val.u.int64
            elif val.format == 9:
                ba = val.u.ba.contents
                kv[key] = ctypes.string_at(ba.data, ba.size)
        return kv["w"], kv["h"], kv["stride"], kv["data"]
    finally:
        mpv.mpv_free_node_contents(byref(node))


def region_stats(w, h, stride, data, x0, y0, x1, y1):
    min_x, min_y, max_x, max_y = w, h, -1, -1
    count = 0
    hasher = hashlib.sha256()
    for y in range(max(0, y0), min(h, y1)):
        row_start = y * stride
        hasher.update(data[row_start + x0 * 4 : row_start + x1 * 4])
        for x in range(x0, x1):
            off = row_start + x * 4
            if data[off] > 8 or data[off + 1] > 8 or data[off + 2] > 8:
                count += 1
                if x < min_x:
                    min_x = x
                if x > max_x:
                    max_x = x
                if y < min_y:
                    min_y = y
                if y > max_y:
                    max_y = y
    if count == 0:
        return None, 0, hasher.hexdigest()
    return (min_x, min_y, max_x, max_y), count, hasher.hexdigest()


def open_fixture(mpv, sub_file: Path, force_rgba: bool, sub_pos_mode: str = "relative", extra_opts=None):
    ctx = mpv.mpv_create()
    assert ctx
    try:
        opts = [
            ("config", "no"),
            ("terminal", "no"),
            ("vo", "null"),
            ("ao", "null"),
            ("hwdec", "no"),
            ("screenshot-sw", "yes"),
            ("sws-allow-zimg", "no"),
            ("force-rgba-osd-rendering", "yes" if force_rgba else "no"),
            ("pause", "yes"),
            ("keep-open", "yes"),
            ("idle", "yes"),
            ("osd-level", "0"),
            ("sub-auto", "no"),
            ("sub-pos-mode", sub_pos_mode),
            ("secondary-sub-pos-mode", sub_pos_mode),
            ("sub-ass-override", "scale"),
        ]
        if extra_opts:
            opts.extend(extra_opts)
        for key, val in opts:
            check_rc(mpv.mpv_set_option_string(ctx, key.encode(), val.encode()), f"opt {key}")
        check_rc(mpv.mpv_initialize(ctx), "initialize")
        mpv_cmd(mpv, ctx, "loadfile", "av://lavfi:color=c=black:s=1280x720:r=10:d=5,format=yuv444p", "replace")
        loaded = False
        restarted = False
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            ev_id = mpv.mpv_wait_event(ctx, 0.2).contents.event_id
            if ev_id == 8:  # MPV_EVENT_FILE_LOADED
                loaded = True
            elif ev_id == 21 and loaded:  # MPV_EVENT_PLAYBACK_RESTART
                restarted = True
                break
        if not (loaded and restarted):
            raise RuntimeError(f"fixture load timed out (loaded={loaded}, restarted={restarted})")
        mpv_cmd(mpv, ctx, "sub-add", str(sub_file), "select")
        mpv_cmd(mpv, ctx, "frame-step")
        step_deadline = time.monotonic() + 5
        while time.monotonic() < step_deadline:
            raw_pos = get_prop_str(mpv, ctx, "time-pos")
            if raw_pos and float(raw_pos) > 0.0:
                break
            mpv.mpv_wait_event(ctx, 0.05)
        else:
            raise RuntimeError("fixture frame-step did not advance time-pos")
        return ctx
    except Exception:
        mpv.mpv_terminate_destroy(ctx)
        raise


def snap(mpv, ctx, pos: float, scale: float, bottom_only: bool):
    check_rc(mpv.mpv_set_property_string(ctx, b"sub-adjust-bottom-only", b"yes" if bottom_only else b"no"), "bottom_only")
    check_rc(mpv.mpv_set_property_string(ctx, b"sub-pos", str(pos).encode()), "sub-pos")
    check_rc(mpv.mpv_set_property_string(ctx, b"sub-scale", str(scale).encode()), "sub-scale")
    return screenshot_raw(mpv, ctx)


def test_ass(mpv, tmpdir: Path):
    ass_file = tmpdir / "mixed.ass"
    ass_file.write_text(
        "[Script Info]\n"
        "ScriptType: v4.00+\n"
        "PlayResX: 1280\n"
        "PlayResY: 720\n"
        "ScaledBorderAndShadow: yes\n\n"
        "[V4+ Styles]\n"
        "Format: Name,Fontname,Fontsize,PrimaryColour,SecondaryColour,"
        "OutlineColour,BackColour,Bold,Italic,Underline,StrikeOut,"
        "ScaleX,ScaleY,Spacing,Angle,BorderStyle,Outline,Shadow,"
        "Alignment,MarginL,MarginR,MarginV,Encoding\n"
        "Style: Default,Arial,44,&H00FFFFFF,&H00FFFFFF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,0,2,20,20,24,1\n"
        "Style: TopNote,Arial,36,&H0000A0FF,&H0000A0FF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,0,8,20,20,20,1\n"
        "Style: Sign,Arial,32,&H0000FF00,&H0000FF00,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,0,0,4,20,20,20,1\n\n"
        "[Events]\n"
        "Format: Layer,Start,End,Style,Name,MarginL,MarginR,MarginV,Effect,Text\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,Default,,0,0,0,,BOTTOM DIALOGUE\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,TopNote,,0,0,0,,TOP NOTE\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,Sign,,0,0,0,,{\\pos(120,610)}SIGN\n",
        encoding="utf-8",
    )

    for force_rgba in (False, True):
        ctx = open_fixture(mpv, ass_file, force_rgba=force_rgba)
        try:
            assert get_prop_str(mpv, ctx, "sub-adjust-bottom-only") == "no"
            w, h, st, base = snap(mpv, ctx, 100, 1.0, False)
            top_b, top_px, top_h = region_stats(w, h, st, base, 0, 0, w, 160)
            sign_b, sign_px, sign_h = region_stats(w, h, st, base, 60, 560, 320, 660)
            bot_b, bot_px, _ = region_stats(w, h, st, base, 340, 560, w, h)
            assert top_px > 50 and sign_px > 50 and bot_px > 50

            # Control: legacy mode alters top note.
            _, _, _, legacy = snap(mpv, ctx, 80, 1.6, False)
            _, _, top_leg = region_stats(w, h, st, legacy, 0, 0, w, 160)
            assert top_leg != top_h

            # Bottom-only: top note AND bottom-half \pos sign stay pixel-identical; bottom scales and moves up.
            _, _, _, active = snap(mpv, ctx, 80, 1.6, True)
            _, _, top_new = region_stats(w, h, st, active, 0, 0, w, 160)
            _, _, sign_new = region_stats(w, h, st, active, 60, 560, 320, 660)
            bot_new, _, _ = region_stats(w, h, st, active, 340, 300, w, h)
            assert top_new == top_h
            assert sign_new == sign_h
            assert (bot_new[3] - bot_new[1]) > (bot_b[3] - bot_b[1]) * 1.25
            assert bot_new[3] < bot_b[3] - 80

            # Bottom-only downward clamp keeps enlarged bottom subtitle inside frame.
            _, _, _, clamped = snap(mpv, ctx, 130, 2.0, True)
            _, _, top_cl = region_stats(w, h, st, clamped, 0, 0, w, 160)
            bot_cl, bot_cl_px, _ = region_stats(w, h, st, clamped, 340, 300, w, h)
            assert top_cl == top_h
            assert bot_cl and bot_cl[3] <= h - 1 and bot_cl_px > bot_px
        finally:
            mpv.mpv_terminate_destroy(ctx)


def test_pgs(mpv, tmpdir: Path):
    def pgs_seg(seg_type, payload, pts_90k):
        return b"PG" + struct.pack(">IIBH", pts_90k, 0, seg_type, len(payload)) + payload

    def rle_rect(width, height, color_idx):
        row = bytes([0x00, 0xC0 | ((width >> 8) & 0x3F), width & 0xFF, color_idx, 0x00, 0x00])
        return row * height

    sup_file = tmpdir / "mixed.sup"
    pcs = struct.pack(">HHBHBBBB", 1280, 720, 0x10, 0, 0x80, 0, 0, 2)
    pcs += struct.pack(">HBBHH", 0, 0, 0, 540, 40)
    pcs += struct.pack(">HBBHH", 1, 1, 0, 290, 640)
    wds = struct.pack(">B", 2)
    wds += struct.pack(">BHHHH", 0, 540, 40, 200, 40)
    wds += struct.pack(">BHHHH", 1, 290, 640, 700, 50)
    pds = struct.pack(">BB", 0, 0)
    pds += struct.pack(">BBBBB", 1, 180, 40, 40, 255)
    pds += struct.pack(">BBBBB", 2, 235, 128, 128, 255)
    rle0 = rle_rect(200, 40, 1)
    ods0 = struct.pack(">HBB", 0, 0, 0xC0) + struct.pack(">I", len(rle0) + 4)[1:] + struct.pack(">HH", 200, 40) + rle0
    rle1 = rle_rect(700, 50, 2)
    ods1 = struct.pack(">HBB", 1, 0, 0xC0) + struct.pack(">I", len(rle1) + 4)[1:] + struct.pack(">HH", 700, 50) + rle1
    pcs_clear = struct.pack(">HHBHBBBB", 1280, 720, 0x10, 1, 0x00, 0, 0, 0)
    with sup_file.open("wb") as stream:
        for seg in [
            pgs_seg(0x16, pcs, 0),
            pgs_seg(0x17, wds, 0),
            pgs_seg(0x14, pds, 0),
            pgs_seg(0x15, ods0, 0),
            pgs_seg(0x15, ods1, 0),
            pgs_seg(0x80, b"", 0),
            pgs_seg(0x16, pcs_clear, 90000 * 9),
            pgs_seg(0x80, b"", 90000 * 9),
        ]:
            stream.write(seg)

    ctx = open_fixture(mpv, sup_file, force_rgba=False)
    try:
        w, h, st, base = snap(mpv, ctx, 100, 1.0, False)
        top_b, _, top_h = region_stats(w, h, st, base, 0, 0, w, 200)
        bot_b, _, _ = region_stats(w, h, st, base, 0, 400, w, h)
        assert top_b == (540, 40, 739, 79)
        assert bot_b == (290, 640, 989, 689)

        # Bottom-only scale=2.2 clamps width to screen and keeps bottom baseline anchored at 689.
        _, _, _, big = snap(mpv, ctx, 100, 2.2, True)
        _, _, top_big = region_stats(w, h, st, big, 0, 0, w, 200)
        bot_big, _, _ = region_stats(w, h, st, big, 0, 300, w, h)
        assert top_big == top_h
        assert bot_big == (0, 599, 1279, 689)

        # Bottom-only scale=1.5 + pos=85 leaves top note untouched and shifts bottom up 15%.
        _, _, _, up = snap(mpv, ctx, 85, 1.5, True)
        _, _, top_up = region_stats(w, h, st, up, 0, 0, w, 200)
        bot_up, _, _ = region_stats(w, h, st, up, 0, 200, w, h)
        assert top_up == top_h
        assert bot_up == (115, 507, 1164, 581)

        # Bottom-only scale=1.5 + pos=130 clamps bottom flush to frame bottom without clipping height.
        _, _, _, down = snap(mpv, ctx, 130, 1.5, True)
        _, _, top_dn = region_stats(w, h, st, down, 0, 0, w, 200)
        bot_dn, _, _ = region_stats(w, h, st, down, 0, 200, w, h)
        assert top_dn == top_h
        assert bot_dn == (115, 645, 1164, 719)
    finally:
        mpv.mpv_terminate_destroy(ctx)


def color_stats(w, h, stride, data, x0, y0, x1, y1, pred):
    min_y, max_y = h, -1
    count = 0
    for y in range(max(0, y0), min(h, y1)):
        row_start = y * stride
        for x in range(max(0, x0), min(w, x1)):
            off = row_start + x * 4
            b, g, r = data[off], data[off + 1], data[off + 2]
            if pred(r, g, b):
                count += 1
                if y < min_y:
                    min_y = y
                if y > max_y:
                    max_y = y
    if count == 0:
        return None, 0
    return (min_y, max_y), count


def test_ass_layer_and_marginv(mpv, tmpdir: Path):
    ass_file = tmpdir / "layer_marginv.ass"
    ass_file.write_text(
        "[Script Info]\n"
        "ScriptType: v4.00+\n"
        "PlayResX: 1280\n"
        "PlayResY: 720\n"
        "ScaledBorderAndShadow: yes\n\n"
        "[V4+ Styles]\n"
        "Format: Name,Fontname,Fontsize,PrimaryColour,SecondaryColour,"
        "OutlineColour,BackColour,Bold,Italic,Underline,StrikeOut,"
        "ScaleX,ScaleY,Spacing,Angle,BorderStyle,Outline,Shadow,"
        "Alignment,MarginL,MarginR,MarginV,Encoding\n"
        "Style: Default,Arial,60,&H00FFFFFF,&H00FFFFFF,&H00FFFFFF,&H00000000,"
        "-1,0,0,0,100,100,0,0,3,8,0,2,20,20,24,1\n"
        "Style: GreenSign,Arial,54,&H0000FF00,&H0000FF00,&H0000FF00,&H00000000,"
        "-1,0,0,0,100,100,0,0,3,6,0,2,20,20,24,1\n"
        "Style: HighMargin,Arial,36,&H00FF8000,&H00FF8000,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,0,2,20,20,600,1\n\n"
        "[Events]\n"
        "Format: Layer,Start,End,Style,Name,MarginL,MarginR,MarginV,Effect,Text\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,Default,,0,0,0,,WWWWWWWWWWWW\n"
        "Dialogue: 3,0:00:00.00,0:00:08.00,GreenSign,,0,0,0,,{\\pos(640,680)}SIGN\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,HighMargin,,0,0,0,,UPPER VIA MARGINV\n",
        encoding="utf-8",
    )

    is_green = lambda r, g, b: g > 180 and r < 60 and b < 60
    for force_rgba in (False, True):
        ctx = open_fixture(mpv, ass_file, force_rgba=force_rgba)
        try:
            w, h, st, base = snap(mpv, ctx, 100, 1.0, False)
            _, green_base = color_stats(w, h, st, base, 0, 560, w, h, is_green)
            hi_b, hi_px, hi_h = region_stats(w, h, st, base, 0, 0, w, 200)
            assert green_base > 500 and hi_px > 50

            # Enabling sub-adjust-bottom-only at unchanged scale/pos must preserve Layer 3 sign over Layer 0 dialogue.
            _, _, _, on_same = snap(mpv, ctx, 100, 1.0, True)
            _, green_on = color_stats(w, h, st, on_same, 0, 560, w, h, is_green)
            assert green_on == green_base, f"rgba={force_rgba}: green {green_on} != {green_base}"

            # High-MarginV (\an2, MarginV=600 on 720p) stays pixel-identical under scale=1.4, pos=88.
            _, _, _, adj = snap(mpv, ctx, 88, 1.4, True)
            _, _, hi_adj = region_stats(w, h, st, adj, 0, 0, w, 200)
            assert hi_adj == hi_h, f"rgba={force_rgba}: MarginV=600 upper text moved/scaled"
        finally:
            mpv.mpv_terminate_destroy(ctx)


def test_bilingual_stack_clamp(mpv, tmpdir: Path):
    pri_file = tmpdir / "pri_stack.ass"
    sec_file = tmpdir / "sec_stack.ass"
    pri_file.write_text(
        "[Script Info]\nScriptType: v4.00+\nPlayResX: 1280\nPlayResY: 720\n\n"
        "[V4+ Styles]\n"
        "Format: Name,Fontname,Fontsize,PrimaryColour,SecondaryColour,"
        "OutlineColour,BackColour,Bold,Italic,Underline,StrikeOut,"
        "ScaleX,ScaleY,Spacing,Angle,BorderStyle,Outline,Shadow,"
        "Alignment,MarginL,MarginR,MarginV,Encoding\n"
        "Style: Default,Arial,36,&H0000FFFF,&H0000FFFF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,0,2,20,20,20,1\n"
        "Style: TopSign,Arial,30,&H00FF00FF,&H00FF00FF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,0,8,20,20,16,1\n\n"
        "[Events]\n"
        "Format: Layer,Start,End,Style,Name,MarginL,MarginR,MarginV,Effect,Text\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,Default,,0,0,0,,PRIMARY BOTTOM LINE\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,TopSign,,0,0,0,,PROTECTED TOP SIGN\n",
        encoding="utf-8",
    )
    sec_file.write_text(
        "[Script Info]\nScriptType: v4.00+\nPlayResX: 1280\nPlayResY: 720\n\n"
        "[V4+ Styles]\n"
        "Format: Name,Fontname,Fontsize,PrimaryColour,SecondaryColour,"
        "OutlineColour,BackColour,Bold,Italic,Underline,StrikeOut,"
        "ScaleX,ScaleY,Spacing,Angle,BorderStyle,Outline,Shadow,"
        "Alignment,MarginL,MarginR,MarginV,Encoding\n"
        "Style: Default,Arial,36,&H00FFFF00,&H00FFFF00,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,0,2,20,20,20,1\n\n"
        "[Events]\n"
        "Format: Layer,Start,End,Style,Name,MarginL,MarginR,MarginV,Effect,Text\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,Default,,0,0,0,,SECONDARY LINE ABOVE\n",
        encoding="utf-8",
    )
    ctx = open_fixture(
        mpv,
        pri_file,
        force_rgba=False,
        extra_opts=[
            ("sub-stack-layout", "bottom"),
            ("sub-stack-order", "secondary-top"),
            ("sub-stack-gap", "12"),
            ("secondary-sub-ass-override", "scale"),
        ],
    )
    try:
        mpv_cmd(mpv, ctx, "sub-add", str(sec_file), "auto")
        check_rc(mpv.mpv_set_property_string(ctx, b"secondary-sid", b"2"), "secondary-sid")
        check_rc(mpv.mpv_set_property_string(ctx, b"secondary-sub-pos", b"100"), "sec-pos 100")
        w, h, st, base = snap(mpv, ctx, 100, 1.0, True)
        _, _, top_h = region_stats(w, h, st, base, 0, 0, w, 140)

        check_rc(mpv.mpv_set_property_string(ctx, b"secondary-sub-pos", b"110"), "sec-pos 110")
        _, _, _, down = snap(mpv, ctx, 110, 1.0, True)
        _, _, top_dn = region_stats(w, h, st, down, 0, 0, w, 140)
        assert top_dn == top_h

        # Primary is yellow (R>180, G>180, B<60); secondary is cyan (R<60, G>180, B>180).
        pri_y, pri_px = color_stats(w, h, st, down, 0, 400, w, h, lambda r, g, b: r > 180 and g > 180 and b < 60)
        sec_y, sec_px = color_stats(w, h, st, down, 0, 400, w, h, lambda r, g, b: r < 60 and g > 180 and b > 180)
        assert pri_px > 50 and sec_px > 50
        assert sec_y[1] < pri_y[0] - 6, f"stacked subs overlapped: sec={sec_y}, pri={pri_y}"
        assert pri_y[1] <= h - 1
    finally:
        mpv.mpv_terminate_destroy(ctx)


def test_pgs_auto_multi_bottom(mpv, tmpdir: Path):
    def pgs_seg(seg_type, payload, pts_90k):
        return b"PG" + struct.pack(">IIBH", pts_90k, 0, seg_type, len(payload)) + payload

    def rle_rect(width, height, color_idx):
        row = bytes([0x00, 0xC0 | ((width >> 8) & 0x3F), width & 0xFF, color_idx, 0x00, 0x00])
        return row * height

    sup_file = tmpdir / "multi_bottom.sup"
    pcs = struct.pack(">HHBHBBBB", 1280, 720, 0x10, 0, 0x80, 0, 0, 2)
    pcs += struct.pack(">HBBHH", 0, 0, 0, 340, 560)
    pcs += struct.pack(">HBBHH", 1, 1, 0, 290, 640)
    wds = struct.pack(">B", 2)
    wds += struct.pack(">BHHHH", 0, 340, 560, 600, 40)
    wds += struct.pack(">BHHHH", 1, 290, 640, 700, 50)
    pds = struct.pack(">BB", 0, 0)
    pds += struct.pack(">BBBBB", 1, 160, 220, 60, 255)
    pds += struct.pack(">BBBBB", 2, 160, 60, 220, 255)
    rle0 = rle_rect(600, 40, 1)
    ods0 = struct.pack(">HBB", 0, 0, 0xC0) + struct.pack(">I", len(rle0) + 4)[1:] + struct.pack(">HH", 600, 40) + rle0
    rle1 = rle_rect(700, 50, 2)
    ods1 = struct.pack(">HBB", 1, 0, 0xC0) + struct.pack(">I", len(rle1) + 4)[1:] + struct.pack(">HH", 700, 50) + rle1
    pcs_clear = struct.pack(">HHBHBBBB", 1280, 720, 0x10, 1, 0x00, 0, 0, 0)
    with sup_file.open("wb") as stream:
        for seg in [
            pgs_seg(0x16, pcs, 0),
            pgs_seg(0x17, wds, 0),
            pgs_seg(0x14, pds, 0),
            pgs_seg(0x15, ods0, 0),
            pgs_seg(0x15, ods1, 0),
            pgs_seg(0x80, b"", 0),
            pgs_seg(0x16, pcs_clear, 90000 * 9),
            pgs_seg(0x80, b"", 90000 * 9),
        ]:
            stream.write(seg)

    ctx = open_fixture(mpv, sup_file, force_rgba=False, sub_pos_mode="auto")
    try:
        # At auto sub-pos=120, both bottom objects clamp together (+30px) without collapsing.
        w, h, st, dn = snap(mpv, ctx, 120, 1.0, True)
        obj1_y, obj1_px = color_stats(w, h, st, dn, 0, 400, w, h, lambda r, g, b: r > 180 and b < 80)
        obj2_y, obj2_px = color_stats(w, h, st, dn, 0, 400, w, h, lambda r, g, b: b > 180 and r < 80)
        assert obj1_px == 24000 and obj2_px == 35000
        assert obj1_y == (590, 629), f"obj1_y={obj1_y}"
        assert obj2_y == (670, 719), f"obj2_y={obj2_y}"
    finally:
        mpv.mpv_terminate_destroy(ctx)


def test_ass_interleaved_and_many_runs(mpv, tmpdir: Path):
    # Case A: Same-layer B1 -> P (green) -> B2 (white opaque box covering P).
    # B2 must stack above B1 AND still render on top of P (zero green exposed).
    same_layer = tmpdir / "same_layer_bpb.ass"
    same_layer.write_text(
        "[Script Info]\nScriptType: v4.00+\nPlayResX: 1280\nPlayResY: 720\n\n"
        "[V4+ Styles]\n"
        "Format: Name,Fontname,Fontsize,PrimaryColour,SecondaryColour,"
        "OutlineColour,BackColour,Bold,Italic,Underline,StrikeOut,"
        "ScaleX,ScaleY,Spacing,Angle,BorderStyle,Outline,Shadow,"
        "Alignment,MarginL,MarginR,MarginV,Encoding\n"
        "Style: WhiteBox,Arial,48,&H00FFFFFF,&H00FFFFFF,&H00FFFFFF,&H00000000,"
        "-1,0,0,0,100,100,0,0,3,10,0,2,20,20,20,1\n"
        "Style: GreenSign,Arial,40,&H0000FF00,&H0000FF00,&H0000FF00,&H00000000,"
        "-1,0,0,0,100,100,0,0,3,6,0,2,20,20,20,1\n\n"
        "[Events]\n"
        "Format: Layer,Start,End,Style,Name,MarginL,MarginR,MarginV,Effect,Text\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,WhiteBox,,0,0,0,,FIRST LINE\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,GreenSign,,0,0,0,,{\\pos(640,625)}G\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,WhiteBox,,0,0,0,,WWWWWWWWWWWWWWWW\n",
        encoding="utf-8",
    )
    is_green = lambda r, g, b: g > 180 and r < 60 and b < 60
    for force_rgba in (False, True):
        ctx = open_fixture(mpv, same_layer, force_rgba=force_rgba)
        try:
            w, h, st, base = snap(mpv, ctx, 100, 1.0, False)
            _, g_base = color_stats(w, h, st, base, 0, 500, w, h, is_green)
            _, _, _, on = snap(mpv, ctx, 100, 1.0, True)
            _, g_on = color_stats(w, h, st, on, 0, 500, w, h, is_green)
            assert g_base == 0 and g_on == 0, f"same-layer B->P->B rgba={force_rgba}: base={g_base} on={g_on}"
        finally:
            mpv.mpv_terminate_destroy(ctx)

    # Case B: 16 alternating layers (exceeds MP_SUB_BB_LIST_MAX=15) ending with
    # top protected green sign over bottom white box; BGRA must keep exact order.
    many_runs = tmpdir / "sixteen_runs.ass"
    lines = [
        "[Script Info]\nScriptType: v4.00+\nPlayResX: 1280\nPlayResY: 720\n\n"
        "[V4+ Styles]\n"
        "Format: Name,Fontname,Fontsize,PrimaryColour,SecondaryColour,"
        "OutlineColour,BackColour,Bold,Italic,Underline,StrikeOut,"
        "ScaleX,ScaleY,Spacing,Angle,BorderStyle,Outline,Shadow,"
        "Alignment,MarginL,MarginR,MarginV,Encoding\n"
        "Style: WhiteBox,Arial,54,&H00FFFFFF,&H00FFFFFF,&H00FFFFFF,&H00000000,"
        "-1,0,0,0,100,100,0,0,3,8,0,2,20,20,24,1\n"
        "Style: GreenSign,Arial,44,&H0000FF00,&H0000FF00,&H0000FF00,&H00000000,"
        "-1,0,0,0,100,100,0,0,3,6,0,2,20,20,24,1\n\n"
        "[Events]\n"
        "Format: Layer,Start,End,Style,Name,MarginL,MarginR,MarginV,Effect,Text\n"
    ]
    for layer in range(16):
        if layer % 2 == 0:
            lines.append(f"Dialogue: {layer},0:00:00.00,0:00:08.00,WhiteBox,,0,0,0,,WWWWWWWW\n")
        elif layer < 15:
            lines.append(f"Dialogue: {layer},0:00:00.00,0:00:08.00,GreenSign,,0,0,0,,{{\\pos({100 + layer * 30},100)}}S\n")
        else:
            lines.append("Dialogue: 15,0:00:00.00,0:00:08.00,GreenSign,,0,0,0,,{\\pos(640,680)}TOP\n")
    many_runs.write_text("".join(lines), encoding="utf-8")

    for force_rgba in (False, True):
        ctx = open_fixture(mpv, many_runs, force_rgba=force_rgba)
        try:
            w, h, st, base = snap(mpv, ctx, 100, 1.0, False)
            _, g_base = color_stats(w, h, st, base, 0, 560, w, h, is_green)
            _, _, _, on = snap(mpv, ctx, 100, 1.0, True)
            _, g_on = color_stats(w, h, st, on, 0, 560, w, h, is_green)
            assert g_base > 500 and g_on == g_base, f"16-run rgba={force_rgba}: base={g_base} on={g_on}"
        finally:
            mpv.mpv_terminate_destroy(ctx)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--libmpv", type=Path, required=True)
    args = parser.parse_args()
    mpv = load_libmpv(args.libmpv.resolve())
    with tempfile.TemporaryDirectory(prefix="mpv-bottom-only-") as tmp:
        root = Path(tmp)
        test_ass(mpv, root)
        test_ass_layer_and_marginv(mpv, root)
        test_ass_interleaved_and_many_runs(mpv, root)
        test_bilingual_stack_clamp(mpv, root)
        test_pgs(mpv, root)
        test_pgs_auto_multi_bottom(mpv, root)
    print("SUB_BOTTOM_ONLY_E2E_OK")


if __name__ == "__main__":
    main()
