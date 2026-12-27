# Generated code: VehicleLoader::onEvent (0x233140) starts a dropped-in car's bundle with pushBundleAsync and asks
# pushBundleAsyncFinished right away; "finished" there can only mean the load did not start (no memory), so it pops
# the bundle and tries again a second later. Our disc reads come from memory and are finished at once, so it
# retried for ever: destroyed cars were never replaced and elimination matches (Battle Royal, King of the Ring)
# could not end. LoadBundleAsync stores the read buffer at 0x4A9028 only when the read has started: then go on as
# if it were still running, and the loader's own check 0.25 s later (finishQueuedLoad) takes the finished bundle.
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ps2x_paths import OUTPUT, ROOT, RUNTIME, TOOLS, out, root, runtime  # noqa: E402,F401
path = out('onEvent__13VehicleLoaderFPC9GameEvent_0x233140.cpp')
s = open(path, encoding='utf-8', newline='').read()
nl = '\r\n' if '\r\n' in s else '\n'
old = '    // 0x2333d4: 0xc091384  jal         func_244E10' + nl
new = ('    if (READ32(0x4A9028u) != 0u) { // patch_queuedload: the read has started' + nl +
       '        SET_GPR_U64(ctx, 2, 0);' + nl +
       '        ctx->pc = 0x2333DCu;' + nl +
       '        goto label_2333dc;' + nl +
       '    }' + nl)
if 'patch_queuedload' in s:
    print('already patched')
else:
    assert s.count(old) == 1 and 'label_2333dc:' in s
    s = s.replace(old, new + old, 1)
    open(path, 'w', encoding='utf-8', newline='').write(s)
    print('patched')
