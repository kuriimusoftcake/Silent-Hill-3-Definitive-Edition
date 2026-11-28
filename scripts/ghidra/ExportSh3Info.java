import java.io.File;
import java.io.FileWriter;
import java.io.PrintWriter;
import java.util.ArrayList;
import java.util.List;

import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.FunctionIterator;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.listing.Listing;
import ghidra.program.model.symbol.Reference;
import ghidra.program.model.symbol.ReferenceIterator;
import ghidra.program.model.symbol.Symbol;
import ghidra.program.model.symbol.SymbolIterator;

public class ExportSh3Info extends GhidraScript {

    private static String jsonEscape(String s) {
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            switch (c) {
                case '\\': sb.append("\\\\"); break;
                case '"':  sb.append("\\\""); break;
                case '\n': sb.append("\\n");  break;
                case '\r': sb.append("\\r");  break;
                case '\t': sb.append("\\t");  break;
                default:   sb.append(c);      break;
            }
        }
        return sb.toString();
    }

    @Override
    protected void run() throws Exception {
        File outDir = new File("S:\\build\\recomp");
        if (!outDir.exists()) {
            outDir.mkdirs();
        }

        File fnFile = new File(outDir, "ghidra_functions.json");
        int count = 0;
        try (PrintWriter pw = new PrintWriter(new FileWriter(fnFile))) {
            pw.println("[");
            FunctionIterator it = currentProgram.getFunctionManager().getFunctions(true);
            boolean first = true;
            while (it.hasNext()) {
                Function fn = it.next();
                if (fn.isExternal()) {
                    continue;
                }
                long start = fn.getEntryPoint().getOffset();
                long end = fn.getBody().getMaxAddress().getOffset() + 1;
                if (!first) {
                    pw.println(",");
                }
                first = false;
                pw.printf("  {\"start\": \"0x%08X\", \"end\": \"0x%08X\", \"size\": %d, \"thunk\": %s, \"name\": \"%s\"}",
                    start, end, fn.getBody().getNumAddresses(),
                    fn.isThunk() ? "true" : "false",
                    jsonEscape(fn.getName()));
                count++;
            }
            pw.println();
            pw.println("]");
        }
        println("Exported " + count + " functions to " + fnFile.getAbsolutePath());

        String[] apis = {
            "GetDriveTypeA", "GetVolumeInformationA", "GetLogicalDrives",
            "Direct3DCreate8", "DirectInput8Create"
        };
        File cdFile = new File(outDir, "ghidra_api_xrefs.txt");
        Listing listing = currentProgram.getListing();
        try (PrintWriter pw = new PrintWriter(new FileWriter(cdFile))) {
            for (String api : apis) {
                pw.println("=== " + api + " ===");
                SymbolIterator syms = currentProgram.getSymbolTable().getSymbols(api);
                List<Address> targets = new ArrayList<>();
                while (syms.hasNext()) {
                    Symbol sym = syms.next();
                    targets.add(sym.getAddress());
                    pw.println("  Symbol: " + sym.getName(true) + " @ " + sym.getAddress() + " (" + sym.getSymbolType() + ")");
                }
                for (Address target : targets) {
                    ReferenceIterator refs = currentProgram.getReferenceManager().getReferencesTo(target);
                    while (refs.hasNext()) {
                        Reference ref = refs.next();
                        Address from = ref.getFromAddress();
                        Function caller = currentProgram.getFunctionManager().getFunctionContaining(from);
                        String callerStr = caller != null
                            ? (caller.getName() + " @ 0x" + Long.toHexString(caller.getEntryPoint().getOffset()))
                            : "<no function>";
                        Instruction ins = listing.getInstructionAt(from);
                        String insStr = ins != null ? ins.toString() : "<data/non-ins>";
                        pw.println("    XREF from " + from + " [" + ref.getReferenceType() + "] in " + callerStr + " : " + insStr);
                    }
                }
            }
        }
        println("Exported API xrefs to " + cdFile.getAbsolutePath());
    }
}
