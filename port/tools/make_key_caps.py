# Key cap button prompts for keyboard players (gs/key_caps.cpp draws them at runtime, from the player's own key
# bindings). This tool writes only what the runtime needs to find in the game's own textures, and the few symbols
# the game's font has no glyph for:
#  - where each letter, digit and symbol is in the menu font page (512x256, the texture the button prompts are in):
#    the key caps are lettered with the game's own font, its white fill and black outline;
#  - where the shoulder / stick labels ("L2 button") are on the Controller Options panel, for their key caps;
#  - = [ ] \ ; ' ` * + drawn in the same style (white, 2 px black outline, the font's cap height), from Impact.
# No texels of the game go into the output: the runtime copies the glyphs out of the font page as the game loads it.
# Inputs: the decoded originals in tools/xbox_icons/<name>_<hash>.png (as for make_xbox_icons.py; dumped with
# PS2X_ICON_LOG=<dir>). Output: PS2Recomp/ps2xRuntime/src/lib/gs/key_caps.inc.
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ps2x_paths import ROOT, runtime  # noqa: E402
import glob
import numpy as np
from PIL import Image, ImageDraw, ImageFont, ImageFilter

SRC_DIR = os.path.join(ROOT, 'tools', 'xbox_icons')
OUT = runtime('src', 'lib', 'gs', 'key_caps.inc')
EXTRA_FONT = r'C:\Windows\Fonts\impact.ttf'
GLYPH_H = 38   # every glyph rectangle: 38 rows, the baseline 32 rows below its top
BASE = 32


def find(name):
    paths = glob.glob(os.path.join(SRC_DIR, name + '_*.png'))
    assert len(paths) == 1, (name, paths)
    base = os.path.basename(paths[0])[:-4]
    return np.array(Image.open(paths[0]).convert('RGBA')).astype(int), int(base.rsplit('_', 1)[1], 16)


def fill_segments(fill, y0, y1, gap=1):
    """Glyphs in a row band: runs of columns holding fill texels (white), with their fill rows."""
    cols = np.where(fill[y0:y1 + 1].any(axis=0))[0]
    out, s, p = [], cols[0], cols[0]
    for c in list(cols[1:]) + [None]:
        if c is not None and c <= p + gap:
            p = c
            continue
        rows = np.where(fill[y0:y1 + 1, s:p + 1].any(axis=1))[0]
        out.append((int(s), int(p), int(y0 + rows.min()), int(y0 + rows.max())))
        if c is not None:
            s = p = c
    return out


font, font_hash = find('font_menu')
fill = (font[..., :3].min(axis=2) > 150) & (font[..., 3] > 64)
digits_row = fill_segments(fill, 0, 35)
upper_row = fill_segments(fill, 81, 117)
lower_row = fill_segments(fill, 42, 78)
last_row = fill_segments(fill, 122, 159)
assert len(digits_row) == 19 and len(upper_row) == 26, (len(digits_row), len(upper_row))
glyphs = {}


def rect(seg, baseline):
    s, p, top, bot = seg
    x0, x1 = max(0, s - 2), min(512, p + 3)
    return (x0, baseline - BASE, x1 - x0, GLYPH_H)


for ch, seg in zip('0123456789', digits_row[:10]):
    glyphs[ch] = rect(seg, baseline=32)
for ch, i in ((':', 10), ('(', 11), (')', 12), ('.', 15), ('!', 16), ('-', 17), ('?', 18)):
    glyphs[ch] = rect(digits_row[i], baseline=32)
for ch, seg in zip('ABCDEFGHIJKLMNOPQRSTUVWXYZ', upper_row):
    glyphs[ch] = rect(seg, baseline=112)
glyphs[','] = rect(lower_row[-1], baseline=74)  # the comma at the end of the lower-case row (its baseline: 'z')
glyphs['/'] = rect(last_row[0], baseline=155)
# The left / right arrows: centred like the capitals (rows 84..112: their middle is 18 rows below a capital's
# rectangle top).
for ch in ('\x01', '\x02'):
    s, p, top, bot = last_row[1 if ch == '\x01' else 2]
    glyphs[ch] = (s - 2, int(round((top + bot) / 2 - (98 - 80))), p - s + 5, GLYPH_H)
for ch, (x, y, w, h) in glyphs.items():
    assert 0 <= x and x + w <= 512 and 0 <= y and y + h <= 256, (repr(ch), x, y, w, h)


