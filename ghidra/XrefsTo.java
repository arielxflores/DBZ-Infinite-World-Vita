// XrefsTo.java ADDR... : the references Ghidra knows to each address (and to the 16 bytes around it), with the
// referring function; for finding who reads a data word (cheat addresses and the like)
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.*;

public class XrefsTo extends GhidraScript {
    @Override
    public void run() throws Exception {
        for (String a : getScriptArgs()) {
            long base = Long.parseLong(a, 16);
            println("== " + a);
            for (long d = -8; d <= 8; d += 4) {
                Address ad = toAddr(base + d);
                for (Reference r : getReferencesTo(ad)) {
                    Function f = getFunctionContaining(r.getFromAddress());
                    Instruction ins = getInstructionAt(r.getFromAddress());
                    println(String.format("  %s%+d <- %s %s in %s", ad, d, r.getFromAddress(), ins == null ? r.getReferenceType().toString() : ins.toString(),
                            f == null ? "?" : f.getName() + "@" + f.getEntryPoint()));
                }
            }
        }
    }
}
