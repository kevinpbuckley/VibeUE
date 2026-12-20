"""Regression check: vibeue.contact_sheet leaves the open map clean and keeps sheets over 2048 px whole.

contact_sheet draws into a render target that the engine creates inside the open map's package, then set its
target_gamma through the editor's property path. That change notification marked the map dirty, and for a
target over 2048 px a side UTextureRenderTarget2D::PostEditChangeProperty asks "Are you sure?" (no, in an
unattended editor) and shrinks the target to 2048: a 3-column sheet of 900 px tiles came out 2048 px wide
with the third column cut short, and the rows of a tall sheet past 2048 px were lost. Now the property is
set without notification. A sheet over 16384 px a side, the engine's render target limit, took the editor
down (an RHI assertion when the target is created); it now raises ValueError before the target is created.

Run from execute_python scripts (top-level await) in a DISPOSABLE editor with a renderer (-RenderOffscreen,
not -nullrhi), e.g. scripts/run_isolated_editor.py. It creates and saves test maps under /Game/VibeUETests/
and writes PNGs to a new folder under the project's Saved/ folder, so never run it in a real project's editor.

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import contact_sheet_regression as t
    await t.run()           # call 1: sizes, tile colours, dirty state: {"passed", "failed", "details"}
    await t.run_limits()    # call 2: the 16384 px limit (crashes an editor without the fix, so its own call)

Checks marked "(no false alarm)" also pass on the old code.
"""

import asyncio
import os
import struct
import time
import zlib

import unreal
import vibeue

ROOT = "/Game/VibeUETests"
# One solid colour per image: each tile's centre must come back as its own colour.
COLOURS = [(220, 40, 40), (40, 200, 60), (50, 80, 230), (230, 210, 40), (200, 50, 200), (40, 200, 210),
           (240, 140, 30), (120, 120, 120), (250, 250, 250)]
IMAGE_W, IMAGE_H = 320, 180
GAP, LABEL_H = 8, 34   # contact_sheet's layout


def _check(results, name, expected, actual):
    ok = expected == actual
    (results["passed"] if ok else results["failed"]).append(name)
    results["details"][name] = {"expected": expected, "actual": actual}
    return ok


async def _settle(frames=5):
    for _ in range(frames):
        await asyncio.sleep(0.1)


def _write_png(path, w, h, rgb):
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xffffffff)
    raw = (b"\x00" + bytes(rgb) * w) * h
    with open(path, "wb") as fh:
        fh.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
                 + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))


