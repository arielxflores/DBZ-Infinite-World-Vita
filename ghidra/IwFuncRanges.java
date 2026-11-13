import ghidra.app.script.GhidraScript;
import ghidra.program.model.listing.*;
import ghidra.program.model.address.*;
import java.io.*;

public class IwFuncRanges extends GhidraScript {
  public void run() throws Exception {
    long textEnd = Long.decode(getScriptArgs()[1]);
    int split = 0, n = 0;
    try (PrintWriter pw = new PrintWriter(getScriptArgs()[0])) {
      pw.println("Name,Start,End,Size");
      for (Function f : currentProgram.getFunctionManager().getFunctions(true)) {
        long s = f.getEntryPoint().getOffset();
        if ((s & 3) != 0 || s >= textEnd || s < 0x100000) continue;
        AddressSetView body = f.getBody();
        AddressRange r = body.getRangeContaining(f.getEntryPoint());
        long e = r.getMaxAddress().getOffset() + 1;
        if (body.getNumAddressRanges() > 1) split++;
        if (e > textEnd) e = textEnd;
        String name = f.getName().replaceAll("[^A-Za-z0-9_]", "_");
        pw.printf("%s,0x%08X,0x%08X,%d%n", name, s, e, e - s);
        n++;
      }
    }
    println("exported " + n + " functions, " + split + " with split bodies");
  }
}
