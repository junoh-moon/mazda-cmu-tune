// Decompile functions whose names contain any of the given substrings (script args).
// Output goes to the file named by env DECOMP_OUT. Local analysis only: do not publish output.
import ghidra.app.script.GhidraScript;
import ghidra.app.decompiler.*;
import ghidra.program.model.listing.*;
import java.io.*;

public class DecompileByName extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] pats = getScriptArgs();
        String outPath = System.getenv("DECOMP_OUT");
        PrintWriter pw = new PrintWriter(new FileWriter(outPath, true));
        DecompInterface di = new DecompInterface();
        di.openProgram(currentProgram);
        FunctionIterator it = currentProgram.getFunctionManager().getFunctions(true);
        while (it.hasNext()) {
            Function f = it.next();
            String n = f.getName();
            boolean hit = false;
            for (String p : pats) if (n.contains(p)) { hit = true; break; }
            if (!hit) continue;
            DecompileResults r = di.decompileFunction(f, 120, monitor);
            pw.println("// ===== " + n + " @ " + f.getEntryPoint());
            pw.println(r.decompileCompleted() ? r.getDecompiledFunction().getC() : "// decompile failed: " + r.getErrorMessage());
        }
        pw.close();
    }
}