def _read_png(path):
    """(width, height, rows of RGB bytes) of an 8-bit RGB or RGBA PNG, unfiltered (the editor has no PIL)."""
    with open(path, "rb") as fh:
        data = fh.read()
    assert data[:8] == b"\x89PNG\r\n\x1a\n", "not a PNG: " + path
    pos, idat, w = 8, [], None
    while pos < len(data):
        length, kind = struct.unpack(">I4s", data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + length]
        if kind == b"IHDR":
            w, h, depth, colour = struct.unpack(">IIBB", body[:10])
            assert depth == 8 and colour in (2, 6) and body[10:13] == b"\x00\x00\x00", body
            bpp = 3 if colour == 2 else 4
        elif kind == b"IDAT":
            idat.append(body)
        elif kind == b"IEND":
            break
        pos += 12 + length
    raw = zlib.decompress(b"".join(idat))
    stride = w * bpp
    assert len(raw) == h * (stride + 1), (len(raw), w, h)
    rows, prev = [], bytearray(stride)
    for y in range(h):
        f = raw[y * (stride + 1)]
        assert f <= 4, "bad PNG filter %d" % f
        line = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride):
            a = line[i - bpp] if i >= bpp else 0
            b = prev[i]
            c = prev[i - bpp] if i >= bpp else 0
            if f == 1:
                line[i] = (line[i] + a) & 255
            elif f == 2:
                line[i] = (line[i] + b) & 255
            elif f == 3:
                line[i] = (line[i] + (a + b) // 2) & 255
            elif f == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[i] = (line[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        rows.append(bytes(line) if bpp == 3 else bytes(v for j, v in enumerate(line) if j % 4 != 3))
        prev = line
    return w, h, rows


def _tile_colours(path, columns, tile_w):
    """The colour at the centre of each image tile, in order, or None past the PNG's edge."""
    w, h, rows = _read_png(path)
    tile_h = int(round(tile_w * IMAGE_H / float(IMAGE_W)))
    out = []
    for index in range(len(COLOURS)):
        col, row = index % columns, index // columns
        x = GAP + col * (tile_w + GAP) + tile_w // 2
        y = GAP + row * (tile_h + LABEL_H + GAP) + tile_h // 2
        out.append(tuple(rows[y][3 * x:3 * x + 3]) if x < w and y < h else None)
    return out


def _expected_size(columns, tile_w):
    rows = -(-len(COLOURS) // columns)
    tile_h = int(round(tile_w * IMAGE_H / float(IMAGE_W)))
    return [columns * tile_w + (columns + 1) * GAP, rows * (tile_h + LABEL_H) + (rows + 1) * GAP]


def _close(a, b, tolerance=2):
    return a is not None and len(a) == len(b) == 3 and all(abs(x - y) <= tolerance for x, y in zip(a, b))


def _dirty_maps():
    """Dirty map and content packages (the source images are imported into /Engine/Transient, never listed)."""
    utils = unreal.EditorLoadingAndSavingUtils
    return sorted(p.get_name() for p in list(utils.get_dirty_map_packages()) + list(utils.get_dirty_content_packages()))


async def _clean_map(path, world_partition):
    les = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
    if not les.new_level(path, world_partition):
        raise RuntimeError("new_level failed for " + path)
    await _settle()
    if not les.save_current_level():
        raise RuntimeError("save_current_level failed")
    await _settle()


async def run():
    results = {"passed": [], "failed": [], "details": {}}
    stamp, out, images = _setup()

    for world_partition in (False, True):
        kind = "World Partition map" if world_partition else "plain map"
        level = "%s/L_VibeUE_ContactSheet%s_%s" % (ROOT, "WP" if world_partition else "", stamp)
        await _clean_map(level, world_partition)
        _check(results, "fixture: %s saved and clean" % kind, [], _dirty_maps())

        # Small sheets just past 2048 px: the check decodes them in pure Python.
        # Past 2048, the last column's and the last row's tile centres lie beyond the old 2048 cut.
        cases = [("3 columns of 600 px tiles, 1832 px wide", 3, 600),
                 ("3 columns of 900 px tiles, 2732 px wide", 3, 900),
                 ("1 column of 400 px tiles, 2411 px tall", 1, 400)]
        if world_partition:
            cases = cases[1:2]
        for name, columns, tile_w in cases:
            sheet = vibeue.contact_sheet(images, os.path.join(out, "sheet_%d_%d_%d.png" % (world_partition, columns,
                                                                                         tile_w)),
                                         columns=columns, tile_width=tile_w)
            await _settle(2)
            control = " (no false alarm)" if tile_w == 600 else ""
            _check(results, "%s, %s: full size%s" % (kind, name, control),
                   _expected_size(columns, tile_w), list(vibeue._png_size(sheet) or []))
            colours = _tile_colours(sheet, columns, tile_w)
            _check(results, "%s, %s: every tile shows its own image%s" % (kind, name, control),
                   [True] * len(COLOURS), [_close(c, rgb) for c, rgb in zip(colours, COLOURS)])
            results["details"]["%s, %s: tile colours" % (kind, name)] = [list(c) if c else None for c in colours]
            _check(results, "%s, %s: the map is still clean" % (kind, name), [], _dirty_maps())

    results["details"]["out"] = out
    return results


def _setup():
    """A run-owned output folder with one solid-colour image per COLOURS entry."""
    stamp = "%d_%s" % (int(time.time() * 1000), os.urandom(4).hex())
    out = os.path.join(unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_saved_dir()),
                       "VibeUETests", "ContactSheet_" + stamp)
    os.makedirs(out)
    images = []
    for i, rgb in enumerate(COLOURS):
        images.append(os.path.join(out, "image%d.png" % i))
        _write_png(images[-1], IMAGE_W, IMAGE_H, rgb)
    return stamp, out, images


async def run_limits():
    """The engine's render target limit: up to 16384 px a side works, past it raises before drawing."""
    results = {"passed": [], "failed": [], "details": {}}
    stamp, out, images = _setup()
    await _clean_map("%s/L_VibeUE_ContactSheetLimit_%s" % (ROOT, stamp), False)
    _check(results, "fixture: plain map saved and clean", [], _dirty_maps())
    sheet = vibeue.contact_sheet(images, os.path.join(out, "sheet_limit.png"), columns=8, tile_width=2039)
    _check(results, "8 columns of 2039 px tiles, exactly 16384 px wide: drawn in full",
           _expected_size(8, 2039), list(vibeue._png_size(sheet) or []))
    for name, columns, tile_w, hint in [("9 columns of 1830 px tiles, 16550 px wide", 9, 1830, "fewer columns"),
                                        ("1 column of 3200 px tiles, 16586 px tall", 1, 3200, "more columns"),
                                        ("2 columns of 8200 px tiles, 16424 x 23278", 2, 8200, "several sheets")]:
        target = os.path.join(out, "sheet_too_big_%d.png" % columns)
        with open(target, "wb") as fh:   # an earlier sheet at the same path must survive the refusal
            fh.write(b"earlier sheet")
        try:
            vibeue.contact_sheet(images, target, columns=columns, tile_width=tile_w)
            raised = ""
        except ValueError as exc:
            raised = str(exc)
        with open(target, "rb") as fh:
            kept = fh.read() == b"earlier sheet"
        _check(results, "%s: raises ValueError naming the limit and the fix, leaves the earlier file" % name,
               [True, True, True], ["render target limit of 16384 px a side" in raised, hint in raised, kept])
    _check(results, "after the refusals: the map is still clean", [], _dirty_maps())
    results["details"]["out"] = out
    return results
