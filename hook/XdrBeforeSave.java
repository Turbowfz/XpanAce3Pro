package com.xpanport.hook;

import android.content.ContentValues;
import android.hardware.HardwareBuffer;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.lang.reflect.Modifier;
import java.util.ArrayList;
import java.util.IdentityHashMap;
import java.util.concurrent.atomic.AtomicLong;
import de.robv.android.xposed.XC_MethodHook;
import de.robv.android.xposed.XposedBridge;

/** Before original save/update, not a writer-argument or post-file patch.
 * Caller must first approve CameraProfile (PJX110 + exact app version).
 * Only complete encoded HEIC byte owners are covered; hardware/native and later
 * tmap creation paths remain unverified, especially for C17. No I/O/decoding.
 */
public final class XdrBeforeSave {
    public interface Gate { boolean enabled(); }
    private static final IdentityHashMap<ClassLoader, InstallResult> INSTALLS =
            new IdentityHashMap<ClassLoader, InstallResult>();

    public static final class InstallResult {
        public final boolean installed;
        public final int registeredHooks;
        public final String detail;
        private final XdrBeforeSave owner;
        private InstallResult(boolean installed, int hooks, String detail, XdrBeforeSave owner) {
            this.installed = installed; this.registeredHooks = hooks;
            this.detail = detail; this.owner = owner;
        }
        public RuntimeStatus runtimeStatus() { return new RuntimeStatus(owner); }
    }

    public static final class RuntimeStatus {
        public final boolean enabled;
        public final long checked, patched, already, unsupported, noTmap, failures;
        public final String detail;
        private RuntimeStatus(XdrBeforeSave h) {
            enabled = h != null && h.active();
            checked = h == null ? 0 : h.checked.get();
            patched = h == null ? 0 : h.patched.get();
            already = h == null ? 0 : h.already.get();
            unsupported = h == null ? 0 : h.unsupported.get();
            noTmap = h == null ? 0 : h.noTmap.get();
            failures = h == null ? 0 : h.failures.get();
            detail = h == null ? "not installed" : h.lastDetail;
        }
    }

    /** Resolve the whole coupled ABI before registering; inactive until all succeed. */
    public static InstallResult install(ClassLoader loader, String version) {
        return install(loader, version, null);
    }

    public static synchronized InstallResult install(ClassLoader loader, String version, Gate gate) {
        boolean c16 = "6.020.876".equals(version);
        boolean c17 = version != null && version.matches("7\\.[0-9].*");
        if (loader == null || (!c16 && !c17))
            return new InstallResult(false, 0, "refused: exact approved app version/loader required", null);
        InstallResult prior = INSTALLS.get(loader);
        if (prior != null) return prior.owner.version.equals(version) ? prior
                : new InstallResult(false, prior.registeredHooks, "refused: loader already bound to another version", prior.owner);
        XdrBeforeSave h = null;
        try {
            Class<?> picture = Class.forName("com.oplus.camera.picturestore.CameraPicture", false, loader);
            // 7.x 混淆名随小版本变化：先试旧 gn.r，再按 CameraPicture 保存方法签名查找当前 Storage 类。
            Class<?> storage = null;
            if (c16) {
                storage = Class.forName("ui.t", false, loader);
            } else {
                for (String name : new String[]{"bn.v", "gn.r"}) {
                    try {
                        Class<?> candidate = Class.forName(name, false, loader);
                        // 新相机里旧名 gn.r 仍存在但已是 WatchOutputRenderer（没有 Storage ABI），
                        // 必须按 ABI 选中，不能只凭"类存在"。
                        if (hasStorageAbi(candidate, picture)) { storage = candidate; break; }
                    } catch (ClassNotFoundException ignored) { }
                }
                if (storage == null || !hasStorageAbi(storage, picture)) {
                    storage = findStorage(loader, picture);
                }
                if (storage == null) throw new ClassNotFoundException("Storage class with save/update ABI");
            }
            Field bytes = field(picture, c16 ? "h" : "i", byte[].class, true);
            Field hardware = field(picture, c16 ? "i" : "k", HardwareBuffer.class, false);
            Field format = field(picture, c16 ? "l" : "n", String.class, false);
            Method save = method(storage, "a", picture, picture);
            Method update = method(storage, c16 ? "P" : "c0", picture, picture, ContentValues.class);
            h = new XdrBeforeSave(picture, bytes, hardware, format, version, gate);
            h.register(save); h.register(update);
            h.enabled = true;
            InstallResult result = new InstallResult(true, h.hooks.size(),
                    version + " before-save ABI installed; complete encoded bytes only; device/native paths unverified", h);
            INSTALLS.put(loader, result);
            return result;
        } catch (Throwable failure) {
            int remaining = h == null ? 0 : h.rollback();
            String detail = "install failed: " + failure + "; remaining hooks=" + remaining + " (disabled)";
            InstallResult result = new InstallResult(false, remaining, detail, h);
            if (remaining != 0) INSTALLS.put(loader, result);
            log(detail);
            return result;
        }
    }

