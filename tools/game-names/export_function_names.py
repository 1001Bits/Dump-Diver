# @runtime Jython
# Ghidra headless post-script: exports every function of one game build that has a real name, for make_ddnames.py.
# First line "#stamp<TAB>timestamp<TAB>image size" from the build's PE header, then "rva<TAB>size<TAB>name" (hex; size
# is the contiguous body from the entry). Args: <out.tsv>
# analyzeHeadless C:\GhidraProjects Combined/Skyrim -process SkyrimAE_1_7_104.exe -noanalysis -readOnly
#                 -scriptPath <this folder> -postScript export_function_names.py <out.tsv>
import re

args = getScriptArgs()
out = open(args[0], 'w')
program = currentProgram
base = program.getImageBase()
fm = program.getFunctionManager()
skip = re.compile(r'(^|::)(FUN_|thunk_FUN_|LAB_|SUB_|Unwind@|Catch@|Catch_All@|_guard_|__guard)')
mem = program.getMemory()
def u32(a):
    b = [mem.getByte(a.add(i)) & 0xFF for i in range(4)]
    return b[0] | (b[1] << 8) | (b[2] << 16) | (b[3] << 24)
pe = base.add(u32(base.add(0x3C)))
stamp = u32(pe.add(8))
image = u32(pe.add(0x18 + 0x38))
out.write('#stamp' + chr(9) + '%x' % stamp + chr(9) + '%x' % image + chr(10))
n = 0
total = 0
for f in fm.getFunctions(True):
    total += 1
    name = f.getName(True)
    if skip.search(name) or name.startswith('entry'):
        continue
    entry = f.getEntryPoint()
    body = f.getBody()
    rng = body.getRangeContaining(entry)
    size = rng.getMaxAddress().subtract(entry) + 1 if rng is not None else 1
    out.write('%x\t%x\t%s\n' % (entry.subtract(base), size, name.encode('utf-8') if isinstance(name, unicode) else name))
    n += 1
out.close()
print('GNAMES %s: %d of %d functions named, stamp %x image %x' % (program.getName(), n, total, stamp, image))
