import json, os, subprocess, sys, urllib.request
from PIL import Image

# Real Solar icons (bold — matches solar-icons.dev style=bold and the BlazeUI redesign mockup) rendered by headless Edge into an RGBA atlas.
# Requires Pillow and Microsoft Edge. Run from the module/ directory:
#   python tools/generate_solar_icons.py src/renderer/ui/solar_icons.hpp
ICONS = [
    ("ICON_PLAY", "play-bold"),
    ("ICON_CODE", "code-bold"),
    ("ICON_TERMINAL", "programming-bold"),
    ("ICON_SETTINGS", "settings-bold"),
    ("ICON_DELETE", "trash-bin-minimalistic-bold"),
    ("ICON_CLIPBOARD", "clipboard-bold"),
    ("ICON_COPY", "copy-bold"),
    ("ICON_PLUS", "add-bold"),
    ("ICON_STOP", "stop-circle-bold"),
    ("ICON_CLOSE", "close-circle-bold"),
    ("ICON_SEARCH", "magnifier-bold"),
    ("ICON_REFRESH", "restart-bold"),
    ("ICON_FOLDER", "folder-bold"),
    ("ICON_SAVE", "diskette-bold"),
    ("ICON_PLUG", "plug-circle-bold"),
    ("ICON_GLOBE", "globe-bold"),
    ("ICON_TREE", "folder-tree-bold"),
    ("ICON_PULSE", "pulse-bold"),
    ("ICON_MINIMIZE", "minimize-bold"),
    ("ICON_CURSOR", "cursor-bold"),
    ("ICON_MOVE", "move-bold"),
    ("ICON_ROTATE", "restart-square-bold"),
    ("ICON_SCALE", "scale-bold"),
    ("ICON_RADAR", "radar-bold"),
    ("ICON_CHECK", "check-read-bold"),
    ("ICON_CHEV_DOWN", "alt-arrow-down-bold"),
    ("ICON_CHEV_RIGHT", "alt-arrow-right-bold"),
    ("ICON_CHEV_LEFT", "alt-arrow-left-bold"),
    ("ICON_X", "close-bold"),
    ("ICON_INFO", "info-circle-bold"),
    ("ICON_WARN", "danger-triangle-bold"),
    ("ICON_BOLT", "bolt-bold"),
    ("ICON_CPU", "cpu-bold"),
    ("ICON_KEY", "key-bold"),
    ("ICON_SHIELD", "shield-check-bold"),
    ("ICON_LAYERS", "layers-bold"),
    ("ICON_SCRIPT", "code-square-bold"),
    ("ICON_PAUSE", "pause-bold"),
    ("ICON_SORT", "sort-bold"),
    ("ICON_FILTER", "filter-bold"),
    ("ICON_TARGET", "target-bold"),
    ("ICON_EXPORT", "export-bold"),
    ("ICON_WIDGET", "widget-bold"),
    ("ICON_STAR", "star-bold"),
    ("ICON_EYE", "eye-bold"),
    ("ICON_LOCK", "lock-keyhole-bold"),
    ("ICON_PALETTE", "palette-bold"),
    ("ICON_FOLDER_OPEN", "folder-open-bold"),
    ("ICON_ARROW_RIGHT", "arrow-right-bold"),
    ("ICON_DOTS", "menu-dots-bold"),
    ("ICON_PIN", "pin-bold"),
    ("ICON_HISTORY", "history-bold"),
    # Not a Solar icon: the Orion mark from ../UI/logo-mark.png, rasterized locally below.
    ("ICON_ORION_MARK", None),
]

CELL = 64
OUT_CELL = 32  # downscaled atlas cell written to the header
COLS = 8
EDGE = r"C://Program Files (x86)//Microsoft//Edge//Application//msedge.exe"