    private static Field field(Class<?> owner, String name, Class<?> type, boolean writable) throws Exception {
        Field f = owner.getDeclaredField(name);
        int m = f.getModifiers();
        if (f.getType() != type || !Modifier.isPublic(m) || Modifier.isStatic(m)
                || (writable && Modifier.isFinal(m))) throw new NoSuchFieldException(name + " descriptor/access");
        return f;
    }
    private static Method method(Class<?> owner, String name, Class<?> result, Class<?>... args) throws Exception {
        Method m = owner.getDeclaredMethod(name, args);
        if (m.getReturnType() != result || !Modifier.isPublic(m.getModifiers())
                || !Modifier.isStatic(m.getModifiers())) throw new NoSuchMethodException(name + " descriptor/access");
        return m;
    }

    private final Class<?> picture;
    private final Field bytes, hardware, format;
    private final String version;
    private final Gate gate;
    private final ArrayList<XC_MethodHook.Unhook> hooks = new ArrayList<XC_MethodHook.Unhook>();
    private final AtomicLong checked = new AtomicLong(), patched = new AtomicLong(), already = new AtomicLong();
    private final AtomicLong unsupported = new AtomicLong(), noTmap = new AtomicLong(), failures = new AtomicLong();
    private volatile boolean enabled;
    private volatile String lastDetail = "awaiting original save/update buffer";

    private XdrBeforeSave(Class<?> picture, Field bytes, Field hardware, Field format, String version,
                          Gate gate) {
        this.picture = picture; this.bytes = bytes; this.hardware = hardware;
        this.format = format; this.version = version; this.gate = gate;
    }
    private void register(final Method method) {
        XC_MethodHook.Unhook hook = XposedBridge.hookMethod(method, new XC_MethodHook() {
            @Override protected void beforeHookedMethod(MethodHookParam p) {
                if (!enabled) return;
                try { patchOwner(p.args[0], method.getName()); }
                catch (Throwable failure) {
                    try { failures.incrementAndGet(); reject(method.getName() + " hook exception: " + failure); }
                    catch (Throwable ignored) { /* Even diagnostic allocation/failure must not escape. */ }
                }
            }
        });
        if (hook == null) throw new IllegalStateException("registration returned no handle");
        hooks.add(hook);
    }
    private int rollback() {
        enabled = false;
        for (int i = hooks.size() - 1; i >= 0; i--) {
            try { hooks.get(i).unhook(); hooks.remove(i); }
            catch (Throwable ignored) { /* Residual callbacks stay disabled. */ }
        }
        return hooks.size();
    }

