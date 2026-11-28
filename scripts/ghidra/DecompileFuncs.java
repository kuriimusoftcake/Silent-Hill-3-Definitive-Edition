import ghidra.app.script.GhidraScript;
import ghidra.app.decompiler.DecompInterface;
import ghidra.app.decompiler.DecompileResults;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import java.io.FileWriter;
import java.io.PrintWriter;

public class DecompileFuncs extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        if (args.length < 2) {
            printerr("Usage: DecompileFuncs.java <out_file> <hex_addr1> [hex_addr2 ...]");
            return;
        }
        String outPath = args[0];

        DecompInterface decomp = new DecompInterface();
        decomp.openProgram(currentProgram);

        int count = 0;
        try (PrintWriter pw = new PrintWriter(new FileWriter(outPath))) {
            for (int i = 1; i < args.length; i++) {
                String s = args[i].trim();
                if (s.isEmpty()) continue;
                Address a = toAddr(s);
                Function fn = getFunctionContaining(a);
                pw.println("/* ============================================================ */");
                pw.println("/* Requested: " + s + " -> " + (fn != null ? fn.getName() + " @ " + fn.getEntryPoint() : "NO FUNCTION") + " */");
                if (fn != null) {
                    DecompileResults res = decomp.decompileFunction(fn, 30, monitor);
                    if (res != null && res.decompileCompleted() && res.getDecompiledFunction() != null) {
                        pw.println(res.getDecompiledFunction().getC());
                        count++;
                    } else {
                        pw.println("/* decompile failed */");
                    }
                }
            }
        } finally {
            decomp.dispose();
        }
        println("Decompiled " + count + " functions -> " + outPath);
    }
}
