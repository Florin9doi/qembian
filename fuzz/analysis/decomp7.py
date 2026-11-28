from ghidra.app.decompiler import DecompInterface
from ghidra.util.task import ConsoleTaskMonitor
decomp=DecompInterface(); decomp.openProgram(currentProgram); mon=ConsoleTaskMonitor()
for a in ['0x8223b7fe','0x8223959e','0x82238d20','0x82239b78','0x82239bcc','0x82239dd6','0x82238e8a','0x82238f50','0x82239702','0x8223989c']:
    fn=getFunctionContaining(toAddr(a)); print('===',a,fn)
    if fn:
        r=decomp.decompileFunction(fn,100,mon); print(r.getDecompiledFunction().getC() if r.decompileCompleted() else r.getErrorMessage())