    private boolean active() {
        try { return enabled && (gate == null || gate.enabled()); }
        catch (Throwable failure) { return false; }
    }
    private void patchOwner(Object owner, String entry) throws Throwable {
        if (gate != null && !gate.enabled()) return;
        checked.incrementAndGet();
        if (!picture.isInstance(owner)) { reject(entry + " unsupported/null owner"); return; }
        synchronized (owner) {
            // Do not inspect/close even an already-closed HardwareBuffer.
            if (hardware.get(owner) != null) { reject(entry + " hardware buffer: not covered"); return; }
            Object kind = format.get(owner);
            if (!"heic_8bits".equals(kind) && !"heic_10bits".equals(kind)) {
                reject(entry + " unsupported format"); return;
            }
            byte[] input = (byte[]) bytes.get(owner);
            XdrRatioPatch.Result r = XdrRatioPatch.raiseRatioMax(input, 8.0);
            String evidence = entry + " format=" + kind + " bytes=" + (input == null ? 0 : input.length)
                    + " status=" + r.status + " items=" + r.itemCount + " tmap=" + r.tmapItemCount
                    + " xmp=" + r.xmpItemCount + " log2=" + r.log2RatioMax() + " " + r.reason;
            if (input == null || input.length == 0) {
                evidence += "; encoded owner unavailable before original update/save";
                if (version != null && version.matches("7\\.[0-9].*")) {
                    try { evidence += "; heifProcessInAps=" + picture.getField("j0").getBoolean(owner); }
                    catch (Throwable ignored) { evidence += "; heifProcessInAps=unknown"; }
                }
            }
            if (r.status == XdrRatioPatch.Status.ALREADY_SUFFICIENT) {
                already.incrementAndGet(); lastDetail = evidence; return;
            }
            if (r.status != XdrRatioPatch.Status.PATCHED || !r.changed()) {
                boolean firstNoTmap = r.status == XdrRatioPatch.Status.NO_TMAP && noTmap.incrementAndGet() == 1;
                reject(evidence + "; unchanged", firstNoTmap); return;
            }
            byte[] copy = r.bytes(); // Pure parser clones only after complete-container validation.
            if (gate != null && !gate.enabled()) { lastDetail = entry + " gate revoked; owner unchanged"; return; }
            if (input == null || copy == null || copy == input || copy.length != input.length
                    || bytes.get(owner) != input || hardware.get(owner) != null || !kind.equals(format.get(owner))) {
                reject(evidence + "; stale owner or invalid clone, unchanged"); return;
            }
            bytes.set(owner, copy); // One assignment: both original write and later EXIF reload see it.
            patched.incrementAndGet(); lastDetail = evidence;
            log(version + " " + evidence + "; owner assigned before original (not final-file proof)");
        }
    }
    private void reject(String reason) { reject(reason, false); }
    private void reject(String reason, boolean firstNoTmap) {
        long n = unsupported.incrementAndGet();
        lastDetail = reason;
        if (n <= 3 || firstNoTmap || n % 64 == 0)
            log(version + " " + reason + "; checked=" + checked.get() + " patched=" + patched.get()
                    + " already=" + already.get() + " unsupported=" + n + " noTmap=" + noTmap.get()
                    + " failures=" + failures.get());
    }
    private static boolean hasStorageAbi(Class<?> storage, Class<?> picture) {
        try {
            Method save = storage.getDeclaredMethod("a", picture);
            Method update = storage.getDeclaredMethod("c0", picture, ContentValues.class);
            return save.getReturnType() == picture && update.getReturnType() == picture;
        } catch (Throwable failure) { return false; }
    }

