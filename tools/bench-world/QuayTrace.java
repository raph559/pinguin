package pinguin.bench;

import java.io.BufferedWriter;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.OutputStreamWriter;
import java.lang.instrument.ClassFileTransformer;
import java.lang.instrument.Instrumentation;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.ProtectionDomain;
import jdk.internal.org.objectweb.asm.ClassReader;
import jdk.internal.org.objectweb.asm.ClassVisitor;
import jdk.internal.org.objectweb.asm.ClassWriter;
import jdk.internal.org.objectweb.asm.MethodVisitor;
import jdk.internal.org.objectweb.asm.Opcodes;

/** Java 8 probe for the three vanilla 1.7.10 methods used by the quay benchmark. */
public final class QuayTrace implements ClassFileTransformer, Opcodes {
    private static final String[] KINDS = {"section_rebuild", "chunk_payload", "section_submit"};
    private static final int CAPACITY = 8192;
    private static final ThreadLocal<long[]> START = new ThreadLocal<long[]>() {
        protected long[] initialValue() { return new long[KINDS.length]; }
    };

    private static final class Batch {
        final byte[] kind = new byte[CAPACITY];
        final long[] start = new long[CAPACITY];
        final long[] elapsed = new long[CAPACITY];
        int size, dropped;
    }

    private static Batch current = new Batch(), spare = new Batch();
    private static final Object LOCK = new Object();
    private static long originNs;
    private static BufferedWriter out;
    private static volatile String playerPose;
    private static long lastPoseNs;
    private static final boolean TRACK_PLAYER = Boolean.getBoolean("pinguin.bench.trackPlayer");

    public static void premain(String directory, Instrumentation instrument) {
        try {
            long before = System.nanoTime();
            long epochMs = System.currentTimeMillis();
            originNs = before + (System.nanoTime() - before) / 2;
            File csv = new File(directory, "quay-trace-" + epochMs + ".csv");
            out = new BufferedWriter(new OutputStreamWriter(new FileOutputStream(csv), StandardCharsets.US_ASCII));
            out.write("# epoch_ms=" + epochMs + " mono_ns=" + originNs + "\nkind,start_us,duration_us\n");
            out.flush();
            Thread writer = new Thread(new Runnable() {
                public void run() {
                    try {
                        String lastPrintedPose = null;
                        while (true) {
                            Thread.sleep(250);
                            flushBatch();
                            String pose = playerPose;
                            if (pose != null && !pose.equals(lastPrintedPose)) {
                                System.out.println(pose);
                                lastPrintedPose = pose;
                            }
                        }
                    } catch (IOException | InterruptedException ex) {
                        System.err.println("quay trace writer stopped: " + ex);
                    }
                }
            }, "Quay trace writer");
            writer.setDaemon(true);
            writer.start();
            Runtime.getRuntime().addShutdownHook(new Thread(new Runnable() {
                public void run() {
                    try { flushBatch(); } catch (IOException ex) {
                        System.err.println("quay trace final flush: " + ex);
                    }
                }
            }));
            instrument.addTransformer(new QuayTrace());
            System.out.println("quay trace csv=" + csv + " epoch_ms=" + epochMs + " mono_ns=" + originNs);
        } catch (Exception ex) {
            System.err.println("quay trace unavailable: " + ex);
        }
    }

    public static void begin(int kind) {
        START.get()[kind] = System.nanoTime();
    }

    public static void playerTick(double x, double feetY, double z, float yaw, float pitch) {
        long now = System.nanoTime();
        if (now - lastPoseNs < 100_000_000L) return;
        lastPoseNs = now;
        playerPose = "world-pose mono_ns=" + now + " x=" + x + " y=" + feetY + " z=" + z
                   + " yaw=" + yaw + " pitch=" + pitch;
    }

    private static MethodVisitor playerTickVisitor(MethodVisitor method) {
        return new MethodVisitor(ASM5, method) {
            public void visitInsn(int opcode) {
                if (opcode == RETURN) {
                    super.visitVarInsn(ALOAD, 0);
                    super.visitFieldInsn(GETFIELD, "sa", "s", "D");
                    super.visitVarInsn(ALOAD, 0);
                    super.visitFieldInsn(GETFIELD, "sa", "C", "Lazt;");
                    super.visitFieldInsn(GETFIELD, "azt", "b", "D");
                    super.visitVarInsn(ALOAD, 0);
                    super.visitFieldInsn(GETFIELD, "sa", "u", "D");
                    super.visitVarInsn(ALOAD, 0);
                    super.visitFieldInsn(GETFIELD, "sa", "y", "F");
                    super.visitVarInsn(ALOAD, 0);
                    super.visitFieldInsn(GETFIELD, "sa", "z", "F");
                    super.visitMethodInsn(INVOKESTATIC, "pinguin/bench/QuayTrace", "playerTick", "(DDDFF)V", false);
                }
                super.visitInsn(opcode);
            }
        };
    }

