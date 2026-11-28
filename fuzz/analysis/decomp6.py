from ghidra.app.decompiler import DecompInterface
from ghidra.util.task import ConsoleTaskMonitor
decomp=DecompInterface(); decomp.openProgram(currentProgram); mon=ConsoleTaskMonitor()
for a in ['0x8223c8ba','0x8223c8f2','0x8223c900','0x8223c934','0x8223c896','0x8223c99d','0x8223c946']:
    print('=== refs to',a)
    for ref in getReferencesTo(toAddr(a)):
        f=getFunctionContaining(ref.getFromAddress())
        print(' ',ref.getFromAddress(),ref.getReferenceType(),f)