def main():
    names = [n for _, n in ICONS if n]
    url = "https://api.iconify.design/solar.json?icons=" + ",".join(names)
    req = urllib.request.Request(url, headers={"User-Agent": "Mozilla/5.0"})
    data = json.load(urllib.request.urlopen(req, timeout=40))
    icons = data["icons"]
    rows = (len(ICONS) + COLS - 1) // COLS
    cells = []
    for _, name in ICONS:
        if name is None:
            cells.append('<div class="c"></div>')
            continue
        body = icons[name]["body"].replace("currentColor", "#ffffff")
        cells.append(f'<div class="c"><svg viewBox="0 0 24 24">{body}</svg></div>')
    html = ("<!DOCTYPE html><html><head><style>"
            "html,body{margin:0;padding:0;background:transparent;overflow:hidden}"
            ".g{display:grid;grid-template-columns:repeat(%d,%dpx);grid-template-rows:repeat(%d,%dpx)}"
            ".c{width:%dpx;height:%dpx;display:flex;align-items:center;justify-content:center}"
            "svg{display:block;width:%dpx;height:%dpx}"
            "</style></head><body><div class=\"g\">%s</div></body></html>"
            % (COLS, CELL, rows, CELL, CELL, CELL, CELL, CELL, "".join(cells)))
    tmp = os.environ.get("TEMP", ".")
    page = os.path.join(tmp, "orion_solar_icons.html")
    shot = os.path.join(tmp, "orion_solar_icons.png")
    with open(page, "w", encoding="utf-8") as f:
        f.write(html)
    if os.path.exists(shot):
        os.remove(shot)
    helper = os.path.join(os.path.dirname(os.path.abspath(__file__)), "edge_screenshot.mjs")
    subprocess.run(["node", helper, page, shot, str(COLS * CELL), str(rows * CELL), "1"],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=90)
    img = Image.open(shot).convert("RGBA")
    if img.size != (COLS * CELL, rows * CELL):
        raise SystemExit(f"unexpected screenshot size {img.size}")
    # Local cell: paste the Orion mark (white on transparency in UI/logo-mark.png)
    # into its empty grid cell, fitted with a small margin like the SVG cells.
    for i, (_, name) in enumerate(ICONS):
        if name is not None:
            continue
        mark_path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "assets", "logo-mark.png")
        mark = Image.open(mark_path).convert("RGBA")
        # Threshold: near-transparent noise past the artwork would offset the mark in its cell.
        bbox = mark.getchannel("A").point(lambda v: 255 if v > 32 else 0).getbbox()
        if bbox is None:
            raise SystemExit(f"{mark_path} has no visible pixels")
        mark = mark.crop(bbox)
        fit = CELL - 8
        scale = min(fit / mark.width, fit / mark.height)
        mark = mark.resize((max(1, round(mark.width * scale)), max(1, round(mark.height * scale))), Image.LANCZOS)
        white = Image.new("RGBA", mark.size, (255, 255, 255, 255))
        white.putalpha(mark.getchannel("A"))
        cx, cy = (i % COLS) * CELL, (i // COLS) * CELL
        img.alpha_composite(white, (cx + (CELL - mark.width) // 2, cy + (CELL - mark.height) // 2))
    # Texture memory is row-major across the whole atlas, not cell by cell.
    aw, ah = COLS * OUT_CELL, rows * OUT_CELL
    rgba = bytearray(aw * ah * 4)
    for i in range(len(ICONS)):
        cx, cy = (i % COLS) * CELL, (i // COLS) * CELL
        cell = img.crop((cx, cy, cx + CELL, cy + CELL)).resize((OUT_CELL, OUT_CELL), Image.LANCZOS)
        raw = cell.tobytes()
        ox = (i % COLS) * OUT_CELL
        for row in range(OUT_CELL):
            dst = ((i // COLS) * OUT_CELL + row) * aw * 4 + ox * 4
            rgba[dst:dst + OUT_CELL * 4] = raw[row * OUT_CELL * 4:(row + 1) * OUT_CELL * 4]

    lines = []
    lines.append("#pragma once")
    lines.append("")
    lines.append("// Solar Icons (https://solar-icons.dev), bold style (solid filled), 24x24 grid.")
    lines.append("// Rasterized from the Iconify \"solar\" mirror of the same set by headless Edge.")
    lines.append("// Last cell (ICON_ORION_MARK) is the Orion mark from module/assets/logo-mark.png.")
    lines.append("// Regenerate with tools/generate_solar_icons.py. Do not edit by hand.")
    lines.append("namespace module::core::graphics::ui")
    lines.append("{")
    lines.append("enum icon_id")
    lines.append("{")
    for enum_name, _ in ICONS:
        lines.append(f"    {enum_name},")
    lines.append("    ICON_COUNT")
    lines.append("};")
    lines.append("")
    lines.append(f"inline constexpr int icon_atlas_cell = {OUT_CELL};")
    lines.append(f"inline constexpr int icon_atlas_width = {COLS * OUT_CELL};")
    lines.append(f"inline constexpr int icon_atlas_height = {rows * OUT_CELL};")
    lines.append("")
    lines.append("inline const unsigned char icon_atlas_rgba[] = {")
    for i in range(0, len(rgba), 24):
        lines.append("    " + " ".join(f"0x{b:02X}," for b in rgba[i:i + 24]))
    lines.append("};")
    lines.append("} // namespace module::core::graphics::ui")
    out = sys.argv[1]
    with open(out, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines) + "\n")
    print("wrote", out, len(ICONS), "icons,", len(rgba), "bytes")

    # Preview of exactly the bytes the header carries, plus a strip at nav size,
    # so the atlas can be checked without launching the client.
    preview = Image.frombytes("RGBA", (aw, ah), bytes(rgba))
    bg = Image.new("RGBA", (aw, ah), (16, 17, 21, 255))
    bg.alpha_composite(preview)
    strip = Image.new("RGBA", (aw * 3, 40), (16, 17, 21, 255))
    for i in range(len(ICONS)):
        icon = preview.crop(((i % COLS) * OUT_CELL, (i // COLS) * OUT_CELL,
                             (i % COLS) * OUT_CELL + OUT_CELL, (i // COLS) * OUT_CELL + OUT_CELL))
        small = icon.resize((17, 17), Image.LANCZOS)
        strip.alpha_composite(small, (i * 24 * 3, 11))
    canvas = Image.new("RGBA", (max(aw * 3, aw * 4), ah * 4 + 60), (16, 17, 21, 255))
    canvas.paste(bg.resize((aw * 4, ah * 4), Image.NEAREST), (0, 0))
    canvas.alpha_composite(strip, (0, ah * 4 + 10))
    prev_path = os.path.join(os.environ.get("TEMP", "."), "orion_solar_icons_preview.png")
    canvas.convert("RGB").save(prev_path)
    print("preview", prev_path)


if __name__ == "__main__":
    main()
