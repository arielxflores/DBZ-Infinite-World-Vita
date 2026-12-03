// ApplyNames.java (build 229): the Rage-lab project's function names (already mapped to the USA executable's addresses:
// /root/iwusa/iw_funcs_usa.csv, "Name,Start,End,Size") put on the USA project's functions. Ghidra's own names
// (FUN_, gap_, thunk_FUN_) are left out; a function missing at a start is created there first.
// args: <csv file>
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import ghidra.program.model.symbol.SourceType;
import java.io.BufferedReader;
import java.io.FileReader;

public class ApplyNames extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] a = getScriptArgs();
        BufferedReader in = new BufferedReader(new FileReader(a[0]));
        String line = in.readLine();   // (the header)
        int named = 0, created = 0, skipped = 0, failed = 0;
        while ((line = in.readLine()) != null) {
            String[] p = line.split(",");
            if (p.length < 2) continue;
            String name = p[0].trim();
            if (name.startsWith("FUN_") || name.startsWith("gap_") || name.startsWith("thunk_FUN_")) { skipped++; continue; }
            Address at = toAddr(Long.parseLong(p[1].trim().replace("0x", "").replace("0X", ""), 16));
            Function f = getFunctionAt(at);
            try {
                if (f == null) {
                    disassemble(at);
                    f = createFunction(at, name);
                    if (f != null) created++;
                    else { failed++; continue; }
                } else
                    f.setName(name, SourceType.IMPORTED);
                named++;
            } catch (Exception e) {
                failed++;
            }
        }
        in.close();
        println("ApplyNames: " + named + " named (" + created + " created), " + skipped + " Ghidra's own names left, " + failed + " failed");
    }
}
