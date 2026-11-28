from ghidra.app.decompiler import DecompInterface
from ghidra.util.task import ConsoleTaskMonitor
decomp=DecompInterface(); decomp.openProgram(currentProgram); mon=ConsoleTaskMonitor()
for a in ['0x8223c99d','0x8223c947','0x82242884','0x822427f4','0x8223c8ba','0x8223c8f2','0x8223c900','0x8223c934']:
    fn=getFunctionContaining(toAddr(a)); print('===',a,fn)
    if fn:
        r=decomp.decompileFunction(fn,90,mon); print(r.getDecompiledFunction().getC() if r.decompileCompleted() else r.getErrorMessage())
