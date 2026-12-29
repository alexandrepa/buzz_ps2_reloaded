// args: outfile mode addr... ; mode=xref -> list referencing functions (+decompile them); mode=dec -> decompile functions containing addr; mode=callers -> callers of functions
import ghidra.app.script.GhidraScript;
import ghidra.app.decompiler.*;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.*;
import java.io.*;
import java.util.*;
public class Dump extends GhidraScript {
  DecompInterface di;
  PrintWriter out;
  String dec(Function f){
    DecompileResults r=di.decompileFunction(f,120,monitor);
    return r.decompileCompleted()? r.getDecompiledFunction().getC() : "// decompile failed "+r.getErrorMessage();
  }
  public void run() throws Exception {
    String[] a=getScriptArgs();
    out=new PrintWriter(new FileWriter(a[0],true));
    String mode=a[1];
    di=new DecompInterface(); di.openProgram(currentProgram);
    FunctionManager fm=currentProgram.getFunctionManager();
    ReferenceManager rm=currentProgram.getReferenceManager();
    Set<Function> done=new LinkedHashSet<>();
    for(int i=2;i<a.length;i++){
      Address ad=mode.equals("scalar")?null:toAddr(a[i]);
      if(mode.equals("scalar")){ long v=Long.decode(a[i]); out.println("=== scalar "+a[i]);
        InstructionIterator it=currentProgram.getListing().getInstructions(true);
        while(it.hasNext()){ Instruction ins=it.next(); for(int k=0;k<ins.getNumOperands();k++){ for(Object o: ins.getOpObjects(k)){ if(o instanceof ghidra.program.model.scalar.Scalar && (((ghidra.program.model.scalar.Scalar)o).getUnsignedValue()==v || ((ghidra.program.model.scalar.Scalar)o).getSignedValue()==v)){ Function f=fm.getFunctionContaining(ins.getAddress()); out.println("  "+ins.getAddress()+" "+ins+"  in "+(f==null?"?":f.getName())); } } } }
        continue; }
      if(mode.equals("range")){ Address e=toAddr(a[++i]); out.println("=== functions "+ad+".."+e);
        for(Function f: fm.getFunctions(new AddressSet(ad,e),true)) out.println("  "+f.getEntryPoint()+" "+f.getName()+" size="+f.getBody().getNumAddresses()+" callers="+f.getCallingFunctions(monitor).size()); continue; }
      if(mode.equals("asm")){ Function f=fm.getFunctionContaining(ad); out.println("=== asm "+f.getName());
        InstructionIterator it=currentProgram.getListing().getInstructions(f.getBody(),true); while(it.hasNext()){Instruction ins=it.next(); out.println("  "+ins.getAddress()+"  "+ins);} continue; }
      if(mode.equals("callees")){ Function f=fm.getFunctionContaining(ad); out.println("=== callees of "+f.getName());
        for(Function c: f.getCalledFunctions(monitor)) out.println("  "+c.getEntryPoint()+" "+c.getName()+" size="+c.getBody().getNumAddresses()); continue; }
      if(mode.equals("callers")){ Function f=fm.getFunctionContaining(ad); out.println("=== callers of "+f.getName());
        for(Function c: f.getCallingFunctions(monitor)) out.println("  "+c.getEntryPoint()+" "+c.getName()); continue; }
      if(mode.equals("dec")){ Function f=fm.getFunctionContaining(ad); if(f!=null) done.add(f); else out.println("// no function at "+ad); continue; }
      out.println("=== refs to "+ad);
      for(Reference r: rm.getReferencesTo(ad)){
        Function f=fm.getFunctionContaining(r.getFromAddress());
        out.println("  from "+r.getFromAddress()+" "+r.getReferenceType()+" in "+(f==null?"?":f.getName()+"@"+f.getEntryPoint()));
        if(f!=null && mode.equals("xrefdec")) done.add(f);
      }
    }
    for(Function f:done){ out.println("\n/////// "+f.getName()+" @ "+f.getEntryPoint()); out.println(dec(f)); }
    out.close();
  }
}