    public static void end(int kind) {
        long end = System.nanoTime();
        long start = START.get()[kind];
        synchronized (LOCK) {
            int i = current.size;
            if (i == CAPACITY) {
                current.dropped++;
                return;
            }
            current.start[i] = (start - originNs) / 1000;
            current.elapsed[i] = (end - start) / 1000;
            current.kind[i] = (byte)kind;
            current.size++;
        }
    }

    private static synchronized void flushBatch() throws IOException {
        Batch ready;
        synchronized (LOCK) {
            if (current.size == 0) return;
            ready = current;
            current = spare;
            spare = ready;
        }
        StringBuilder rows = new StringBuilder(ready.size * 32);
        for (int i = 0; i < ready.size; i++) {
            rows.append(KINDS[ready.kind[i]]).append(',').append(ready.start[i])
                .append(',').append(ready.elapsed[i]).append('\n');
        }
        if (ready.dropped > 0) rows.append("# dropped=").append(ready.dropped).append('\n');
        out.write(rows.toString());
        out.flush();
        ready.size = ready.dropped = 0;
    }

    public byte[] transform(ClassLoader loader, String type, Class<?> previous, ProtectionDomain domain, byte[] original) {
        boolean renderer = "blo".equals(type);
        boolean player = TRACK_PLAYER && "bjk".equals(type);
        if (!renderer && !player && !"apx".equals(type)) return null;
        try {
            String expected = player ? "36c3c670d56d3fb9ee32fca10f396ff7ef94076ac3db70564a9873ff096c3f73"
                              : renderer ? "8bf32d8a40d0c7bac935fa78aeaceaba700648d7759e9cba916fd0fb848e1943"
                                       : "3c72c3c1eb377f7d073d01f50bc979b632206085d2a68c19c9c98d3596872efe";
            byte[] hash = MessageDigest.getInstance("SHA-256").digest(original);
            for (int i = 0; i < hash.length; i++) {
                if ((hash[i] & 255) != Integer.parseInt(expected.substring(2 * i, 2 * i + 2), 16)) {
                    System.err.println("quay trace skipping unrecognized class " + type);
                    return null;
                }
            }
            ClassReader reader = new ClassReader(original);
            ClassWriter writer = new ClassWriter(reader, ClassWriter.COMPUTE_MAXS);
            reader.accept(new ClassVisitor(ASM5, writer) {
                public MethodVisitor visitMethod(int access, String name, String desc, String sig, String[] exceptions) {
                    MethodVisitor originalMethod = super.visitMethod(access, name, desc, sig, exceptions);
                    if (player) return "h".equals(name) && "()V".equals(desc)
                                       ? playerTickVisitor(originalMethod) : originalMethod;
                    if (!"a".equals(name)) return originalMethod;
                    int kind;
                    if (renderer && "(Lsv;)V".equals(desc)) kind = 0;
                    else if (!renderer && "([BIIZ)V".equals(desc)) kind = 1;
                    else if (renderer && "(ILsv;)V".equals(desc)) kind = 2;
                    else return originalMethod;
                    return new MethodVisitor(ASM5, originalMethod) {
                        boolean started;

                        private void hook(String name) {
                            super.visitInsn(ICONST_0 + kind);
                            super.visitMethodInsn(INVOKESTATIC, "pinguin/bench/QuayTrace", name, "(I)V", false);
                        }

                        public void visitCode() {
                            super.visitCode();
                            if (kind != 0) {
                                hook("begin");
                                started = true;
                            }
                        }

                        public void visitFieldInsn(int opcode, String owner, String field, String descriptor) {
                            super.visitFieldInsn(opcode, owner, field, descriptor);
                            // updateRenderer returns immediately for a clean section, then clears its dirty flag.
                            if (kind == 0 && !started && opcode == PUTFIELD && "blo".equals(owner)
                                && "q".equals(field) && "Z".equals(descriptor)) {
                                hook("begin");
                                started = true;
                            }
                        }

                        public void visitInsn(int opcode) {
                            if (started && opcode == RETURN) hook("end");
                            super.visitInsn(opcode);
                        }
                    };
                }
            }, 0);
            System.out.println("quay trace instrumented " + type);
            return writer.toByteArray();
        } catch (Exception ex) {
            System.err.println("quay trace transform " + type + ": " + ex);
            return null;
        }
    }
}
