# Recomp Achievements hooks (ps2xRuntime/src/lib/host/achievements.cpp). Idempotent; runs after patch_modmenu.
#  - Referee::Win(int) (0x226640) entry: ps2x_ach_win(rdram, this, player). Every match type's Win calls it
#    (RefereeReturn's only goes through its own logic and is not used by any match on the disc).
#  - Season::CompleteThisEvent (0x1cfcd0) and Season::SeasonDone (0x1cff40) entries: a season event / the
#    whole season finished.
#  - WWFOptions::Load(bool) (0x1facd0) and WWFOptions::InitialLoad (0x1fa9c0) entries: a save is loaded.
#  - ps2_wait_for_vsync (0x1771a0), after the mod menu's frame hook: ps2x_ach_frame(rdram), once per game frame.
import glob
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ps2x_paths import OUTPUT  # noqa: E402

TAG = 'patch_achievements'


def patch(func, hook, decl, anchor=None):
    files = glob.glob(os.path.join(OUTPUT, func + '_0x*.cpp'))
    assert len(files) == 1, func
    p = files[0]
    s = open(p, encoding='utf-8').read()
    if TAG in s:
        print('already patched', func)
        return
    name = os.path.splitext(os.path.basename(p))[0]
    if anchor is None:
        anchor = f'    PS_LOG_ENTRY("{name}");\n#endif\n'
    assert s.count(anchor) == 1, 'anchor ' + func
    s = s.replace(anchor, anchor + hook + f' // {TAG}\n', 1)
    assert s.count('#include "ps2_stubs.h"\n') == 1
    s = s.replace('#include "ps2_stubs.h"\n', '#include "ps2_stubs.h"\n' + decl, 1)
    open(p, 'w', encoding='utf-8', newline='').write(s)
    print('patched', func)


patch('Win__7RefereeFi', '    ps2x_ach_win(rdram, GPR_U32(ctx, 4), GPR_U32(ctx, 5));',
      'extern "C" void ps2x_ach_win(uint8_t *rdram, uint32_t referee, uint32_t player);\n')
patch('CompleteThisEvent__6SeasonFv', '    ps2x_ach_season(rdram, 0);',
      'extern "C" void ps2x_ach_season(uint8_t *rdram, int done);\n')
patch('SeasonDone__6SeasonFv', '    ps2x_ach_season(rdram, 1);',
      'extern "C" void ps2x_ach_season(uint8_t *rdram, int done);\n')
patch('Load__10WWFOptionsFb', '    ps2x_ach_save_loaded();', 'extern "C" void ps2x_ach_save_loaded();\n')
patch('InitialLoad__10WWFOptionsFv', '    ps2x_ach_save_loaded();', 'extern "C" void ps2x_ach_save_loaded();\n')
patch('ps2_wait_for_vsync__Fv', '    ps2x_ach_frame(rdram);', 'extern "C" void ps2x_ach_frame(uint8_t *rdram);\n',
      anchor='    ps2x_mods_frame(rdram); // patch_modmenu\n')
