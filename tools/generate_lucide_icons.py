"""Regenerate src/renderer/ui/solar_icons.hpp from Lucide SVGs (ISC licence).

The header keeps the Solar generator's data layout (so the renderer in ui.cpp
is unchanged) but the geometry comes from Lucide: 24x24 grid, stroke only.

Usage: python3 tools/generate_lucide_icons.py <lucide icons dir> [output.hpp]
"""
import importlib.util
import math
import re
import sys
from pathlib import Path

here = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("solar_gen", here / "generate_solar_icons.py")
solar = importlib.util.module_from_spec(spec)
spec.loader.exec_module(solar)  # main() is guarded by __name__

ICONS = [
    ("ICON_PLAY", "play"),
    ("ICON_CODE", "code-xml"),
    ("ICON_TERMINAL", "terminal"),
    ("ICON_SETTINGS", "settings"),
    ("ICON_DELETE", "trash-2"),
    ("ICON_CLIPBOARD", "clipboard"),
    ("ICON_COPY", "copy"),
    ("ICON_PLUS", "plus"),
    ("ICON_STOP", "square"),
    ("ICON_CLOSE", "x"),
    ("ICON_SEARCH", "search"),
    ("ICON_REFRESH", "refresh-cw"),
    ("ICON_FOLDER", "folder-open"),
    ("ICON_SAVE", "save"),
    ("ICON_PLUG", "plug"),
    ("ICON_GLOBE", "globe"),
    ("ICON_TREE", "list-tree"),
    ("ICON_PULSE", "activity"),
    ("ICON_MINIMIZE", "minus"),
    ("ICON_CURSOR", "mouse-pointer-2"),
    ("ICON_MOVE", "move"),
    ("ICON_ROTATE", "rotate-3d"),
    ("ICON_SCALE", "scale-3d"),
    ("ICON_CHEVRON_RIGHT", "chevron-right"),
    ("ICON_CHEVRON_DOWN", "chevron-down"),
    ("ICON_FILE_CODE", "file-code"),
    ("ICON_IMAGE", "image"),
    ("ICON_BOX", "box"),
    ("ICON_FOLDER_CLOSED", "folder"),
    ("ICON_CIRCLE", "circle"),
]


def num(tag, name, default=0.0):
    v = solar.attr(tag, name)
    return float(v) if v is not None else default


def ellipse_pts(cx, cy, rx, ry, steps=40):
    return [(cx + math.cos(2 * math.pi * i / steps) * rx, cy + math.sin(2 * math.pi * i / steps) * ry)
            for i in range(steps)]


def rect_pts(x, y, w, h, rx, ry):
    if rx <= 0 and ry <= 0:
        return [(x, y), (x + w, y), (x + w, y + h), (x, y + h)]
    rx = min(rx or ry, w / 2)
    ry = min(ry or rx, h / 2)
    pts = []
    corners = [(x + w - rx, y + ry, -90), (x + w - rx, y + h - ry, 0), (x + rx, y + h - ry, 90), (x + rx, y + ry, 180)]
    for cx, cy, start in corners:
        for k in range(7):
            a = math.radians(start + 90 * k / 6)
            pts.append((cx + math.cos(a) * rx, cy + math.sin(a) * ry))
    return pts


def parse_numbers(text):
    return [float(v) for v in solar.NUM_RE.findall(text)]


def parse_svg(text):
    """Return [(points, closed, filled)] for every shape in a Lucide SVG."""
    body = text[text.index(">", text.index("<svg")) + 1:text.rindex("</svg>")]
    out = []
    for m in re.finditer(r"<([a-zA-Z]+)\b([^>]*?)/?>", body, re.S):
        tag, a = m.group(1), m.group(2)
        if tag == "path":
            for pts, closed in solar.parse_path(solar.attr(a, "d", "")):
                out.append((pts, closed, False))
        elif tag == "circle":
            r = num(a, "r")
            out.append((ellipse_pts(num(a, "cx"), num(a, "cy"), r, r), True, False))
        elif tag == "ellipse":
            out.append((ellipse_pts(num(a, "cx"), num(a, "cy"), num(a, "rx"), num(a, "ry")), True, False))
        elif tag == "rect":
            out.append((rect_pts(num(a, "x"), num(a, "y"), num(a, "width"), num(a, "height"),
                                 num(a, "rx"), num(a, "ry")), True, False))
        elif tag == "line":
            out.append(([(num(a, "x1"), num(a, "y1")), (num(a, "x2"), num(a, "y2"))], False, False))
        elif tag in ("polyline", "polygon"):
            n = parse_numbers(solar.attr(a, "points", ""))
            pts = list(zip(n[0::2], n[1::2]))
            out.append((pts, tag == "polygon", False))
    return out


def main():
    src = Path(sys.argv[1])
    out_path = Path(sys.argv[2]) if len(sys.argv) > 2 else here.parent / "src" / "renderer" / "ui" / "solar_icons.hpp"
    all_points, all_subpaths, ranges = [], [], []
    for enum_name, name in ICONS:
        shapes = parse_svg((src / f"{name}.svg").read_text(encoding="utf-8"))
        first_sub = len(all_subpaths)
        for pts, closed, filled in shapes:
            clean = []
            for p in pts:
                if not clean or abs(p[0] - clean[-1][0]) > 1e-3 or abs(p[1] - clean[-1][1]) > 1e-3:
                    clean.append(p)
            if len(clean) < 2:
                continue
            first_pt = len(all_points)
            all_points.extend(clean)
            all_subpaths.append((first_pt, len(clean), closed, filled))
        ranges.append((first_sub, len(all_subpaths) - first_sub))
    print("icons", len(ICONS), "points", len(all_points), "subpaths", len(all_subpaths))

    L = ["#pragma once", "",
         "// Lucide icons (https://lucide.dev, ISC licence, see third_party/lucide/LICENSE): 24x24 grid, 2 stroke.",
         "// Geometry flattened from the Lucide SVGs. Regenerate with tools/generate_lucide_icons.py.",
         "// The solar_* names are kept so the renderer in ui.cpp does not change.",
         "// clang-format off",
         "namespace module::core::graphics::ui", "{", "enum icon_id", "{"]
    L += [f"    {e}," for e, _ in ICONS]
    L += ["    ICON_COUNT", "};", "",
          "struct solar_subpath_t", "{", "    unsigned short first;", "    unsigned short count;",
          "    unsigned char closed;", "    unsigned char filled;", "};", "",
          "struct solar_icon_range_t", "{", "    unsigned short first;", "    unsigned short count;", "};", "",
          "inline constexpr float solar_points[] = {"]
    row = []
    for x, y in all_points:
        row.append(f"{x:.2f}f, {y:.2f}f,")
        if len(row) == 6:
            L.append("    " + " ".join(row))
            row = []
    if row:
        L.append("    " + " ".join(row))
    L += ["};", "", "inline constexpr solar_subpath_t solar_subpaths[] = {"]
    L += [f"    {{{f}, {c}, {1 if cl else 0}, {1 if fi else 0}}}," for f, c, cl, fi in all_subpaths]
    L += ["};", "", "inline constexpr solar_icon_range_t solar_icon_ranges[ICON_COUNT] = {"]
    L += [f"    {{{f}, {c}}}," for f, c in ranges]
    L += ["};", "} // namespace module::core::graphics::ui", "// clang-format on"]
    out_path.write_text("\n".join(L) + "\n", encoding="utf-8", newline="\n")
    print("wrote", out_path)


if __name__ == "__main__":
    main()
