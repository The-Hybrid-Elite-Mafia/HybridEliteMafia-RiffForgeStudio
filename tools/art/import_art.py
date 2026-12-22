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

# ---- Instrument Forge: two rows of four knobs ------------------------------
# Steven's plate has two rows of three knob holes. This cuts two rows of four
# from the same metal, holes and lettering. All numbers are in the art's own
# 3840x2160 pixels (twice the canvas).
HOLE_R   = 95                              # the hole's rim
HOLE_FAR = 112                             # where its shadow has gone
OLD_X    = (2387, 2800, 3221)
NEW_X    = (2382, 2664, 2948, 3230)        # src/ui/ControlManifest.cpp, pcx
ROW_Y    = (1026, 1290)
NAME_Y   = ((1121, 1153), (1384, 1416))    # the band each row of names sits in
NAMES    = (((2261, 2508), (2694, 2911), (3088, 3358)),   # STRING TENSION, PICK POSITION, BODY RESONANCE
            ((2262, 2508), (2673, 2932), (3099, 3348)))   # 808 SUB WEIGHT, HARMONIC DRIVE, PITCH ENVELOPE
NAME_SIZE = 0.92                           # eight names a row need a little more air
# The two new names, spelled with letters cut from the old ones: (row, first, last, gap after).
STRING_RING = ((0, 2260, 2368, 10), (0, 2298, 2368, 0))
SUB_LENGTH  = ((1, 2261, 2315, 9), (1, 3274, 3290, 2), (1, 3257, 3272, 2), (1, 3214, 3234, 2),
               (1, 2447, 2466, 2), (1, 2490, 2509, 1), (1, 2469, 2489, 0))

# The switches beside them. GLIDE TIME gets its own slot, cut from FRET BUZZ's.
SLOT_AT  = (3513, 1031)                    # FRET BUZZ
SLOT_NEW = (3513, 1132)                    # GLIDE TIME, src/ui/ControlManifest.cpp
SLOT_W, SLOT_H, SLOT_FADE = 68, 25, 11     # half its size with the rim, and its shadow
# EXCITER TYPE's two positions ran together as LOOPPLUCK. FRET-BUZZ stood under
# WOOD DAMPING, which has nothing to do with it: FRET BUZZ is on the other side.
LOOP, PLUCK, CAPTION_X, CAPTION_Y = (2018, 2090), (2091, 2180), 2099, (1064, 1100)
STROKE   = (3470, 3476)                    # the I of GLIDE, leaned over for the slash
WRONG    = (2020, 2179, 1338, 1376)        # FRET-BUZZ

def forge_switches(full):
    # Bare metal where the two captions were.
    x0, x1, y0, y1 = 1965, 2250, 1060, 1380
    img  = full[y0:y1, x0:x1].copy()
    hole = np.zeros(img.shape[:2], bool)
    hole[CAPTION_Y[0] - y0:CAPTION_Y[1] - y0, LOOP[0] - 6 - x0:PLUCK[1] + 7 - x0] = True
    hole[WRONG[2] - y0:WRONG[3] - y0, WRONG[0] - x0:WRONG[1] - x0] = True
    metal = bare_metal(img, hole)
    ink   = (img - metal)[CAPTION_Y[0] - y0:CAPTION_Y[1] - y0]
    part  = lambda ab: ink[:, ab[0] - x0:ab[1] + 1 - x0]

    # LOOP / PLUCK. The slash is a letter I leaned over.
    a, b = STROKE
    band = full[CAPTION_Y[0]:CAPTION_Y[1], a - 1:b + 2]
    base = 0.5 * (band[:, :1] + band[:, -1:])
    bar  = np.pad(np.maximum(band - base, 0.0), ((0, 0), (6, 6), (0, 0)))
    h, w = bar.shape[:2]
    slash = np.zeros_like(bar)
    for y in range(h):
        lean = ((h - 1) / 2 - y) * 0.42
        for c in range(3):
            slash[y, :, c] = np.interp(np.arange(w) - lean, np.arange(w), bar[y, :, c], 0.0, 0.0)
    gap  = np.zeros((h, 2, 3))
    word = np.concatenate([part(LOOP), gap, slash, gap, part(PLUCK)], axis=1)
    at   = CAPTION_X - x0 - word.shape[1] // 2
    metal[CAPTION_Y[0] - y0:CAPTION_Y[1] - y0, at:at + word.shape[1]] += word
    full[y0:y1, x0:x1] = metal

    # GLIDE TIME's slot.
    m = SLOT_W + SLOT_FADE + 2, SLOT_H + SLOT_FADE + 2
    (ox, oy), (nx, ny) = SLOT_AT, SLOT_NEW
    yy, xx = np.mgrid[-m[1]:m[1] + 1, -m[0]:m[0] + 1]
    d = np.hypot(np.maximum(np.abs(xx) - (SLOT_W - SLOT_H), 0), yy) - SLOT_H
    k = np.clip(1 - d / SLOT_FADE, 0, 1)[..., None]
    old = full[oy - m[1]:oy + m[1] + 1, ox - m[0]:ox + m[0] + 1]
    new = full[ny - m[1]:ny + m[1] + 1, nx - m[0]:nx + m[0] + 1]
    new[:] = new * (1 - k) + old * k

