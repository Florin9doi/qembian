from ghidra.app.decompiler import DecompInterface
from ghidra.util.task import ConsoleTaskMonitor
decomp=DecompInterface(); decomp.openProgram(currentProgram); mon=ConsoleTaskMonitor()
for a in ['0x8223d13e','0x8223cb74','0x8223cbbe','0x8223d29a','0x8223d29e','0x8223c900','0x8223c934','0x8223c8f2']:
    fn=getFunctionContaining(toAddr(a)); print('===',a,fn)
    if fn:
        r=decomp.decompileFunction(fn,90,mon); print(r.getDecompiledFunction().getC() if r.decompileCompleted() else r.getErrorMessage())
