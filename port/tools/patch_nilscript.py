# Generated code: Glua::executeFunction (0x29d6b0) looks a script function up by name and calls it, also when the
# script has none of that name; Lua then only prints "attempt to call a nil value". Iron Man is the one match arena
# whose init script on the disc has no onLevelInit, so every match there logged that error. Skip the call instead:
# the code after it takes the nil off the Lua stack again.
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ps2x_paths import out  # noqa: E402
path = out('executeFunction__4GluaFPCc_0x29d6b0.cpp')
s = open(path, encoding='utf-8', newline='').read()
nl = '\r\n' if '\r\n' in s else '\n'
old = '    // 0x29d714: 0xc0a85dc  jal         func_2A1770' + nl
# $a0 = lua_State, its first word = the stack top; a value is 8 bytes and starts with its type (1 = nil).
new = ('    if (READ32(READ32(GPR_U32(ctx, 4)) - 8u) == 1u) { // patch_nilscript: no such function' + nl +
       '        ctx->pc = 0x29D71Cu;' + nl +
       '        goto label_29d71c;' + nl +
       '    }' + nl)
if 'patch_nilscript' in s:
    print('already patched')
else:
    assert s.count(old) == 1 and 'label_29d71c:' in s
    s = s.replace(old, new + old, 1)
    open(path, 'w', encoding='utf-8', newline='').write(s)
    print('patched')