def extra_glyph(ch):
    """A symbol the font has none of: white fill, ~2 px black outline, capitals' height, baseline 32 rows down."""
    S = 8
    cap = 112 - 84 + 1  # fill rows of a capital
    f = ImageFont.truetype(EXTRA_FONT, int(round(cap * S / 0.79)))  # Impact's cap height ~0.79 em
    W, H = 40 * S, GLYPH_H * S
    im = Image.new('L', (W, H), 0)
    d = ImageDraw.Draw(im)
    bb = d.textbbox((0, 0), ch, font=f, anchor='ls')
    d.text((4 * S - bb[0], BASE * S), ch, fill=255, font=f, anchor='ls')
    outline = im.filter(ImageFilter.MaxFilter(2 * 2 * S + 1))
    fa = np.asarray(im.resize((W // S, H // S), Image.LANCZOS)).astype(np.float32) / 255
    oa = np.asarray(outline.resize((W // S, H // S), Image.LANCZOS)).astype(np.float32) / 255
    a = np.clip(oa, 0, 1)
    rgb = np.clip(fa / np.maximum(a, 1e-4), 0, 1) * 255  # white over black, by the fill's share
    cols = np.where(a.max(axis=0) > 0.02)[0]
    x0, x1 = cols.min(), cols.max() + 1
    out = np.zeros((H // S, x1 - x0, 4), np.uint32)
    out[..., 0] = out[..., 1] = out[..., 2] = np.round(rgb[:, x0:x1]).astype(np.uint32)
    out[..., 3] = np.round(a[:, x0:x1] * 128).astype(np.uint32)
    return out


EXTRAS = '=[]\\;\'`*+'
extras = {ch: extra_glyph(ch) for ch in EXTRAS}

# Controller Options: the shoulder / stick labels' "L2" (lavender on black) and where "button" starts after it.
co, co_hash = find('controller_options')
rgb = co[..., :3]
label_fill = (rgb[..., 2] > rgb[..., 0] + 6) & (rgb.min(axis=2) > 105)
labels = []
for bit, box in ((8, (15, 36, 95, 56)), (10, (15, 72, 95, 94)), (9, (370, 42, 450, 62)), (11, (370, 76, 450, 98)),
                 (2, (178, 222, 245, 242))):
    x0, y0, x1, y1 = box
    segs = fill_segments(label_fill[:, x0:x1], y0, y1, gap=2)
    (a0, _, _, _), (_, b1, _, _), (c0, _, _, _) = segs[0], segs[1], segs[2]
    rows = np.where(label_fill[y0:y1, x0 + a0:x0 + b1 + 1].any(axis=1))[0]
    labels.append((bit, x0 + a0, y0 + int(rows.min()), x0 + b1, y0 + int(rows.max()), x0 + c0))

lines = ['// Generated by tools/make_key_caps.py: where gs/key_caps.cpp finds the game\'s font glyphs and labels, and the',
         '// symbols the font has none of (drawn in its style). Texture ids: fnv1a of rows 122..159, columns 72..219.',
         'static constexpr uint64_t kFontPage = 0x%016xull, kControllerOptions = 0x%016xull;' % (font_hash, co_hash),
         '// A glyph in the font page: its character (\\x01 / \\x02: the left / right arrows), rectangle (%d rows, the' % GLYPH_H,
         '// baseline %d rows below its top), fill and outline included.' % BASE,
         'struct FontGlyph { char ch; uint16_t x, y, w; };',
         'static constexpr uint16_t kGlyphH = %d;' % GLYPH_H,
         'static const FontGlyph kFontGlyphs[] = {%s};' % ', '.join(
             "{'%s', %d, %d, %d}" % ({'\x01': '\\x01', '\x02': '\\x02', "'": "\\'", '\\': '\\\\'}.get(c, c), x, y, w)
             for c, (x, y, w, h) in glyphs.items()),
         '// A symbol drawn here: %d rows, RGBA texels (PS2 alpha 0..128) as uint32 0xAABBGGRR.' % GLYPH_H,
         'struct ExtraGlyph { char ch; uint16_t w; const uint32_t *texels; };']
for i, (ch, g) in enumerate(extras.items()):
    words = g[..., 0] | (g[..., 1] << 8) | (g[..., 2] << 16) | (g[..., 3] << 24)
    lines.append('static const uint32_t kExtraGlyph%d[%d] = {%s};' % (i, words.size, ','.join('0x%x' % v for v in words.ravel())))
lines.append('static const ExtraGlyph kExtraGlyphs[] = {%s};' % ', '.join(
    "{'%s', %d, kExtraGlyph%d}" % ({"'": "\\'", '\\': '\\\\'}.get(ch, ch), g.shape[1], i) for i, (ch, g) in enumerate(extras.items())))
lines += ['// Controller Options labels: the PS2 button (its bit), the "L2" text\'s fill box (x0, y0, x1, y1, inclusive)',
          '// and the column "button" starts at.',
          'struct ShoulderLabel { int bit; uint16_t x0, y0, x1, y1, next; };',
          'static const ShoulderLabel kShoulderLabels[] = {%s};' % ', '.join('{%d, %d, %d, %d, %d, %d}' % l for l in labels)]
open(OUT, 'w', newline='\n').write('\n'.join(lines) + '\n')
print('glyphs', len(glyphs), 'extras', len(extras), 'labels', labels, '->', OUT)