    /** Find the unique app class exposing Storage.a(CameraPicture) and c0(CameraPicture,ContentValues). */
    private static Class<?> findStorage(ClassLoader loader, Class<?> picture) {
        try {
            String path = picture.getName().replace('.', '/') + ".class";
            java.io.InputStream in = loader.getResourceAsStream(path);
            if (in == null) return null;
            java.io.File apk = null;
            try {
                java.net.URL url = loader.getResource(path);
                if (url == null || !"jar".equals(url.getProtocol())) return null;
                String spec = url.getPath();
                int bang = spec.indexOf("!/");
                if (bang < 0) return null;
                String file = spec.substring(0, bang);
                if (file.startsWith("file:")) file = file.substring(5);
                apk = new java.io.File(java.net.URLDecoder.decode(file, "UTF-8"));
            } finally { in.close(); }
            if (apk == null || !apk.isFile()) return null;
            Class<?> found = null;
            java.util.zip.ZipFile zip = new java.util.zip.ZipFile(apk);
            try {
                java.util.Enumeration<? extends java.util.zip.ZipEntry> entries = zip.entries();
                while (entries.hasMoreElements()) {
                    String name = entries.nextElement().getName();
                    if (!name.startsWith("classes") || !name.endsWith(".dex")) continue;
                    java.io.InputStream dexIn = zip.getInputStream(zip.getEntry(name));
                    java.io.ByteArrayOutputStream bos = new java.io.ByteArrayOutputStream();
                    byte[] buf = new byte[8192];
                    for (int n; (n = dexIn.read(buf)) > 0;) bos.write(buf, 0, n);
                    dexIn.close();
                    for (String cls : DexClasses.from(bos.toByteArray())) {
                        if (cls.equals(picture.getName())) continue;
                        try {
                            Class<?> candidate = Class.forName(cls, false, loader);
                            if (hasStorageAbi(candidate, picture)) {
                                if (found != null && found != candidate) return null;
                                found = candidate;
                            }
                        } catch (Throwable ignored) { }
                    }
                }
            } finally { zip.close(); }
            return found;
        } catch (Throwable failure) { return null; }
    }

    /** Minimal DEX class-name reader: only returns classes defined in the given DEX. */
    private static final class DexClasses {
        static java.util.List<String> from(byte[] d) {
            java.util.ArrayList<String> out = new java.util.ArrayList<>();
            if (d == null || d.length < 112 || d[0] != 'd' || d[1] != 'e' || d[2] != 'x' || d[3] != 10) return out;
            int stringsCount = le32(d, 56), stringsOff = le32(d, 60);
            int typesCount = le32(d, 64), typesOff = le32(d, 68);
            int classesCount = le32(d, 96), classesOff = le32(d, 100);
            if (classesCount < 0 || classesCount > 200000 || stringsCount < 0 || stringsCount > 2000000) return out;
            for (int i = 0; i < classesCount; i++) {
                int at = classesOff + i * 32;
                if (at + 4 > d.length) break;
                int typeIdx = le32(d, at);
                if (typeIdx < 0 || typeIdx >= typesCount) continue;
                int strIdx = le32(d, typesOff + typeIdx * 4);
                if (strIdx < 0 || strIdx >= stringsCount) continue;
                int dataOff = le32(d, stringsOff + strIdx * 4);
                if (dataOff < 0 || dataOff >= d.length) continue;
                int p = dataOff;
                while (p < d.length && (d[p] & 0x80) != 0) p++;
                p++;
                int end = p;
                while (end < d.length && d[end] != 0) end++;
                if (end <= p) continue;
                String desc = new String(d, p, end - p, java.nio.charset.StandardCharsets.UTF_8);
                if (desc.length() > 3 && desc.charAt(0) == 'L' && desc.charAt(desc.length() - 1) == ';')
                    out.add(desc.substring(1, desc.length() - 1).replace('/', '.'));
            }
            return out;
        }
        private static int le32(byte[] d, int at) {
            if (at < 0 || at + 4 > d.length) return -1;
            return (d[at] & 0xff) | ((d[at + 1] & 0xff) << 8) | ((d[at + 2] & 0xff) << 16) | ((d[at + 3] & 0xff) << 24);
        }
    }

    private static void log(String message) {
        try { XposedBridge.log("[XdrBeforeSave] " + message); }
        catch (Throwable ignored) { /* Logging must never affect the original save. */ }
    }
}
