# Generated code: the pause / after-match menu (GameMenu::render, 0x212dd0) puts the bottom edge of its frame at 1.1
# screen heights, so on every screen the frame runs off the bottom (on the PS2 as well, where a TV hid the edge).
# Give it a fixed height, slide the whole frame in, and move frame, text and button prompt up so it sits in the middle.
# Heights are parts of the screen. The menu settles with its top at 0.187: 0.187 - 0.06 = 0.127, + 0.746 = 0.873.
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ps2x_paths import out  # noqa: E402
path = out('render__8GameMenuFv_0x212dd0.cpp')
s = open(path, encoding='utf-8', newline='').read()
nl = '\r\n' if '\r\n' in s else '\n'
if 'patch_menuframe' in s:
    print('already patched')
    sys.exit(0)


def insert_before(old, new):
    global s
    assert s.count(old) == 1, (s.count(old), old)
    s = s.replace(old, new + old, 1)


# $f21 = the title's y (the frame's top + 0.05), $f20 = the first item's y - 0.3: both ready here, not yet used.
insert_before('    // 0x212fec: ', '    ctx->f[21] -= 0.06f; ctx->f[20] -= 0.06f; // patch_menuframe: up' + nl)
# SetWindowPosition(window, left $f12, top $f13 = $f21 - 0.05, right $f14, bottom $f15).
insert_before('    // 0x213024: ', '    ctx->f[15] = ctx->f[21] - 0.05f + 0.746f; // patch_menuframe: closed at the bottom' + nl)
# The button prompt's y, 0.9 (two calls: item with its own text, text with the button's name).
for load, use in (('0x2133e8', '0x2133ec'), ('0x213458', '0x21345c')):
    insert_before('label_' + use[2:] + ':' + nl, '    ctx->f[13] = 0.785f; // patch_menuframe: prompt inside the frame' + nl)
open(path, 'w', encoding='utf-8', newline='').write(s)
print('patched')
