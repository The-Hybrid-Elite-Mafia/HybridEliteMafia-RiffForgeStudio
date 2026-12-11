#!/usr/bin/env python3
"""Turn Steven's art into the files RiffForge Studio loads.

Inputs (faceplates/art_src/):
  plate_<tab>.webp   clean chassis plates, 16:9, no movable controls
  sheet_<tab>.webp   green-screen sheets of the movable controls

Outputs:
  faceplates/clean_plates/0N_<tab>_clean.png   1920x1080
  faceplates/skins/<tab>/<piece>.png           keyed, trimmed cut-outs
  faceplates/font/rajdhani_bold_64.png + .txt  glyph atlas for labels

Every PNG is written the way tools/MiniPng.hpp writes them (8-bit RGBA,
filter 0, stored deflate) because that is what the app's reader takes.

Run:  python3 tools/art/import_art.py   (needs Pillow, numpy, scipy)
Deterministic: same inputs give byte-identical outputs.
"""
import os, struct, sys, zlib
import numpy as np
from PIL import Image, ImageDraw, ImageFont
from scipy import ndimage

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SRC = os.path.join(ROOT, "faceplates", "art_src")
OUT_PLATES = os.path.join(ROOT, "faceplates", "clean_plates")
OUT_SKINS = os.path.join(ROOT, "faceplates", "skins")
OUT_FONT = os.path.join(ROOT, "faceplates", "font")

def write_png(path, rgba):
    """MiniPng format: RGBA8, filter 0 on every row, stored (level 0) zlib."""
    h, w, _ = rgba.shape
    raw = b"".join(b"\x00" + rgba[y].tobytes() for y in range(h))
    def chunk(t, d):
        c = struct.pack(">I", len(d)) + t + d
        return c + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)
    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(raw, 0))
    png += chunk(b"IEND", b"")
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(png)

PLATES = [
    ("plate_arrange", "01_arrange_riff_lab_clean.png"),
    ("plate_mixer",   "02_console_mixer_clean.png"),
    ("plate_forge",   "03_instrument_forge_clean.png"),
    ("plate_beat",    "04_beat_piano_roll_clean.png"),
    ("plate_ace",     "05_acestep_studio_clean.png"),
]

def load(name):
    return Image.open(os.path.join(SRC, name + ".webp")).convert("RGB")

def key_green(rgb):
    """Chroma key on (0,255,0): alpha from green dominance, then despill."""
    a = rgb.astype(np.float32)
    r, g, b = a[..., 0], a[..., 1], a[..., 2]
    m = np.maximum(r, b)
    d = g - m
    alpha = np.clip((110.0 - d) / 80.0, 0.0, 1.0)
    g2 = np.where(g > m, m, g)          # no green spill on the edges
    out = np.dstack([r, g2, b, alpha * 255.0])
    return np.clip(out + 0.5, 0, 255).astype(np.uint8)

