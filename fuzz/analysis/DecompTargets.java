import ghidra.app.script.GhidraScript;
import ghidra.app.decompiler.*;
import ghidra.program.model.listing.*;

public class DecompTargets extends GhidraScript {
    public void run() throws Exception {
        DecompInterface d = new DecompInterface();
        d.openProgram(currentProgram);
        String[] addrs = {"0x8223c946","0x8223c8ba","0x8223c8f2","0x8223c900","0x8223c934","0x8223c896","0x8223d646"};
        for (String a : addrs) {
            Function f = getFunctionContaining(toAddr(a));
            println("=== " + a + " " + f);
            if (f == null) continue;
            DecompileResults r = d.decompileFunction(f, 60, monitor);
            if (r.decompileCompleted()) println(r.getDecompiledFunction().getC());
            else println("ERROR " + r.getErrorMessage());
        }
    }
}
