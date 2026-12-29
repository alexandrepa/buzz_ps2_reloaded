// Apply names + plate comments from a TSV file (address<TAB>name<TAB>comment) to the program.
// Functions are created if missing; data addresses get a primary label.
// Usage (headless): -postScript ApplySymbols.java /abs/path/symbols.tsv
//@category Buzz
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.*;
import java.io.*;
import java.nio.charset.StandardCharsets;

public class ApplySymbols extends GhidraScript {
  public void run() throws Exception {
    String path = getScriptArgs().length > 0 ? getScriptArgs()[0] : askFile("symbols.tsv", "Apply").getAbsolutePath();
    FunctionManager fm = currentProgram.getFunctionManager();
    SymbolTable st = currentProgram.getSymbolTable();
    Listing listing = currentProgram.getListing();
    int nFunc = 0, nLabel = 0;
    try (BufferedReader r = new BufferedReader(new InputStreamReader(new FileInputStream(path), StandardCharsets.UTF_8))) {
      String line;
      while ((line = r.readLine()) != null) {
        if (line.isBlank() || line.startsWith("#")) continue;
        String[] f = line.split("\t", 3);
        Address a = toAddr(f[0].trim());
        String name = f[1].trim();
        String comment = f.length > 2 ? f[2].trim().replace("\\n", "\n") : "";
        Function fn = fm.getFunctionAt(a);
        if (fn == null && !name.startsWith("s_") && !name.startsWith("g_")) fn = createFunction(a, null);
        if (fn != null) {
          fn.setName(name, SourceType.USER_DEFINED);
          if (!comment.isEmpty()) fn.setComment(comment);
          nFunc++;
        } else {
          Symbol s = st.getPrimarySymbol(a);
          if (s != null && s.getSource() != SourceType.DEFAULT) s.setName(name, SourceType.USER_DEFINED);
          else st.createLabel(a, name, SourceType.USER_DEFINED).setPrimary();
          if (!comment.isEmpty()) listing.setComment(a, CommentType.PLATE, comment);
          nLabel++;
        }
      }
    }
    println("ApplySymbols: " + nFunc + " functions, " + nLabel + " labels from " + path);
  }
}
