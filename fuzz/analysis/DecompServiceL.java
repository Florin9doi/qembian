import ghidra.app.script.GhidraScript;
import ghidra.app.decompiler.*;
import ghidra.program.model.address.Address;
import ghidra.program.model.lang.Register;
import ghidra.program.model.listing.*;
import java.math.BigInteger;

public class DecompServiceL extends GhidraScript {
    public void run() throws Exception {
        Address a = toAddr(0x82238b2e);
        Register tmode = currentProgram.getRegister("TMode");
        println("tmode=" + tmode + " function=" + getFunctionAt(a));
        currentProgram.getProgramContext().setValue(tmode, a, a, BigInteger.ONE);
        clearListing(a, a.add(3));
        disassemble(a);
        Function f = createFunction(a, "CABServerSession_ServiceL");
        println("created=" + f);
        DecompInterface d = new DecompInterface();
        d.openProgram(currentProgram);
        DecompileResults r = d.decompileFunction(f, 120, monitor);
        if (r.decompileCompleted()) println(r.getDecompiledFunction().getC());
        else println("ERROR " + r.getErrorMessage());
    }
}
