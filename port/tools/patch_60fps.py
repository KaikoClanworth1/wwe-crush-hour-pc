# 60 fps: the game's frame limiter (ps2_wait_for_vsync @ 0x1771a0) spins until the VSync counter at
# 0x49A9F0 reaches 2 (sltiu $at, $v1, 2 @ 0x1771BC), i.e. 30 fps. Make the threshold come from the
# host (ps2x_frame_vsync_threshold(): 1 when TargetFPS >= 60). GameClock is a real-time stopwatch and
# Havok steps with a variable dt, so game speed stays correct.
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ps2x_paths import OUTPUT, ROOT, RUNTIME, TOOLS, out, root, runtime  # noqa: E402,F401
p = out('ps2_wait_for_vsync__Fv_0x1771a0.cpp')
s = open(p, encoding='utf-8').read()
old = 'SET_GPR_U64(ctx, 1, ((uint64_t)GPR_U64(ctx, 3) < (uint64_t)(int64_t)(int32_t)2) ? 1 : 0);'
new = 'SET_GPR_U64(ctx, 1, ((uint64_t)GPR_U64(ctx, 3) < (uint64_t)ps2x_frame_vsync_threshold()) ? 1 : 0);'
if new not in s:
    assert old in s
    s = s.replace(old, new, 1)
    s = s.replace('#include "ps2_stubs.h"', '#include "ps2_stubs.h"\nextern "C" uint32_t ps2x_frame_vsync_threshold();', 1)
    open(p, 'w', encoding='utf-8', newline='').write(s)
# The AI's moving-object paths (BrainMgr::AddMovingObject): one sample per game frame overflowed the 299-sample
# record at 60 fps (Battle Royal trains -> the AI brains after it were overwritten). Before a sample is appended
# (0x14d7f8), ps2x_movobj_sample() decides: append, end the path (as a completed loop does), or skip this frame.
p = out('AddMovingObject__8BrainMgrFP15CollisionRegioniPA4_f_0x14d520.cpp')
s = open(p, encoding='utf-8').read()
hook = ('    { const int r = ps2x_movobj_sample(rdram, GPR_U32(ctx, 5)); // patch_60fps\n'
        '      if (r == 1) WRITE8(GPR_U32(ctx, 5), (uint8_t)1);\n'
        '      if (r != 0) { ctx->pc = 0x14D85Cu; goto label_14d85c; } }\n')
if 'ps2x_movobj_sample' not in s:
    anchor = 'label_14d7f8:\n'
    assert s.count(anchor) == 1 and 'label_14d85c:' in s
    s = s.replace(anchor, anchor + hook, 1)
    s = s.replace('#include "ps2_stubs.h"', '#include "ps2_stubs.h"\nextern "C" int ps2x_movobj_sample(uint8_t *rdram, uint32_t flagAddr);', 1)
    open(p, 'w', encoding='utf-8', newline='').write(s)
print('ok')
