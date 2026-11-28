import ghidra.app.script.GhidraScript;
import ghidra.app.decompiler.*;
import ghidra.program.model.listing.*;

public class DecompABClient extends GhidraScript {
    public void run() throws Exception {
        DecompInterface d = new DecompInterface();
        d.openProgram(currentProgram);
        String[] addrs = {"0x82235e10","0x82235e52","0x82235e88","0x82235d94","0x82235db2","0x82235dd8","0x82235dfa","0x82235cc8","0x82235d6e","0x82235ea0","0x82235d0a"};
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
