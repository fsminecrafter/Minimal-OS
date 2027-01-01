import java.io.*; import java.nio.*; import java.nio.channels.*; import java.nio.file.*; import java.util.*; import java.util.concurrent.*; import java.util.stream.*; import java.util.zip.*;
// What Java needs from the kernel, run by tools/debug/ci_linux.py. Ends with "JTEST PASS".
public class JTest {
  static int bad=0; static void ok(String n, boolean b){ System.out.println((b?"ok   ":"FAIL ")+n); if(!b)bad++; }
  interface T{ void run() throws Exception; }
  static void t(String n, T r){ try{ r.run(); }catch(Throwable e){ ok(n+" "+e,false); e.printStackTrace(System.out);} }
  static int depth(int n){ return 1+depth(n+1); }
  static long fib(int n){ return n<2?n:fib(n-1)+fib(n-2); }
  public static void main(String[] a) throws Exception {
    long t0=System.nanoTime(); final String tmp=a.length>0?a[0]:"/tmp";
    t("npe",()->{ int n=0; for(int i=0;i<20000;i++){ String s=i%2==0?null:"x"; try{ n+=s.length(); }catch(NullPointerException e){ n+=10; } } ok("null pointer 20000x",n==110000); });
    t("soe",()->{ boolean g=false; try{ depth(0); }catch(StackOverflowError e){ g=true; } ok("stack overflow caught",g); Thread th=new Thread(()->{ try{ depth(0); }catch(StackOverflowError e){ System.out.println("ok   stack overflow in a thread"); } }); th.start(); th.join(); });
    t("div",()->{ boolean g=false; int z=a.length==99?1:0; try{ System.out.println(5/z); }catch(ArithmeticException e){ g=true; } ok("division by zero",g); });
    t("fib",()->ok("fib(32), compiled",fib(32)==2178309));
    t("pool",()->{ ExecutorService p=Executors.newFixedThreadPool(8); List<Future<Long>> f=new ArrayList<>(); for(int i=0;i<64;i++){ final int k=i; f.add(p.submit(()->{ long s=0; for(int j=0;j<200000;j++) s+=(j^k)%7; return s; })); } long s=0; for(Future<Long> x:f) s+=x.get(); p.shutdown(); ok("thread pool "+s,p.awaitTermination(10,TimeUnit.SECONDS)&&s>0); });
    t("virtual",()->{ try(var e=Executors.newVirtualThreadPerTaskExecutor()){ var l=new ArrayList<Future<Integer>>(); for(int i=0;i<500;i++){ int k=i; l.add(e.submit(()->{ Thread.sleep(5); return k; })); } int s=0; for(var x:l)s+=x.get(); ok("500 virtual threads",s==124750); } });
    t("gc",()->{ List<byte[]> keep=new ArrayList<>(); for(int i=0;i<6000;i++){ byte[] b=new byte[50000]; b[i]=1; if(i%100==0)keep.add(b); } System.gc(); ok("garbage collection, 300 MB",keep.size()==60); });
    t("files",()->{ Path d=Path.of(tmp,"jt"); if(Files.exists(d)) { try(var s=Files.walk(d)){ for(Path p:s.sorted(Comparator.reverseOrder()).toList()) Files.delete(p);} } Files.createDirectories(d.resolve("a/b")); Path f=d.resolve("a/b/x.txt"); Files.writeString(f,"hello\nworld\n"); Files.writeString(f,"more\n",StandardOpenOption.APPEND); ok("write, append, read",Files.readAllLines(f).equals(List.of("hello","world","more"))); Files.move(f,d.resolve("y.txt")); Files.copy(d.resolve("y.txt"),d.resolve("z.txt")); try(var s=Files.list(d)){ ok("list",s.map(p->p.getFileName().toString()).sorted().toList().equals(List.of("a","y.txt","z.txt"))); } ok("size, kind",Files.size(d.resolve("z.txt"))==17&&Files.isDirectory(d)&&!Files.exists(f)); Files.delete(d.resolve("y.txt")); ok("delete",!new File(tmp,"jt/y.txt").exists()); });
    t("raf",()->{ try(RandomAccessFile r=new RandomAccessFile(tmp+"/r.bin","rw")){ r.setLength(0); for(int i=0;i<1000;i++) r.writeInt(i); r.seek(400); ok("random access",r.readInt()==100&&r.length()==4000); MappedByteBuffer m=r.getChannel().map(FileChannel.MapMode.READ_ONLY,0,4000); ok("mapped file",m.getInt(3996)==999); } });
    t("zip",()->{ var bo=new ByteArrayOutputStream(); try(var z=new ZipOutputStream(bo)){ z.putNextEntry(new ZipEntry("a")); z.write(new byte[100000]); z.closeEntry(); } try(var z=new ZipInputStream(new ByteArrayInputStream(bo.toByteArray()))){ z.getNextEntry(); ok("zip",z.readAllBytes().length==100000); } });
    t("time",()->{ long x=System.nanoTime(); Thread.sleep(50); long d=(System.nanoTime()-x)/1000000; ok("sleep 50 ms: "+d,d>=50&&d<250); ok("date "+java.time.LocalDate.now(),java.time.Year.now().getValue()>=2026); });
    t("wait",()->{ Object o=new Object(); long x=System.nanoTime(); synchronized(o){ o.wait(30); } long d=(System.nanoTime()-x)/1000000; ok("wait 30 ms: "+d,d>=30&&d<200); });
    t("pipe",()->{ Pipe p=Pipe.open(); Selector s=Selector.open(); p.source().configureBlocking(false); p.source().register(s,SelectionKey.OP_READ); ok("selector, nothing",s.selectNow()==0); new Thread(()->{ try{ Thread.sleep(20); p.sink().write(ByteBuffer.wrap(new byte[]{1,2,3})); }catch(Exception e){} }).start(); ok("selector wakes",s.select(5000)==1); ByteBuffer b=ByteBuffer.allocate(9); ok("pipe",p.source().read(b)==3); });
    t("stream",()->ok("parallel stream",IntStream.range(0,1000000).parallel().filter(i->i%3==0).count()==333334));
    t("info",()->System.out.println("     cpus "+Runtime.getRuntime().availableProcessors()+", max heap "+(Runtime.getRuntime().maxMemory()>>20)+" MB, cwd "+new File(".").getAbsolutePath()));
    Runtime.getRuntime().addShutdownHook(new Thread(()->System.out.println("ok   shutdown hook")));
    System.out.println("JTEST "+(bad==0?"PASS":"FAIL")+" "+(System.nanoTime()-t0)/1000000+" ms"); System.exit(bad==0?3:4);
  }
}
