#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Generate a diagram mapping the MS-20 front panel to every FLAT-20 firmware screen.

Derives everything directly from the real firmware (firmware/src/flat20.c, ms20.h)
and the Mac app (mac/Sources/FlatPanelUI/Layout.swift via panel-render), so the
diagram stays in sync whenever pages, knobs, or layouts change.

Usage:
    ./tools/gen_panel_diagram.py [-o docs/panel-diagram.png] [--scale 2] [--preset 14]
"""
from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

try:
    from PIL import Image, ImageDraw
except ImportError:
    venv_py = ROOT / ".venv/bin/python"
    if venv_py.exists() and Path(sys.executable).resolve() != venv_py.resolve():
        os.execv(str(venv_py), [str(venv_py), __file__, *sys.argv[1:]])
    raise

# Styling
BG_COLOR = (23, 23, 25)          # Palette.room from mac/Sources/FlatPanelUI/PanelView.swift
RED = (238, 54, 46)              # crisp diagram red
SCREEN_BORDER = (56, 56, 62)     # subtle border around black 240x240 screens


def parse_firmware_pages() -> tuple[list[str], list[list[int]], int]:
    """Parse P_* enum names, PAGE[NPAGE] knob lists, and PG_PATCH from ms20.h + flat20.c."""
    ms20_h = (ROOT / "firmware/src/ms20.h").read_text()
    flat20_c = (ROOT / "firmware/src/flat20.c").read_text()

    m_enum = re.search(r"enum\s*\{([^}]*\bP_V1WAVE\b[^}]*)\}", ms20_h)
    if not m_enum:
        raise RuntimeError("Could not find P_* enum in firmware/src/ms20.h")
    body = re.sub(r"/\*.*?\*/", "", m_enum.group(1), flags=re.S)
    p_names = [x.strip().split("=")[0].strip() for x in body.split(",") if x.strip()]
    p_names = [x for x in p_names if x != "MS_NPARAM"]
    p_idx = {name: i for i, name in enumerate(p_names)}

    m_npage = re.search(r"#define\s+NPAGE\s+(\d+)u?", flat20_c)
    m_patch = re.search(r"#define\s+PG_PATCH\s+(\d+)u?", flat20_c)
    if not m_npage or not m_patch:
        raise RuntimeError("Could not find NPAGE / PG_PATCH in firmware/src/flat20.c")
    npage = int(m_npage.group(1))
    pg_patch = int(m_patch.group(1))

    m_page = re.search(r"PAGE\s*\[\s*NPAGE\s*\]\s*=\s*\{(.*?)\};", flat20_c, flags=re.S)
    if not m_page:
        raise RuntimeError("Could not find PAGE[NPAGE] in firmware/src/flat20.c")
    rows = re.findall(r"\{\{\s*([^}]+?)\s*\}\}", m_page.group(1))
    if len(rows) != npage:
        raise RuntimeError(f"Expected {npage} PAGE rows, found {len(rows)}")

    pages: list[list[int]] = []
    for pg, row in enumerate(rows):
        if pg == pg_patch:
            pages.append([])
        else:
            items = [x.strip() for x in row.split(",") if x.strip()]
            pages.append([p_idx[x] for x in items])
    return p_names, pages, pg_patch


def build_and_run_firmware(work: Path, npage: int, preset: int, keys_mask: int) -> tuple[Path, dict[int, Path]]:
    """Compile flat20.c on host, cycle through all NPAGE screens, return (host_log, {page: ppm_path})."""
    exe = work / "flat20_host"
    cc = os.environ.get("CC", "cc")
    cmd = [
        cc, "-O2", "-Wall", "-Wno-unused-function", "-Wno-initializer-overrides",
        "-DDINGHY_HOST", '-DAPP_VER="diagram"',
        f"-I{ROOT / 'firmware/hal'}", f"-I{ROOT / 'firmware/src'}", f"-I{ROOT / 'firmware/gen'}",
        "-o", str(exe), str(ROOT / "firmware/src/flat20.c"),
    ]
    subprocess.run(cmd, check=True)

    script = work / "script.txt"
    out_prefix = work / "shot"
    lines = [
        f"100 midi 0xC0 {preset} 0",
        f"200 keys {keys_mask}",
    ]
    t = 1900
    shot_times: list[int] = []
    for i in range(npage):
        if i > 0:
            lines.append(f"{t} enc 0 1")
            t += 200
        else:
            t += 100
        lines.append(f"{t} shot")
        shot_times.append(t)
        t += 100
    lines.append(f"{t + 100} end")
    script.write_text("\n".join(lines) + "\n")

    proc = subprocess.run([str(exe), str(out_prefix), str(script)], capture_output=True, text=True, check=True)
    log_path = work / "host.log"
    log_path.write_text(proc.stdout)

    view_events: list[tuple[int, int]] = []
    for line in proc.stdout.splitlines():
        if "SysEx out" not in line:
            continue
        parts = line.split()
        ms = int(parts[0])
        idx = parts.index("out") + 1
        b = [int(x, 16) for x in parts[idx:]]
        if len(b) >= 8 and b[0] == 0xF0 and b[1] == 0x7D and b[5] == 0x03 and b[6] == 0x04:
            view_events.append((ms, b[7]))

    page_ppms: dict[int, Path] = {}
    for st in shot_times:
        pg = None
        for ms, p in view_events:
            if ms <= st:
                pg = p
        if pg is None:
            raise RuntimeError(f"No LINK_VIEW event before shot at {st} ms")
        ppm = Path(f"{out_prefix}-{st}.ppm")
        if not ppm.exists():
            raise RuntimeError(f"Missing screenshot {ppm}")
        page_ppms[pg] = ppm

    if len(page_ppms) != npage:
        raise RuntimeError(f"Captured {len(page_ppms)} pages, expected {npage}: {sorted(page_ppms)}")
    return log_path, page_ppms


def run_panel_render(work: Path, log_path: Path, panel_width_pt: float) -> tuple[dict, Path]:
    """Build (if needed) and run mac/ panel-render for layout JSON and MS-20 panel PNG."""
    mac_dir = ROOT / "mac"
    subprocess.run(["swift", "build", "-c", "release", "--product", "panel-render"], cwd=mac_dir, check=True)
    bin_path = subprocess.check_output(
        ["swift", "build", "-c", "release", "--show-bin-path"], cwd=mac_dir, text=True
    ).strip()
    panel_render = Path(bin_path) / "panel-render"

    layout_json = subprocess.check_output([str(panel_render), "--dump-layout"], text=True)
    layout = json.loads(layout_json)

    panel_png = work / "panel.png"
    subprocess.run([str(panel_render), str(panel_png), str(log_path), "999999", f"{panel_width_pt:.3f}"], check=True)
    return layout, panel_png


# ---- Geometry helpers (in panel units)

Rect = tuple[float, float, float, float]  # x0, y0, x1, y1
Poly = list[tuple[float, float]]


def union(r1: Rect, r2: Rect) -> Rect:
    return (min(r1[0], r2[0]), min(r1[1], r2[1]), max(r1[2], r2[2]), max(r1[3], r2[3]))


def overlaps(r1: Rect, r2: Rect, pad: float = 0.0) -> bool:
    return not (
        r1[2] + pad <= r2[0]
        or r2[2] + pad <= r1[0]
        or r1[3] + pad <= r2[1]
        or r2[3] + pad <= r1[1]
    )


def near(r1: Rect, r2: Rect, gap: float = 70.0) -> bool:
    dx = max(0.0, max(r1[0] - r2[2], r2[0] - r1[2]))
    dy = max(0.0, max(r1[1] - r2[3], r2[1] - r1[3]))
    return dx <= gap and dy <= gap


def knob_rect(k: dict) -> Rect:
    x, y = k["x"], k["y"]
    if k["isSelector"]:
        return (x - 51.0, y - 59.0, x + 51.0, y + k["labelDrop"] + 8.0)
    if k["diameter"] >= 55.0:
        return (x - 45.0, y - 47.0, x + 45.0, y + k["labelDrop"] + 7.0)
    if k["name"] in ("mgWave", "v1pw"):
        return (x - 51.0, y - 48.0, x + 51.0, y + k["labelDrop"] + 7.0)
    return (x - 39.0, y - 37.0, x + 39.0, y + k["labelDrop"] + 6.5)


def jack_rect(j: dict) -> Rect:
    x, y = j["x"], j["y"]
    if j["extra"] and "LINE OUT" in j["label"]:
        return (x - 76.0, y - 24.0, x + 24.0, y + 24.0)
    if j["extra"]:
        return (x - 24.0, y - 31.0, x + 24.0, y + 21.0)
    return (x - 30.0, y - 28.0, x + 34.0, y + 24.0)


def merge_rects(rects: list[Rect], obstacles: list[Rect], gap: float = 70.0) -> list[Rect]:
    cur = list(rects)
    changed = True
    while changed:
        changed = False
        for i in range(len(cur)):
            for j in range(i + 1, len(cur)):
                u = union(cur[i], cur[j])
                if near(cur[i], cur[j], gap=gap) and not any(overlaps(u, o, pad=1.0) for o in obstacles):
                    cur[i] = u
                    cur.pop(j)
                    changed = True
                    break
            if changed:
                break
    return cur


def notch_top_rect(outer: Rect, hole: Rect, margin: float = 6.0) -> Poly:
    """Carve a rectangular notch out of the top edge of `outer` around `hole` (if inside near top)."""
    ox0, oy0, ox1, oy1 = outer
    hx0, hy0, hx1, hy1 = hole[0] - margin, hole[1] - margin, hole[2] + margin, hole[3] + margin
    if not overlaps(outer, hole) or hy0 > oy0 + 40.0 or hx0 <= ox0 or hx1 >= ox1:
        return [(ox0, oy0), (ox1, oy0), (ox1, oy1), (ox0, oy1)]
    return [
        (ox0, oy0),
        (hx0, oy0),
        (hx0, hy1),
        (hx1, hy1),
        (hx1, oy0),
        (ox1, oy0),
        (ox1, oy1),
        (ox0, oy1),
    ]


def poly_bbox(poly: Poly) -> Rect:
    xs = [p[0] for p in poly]
    ys = [p[1] for p in poly]
    return (min(xs), min(ys), max(xs), max(ys))


def build_page_regions(
    layout: dict, pages: list[list[int]], pg_patch: int
) -> dict[int, list[Poly]]:
    """Compute non-overlapping panel outline polygons for every knob page (patch panel skipped)."""
    knob_by_param = {k["param"]: k for k in layout["knobs"]}
    all_knob_rects = {p: knob_rect(k) for p, k in knob_by_param.items()}

    regions: dict[int, list[Poly]] = {}
    for pg, params in enumerate(pages):
        if pg == pg_patch:
            regions[pg] = []
            continue
        ps = set(params)
        obs = [r for op, r in all_knob_rects.items() if op not in ps]
        merged = merge_rects([all_knob_rects[p] for p in params], obs, gap=70.0)
        regions[pg] = [[(r[0], r[1]), (r[2], r[1]), (r[2], r[3]), (r[0], r[3])] for r in merged]
    return regions


def find_top_path(
    poly: Poly, pg: int, all_regions: dict[int, list[Poly]], panel_w: float,
    patch_panel_x: float, top_margin_u: float = -22.0
) -> list[tuple[float, float]] | None:
    """Try finding an unobstructed orthogonal path from `poly` upward to `y = top_margin_u` above the MS-20."""
    bx0, by0, bx1, by1 = poly_bbox(poly)
    bcx = (bx0 + bx1) / 2.0
    other_boxes = [
        poly_bbox(p) for opg, polys in all_regions.items() for p in polys
        if p is not poly and opg != pg
    ]

    def clear_up(x: float, y_start: float) -> bool:
        for ox0, oy0, ox1, oy1 in other_boxes:
            if (ox0 - 3.0) <= x <= (ox1 + 3.0) and oy0 < y_start:
                return False
        return True

    # In the knob columns (x < patch_panel_x), section headings sit centered above each column;
    # prefer exiting sideways into the column divider alley first so lines don't cross title text.
    ymid = (by0 + by1) / 2.0
    if bcx < patch_panel_x:
        for dx in range(8, 60, 2):
            for sx, ex in [(bx1, bx1 + dx), (bx0, bx0 - dx)]:
                if 4.0 <= ex <= panel_w - 4.0 and clear_up(ex, ymid):
                    hx0, hx1 = min(sx, ex), max(sx, ex)
                    hit = any(
                        not (hx1 <= ox0 or hx0 >= ox1) and (oy0 - 2.0 <= ymid <= oy1 + 2.0)
                        for ox0, oy0, ox1, oy1 in other_boxes
                    )
                    if not hit:
                        return [(sx, ymid), (ex, ymid), (ex, top_margin_u)]

    # Direct vertical exit upward from top edge (e.g. VOLUME in the patch panel)
    if clear_up(bcx, by0 - 1.0):
        return [(bcx, by0), (bcx, top_margin_u)]

    for dx in range(4, 100, 2):
        for sx, ex in [(bx0, bx0 - dx), (bx1, bx1 + dx)]:
            if 4.0 <= ex <= panel_w - 4.0 and clear_up(ex, ymid):
                hx0, hx1 = min(sx, ex), max(sx, ex)
                hit = any(
                    not (hx1 <= ox0 or hx0 >= ox1) and (oy0 - 2.0 <= ymid <= oy1 + 2.0)
                    for ox0, oy0, ox1, oy1 in other_boxes
                )
                if not hit:
                    return [(sx, ymid), (ex, ymid), (ex, top_margin_u)]
    return None


def find_drop_path(
    poly: Poly, pg: int, all_regions: dict[int, list[Poly]], panel_w: float, total_unit_h: float,
    target_x: float | None = None, avoid_xs: list[float] | None = None,
) -> list[tuple[float, float]]:
    """Find a clean orthogonal polyline from `poly` down to the bottom of the MS-20 (`total_unit_h`)."""
    bx0, by0, bx1, by1 = poly_bbox(poly)
    bcx = (bx0 + bx1) / 2.0
    pref_x = target_x if (target_x is not None and (bx1 - bx0) > 250.0) else bcx
    avoid = avoid_xs or []
    other_boxes = [
        poly_bbox(p) for opg, polys in all_regions.items() for p in polys
        if p is not poly and (opg != pg or poly_bbox(p)[1] > by1)
    ]

    def clear_vertical(x: float, y_start: float, y_end: float) -> bool:
        for ox0, oy0, ox1, oy1 in other_boxes:
            if (ox0 - 3.0) <= x <= (ox1 + 3.0) and not (y_end <= oy0 or y_start >= oy1):
                return False
        return True

    def min_avoid_dist(x: float) -> float:
        return min((abs(x - ax) for ax in avoid), default=1e9)

    best_x = None
    best_score = 1e9
    x = bx0 + 8.0
    while x <= bx1 - 8.0:
        if clear_vertical(x, by1 + 1.0, total_unit_h):
            # Strongly penalize dropping near another page's screen stem or drop line
            d_avoid = min_avoid_dist(x)
            penalty = max(0.0, 24.0 - d_avoid) * 20.0
            score = abs(x - pref_x) + penalty
            if score < best_score:
                best_score = score
                best_x = x
        x += 2.0

    if best_x is not None:
        return [(best_x, by1), (best_x, total_unit_h)]

    ymid = (by0 + by1) / 2.0
    for dx in range(4, 120, 2):
        for sx, ex in [(bx0, bx0 - dx), (bx1, bx1 + dx)]:
            if 4.0 <= ex <= panel_w - 4.0 and clear_vertical(ex, ymid, total_unit_h):
                hx0, hx1 = min(sx, ex), max(sx, ex)
                hit = any(
                    not (hx1 <= ox0 or hx0 >= ox1) and (oy0 - 2.0 <= ymid <= oy1 + 2.0)
                    for ox0, oy0, ox1, oy1 in other_boxes
                )
                if not hit:
                    return [(sx, ymid), (ex, ymid), (ex, total_unit_h)]

    return [(bcx, by1), (bcx, total_unit_h)]


def draw_polyline(
    draw: ImageDraw.ImageDraw, pts: list[tuple[float, float]], width: int, color: tuple[int, int, int],
    halo_color: tuple[int, int, int] | None = None, radius: float = 0.0
) -> None:
    """Draw an orthogonal polyline with optional dark casing and rounded corners."""
    if len(pts) < 2:
        return
    if radius > 0 and len(pts) >= 3:
        rounded: list[tuple[float, float]] = [pts[0]]
        for i in range(1, len(pts) - 1):
            ax, ay = pts[i - 1]
            bx, by = pts[i]
            cx, cy = pts[i + 1]
            d1 = ((bx - ax) ** 2 + (by - ay) ** 2) ** 0.5
            d2 = ((cx - bx) ** 2 + (cy - by) ** 2) ** 0.5
            r = min(radius, d1 * 0.45, d2 * 0.45)
            if r >= 2.0 and d1 > 0 and d2 > 0:
                p1 = (bx - (bx - ax) / d1 * r, by - (by - ay) / d1 * r)
                p2 = (bx + (cx - bx) / d2 * r, by + (cy - by) / d2 * r)
                for t_i in range(7):
                    t = t_i / 6.0
                    u = 1.0 - t
                    qx = u * u * p1[0] + 2 * u * t * bx + t * t * p2[0]
                    qy = u * u * p1[1] + 2 * u * t * by + t * t * p2[1]
                    rounded.append((qx, qy))
            else:
                rounded.append((bx, by))
        rounded.append(pts[-1])
        pts = rounded

    if halo_color is not None:
        draw.line(pts, fill=halo_color, width=width + 6, joint="curve")
    draw.line(pts, fill=color, width=width, joint="curve")


def draw_diagram(
    panel_png: Path,
    page_ppms: dict[int, Path],
    layout: dict,
    pages: list[list[int]],
    pg_patch: int,
    out_path: Path,
    scale: int,
) -> None:
    panel_img = Image.open(panel_png).convert("RGB")
    pw_px, ph_px = panel_img.size

    npage = len(pages)
    scr_sz = 240 * scale
    scr_gap = 18 * scale
    margin_x = 30 * scale
    margin_top = 46 * scale        # room above the MS-20 for top-routed bus (e.g. Page 7)
    margin_bot = 24 * scale
    gutter_h = 120 * scale

    total_screens_w = npage * scr_sz + (npage - 1) * scr_gap
    total_w = total_screens_w + 2 * margin_x

    # Center the scaled-down MS-20 panel over the row of screens
    panel_x0 = (total_w - pw_px) // 2
    panel_y0 = margin_top

    panel_unit_w = layout["size"]["width"]
    panel_unit_h = layout["size"]["height"]
    S = pw_px / panel_unit_w

    screens_y = panel_y0 + ph_px + gutter_h
    total_h = screens_y + scr_sz + margin_bot

    canvas = Image.new("RGB", (total_w, total_h), BG_COLOR)
    canvas.paste(panel_img, (panel_x0, panel_y0))

    scr_x0 = margin_x
    scr_cx = [scr_x0 + i * (scr_sz + scr_gap) + scr_sz / 2.0 for i in range(npage)]

    draw = ImageDraw.Draw(canvas)
    for pg in range(npage):
        sx = scr_x0 + pg * (scr_sz + scr_gap)
        im = Image.open(page_ppms[pg]).convert("RGB").resize((scr_sz, scr_sz), Image.NEAREST)
        canvas.paste(im, (sx, screens_y))
        draw.rectangle([sx - 1, screens_y - 1, sx + scr_sz, screens_y + scr_sz], outline=SCREEN_BORDER, width=max(1, scale))

    regions = build_page_regions(layout, pages, pg_patch)

    line_w = max(2, round(1.8 * scale))
    box_w = max(2, round(2.0 * scale))
    corner_r = 6.0 * scale
    dot_r = max(3.0, 2.5 * scale)

    def to_px(pt: tuple[float, float]) -> tuple[float, float]:
        return (panel_x0 + pt[0] * S, panel_y0 + pt[1] * S)

    # Split pages with regions into Left (connector goes strictly left) and Right (connector goes strictly right)
    left_pages: list[int] = []
    right_pages: list[int] = []
    for pg in range(npage):
        if not regions[pg]:
            continue
        avg_bx = sum(
            (poly_bbox(p)[0] + poly_bbox(p)[2]) / 2.0 for p in regions[pg]
        ) / len(regions[pg])
        bx_px = panel_x0 + avg_bx * S
        if scr_cx[pg] < bx_px:
            left_pages.append(pg)
        else:
            right_pages.append(pg)

    # Lane heights in the bottom gutter:
    # Left side: 0 highest .. 3 lowest -> 0 crossings!
    # Right side: [8 & 4] highest, then 7, 6, 5 -> EG2 (6) sits below ESP (8) & espCv (7),
    # and MG+EG1 (5) sits below EG2 (6), so EG2 never crosses Page 7 or Page 8!
    left_order = sorted(left_pages)
    right_pref = [8, 7, 6, 5, 4]
    right_order = [p for p in right_pref if p in right_pages] + [p for p in right_pages if p not in right_pref]

    lane_top = panel_y0 + ph_px + 20 * scale
    lane_bot = screens_y - 18 * scale

    lane_y: dict[int, float] = {}
    for rank, pg in enumerate(left_order):
        t = rank / max(1, len(left_order) - 1) if len(left_order) > 1 else 0.5
        lane_y[pg] = lane_top + t * (lane_bot - lane_top)
    right_tiers = [p for p in right_order if p != 4]
    for rank, pg in enumerate(right_tiers):
        t = rank / max(1, len(right_tiers) - 1) if len(right_tiers) > 1 else 0.5
        lane_y[pg] = lane_top + t * (lane_bot - lane_top)
    if 4 in right_order:
        lane_y[4] = lane_top

    panel_bottom_px = panel_y0 + ph_px
    top_bus_y = panel_y0 - 20 * scale

    # Route Page 7's upper knobs (e1Delay, e2Hold, volume) above the MS-20 and straight down outside the right edge!
    top_routed_polys: dict[int, list[list[tuple[float, float]]]] = {}
    bottom_routed_polys: dict[int, list[list[tuple[float, float]]]] = {}
    # Avoid aligning any box drop with another page's screen stem
    scr_units = [(cx - panel_x0) / S for cx in scr_cx]

    for pg in range(npage):
        scx = scr_cx[pg]
        screen_outside_right = scx > (panel_x0 + pw_px + 6 * scale)
        avoid_u = [scr_units[opg] for opg in range(npage) if opg != pg]
        top_routes: list[list[tuple[float, float]]] = []
        bot_routes: list[list[tuple[float, float]]] = []
        for poly in regions[pg]:
            _, by0, _, by1 = poly_bbox(poly)
            used_top = False
            if screen_outside_right and by1 < layout["panel"]["height"] * 0.72 and pg != pg_patch:
                tp = find_top_path(poly, pg, regions, panel_unit_w, layout["patchPanelX"], top_margin_u=-20.0 * scale / S)
                if tp is not None:
                    pts_px = [to_px(p) for p in tp]
                    pts_px[-1] = (pts_px[-1][0], top_bus_y)
                    top_routes.append(pts_px)
                    used_top = True
            if not used_top:
                target_u = (scx - panel_x0) / S
                dp = find_drop_path(poly, pg, regions, panel_unit_w, panel_unit_h, target_x=target_u, avoid_xs=avoid_u)
                pts_px = [to_px(p) for p in dp]
                pts_px.append((pts_px[-1][0], lane_y[pg]))
                bot_routes.append(pts_px)
        if top_routes:
            top_routed_polys[pg] = top_routes
        if bot_routes:
            bottom_routed_polys[pg] = bot_routes

    # Draw bottom-routed pages (left side and right side)
    draw_order = list(reversed(left_order)) + list(reversed(right_order))
    for pg in draw_order:
        scx = scr_cx[pg]
        ly = lane_y[pg]
        routes = bottom_routed_polys.get(pg, [])
        top_routes = top_routed_polys.get(pg, [])

        # If this page has top routes AND bottom routes (e.g. Page 7: 3 top knobs + espCv bottom),
        # the top bus goes right to scx, drops down outside the MS-20 into screen scx, and the bottom
        # route merges into that vertical stem at ly!
        if top_routes:
            txs = [r[-1][0] for r in top_routes] + [scx]
            t_x0, t_x1 = min(txs), max(txs)
            for r in top_routes:
                draw_polyline(draw, r, width=line_w, color=RED, radius=corner_r)
            draw_polyline(draw, [(t_x0, top_bus_y), (t_x1, top_bus_y)], width=line_w, color=RED)
            # Stem down outside MS-20 right edge into screen top
            draw_polyline(draw, [(scx, top_bus_y), (scx, screens_y - 1)], width=line_w, color=RED, halo_color=BG_COLOR)
            for jx in set(round(r[-1][0], 1) for r in top_routes):
                if t_x0 + 1.0 < jx < t_x1 - 1.0:
                    draw.ellipse([jx - dot_r, top_bus_y - dot_r, jx + dot_r, top_bus_y + dot_r], fill=RED)

        if routes:
            xs = [r[-1][0] for r in routes] + [scx]
            bx0, bx1 = min(xs), max(xs)
            for r in routes:
                upper: list[tuple[float, float]] = []
                lower: list[tuple[float, float]] = []
                for pt in r:
                    if pt[1] <= panel_bottom_px + 1.0:
                        upper.append(pt)
                    else:
                        if not lower and upper:
                            lower.append(upper[-1])
                        lower.append(pt)
                if len(upper) >= 2:
                    draw_polyline(draw, upper, width=line_w, color=RED, halo_color=None, radius=corner_r)
                if len(lower) >= 2:
                    draw_polyline(draw, lower, width=line_w, color=RED, halo_color=BG_COLOR, radius=corner_r)

            if abs(bx1 - bx0) > 1.0:
                draw_polyline(draw, [(bx0, ly), (bx1, ly)], width=line_w, color=RED, halo_color=BG_COLOR)
            if not top_routes:
                draw_polyline(draw, [(scx, ly), (scx, screens_y - 1)], width=line_w, color=RED, halo_color=BG_COLOR)
            else:
                draw.ellipse([scx - dot_r, ly - dot_r, scx + dot_r, ly + dot_r], fill=RED)

            if len(routes) > 1:
                for jx in set(round(r[-1][0], 1) for r in routes) | {round(scx, 1)}:
                    if bx0 + 1.0 < jx < bx1 - 1.0:
                        draw.ellipse([jx - dot_r, ly - dot_r, jx + dot_r, ly + dot_r], fill=RED)

    # Draw red boxes on top of the MS-20 panel
    for pg in range(npage):
        for poly in regions[pg]:
            pts = [to_px(p) for p in poly]
            draw.polygon(pts, outline=RED, width=box_w)

    out_path.parent.mkdir(parents=True, exist_ok=True)
    canvas.save(out_path)
    print(f"diagram -> {out_path} ({canvas.size[0]}x{canvas.size[1]})")


def main() -> int:
    ap = argparse.ArgumentParser(description="Generate MS-20 panel-to-screen mapping diagram from firmware + Mac app.")
    ap.add_argument("-o", "--output", type=Path, default=ROOT / "docs/panel-diagram.png", help="Output PNG path")
    ap.add_argument("--scale", type=int, choices=[1, 2], default=2, help="Screenshot scale (1=240px, 2=480px; default 2)")
    ap.add_argument("--panel-ratio", type=float, default=0.48, help="MS-20 panel width as fraction of screen row width (default 0.48)")
    ap.add_argument("--preset", type=int, default=14, help="Factory preset index (default 14: F-V TRACK)")
    ap.add_argument("--keys", type=lambda s: int(s, 0), default=128, help="Held key bitmask (default 128 = C4)")
    args = ap.parse_args()

    _, pages, pg_patch = parse_firmware_pages()
    npage = len(pages)
    scr_sz = 240 * args.scale
    scr_gap = 18 * args.scale
    total_screens_w = npage * scr_sz + (npage - 1) * scr_gap
    pw_px = total_screens_w * args.panel_ratio
    # panel-render renders at r.scale = 2, so pass width = pw_px / 2
    panel_width_pt = pw_px / 2.0

    with tempfile.TemporaryDirectory(prefix="flat20-diagram-") as tmp:
        work = Path(tmp)
        log_path, page_ppms = build_and_run_firmware(work, npage, args.preset, args.keys)
        layout, panel_png = run_panel_render(work, log_path, panel_width_pt)
        draw_diagram(panel_png, page_ppms, layout, pages, pg_patch, args.output, args.scale)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
