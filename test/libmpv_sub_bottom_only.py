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


def open_fixture(mpv, sub_file: Path, force_rgba: bool):
    ctx = mpv.mpv_create()
    assert ctx
    for key, val in [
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
        ("sub-pos-mode", "relative"),
        ("sub-ass-override", "scale"),
    ]:
        check_rc(mpv.mpv_set_option_string(ctx, key.encode(), val.encode()), f"opt {key}")
    check_rc(mpv.mpv_initialize(ctx), "initialize")
    mpv_cmd(mpv, ctx, "loadfile", "av://lavfi:color=c=black:s=1280x720:r=10:d=5,format=yuv444p", "replace")
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        if mpv.mpv_wait_event(ctx, 0.2).contents.event_id == 8:
            break
    mpv_cmd(mpv, ctx, "sub-add", str(sub_file), "select")
    mpv_cmd(mpv, ctx, "frame-step")
    time.sleep(0.05)
    return ctx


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


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--libmpv", type=Path, required=True)
    args = parser.parse_args()
    mpv = load_libmpv(args.libmpv.resolve())
    with tempfile.TemporaryDirectory(prefix="mpv-bottom-only-") as tmp:
        root = Path(tmp)
        test_ass(mpv, root)
        test_pgs(mpv, root)
    print("SUB_BOTTOM_ONLY_E2E_OK")


if __name__ == "__main__":
    main()