# Pieces: (skin/piece, sheet, centre x, centre y) in 3840x2160 sheet units.
# The piece is the keyed blob under that point.
PIECES = [
    # ---- ACE-Step Studio --------------------------------------------------
    ("ace/knob",        "sheet_ace2", 662, 321),
    ("ace/play",        "sheet_ace2", 909, 1151),
    ("ace/stop",        "sheet_ace2", 1403, 1151),
    ("ace/pause",       "sheet_ace2", 1902, 1151),
    ("ace/rec",         "sheet_ace2", 2403, 1151),
    ("ace/loop",        "sheet_ace2", 2900, 1150),
    ("ace/btn",         "sheet_ace2", 1927, 1499),
    ("ace/btn_hex",     "sheet_ace2", 2330, 1499),
    ("ace/pill",        "sheet_ace2", 2798, 1499),
    ("ace/gold",        "sheet_ace2", 3423, 1502),
    ("ace/phones",      "sheet_ace2", 268, 1499),
    ("ace/mute",        "sheet_ace2", 1129, 1499),
    ("ace/download",    "sheet_ace2", 1549, 1499),
    ("ace/slider_track","sheet_ace2", 571, 796),
    ("ace/slider_cap",  "sheet_ace2", 1169, 794),
    ("ace/led",         "sheet_ace2", 3259, 791),
    ("ace/vu",          "sheet_ace2", 1520, 1894),
    ("ace/needle",      "sheet_ace2", 2546, 1889),
    ("ace/ladder",      "sheet_ace2", 2650, 795),
    # ---- Beat & Piano Roll ------------------------------------------------
    ("beat/play",       "sheet_beat", 416, 260),
    ("beat/stop",       "sheet_beat", 1096, 260),
    ("beat/pause",      "sheet_beat", 1748, 260),
    ("beat/rec",        "sheet_beat", 2412, 261),
    ("beat/loop",       "sheet_beat", 3033, 261),
    ("beat/knob",       "sheet_beat", 381, 767),
    ("beat/knob_big",   "sheet_beat", 936, 767),
    ("beat/pad_off",    "sheet_beat", 750, 1198),
    ("beat/pad_on",     "sheet_beat", 1760, 1532),
    ("beat/btn",        "sheet_beat", 1261, 1198),
    ("beat/btn_wide",   "sheet_beat", 3281, 1198),
    ("beat/dropdown",   "sheet_beat", 1757, 1198),
    ("beat/slider_track","sheet_beat", 2836, 749),
    ("beat/slider_cap", "sheet_beat", 2152, 1534),
    ("beat/vu",         "sheet_beat", 923, 1918),
    ("beat/needle",     "sheet_beat", 2093, 1921),
    # ---- Instrument Forge -------------------------------------------------
    ("forge/knob",      "sheet_forge", 464, 349),
    ("forge/play",      "sheet_forge", 253, 882),
    ("forge/stop",      "sheet_forge", 580, 882),
    ("forge/pause",     "sheet_forge", 909, 882),
    ("forge/rec",       "sheet_forge", 1237, 882),
    ("forge/loop",      "sheet_forge", 1567, 882),
    ("forge/btn",       "sheet_forge", 1937, 884),
    ("forge/btn_wide",  "sheet_forge", 2547, 884),
    ("forge/btn_sq",    "sheet_forge", 3548, 1946),
    ("forge/switch",    "sheet_forge", 1882, 348),
    ("forge/ridged",    "sheet_forge", 2324, 350),
    ("forge/white_key", "sheet_forge", 552, 1406),
    ("forge/black_key", "sheet_forge", 1180, 1388),
    ("forge/wheel",     "sheet_forge", 1862, 1409),
    ("forge/led",       "sheet_forge", 2123, 1945),
    ("forge/vu",        "sheet_forge", 612, 1943),
    ("forge/needle",    "sheet_forge", 1544, 1950),
    ("forge/toggle",    "sheet_forge", 2840, 350),
    # ---- Arrange / Riff Lab -----------------------------------------------
    ("arr/knob_big",    "sheet_arrange", 507, 403),
    ("arr/knob",        "sheet_arrange", 1207, 440),
    ("arr/knob_key",    "sheet_arrange", 2300, 447),
    ("arr/knob_sm",     "sheet_arrange", 1737, 437),
    ("arr/play",        "sheet_arrange", 281, 958),
    ("arr/stop",        "sheet_arrange", 601, 958),
    ("arr/pause",       "sheet_arrange", 916, 958),
    ("arr/rec",         "sheet_arrange", 1230, 958),
    ("arr/loop",        "sheet_arrange", 1546, 958),
    ("arr/plus",        "sheet_arrange", 1946, 953),
    ("arr/sliders",     "sheet_arrange", 2282, 953),
    ("arr/m",           "sheet_arrange", 2718, 951),
    ("arr/s",           "sheet_arrange", 2991, 952),
    ("arr/phase",       "sheet_arrange", 3259, 951),
    ("arr/round",       "sheet_arrange", 3600, 958),
    ("arr/marker",      "sheet_arrange", 3418, 1347),
    ("arr/sq",          "sheet_arrange", 229, 1364),
    ("arr/slot",        "sheet_arrange", 669, 1362),
    ("arr/slot_wide",   "sheet_arrange", 1357, 1365),
    ("arr/gold",        "sheet_arrange", 2240, 1363),
    ("arr/red",         "sheet_arrange", 1615, 1852),
    ("arr/vu",          "sheet_arrange", 2436, 1854),
    ("arr/needle",      "sheet_arrange", 3228, 1869),
    # ---- Console Mixer ----------------------------------------------------
    ("mix/knob_big",    "sheet_mixer", 434, 336),
    ("mix/knob",        "sheet_mixer", 1068, 370),
    ("mix/knob_sm",     "sheet_mixer", 1568, 391),
    ("mix/knob_md",     "sheet_mixer", 2061, 391),
    ("mix/fader_cap",   "sheet_mixer", 833, 1061),
    ("mix/chip",        "sheet_mixer", 2967, 1004),
    ("mix/play",        "sheet_mixer", 266, 1538),
    ("mix/stop",        "sheet_mixer", 583, 1538),
    ("mix/pause",       "sheet_mixer", 901, 1538),
    ("mix/rec",         "sheet_mixer", 1217, 1539),
    ("mix/loop",        "sheet_mixer", 1532, 1538),
    ("mix/led",         "sheet_mixer", 1847, 1544),
    ("mix/m",           "sheet_mixer", 2183, 1537),
    ("mix/s",           "sheet_mixer", 2522, 1537),
    ("mix/btn",         "sheet_mixer", 2892, 1540),
    ("mix/vu",          "sheet_mixer", 627, 1929),
    ("mix/needle",      "sheet_mixer", 1488, 1929),
    ("mix/slot",        "sheet_mixer", 2560, 1015),
]

