from ghidra.app.decompiler import DecompInterface
from ghidra.util.task import ConsoleTaskMonitor
decomp = DecompInterface(); decomp.openProgram(currentProgram)
mon = ConsoleTaskMonitor()
for a in ['0x8223ceb0','0x8223d626']:
    fn = getFunctionContaining(toAddr(a))
    print('===',a,fn)
    if fn:
        r=decomp.decompileFunction(fn,90,mon)
        print(r.getDecompiledFunction().getC() if r.decompileCompleted() else r.getErrorMessage())
for a in ['0x8223ceb0','0x8223d6b2','0x8223c896','0x8223d638']:
    print('=== refs to',a)
    for ref in getReferencesTo(toAddr(a)):
        f=getFunctionContaining(ref.getFromAddress())
        print(' ',ref.getFromAddress(),ref.getReferenceType(),f)
