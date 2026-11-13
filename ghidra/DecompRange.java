// Decompile every function with an entry point in [start, end) to a C file.
// args: <start hex> <end hex> <out file>
import ghidra.app.script.GhidraScript;
import ghidra.app.decompiler.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.address.*;
import java.io.*;

public class DecompRange extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] a = getScriptArgs();
        long lo = Long.parseLong(a[0], 16), hi = Long.parseLong(a[1], 16);
        PrintWriter out = new PrintWriter(new FileWriter(a[2]));
        DecompInterface d = new DecompInterface();
        d.openProgram(currentProgram);
        AddressSpace sp = currentProgram.getAddressFactory().getDefaultAddressSpace();
        FunctionIterator it = currentProgram.getFunctionManager().getFunctions(sp.getAddress(lo), true);
        while (it.hasNext()) {
            Function f = it.next();
            if (f.getEntryPoint().getOffset() >= hi) break;
            DecompileResults r = d.decompileFunction(f, 60, monitor);
            out.println("/* ==== " + f.getName() + " @ " + f.getEntryPoint() + " ==== */");
            if (r != null && r.decompileCompleted()) out.println(r.getDecompiledFunction().getC());
            else out.println("/* failed */");
        }
        out.close();
    }
}
