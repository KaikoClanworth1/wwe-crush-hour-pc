# Faarooq's own superstar select slot (ps2xRuntime/src/lib/host/mod_menu.cpp: builtin 5). Idempotent.
#  - Every read of the select list (Shell + 0x111D + index, a byte superstar id) in the Shell functions that use it
#    goes through ps2x_charsel_entry, which answers Bradshaw's id for entry 32 (the Faarooq slot, which lies on the
#    list's length byte at + 0x113D). Its last argument says what the read is for: 1 a player's pick
#    (OnSetPlayerSelection), 2 taking a pick back (OnRetractPlayerSelection), 0 the rest.
#  - DisplayPortraits also reads an entry through a pointer it kept (0x1daaac: the portrait's sprite index).
#  - Shell::OnBeginCharacterSelect_Tag (0x1d5b90) entry: ps2x_charsel_begin (no Faarooq pick yet).
import os, re, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ps2x_paths import OUTPUT, ROOT, RUNTIME, TOOLS, out, root, runtime  # noqa: E402,F401
import glob

TAG = 'patch_faarooqslot'
DECL = 'extern "C" uint32_t ps2x_charsel_entry(uint8_t *rdram, uint32_t addr, int pick);'
READ = re.compile(r'READ8\(ADD32\(GPR_U32\(ctx, (\d+)\), 4381\)\)')


def load(pattern):
    files = glob.glob(os.path.join(OUTPUT, pattern))
    assert len(files) == 1, pattern
    return files[0], open(files[0], encoding='utf-8').read()


def save(path, s, decls):
    assert s.count('#include "ps2_stubs.h"\n') == 1
    s = s.replace('#include "ps2_stubs.h"\n', '#include "ps2_stubs.h"\n// ' + TAG + '\n' + ''.join(d + '\n' for d in decls), 1)
    open(path, 'w', encoding='utf-8', newline='').write(s)


FILES = {  # file pattern: pick argument
    'OnUpdateSuperstar_Tag__5ShellFiPPCc_0x1d5c50.cpp': 0,
    'OnSetPlayerSelection_Tag__5ShellFiPPCc_0x1d6260.cpp': 1,
    'OnRetractPlayerSelection_Tag__5ShellFiPPCc_0x1d6380.cpp': 2,
    'OnLaunchGame_Tag__5ShellFiPPCc_0x1d6a20.cpp': 0,
    'Update__5ShellFv_0x1d7bd0.cpp': 0,
    'DisplayPortraits__5ShellFv_0x1da8e0.cpp': 0,
}
for pattern, pick in FILES.items():
    path, s = load(pattern)
    if TAG in s:
        print('already patched', pattern)
        continue
    s, n = READ.subn(lambda m: 'ps2x_charsel_entry(rdram, ADD32(GPR_U32(ctx, %s), 4381), %d)' % (m.group(1), pick), s)
    assert n > 0, pattern
    if pattern.startswith('DisplayPortraits'):
        old = 'SET_GPR_ZE32(ctx, 2, (uint8_t)READ8(ADD32(GPR_U32(ctx, 19), 0)));'
        assert s.count(old) == 1
        s = s.replace(old, 'SET_GPR_ZE32(ctx, 2, (uint8_t)ps2x_charsel_entry(rdram, ADD32(GPR_U32(ctx, 19), 0), 0));')
        n += 1
    save(path, s, [DECL])
    print('patched', pattern, n, 'reads')

path, s = load('OnBeginCharacterSelect_Tag__5ShellFiPPCc_0x1d5b90.cpp')
if TAG in s:
    print('already patched OnBeginCharacterSelect')
else:
    anchor = '    // 0x1d5b90:'
    assert s.count(anchor) == 1
    s = s.replace(anchor, '    ps2x_charsel_begin(); // ' + TAG + '\n' + anchor, 1)
    save(path, s, ['extern "C" void ps2x_charsel_begin();'])
    print('patched OnBeginCharacterSelect')
