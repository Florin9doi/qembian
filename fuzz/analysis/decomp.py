# Ghidra Jython post-script: decompile functions at addresses given in argv.
import os
from ghidra.app.decompiler import DecompInterface
from ghidra.util.task import ConsoleTaskMonitor

args = getScriptArgs()
prog = currentProgram
decomp = DecompInterface()
decomp.openProgram(prog)
mon = ConsoleTaskMonitor()

for a in args:
    addr = toAddr(a)
    fn = getFunctionAt(addr)
    if fn is None:
        fn = getFunctionContaining(addr)
    print("=== %s -> %s" % (a, fn))
    if fn is None:
        continue
    res = decomp.decompileFunction(fn, 60, mon)
    if not res.decompileCompleted():
        print("  decompile failed:", res.getErrorMessage())
        continue
    print(res.getDecompiledFunction().getC())
