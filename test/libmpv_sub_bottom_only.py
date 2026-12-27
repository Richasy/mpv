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


def test_ass_explicit_bottom_subtitles(mpv, tmpdir: Path):
    # Case 1: Dual-layer positioned OP lyrics (top + bottom), mid-screen title,
    # bottom-left corner logo, and rotated bottom sign.
    dual_pos = tmpdir / "dual_pos_op.ass"
    dual_pos.write_text(
        "[Script Info]\nScriptType: v4.00+\nPlayResX: 1280\nPlayResY: 720\n"
        "ScaledBorderAndShadow: yes\n\n"
        "[V4+ Styles]\n"
        "Format: Name,Fontname,Fontsize,PrimaryColour,SecondaryColour,"
        "OutlineColour,BackColour,Bold,Italic,Underline,StrikeOut,"
        "ScaleX,ScaleY,Spacing,Angle,BorderStyle,Outline,Shadow,"
        "Alignment,MarginL,MarginR,MarginV,Encoding\n"
        "Style: Lyric,Arial,44,&H00FFFFFF,&H00FFFFFF,&H000000FF,&H80000000,"
        "-1,0,0,0,100,100,0,0,1,3,0,2,20,20,20,1\n"
        "Style: MidTitle,Arial,36,&H00FFFF00,&H00FFFF00,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,0,5,20,20,20,1\n"
        "Style: Logo,Arial,30,&H0000FF00,&H0000FF00,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,0,0,4,20,20,20,1\n\n"
        "[Events]\n"
        "Format: Layer,Start,End,Style,Name,MarginL,MarginR,MarginV,Effect,Text\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,Lyric,,0,0,0,,{\\an8\\pos(640,30)\\bord6\\3c&H000000&}TOP OP LYRIC\n"
        "Dialogue: 1,0:00:00.00,0:00:08.00,Lyric,,0,0,0,,{\\an8\\pos(640,30)\\bord3\\3c&H0000FF&}TOP OP LYRIC\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,MidTitle,,0,0,0,,{\\an5\\pos(640,410)}MID TITLE\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,Logo,,0,0,0,,{\\pos(110,650)}LOGO\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,Logo,,0,0,0,,{\\frz25\\an5\\pos(1120,640)}TILT\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,Lyric,,0,0,0,,{\\an2\\pos(640,695)\\bord6\\3c&H000000&}BOTTOM OP LYRIC LINE\n"
        "Dialogue: 1,0:00:00.00,0:00:08.00,Lyric,,0,0,0,,{\\an2\\pos(640,695)\\bord3\\3c&H0000FF&}BOTTOM OP LYRIC LINE\n",
        encoding="utf-8",
    )

    is_red = lambda r, g, b: r > 160 and g < 70 and b < 70
    for force_rgba in (False, True):
        ctx = open_fixture(mpv, dual_pos, force_rgba=force_rgba)
        try:
            w, h, st, base = snap(mpv, ctx, 100, 1.0, False)
            _, top_px, top_h = region_stats(w, h, st, base, 0, 0, w, 140)
            _, mid_px, mid_h = region_stats(w, h, st, base, 300, 350, 980, 470)
            _, logo_px, logo_h = region_stats(w, h, st, base, 0, 580, 260, h)
            _, tilt_px, tilt_h = region_stats(w, h, st, base, 1020, 560, w, h)
            bot_b, bot_px, _ = region_stats(w, h, st, base, 280, 580, 1000, h)
            bot_red_b, bot_red_px = color_stats(w, h, st, base, 280, 580, 1000, h, is_red)
            assert top_px > 50 and mid_px > 50 and logo_px > 50 and tilt_px > 50
            assert bot_px > 100 and bot_red_px > 100

            # Position shift (sub-pos=78, scale=1.0): bottom dual-layer lyric moves up ~22%,
            # while top lyric, mid-screen title, corner logo, and tilted sign stay pixel-identical.
            _, _, _, moved = snap(mpv, ctx, 78, 1.0, True)
            _, _, top_mv = region_stats(w, h, st, moved, 0, 0, w, 140)
            _, _, mid_mv = region_stats(w, h, st, moved, 300, 350, 980, 470)
            _, _, logo_mv = region_stats(w, h, st, moved, 0, 580, 260, h)
            _, _, tilt_mv = region_stats(w, h, st, moved, 1020, 560, w, h)
            bot_mv, _, _ = region_stats(w, h, st, moved, 280, 470, 1000, h)
            bot_red_mv, bot_red_mv_px = color_stats(w, h, st, moved, 280, 470, 1000, h, is_red)
            assert top_mv == top_h and mid_mv == mid_h and logo_mv == logo_h and tilt_mv == tilt_h
            assert bot_mv and abs((bot_b[1] - bot_mv[1]) - round(0.22 * h)) <= 4
            assert bot_red_mv and bot_red_mv_px >= bot_red_px * 0.9

            # Scale (sub-pos=100, scale=1.5): bottom dual-layer lyric scales sharply and stays anchored.
            _, _, _, scaled = snap(mpv, ctx, 100, 1.5, True)
            _, _, top_sc = region_stats(w, h, st, scaled, 0, 0, w, 140)
            _, _, mid_sc = region_stats(w, h, st, scaled, 300, 350, 980, 470)
            _, _, logo_sc = region_stats(w, h, st, scaled, 0, 580, 260, h)
            _, _, tilt_sc = region_stats(w, h, st, scaled, 1020, 560, w, h)
            bot_sc, bot_sc_px, _ = region_stats(w, h, st, scaled, 260, 520, 1020, h)
            assert top_sc == top_h and mid_sc == mid_h and logo_sc == logo_h and tilt_sc == tilt_h
            assert bot_sc and (bot_sc[3] - bot_sc[1]) > (bot_b[3] - bot_b[1]) * 1.3
            assert bot_sc[3] <= h - 1 and abs(bot_sc[3] - bot_b[3]) <= 4
            assert bot_sc_px > bot_px * 1.5

            # Clamp downward + large scale inside frame without clipping off glyphs.
            _, _, _, ref_2x = snap(mpv, ctx, 100, 2.0, True)
            bot_ref2, bot_ref2_px, _ = region_stats(w, h, st, ref_2x, 260, 480, 1020, h)
            _, _, _, clamped = snap(mpv, ctx, 130, 2.0, True)
            _, _, top_cl = region_stats(w, h, st, clamped, 0, 0, w, 140)
            bot_cl, bot_cl_px, _ = region_stats(w, h, st, clamped, 260, 480, 1020, h)
            assert top_cl == top_h and bot_ref2 and bot_cl
            assert abs((bot_cl[3] - bot_cl[1]) - (bot_ref2[3] - bot_ref2[1])) <= 2
            assert bot_cl_px >= bot_ref2_px * 0.98
            assert bot_cl[3] > bot_ref2[3] and (bot_cl[3] - bot_ref2[3]) < round(0.15 * h)

            # Control-bar avoidance lifts positioned bottom lyric clear of reserved area.
            check_rc(mpv.mpv_set_property_string(ctx, b"sub-avoid-bottom-px", b"120"), "avoid")
            _, _, _, avoided = snap(mpv, ctx, 100, 1.0, True)
            _, _, top_av = region_stats(w, h, st, avoided, 0, 0, w, 140)
            bot_av, _, _ = region_stats(w, h, st, avoided, 280, 470, 1000, h)
            assert top_av == top_h and bot_av and bot_av[3] <= h - 120
            check_rc(mpv.mpv_set_property_string(ctx, b"sub-avoid-bottom-px", b"0"), "avoid-reset")
        finally:
            mpv.mpv_terminate_destroy(ctx)

    # Case 2: Per-syllable bottom karaoke (\an5\pos across horizontal baseline)
    # + bottom \clip gradient dialogue + {\p0} non-drawing dialogue.
    karaoke = tmpdir / "karaoke_and_clip.ass"
    syls = ["K", "A", "R", "A", "O", "K", "E", "X"]
    k_lines = [
        "[Script Info]\nScriptType: v4.00+\nPlayResX: 1280\nPlayResY: 720\n"
        "ScaledBorderAndShadow: yes\n\n"
        "[V4+ Styles]\n"
        "Format: Name,Fontname,Fontsize,PrimaryColour,SecondaryColour,"
        "OutlineColour,BackColour,Bold,Italic,Underline,StrikeOut,"
        "ScaleX,ScaleY,Spacing,Angle,BorderStyle,Outline,Shadow,"
        "Alignment,MarginL,MarginR,MarginV,Encoding\n"
        "Style: K,Arial,44,&H00FFFFFF,&H00FFFFFF,&H00000000,&H80000000,"
        "-1,0,0,0,100,100,0,0,1,2,0,5,20,20,20,1\n"
        "Style: ClipSub,Arial,42,&H0000FFFF,&H0000FFFF,&H00000000,&H80000000,"
        "-1,0,0,0,100,100,0,0,1,2,0,2,20,20,76,1\n"
        "Style: Top,Arial,36,&H0000A0FF,&H0000A0FF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,0,8,20,20,20,1\n\n"
        "[Events]\n"
        "Format: Layer,Start,End,Style,Name,MarginL,MarginR,MarginV,Effect,Text\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,Top,,0,0,0,,TOP NOTE\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,ClipSub,,0,0,0,,{\\clip(0,560,1280,660)\\p0}CLIPPED GRADIENT\n"
    ]
    for idx, ch in enumerate(syls):
        x = 310 + idx * 94
        k_lines.append(
            f"Dialogue: 0,0:00:00.00,0:00:08.00,K,,0,0,0,,{{\\an5\\pos({x},685)}}{ch}\n"
        )
    karaoke.write_text("".join(k_lines), encoding="utf-8")

    for mode in ("relative", "auto"):
        ctx = open_fixture(mpv, karaoke, force_rgba=False, sub_pos_mode=mode)
        try:
            w, h, st, base = snap(mpv, ctx, 100, 1.0, False)
            _, _, top_h = region_stats(w, h, st, base, 0, 0, w, 140)
            k_base, k_px, _ = region_stats(w, h, st, base, 0, 560, w, h)
            assert k_base and k_px > 200

            # Moving up 20%: ALL karaoke syllables and \clip dialogue move together; nothing left behind.
            _, _, _, up = snap(mpv, ctx, 80, 1.0, True)
            _, _, top_up = region_stats(w, h, st, up, 0, 0, w, 140)
            _, leftover_px, _ = region_stats(w, h, st, up, 0, 620, w, h)
            k_up, k_up_px, _ = region_stats(w, h, st, up, 0, 350, w, 620)
            assert top_up == top_h
            assert leftover_px == 0, f"mode={mode}: karaoke/clip left {leftover_px}px at bottom"
            assert k_up and k_up_px >= k_px * 0.9

            # Scaling 1.4x: karaoke + \clip scale cleanly without clipping or tearing.
            _, _, _, big = snap(mpv, ctx, 100, 1.4, True)
            _, _, top_big = region_stats(w, h, st, big, 0, 0, w, 140)
            k_big, k_big_px, _ = region_stats(w, h, st, big, 0, 420, w, h)
            assert top_big == top_h
            assert k_big and (k_big[3] - k_big[1]) > (k_base[3] - k_base[1]) * 1.25
            assert k_big[3] <= h - 1 and k_big_px > k_px * 1.4
        finally:
            mpv.mpv_terminate_destroy(ctx)

    # Case 3: \move bottom slide-in + high-MarginV \an8 + \p1 vector drawing protection
    # + shrink (0.6x) / restore (1.0x) + wide 2.5x clamp + sub-ass-override=no.
    edge_sub = tmpdir / "explicit_edges.ass"
    edge_sub.write_text(
        "[Script Info]\nScriptType: v4.00+\nPlayResX: 1280\nPlayResY: 720\n"
        "ScaledBorderAndShadow: yes\n\n"
        "[V4+ Styles]\n"
        "Format: Name,Fontname,Fontsize,PrimaryColour,SecondaryColour,"
        "OutlineColour,BackColour,Bold,Italic,Underline,StrikeOut,"
        "ScaleX,ScaleY,Spacing,Angle,BorderStyle,Outline,Shadow,"
        "Alignment,MarginL,MarginR,MarginV,Encoding\n"
        "Style: MoveSub,Arial,40,&H0000FFFF,&H0000FFFF,&H00000000,&H80000000,"
        "-1,0,0,0,100,100,0,0,1,2,0,2,20,20,20,1\n"
        "Style: An8Bot,Arial,40,&H00FF00FF,&H00FF00FF,&H00000000,&H80000000,"
        "-1,0,0,0,100,100,0,0,1,2,0,8,20,20,640,1\n"
        "Style: Draw,Arial,40,&H0000FF00,&H0000FF00,&H0000FF00,&H00000000,"
        "0,0,0,0,100,100,0,0,1,0,0,2,20,20,20,1\n"
        "Style: Top,Arial,36,&H0000A0FF,&H0000A0FF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,0,8,20,20,20,1\n\n"
        "[Events]\n"
        "Format: Layer,Start,End,Style,Name,MarginL,MarginR,MarginV,Effect,Text\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,Top,,0,0,0,,{\\an8\\pos(640,30)}TOP LYRIC\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,Draw,,0,0,0,,{\\an2\\pos(640,700)\\p1}m 0 0 l 120 0 120 20 0 20\n"
        "Dialogue: 1,0:00:00.00,0:00:08.00,MoveSub,,0,0,0,,{\\an2\\move(640,660,640,640,0,5000)}WIDE SLIDE BOTTOM SUBTITLE LINE TEST\n"
        "Dialogue: 1,0:00:00.00,0:00:08.00,An8Bot,,0,0,0,,AN8 PUSHED TO BOTTOM\n",
        encoding="utf-8",
    )
    is_green = lambda r, g, b: g > 180 and r < 80 and b < 80
    is_yellow = lambda r, g, b: r > 180 and g > 180 and b < 80
    is_magenta = lambda r, g, b: r > 180 and b > 180 and g < 100
    ctx = open_fixture(mpv, edge_sub, force_rgba=False)
    try:
        w, h, st, b0 = snap(mpv, ctx, 100, 1.0, False)
        _, _, top_h = region_stats(w, h, st, b0, 0, 0, w, 140)
        g0, g0_px = color_stats(w, h, st, b0, 500, 660, 780, h, is_green)
        y0, y0_px = color_stats(w, h, st, b0, 0, 550, w, h, is_yellow)
        m0, m0_px = color_stats(w, h, st, b0, 0, 550, w, h, is_magenta)
        assert g0_px > 500 and y0_px > 100 and m0_px > 100

        _, _, _, b1 = snap(mpv, ctx, 78, 1.0, True)
        _, _, top_1 = region_stats(w, h, st, b1, 0, 0, w, 140)
        g1, g1_px = color_stats(w, h, st, b1, 500, 660, 780, h, is_green)
        y1, _ = color_stats(w, h, st, b1, 0, 350, w, 600, is_yellow)
        m1, _ = color_stats(w, h, st, b1, 0, 350, w, 600, is_magenta)
        assert top_1 == top_h and g1 == g0 and g1_px == g0_px
        assert y1 and y1[0] < y0[0] - 120 and m1 and m1[0] < m0[0] - 120

        _, _, _, b_sh = snap(mpv, ctx, 100, 0.6, True)
        y_sh, _ = color_stats(w, h, st, b_sh, 0, 550, w, h, is_yellow)
        assert y_sh and (y_sh[1] - y_sh[0]) < (y0[1] - y0[0]) * 0.75

        _, _, _, b_big = snap(mpv, ctx, 100, 2.5, True)
        def color_bbox(buf, pred):
            bx0, by0, bx1, by1, cnt = w, h, -1, -1, 0
            for yy in range(400, h):
                row = yy * st
                for xx in range(w):
                    off = row + xx * 4
                    if pred(buf[off + 2], buf[off + 1], buf[off]):
                        cnt += 1
                        bx0 = min(bx0, xx)
                        bx1 = max(bx1, xx)
                        by0 = min(by0, yy)
                        by1 = max(by1, yy)
            return ((bx0, by0, bx1, by1) if cnt else None), cnt
        y_base_box, y_base_px = color_bbox(b0, is_yellow)
        y_big_box, y_big_px = color_bbox(b_big, is_yellow)
        assert y_base_box and y_big_box
        base_aspect = (y_base_box[2] - y_base_box[0]) / max(1, y_base_box[3] - y_base_box[1])
        big_aspect = (y_big_box[2] - y_big_box[0]) / max(1, y_big_box[3] - y_big_box[1])
        # Uniform width-clamped scale preserves aspect ratio and leaves positive side margins (no edge clip).
        assert abs(big_aspect - base_aspect) / base_aspect < 0.08
        assert y_big_box[0] > 0 and y_big_box[2] < w - 1
        assert y_big_px > y_base_px * 2.0

        _, _, _, b_bk = snap(mpv, ctx, 100, 1.0, True)
        y_bk, _ = color_stats(w, h, st, b_bk, 0, 550, w, h, is_yellow)
        assert y_bk == y0

        # Under sub-ass-override=no, relative sub-pos still shifts bottom explicit subs while scale stays 1.0x.
        check_rc(mpv.mpv_set_property_string(ctx, b"sub-ass-override", b"no"), "override no")
        _, _, _, b_no_ref = snap(mpv, ctx, 100, 1.0, False)
        _, _, top_no_ref = region_stats(w, h, st, b_no_ref, 0, 0, w, 140)
        y_no_ref, y_no_px = color_stats(w, h, st, b_no_ref, 0, 550, w, h, is_yellow)
        _, _, _, b_no = snap(mpv, ctx, 80, 1.8, True)
        _, _, top_no = region_stats(w, h, st, b_no, 0, 0, w, 140)
        y_no, y_no_moved_px = color_stats(w, h, st, b_no, 0, 350, w, 620, is_yellow)
        assert top_no == top_no_ref
        assert y_no and y_no[0] < y_no_ref[0] - 120 and y_no_moved_px == y_no_px
    finally:
        mpv.mpv_terminate_destroy(ctx)

    # Case 4: Same-layer \clip dialogue AND mixed flow+\clip dialogue separated
    # by a protected top lyric keep exact collision stacking across pos/scale in LIBASS and BGRA.
    for variant, first_text in (
        ("both-clip", "{\\clip(0,520,1280,720)}FIRST CLIPPED LINE"),
        ("mixed-flow-clip", "FIRST FLOW LINE"),
    ):
        clip_stack = tmpdir / f"clip_collision_{variant}.ass"
        clip_stack.write_text(
            "[Script Info]\nScriptType: v4.00+\nPlayResX: 1280\nPlayResY: 720\n"
            "ScaledBorderAndShadow: yes\n\n"
            "[V4+ Styles]\n"
            "Format: Name,Fontname,Fontsize,PrimaryColour,SecondaryColour,"
            "OutlineColour,BackColour,Bold,Italic,Underline,StrikeOut,"
            "ScaleX,ScaleY,Spacing,Angle,BorderStyle,Outline,Shadow,"
            "Alignment,MarginL,MarginR,MarginV,Encoding\n"
            "Style: LineA,Arial,42,&H0000FFFF,&H0000FFFF,&H00000000,&H80000000,"
            "-1,0,0,0,100,100,0,0,1,2,0,2,20,20,24,1\n"
            "Style: LineB,Arial,42,&H00FF00FF,&H00FF00FF,&H00000000,&H80000000,"
            "-1,0,0,0,100,100,0,0,1,2,0,2,20,20,24,1\n"
            "Style: Top,Arial,36,&H00FFFFFF,&H00FFFFFF,&H00000000,&H80000000,"
            "0,0,0,0,100,100,0,0,1,2,0,8,20,20,20,1\n\n"
            "[Events]\n"
            "Format: Layer,Start,End,Style,Name,MarginL,MarginR,MarginV,Effect,Text\n"
            f"Dialogue: 0,0:00:00.00,0:00:08.00,LineA,,0,0,0,,{first_text}\n"
            "Dialogue: 0,0:00:00.00,0:00:08.00,Top,,0,0,0,,PROTECTED TOP LYRIC\n"
            "Dialogue: 0,0:00:00.00,0:00:08.00,LineB,,0,0,0,,{\\clip(0,520,1280,720)}SECOND CLIPPED LINE\n",
            encoding="utf-8",
        )
        for force_rgba in (False, True):
            ctx = open_fixture(mpv, clip_stack, force_rgba=force_rgba)
            try:
                w, h, st, base = snap(mpv, ctx, 100, 1.0, False)
                ya_b, _ = color_stats(w, h, st, base, 0, 500, w, h, is_yellow)
                mb_b, _ = color_stats(w, h, st, base, 0, 500, w, h, is_magenta)
                assert ya_b and mb_b and mb_b[1] < ya_b[0]

                _, _, _, on = snap(mpv, ctx, 100, 1.0, True)
                ya_on, _ = color_stats(w, h, st, on, 0, 500, w, h, is_yellow)
                mb_on, _ = color_stats(w, h, st, on, 0, 500, w, h, is_magenta)
                assert ya_on == ya_b and mb_on == mb_b, f"{variant} rgba={force_rgba}: {ya_on} vs {ya_b}, {mb_on} vs {mb_b}"

                _, _, _, mv = snap(mpv, ctx, 80, 1.0, True)
                ya_mv, _ = color_stats(w, h, st, mv, 0, 350, w, 620, is_yellow)
                mb_mv, _ = color_stats(w, h, st, mv, 0, 350, w, 620, is_magenta)
                assert ya_mv and mb_mv and mb_mv[1] < ya_mv[0], f"{variant} pos=80 rgba={force_rgba}: A={ya_mv} B={mb_mv}"

                _, _, _, sc = snap(mpv, ctx, 100, 1.5, True)
                ya_sc, _ = color_stats(w, h, st, sc, 0, 450, w, h, is_yellow)
                mb_sc, _ = color_stats(w, h, st, sc, 0, 450, w, h, is_magenta)
                assert ya_sc and mb_sc and mb_sc[1] < ya_sc[0], f"{variant} scale=1.5 rgba={force_rgba}: A={ya_sc} B={mb_sc}"
            finally:
                mpv.mpv_terminate_destroy(ctx)

    # Case 5: Corner logos (adjacent to a wide centered lyric, and clipped without \pos)
    # stay protected; inert \org and standalone \p0 move, avoid bottom, and scale;
    # stacked high-MarginV \an8 keeps its exact collision-resolved bottom anchor at 1.5x.
    corner_and_inert = tmpdir / "corner_inert_anchor.ass"
    corner_and_inert.write_text(
        "[Script Info]\nScriptType: v4.00+\nPlayResX: 1280\nPlayResY: 720\n"
        "ScaledBorderAndShadow: yes\n\n"
        "[V4+ Styles]\n"
        "Format: Name,Fontname,Fontsize,PrimaryColour,SecondaryColour,"
        "OutlineColour,BackColour,Bold,Italic,Underline,StrikeOut,"
        "ScaleX,ScaleY,Spacing,Angle,BorderStyle,Outline,Shadow,"
        "Alignment,MarginL,MarginR,MarginV,Encoding\n"
        "Style: Lyric,Arial,44,&H00FFFFFF,&H00FFFFFF,&H00000000,&H80000000,"
        "-1,0,0,0,100,100,0,0,1,2,0,2,20,20,20,1\n"
        "Style: CornerClip,Arial,30,&H0000FF00,&H0000FF00,&H00000000,&H80000000,"
        "-1,0,0,0,100,100,0,0,1,0,0,1,60,20,24,1\n"
        "Style: OrgSub,Arial,40,&H0000FFFF,&H0000FFFF,&H00000000,&H80000000,"
        "-1,0,0,0,100,100,0,0,1,2,0,2,20,20,20,1\n"
        "Style: P0Sub,Arial,40,&H00FF00FF,&H00FF00FF,&H00000000,&H80000000,"
        "-1,0,0,0,100,100,0,0,1,2,0,2,20,20,82,1\n\n"
        "[Events]\n"
        "Format: Layer,Start,End,Style,Name,MarginL,MarginR,MarginV,Effect,Text\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,Lyric,,0,0,0,,{\\an2\\pos(110,675)}LG\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,CornerClip,,0,0,0,,{\\clip(40,630,220,715)}CLIP\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,OrgSub,,0,0,0,,{\\an2\\pos(640,675)\\org(640,360)}VERY WIDE CENTERED ORG LYRIC LINE\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,P0Sub,,0,0,0,,{\\p0}STANDALONE P0 BOTTOM\n",
        encoding="utf-8",
    )
    ctx = open_fixture(mpv, corner_and_inert, force_rgba=False)
    try:
        w, h, st, b0 = snap(mpv, ctx, 100, 1.0, False)
        _, lg_px, lg_h = region_stats(w, h, st, b0, 0, 620, 210, h)
        org0, org0_px = color_stats(w, h, st, b0, 220, 600, w, h, is_yellow)
        p0_0, p0_0_px = color_stats(w, h, st, b0, 220, 540, w, h, is_magenta)
        assert lg_px > 100 and org0_px > 100 and p0_0_px > 100

        _, _, _, b_mv = snap(mpv, ctx, 80, 1.0, True)
        _, _, lg_mv = region_stats(w, h, st, b_mv, 0, 620, 210, h)
        org_mv, _ = color_stats(w, h, st, b_mv, 220, 420, w, 620, is_yellow)
        p0_mv, _ = color_stats(w, h, st, b_mv, 220, 360, w, 580, is_magenta)
        assert lg_mv == lg_h, "corner logo or clipped corner logo moved"
        assert org_mv and org_mv[0] < org0[0] - 120
        assert p0_mv and p0_mv[0] < p0_0[0] - 120

        _, _, _, b_sc = snap(mpv, ctx, 80, 1.5, True)
        _, _, lg_sc = region_stats(w, h, st, b_sc, 0, 620, 210, h)
        org_sc, org_sc_px = color_stats(w, h, st, b_sc, 0, 350, w, 600, is_yellow)
        p0_sc, p0_sc_px = color_stats(w, h, st, b_sc, 0, 300, w, 560, is_magenta)
        assert lg_sc == lg_h, "corner logo moved or scaled"
        assert org_sc and (org_sc[1] - org_sc[0]) > (org0[1] - org0[0]) * 1.3 and org_sc_px > org0_px * 1.5
        assert p0_sc and (p0_sc[1] - p0_sc[0]) > (p0_0[1] - p0_0[0]) * 1.3 and p0_sc_px > p0_0_px * 1.5

        check_rc(mpv.mpv_set_property_string(ctx, b"sub-avoid-bottom-px", b"110"), "avoid-org")
        _, _, _, b_av = snap(mpv, ctx, 100, 1.0, True)
        _, _, lg_av = region_stats(w, h, st, b_av, 0, 620, 210, h)
        org_av, _ = color_stats(w, h, st, b_av, 220, 450, w, h, is_yellow)
        assert lg_av == lg_h and org_av and org_av[1] <= h - 110
        check_rc(mpv.mpv_set_property_string(ctx, b"sub-avoid-bottom-px", b"0"), "avoid-org-reset")
    finally:
        mpv.mpv_terminate_destroy(ctx)

    # Case 6: Dual-layer 33-syllable karaoke (66 candidate events > 64) +
    # stacked high-MarginV \an8 anchor + horizontal slide-in \move consistency.
    large_k = tmpdir / "large_karaoke_66.ass"
    lk_lines = [
        "[Script Info]\nScriptType: v4.00+\nPlayResX: 1280\nPlayResY: 720\n"
        "ScaledBorderAndShadow: yes\n\n"
        "[V4+ Styles]\n"
        "Format: Name,Fontname,Fontsize,PrimaryColour,SecondaryColour,"
        "OutlineColour,BackColour,Bold,Italic,Underline,StrikeOut,"
        "ScaleX,ScaleY,Spacing,Angle,BorderStyle,Outline,Shadow,"
        "Alignment,MarginL,MarginR,MarginV,Encoding\n"
        "Style: K,Arial,28,&H00FFFFFF,&H00FFFFFF,&H000000FF,&H80000000,"
        "-1,0,0,0,100,100,0,0,1,2,0,5,20,20,20,1\n"
        "Style: Top,Arial,32,&H0000A0FF,&H0000A0FF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,0,8,20,20,20,1\n\n"
        "[Events]\n"
        "Format: Layer,Start,End,Style,Name,MarginL,MarginR,MarginV,Effect,Text\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,Top,,0,0,0,,TOP NOTE\n"
    ]
    for idx in range(33):
        x = 224 + idx * 26
        lk_lines.append(f"Dialogue: 0,0:00:00.00,0:00:08.00,K,,0,0,0,,{{\\an5\\pos({x},685)\\bord4\\3c&H000000&}}A\n")
        lk_lines.append(f"Dialogue: 1,0:00:00.00,0:00:08.00,K,,0,0,0,,{{\\an5\\pos({x},685)\\bord2\\3c&H0000FF&}}A\n")
    large_k.write_text("".join(lk_lines), encoding="utf-8")

    ctx = open_fixture(mpv, large_k, force_rgba=False)
    try:
        w, h, st, b0 = snap(mpv, ctx, 100, 1.0, False)
        _, _, top_h = region_stats(w, h, st, b0, 0, 0, w, 140)
        k0, k0_px, _ = region_stats(w, h, st, b0, 0, 620, w, h)
        assert k0 and k0_px > 500

        _, _, _, b_up = snap(mpv, ctx, 80, 1.0, True)
        _, _, top_up = region_stats(w, h, st, b_up, 0, 0, w, 140)
        _, leftover, _ = region_stats(w, h, st, b_up, 0, 620, w, h)
        k_up, k_up_px, _ = region_stats(w, h, st, b_up, 0, 480, w, 620)
        assert top_up == top_h and leftover == 0 and k_up and k_up_px >= k0_px * 0.95

        _, _, _, b_sc = snap(mpv, ctx, 100, 1.35, True)
        k_sc, k_sc_px, _ = region_stats(w, h, st, b_sc, 0, 560, w, h)
        assert k_sc and (k_sc[3] - k_sc[1]) > (k0[3] - k0[1]) * 1.2 and k_sc_px > k0_px * 1.4
    finally:
        mpv.mpv_terminate_destroy(ctx)

    # Stacked high-MarginV \an8 anchor preservation across font sizes and MarginV 630/610 round-trip 1x -> 1.5x -> 1x.
    for tag, fs, mv1, mv2 in (
        ("fs36", 36, 620, 620),
        ("fs32", 32, 620, 620),
        ("mv630_610", 36, 630, 610),
    ):
        stacked_an8 = tmpdir / f"stacked_an8_{tag}.ass"
        stacked_an8.write_text(
            "[Script Info]\nScriptType: v4.00+\nPlayResX: 1280\nPlayResY: 720\n"
            "ScaledBorderAndShadow: yes\n\n"
            "[V4+ Styles]\n"
            "Format: Name,Fontname,Fontsize,PrimaryColour,SecondaryColour,"
            "OutlineColour,BackColour,Bold,Italic,Underline,StrikeOut,"
            "ScaleX,ScaleY,Spacing,Angle,BorderStyle,Outline,Shadow,"
            "Alignment,MarginL,MarginR,MarginV,Encoding\n"
            f"Style: An8A,Arial,{fs},&H0000FFFF,&H0000FFFF,&H00404040,&H80000000,"
            f"-1,0,0,0,100,100,0,0,1,2,0,8,20,20,{mv1},1\n"
            f"Style: An8B,Arial,{fs},&H00FF00FF,&H00FF00FF,&H00404040,&H80000000,"
            f"-1,0,0,0,100,100,0,0,1,2,0,8,20,20,{mv2},1\n\n"
            "[Events]\n"
            "Format: Layer,Start,End,Style,Name,MarginL,MarginR,MarginV,Effect,Text\n"
            "Dialogue: 0,0:00:00.00,0:00:08.00,An8A,,0,0,0,,FIRST STACKED AN8 LINE\n"
            "Dialogue: 0,0:00:00.00,0:00:08.00,An8B,,0,0,0,,SECOND STACKED AN8 LINE\n",
            encoding="utf-8",
        )
        ctx = open_fixture(mpv, stacked_an8, force_rgba=False)
        try:
            w, h, st, b0 = snap(mpv, ctx, 100, 1.0, False)
            a0, _, _ = region_stats(w, h, st, b0, 0, 500, w, h)
            _, _, _, b_on = snap(mpv, ctx, 100, 1.0, True)
            a_on, _, _ = region_stats(w, h, st, b_on, 0, 500, w, h)
            _, _, _, b_sc = snap(mpv, ctx, 100, 1.5, True)
            a_sc, _, _ = region_stats(w, h, st, b_sc, 0, 400, w, h)
            _, _, _, b_bk = snap(mpv, ctx, 100, 1.0, True)
            a_bk, _, _ = region_stats(w, h, st, b_bk, 0, 500, w, h)
            assert a0 and a_on == a0 and a_bk == a0, f"{tag}: 1x round-trip drifted {a0} -> {a_on} -> {a_bk}"
            assert a_sc and abs(a_sc[3] - a0[3]) <= 2, f"{tag}: stacked an8 bottom drifted: {a0} -> {a_sc}"
            assert (a_sc[3] - a_sc[1]) > (a0[3] - a0[1]) * 1.3
        finally:
            mpv.mpv_terminate_destroy(ctx)

    # Horizontal slide-in \move(-200,670,640,670,0,2000): consistent Y before and after center.
    slide_move = tmpdir / "slide_move.ass"
    slide_move.write_text(
        "[Script Info]\nScriptType: v4.00+\nPlayResX: 1280\nPlayResY: 720\n"
        "ScaledBorderAndShadow: yes\n\n"
        "[V4+ Styles]\n"
        "Format: Name,Fontname,Fontsize,PrimaryColour,SecondaryColour,"
        "OutlineColour,BackColour,Bold,Italic,Underline,StrikeOut,"
        "ScaleX,ScaleY,Spacing,Angle,BorderStyle,Outline,Shadow,"
        "Alignment,MarginL,MarginR,MarginV,Encoding\n"
        "Style: Slide,Arial,44,&H00FFFFFF,&H00FFFFFF,&H00000000,&H80000000,"
        "-1,0,0,0,100,100,0,0,1,2,0,2,20,20,20,1\n\n"
        "[Events]\n"
        "Format: Layer,Start,End,Style,Name,MarginL,MarginR,MarginV,Effect,Text\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,Slide,,0,0,0,,{\\an2\\move(-200,670,640,670,0,2000)}SLIDING LYRIC\n",
        encoding="utf-8",
    )
    for mode in ("relative", "auto"):
        ctx = open_fixture(mpv, slide_move, force_rgba=False, sub_pos_mode=mode)
        try:
            mpv_cmd(mpv, ctx, "seek", "0.6", "absolute+exact")
            for _ in range(40):
                if mpv.mpv_wait_event(ctx, 0.05).contents.event_id == 21:
                    break
            w, h, st, early = snap(mpv, ctx, 80, 1.0, True)
            e_box, _, _ = region_stats(w, h, st, early, 0, 350, w, h)
            mpv_cmd(mpv, ctx, "seek", "1.9", "absolute+exact")
            for _ in range(40):
                if mpv.mpv_wait_event(ctx, 0.05).contents.event_id == 21:
                    break
            _, _, _, late = snap(mpv, ctx, 80, 1.0, True)
            l_box, _, _ = region_stats(w, h, st, late, 0, 350, w, h)
            assert e_box and l_box
            assert abs(e_box[1] - l_box[1]) <= 2 and abs(e_box[3] - l_box[3]) <= 2, (
                f"mode={mode}: slide-in vertical jump {e_box} -> {l_box}"
            )
            assert e_box[3] < 560, f"mode={mode}: slide-in not shifted up early: {e_box}"
        finally:
            mpv.mpv_terminate_destroy(ctx)

    # Case 7: Gradient-\clip per-syllable karaoke + fake-centered corner-\clip logo
    # + smaller inline \fs mid-screen sign protection.
    grad_k = tmpdir / "gradient_clip_karaoke.ass"
    gk_lines = [
        "[Script Info]\nScriptType: v4.00+\nPlayResX: 1280\nPlayResY: 720\n"
        "ScaledBorderAndShadow: yes\n\n"
        "[V4+ Styles]\n"
        "Format: Name,Fontname,Fontsize,PrimaryColour,SecondaryColour,"
        "OutlineColour,BackColour,Bold,Italic,Underline,StrikeOut,"
        "ScaleX,ScaleY,Spacing,Angle,BorderStyle,Outline,Shadow,"
        "Alignment,MarginL,MarginR,MarginV,Encoding\n"
        "Style: K,Arial,40,&H00FFFFFF,&H00FFFFFF,&H000000FF,&H80000000,"
        "-1,0,0,0,100,100,0,0,1,2,0,5,20,20,20,1\n"
        "Style: Big,Arial,60,&H0000FF00,&H0000FF00,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,0,8,20,20,20,1\n\n"
        "[Events]\n"
        "Format: Layer,Start,End,Style,Name,MarginL,MarginR,MarginV,Effect,Text\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,Big,,0,0,0,,{\\an8\\fs24\\pos(640,445)}SMALL MID SIGN\n"
        "Dialogue: 0,0:00:00.00,0:00:08.00,Big,,0,0,0,,{\\an2\\fs28\\pos(640,680)\\clip(40,630,220,715)}FAKE CENTER CORNER CLIP\n"
    ]
    for i, ch in enumerate("GRADIENT"):
        x = 310 + i * 94
        gk_lines.append(f"Dialogue: 0,0:00:00.00,0:00:08.00,K,,0,0,0,,{{\\an5\\pos({x},685)\\clip(0,660,1280,685)}}{ch}\n")
        gk_lines.append(f"Dialogue: 1,0:00:00.00,0:00:08.00,K,,0,0,0,,{{\\an5\\pos({x},685)\\clip(0,685,1280,715)\\1c&H00FFFF&}}{ch}\n")
    grad_k.write_text("".join(gk_lines), encoding="utf-8")

    ctx = open_fixture(mpv, grad_k, force_rgba=False)
    try:
        w, h, st, b0 = snap(mpv, ctx, 100, 1.0, False)
        _, mid_px, mid_h = region_stats(w, h, st, b0, 400, 420, 880, 490)
        _, cc_px, cc_h = region_stats(w, h, st, b0, 0, 620, 230, h)
        g0, g0_px, _ = region_stats(w, h, st, b0, 240, 620, w, h)
        assert mid_px > 50 and g0 and g0_px > 500

        _, _, _, b_up = snap(mpv, ctx, 80, 1.0, True)
        _, _, mid_up = region_stats(w, h, st, b_up, 400, 420, 880, 490)
        _, _, cc_up = region_stats(w, h, st, b_up, 0, 620, 230, h)
        _, leftover, _ = region_stats(w, h, st, b_up, 240, 620, w, h)
        g_up, g_up_px, _ = region_stats(w, h, st, b_up, 240, 470, w, 620)
        assert mid_up == mid_h, "smaller inline \\fs mid-screen sign moved"
        assert cc_up == cc_h, "fake-centered corner \\clip logo moved"
        assert leftover == 0 and g_up and g_up_px >= g0_px * 0.95

        _, _, _, b_sc = snap(mpv, ctx, 100, 1.4, True)
        _, _, mid_sc = region_stats(w, h, st, b_sc, 400, 420, 880, 490)
        g_sc, g_sc_px, _ = region_stats(w, h, st, b_sc, 0, 560, w, h)
        assert mid_sc == mid_h
        assert g_sc and (g_sc[3] - g_sc[1]) > (g0[3] - g0[1]) * 1.25 and g_sc_px > g0_px * 1.4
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
        test_ass_explicit_bottom_subtitles(mpv, root)
        test_bilingual_stack_clamp(mpv, root)
        test_pgs(mpv, root)
        test_pgs_auto_multi_bottom(mpv, root)
    print("SUB_BOTTOM_ONLY_E2E_OK")


if __name__ == "__main__":
    main()