MAX_SIDE = 288   # sprites are drawn at most ~140 px; 2x headroom for scaling

def trim(rgba):
    a = rgba[..., 3]
    ys, xs = np.nonzero(a > 8)
    return rgba[ys.min():ys.max() + 1, xs.min():xs.max() + 1]

def resize_rgba(arr, w, h):
    """Premultiplied area resize so keyed edges do not halo."""
    f = arr.astype(np.float32)
    al = f[..., 3:4] / 255.0
    pm = np.concatenate([f[..., :3] * al, f[..., 3:4]], axis=2)
    im = Image.fromarray(np.clip(pm, 0, 255).astype(np.uint8), "RGBA")
    # Pillow treats RGBA as non-premultiplied; we resize the premultiplied
    # channels as plain data and divide back afterwards.
    chans = [Image.fromarray(np.clip(pm[..., c], 0, 255).astype(np.uint8), "L")
             .resize((w, h), Image.BOX if (w < arr.shape[1]) else Image.BICUBIC)
             for c in range(4)]
    out = np.stack([np.asarray(c, dtype=np.float32) for c in chans], axis=2)
    a = out[..., 3:4]
    rgb = np.where(a > 0, out[..., :3] * 255.0 / np.maximum(a, 1e-3), 0)
    return np.clip(np.concatenate([rgb, a], axis=2) + 0.5, 0, 255).astype(np.uint8)

def pieces():
    sheets = {}
    for name, sheet, cx, cy in PIECES:
        if sheet not in sheets:
            rgb = np.asarray(load(sheet))
            sc = rgb.shape[1] / 3840.0
            keyed = key_green(rgb)
            lab, _ = ndimage.label(ndimage.binary_dilation(keyed[..., 3] > 128, iterations=3))
            sheets[sheet] = (keyed, lab, sc)
        keyed, lab, sc = sheets[sheet]
        x, y = int(cx * sc), int(cy * sc)
        lid = lab[y, x]
        if lid == 0:
            sys.exit(f"{name}: no piece at {cx},{cy} on {sheet}")
        ys, xs = np.nonzero(lab == lid)
        crop = keyed[ys.min():ys.max() + 1, xs.min():xs.max() + 1].copy()
        mask = (lab[ys.min():ys.max() + 1, xs.min():xs.max() + 1] == lid)
        crop[..., 3] = np.where(mask, crop[..., 3], 0)
        crop = trim(crop)
        h, w = crop.shape[:2]
        s = min(1.0, MAX_SIDE / max(w, h))
        if s < 1.0:
            crop = resize_rgba(crop, max(1, round(w * s)), max(1, round(h * s)))
        write_png(os.path.join(OUT_SKINS, name + ".png"), crop)
        print(f"  {name:22s} {crop.shape[1]}x{crop.shape[0]}")

def plates():
    for src, dst in PLATES:
        im = load(src).resize((1920, 1080), Image.LANCZOS)
        arr = np.asarray(im.convert("RGBA"))
        write_png(os.path.join(OUT_PLATES, dst), arr)
        print(f"  plate {dst}")

FONT_PX = 64
def font():
    ttf = os.path.join(SRC, "Rajdhani-Bold.ttf")
    f = ImageFont.truetype(ttf, FONT_PX)
    asc, desc = f.getmetrics()
    cell_h = asc + desc + 4
    chars = [chr(c) for c in range(32, 127)] + ["—", "Ø", "▶", "•", "°"]
    boxes, x = [], 2
    for ch in chars:
        l, t, r, b = f.getbbox(ch)
        w = max(1, r - l)
        adv = f.getlength(ch)
        boxes.append((ch, x, w, l, adv))
        x += w + 4
    atlas = Image.new("L", (x, cell_h), 0)
    d = ImageDraw.Draw(atlas)
    lines = [f"{FONT_PX} {asc} {desc} {cell_h}"]
    for ch, ax, w, l, adv in boxes:
        d.text((ax - l, 2), ch, font=f, fill=255)
        lines.append(f"{ord(ch)} {ax} {w} {l} {adv:.3f}")
    a = np.asarray(atlas)
    rgba = np.dstack([np.full_like(a, 255)] * 3 + [a])
    write_png(os.path.join(OUT_FONT, "rajdhani_bold_64.png"), rgba)
    with open(os.path.join(OUT_FONT, "rajdhani_bold_64.txt"), "w") as fo:
        fo.write("\n".join(lines) + "\n")
    print(f"  font atlas {x}x{cell_h}, {len(chars)} glyphs")

ALIASES = [("forge/mini_track", "forge/switch"), ("forge/mini_cap", "forge/ridged")]

def aliases():
    import shutil
    for dst, src in ALIASES:
        shutil.copyfile(os.path.join(OUT_SKINS, src + ".png"), os.path.join(OUT_SKINS, dst + ".png"))

if __name__ == "__main__":
    plates(); pieces(); aliases(); font()
