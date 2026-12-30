# Widescreen: the HUD layer is drawn 3/4 as wide about the frame's centre (gs_d3d11_backend.cpp), which leaves the
# scoreboard an eighth of the screen away from the left edge and partly under the pause / after-match menu. Move it to
# the edge: ps2x_ws_hud_left (ps2_runtime.cpp) gives the way in screen widths of the HUD layer, 0 without widescreen.
# Its two parts are drawn apart: the plate (FrameHudElement) and the portraits with the scores (PlayerInfoHudElement).
# Update($f12 = seconds, $f13 = left, $f14 = right, $f15 = top, $f16 = bottom). The other plates (turbo, health) are
# drawn through the Update with a per-player screen config and stay.
# PcplSpriteBank::AddSprite drops sprites that are wholly left of the 4:3 frame. That edge moves along, but only while
# the scoreboard is being drawn (ps2x_ws_hud_past_edge), so nothing else the game keeps out there shows up.
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ps2x_paths import out  # noqa: E402

DECL = 'extern "C" float ps2x_ws_hud_left(); extern "C" float ps2x_ws_hud_past_edge(int set);'


def patch(name, edits):
    path = out(name)
    s = open(path, encoding='utf-8', newline='').read()
    nl = '\r\n' if '\r\n' in s else '\n'
    if 'patch_ws_scoreboard' in s:
        print('already patched')
        return
    for at, code in edits + [('#include "ps2_stubs.h"' + nl, None)]:
        assert s.count(at) == 1, (name, at, s.count(at))
        s = s.replace(at, at + DECL + nl if code is None else code.replace('\n', nl) + at, 1)
    open(path, 'w', encoding='utf-8', newline='').write(s)
    print('patched')


SHIFT = ('    { const float left = (ctx->f[14] - ctx->f[13]) * ps2x_ws_hud_left(); // patch_ws_scoreboard\n'
         '      ctx->f[13] -= left; ctx->f[14] -= left; ps2x_ws_hud_past_edge(1); }\n')
DONE = '    ps2x_ws_hud_past_edge(0); // patch_ws_scoreboard\n'
patch('Update__20PlayerInfoHudElementFfffffPCv_0x23b820.cpp',
      [('    // 0x23b8ac: ', SHIFT), ('    // 0x23c474: ', DONE)])
patch('Update__15FrameHudElementFfffffPCv_0x23dd50.cpp',
      [('    // 0x23dd90: ', SHIFT), ('    // 0x23dfe4: ', DONE)])
patch('AddSprite__14PcplSpriteBankFRC10PcplSpriteff_0x2613a0.cpp',
      [('    // 0x261c44: ', '    ctx->f[1] -= ps2x_ws_hud_past_edge(-1); // patch_ws_scoreboard\n')])