def bare_metal(img, hole):
    """Fill `hole` with the brushed metal beside it, mirrored in along each
    row and blended in the middle, so the grain runs on without a seam."""
    out = img.copy()
    h, w, _ = img.shape
    for y in range(h):
        xs = np.nonzero(hole[y])[0]
        if xs.size == 0:
            continue
        for run in np.split(xs, np.nonzero(np.diff(xs) > 1)[0] + 1):
            a, b = int(run[0]) - 1, int(run[-1]) + 1
            free = ~hole[y]
            left = right = 0
            while a - left >= 0 and free[a - left]:   left += 1
            while b + right < w and free[b + right]:  right += 1
            i = np.arange(a + 1, b)
            def fold(d, n):                 # walk into the clean side and back
                d = d % (2 * n)
                return np.where(d < n, d, 2 * n - 1 - d)
            l = img[y, a - fold(i - a, left)] if left else None
            r = img[y, b + fold(b - i, right)] if right else None
            if l is None or r is None:
                out[y, i] = r if l is None else l
                continue
            mid  = a + (b - a) * left / (left + right)
            soft = 0.45 * min(mid - a, b - mid)
            k = np.clip((i - mid) / (2 * soft) + 0.5, 0, 1)[:, None]
            k = k * k * (3 - 2 * k)
            out[y, i] = (1 - k) * l + k * r
    return out

def forge_plate(im):
    x0, x1, y0, y1 = 2206, 3420, 904, 1424   # between the switch columns, screws left out
    full = np.asarray(im).astype(np.float64)
    img  = full[y0:y1, x0:x1].copy()
    yy, xx = np.mgrid[y0:y1, x0:x1]
    hole = np.zeros(img.shape[:2], bool)
    for cy in ROW_Y:
        for cx in OLD_X:
            hole |= (np.abs(xx - cx) <= HOLE_FAR) & (np.abs(yy - cy) <= HOLE_FAR)
    for (ny0, ny1), names in zip(NAME_Y, NAMES):
        for a, b in names:
            hole |= (xx >= a - 9) & (xx <= b + 9) & (yy >= ny0 - 4) & (yy <= ny1 + 4)
    metal = bare_metal(img, hole)
    ink   = img - metal                      # what stood on the metal: rims, shadows, letters
    out   = metal.copy()

    r = lambda cx, cy: np.hypot(xx - cx, yy - cy)
    for row, cy in enumerate(ROW_Y):
        for new, old in zip(NEW_X, (OLD_X[0], OLD_X[1], OLD_X[1], OLD_X[2])):
            k = np.clip((HOLE_FAR - r(new, cy)) / (HOLE_FAR - HOLE_R - 3), 0, 1)
            k = k * np.clip((NAME_Y[row][0] - yy) / 2, 0, 1)      # the old name is right below
            moved = np.roll(img, new - old, axis=1)
            out = out * (1 - k[..., None]) + moved * k[..., None]

    def strip(row, a, b):
        ny0, ny1 = NAME_Y[row]
        return ink[ny0 - y0:ny1 - y0, a - x0:b + 1 - x0]
    def spell(parts):
        cut = []
        for row, a, b, gap in parts:
            cut.append(strip(row, a, b))
            if gap: cut.append(np.zeros((cut[-1].shape[0], gap, 3)))
        return np.concatenate(cut, axis=1)
    whole = lambda row, n: strip(row, NAMES[row][n][0] - 3, NAMES[row][n][1] + 3)
    rows = ((whole(0, 0), spell(STRING_RING), whole(0, 1), whole(0, 2)),
            (whole(1, 0), spell(SUB_LENGTH), whole(1, 1), whole(1, 2)))
    for row, names in enumerate(rows):
        for cx, name in zip(NEW_X, names):
            h, w = name.shape[:2]
            nh, nw = round(h * NAME_SIZE), round(w * NAME_SIZE)
            small = np.dstack([np.asarray(Image.fromarray(name[..., c].astype(np.float32), "F")
                                          .resize((nw, nh), Image.LANCZOS)) for c in range(3)])
            ty = NAME_Y[row][0] - y0 + (h - nh) // 2
            tx = cx - x0 - nw // 2
            out[ty:ty + nh, tx:tx + nw] += small
    full[y0:y1, x0:x1] = out
    forge_switches(full)
    return Image.fromarray(np.clip(full + 0.5, 0, 255).astype(np.uint8), "RGB")

def plates():
    for src, dst in PLATES:
        im = load(src)
        if src == "plate_forge":
            im = forge_plate(im)
        im = im.resize((1920, 1080), Image.LANCZOS)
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
