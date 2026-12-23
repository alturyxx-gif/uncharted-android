package dev.unchartedg2.game;

import android.content.Context;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.security.MessageDigest;
import java.util.function.BooleanSupplier;
import java.util.function.BiConsumer;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;
import org.json.JSONObject;

/** Private, game-specific locally built unit libraries. A manifest is published only after its library is verified. */
final class AotLibrary {
    private static final long MAX_LIBRARY = 1L << 30;
    static boolean supportsResolution(String resolution) { return "640x360".equals(resolution) || "960x540".equals(resolution) || "1280x720".equals(resolution) || "1920x1080".equals(resolution); }
    private AotLibrary() {}

    private static File root(Context context) { return new File(context.getFilesDir(), "aot"); }
    private static File gameDir(Context context, String game, String resolution) { return new File(root(context), game + "/" + resolution); }
    private static File active(Context context, String game, String resolution) { return new File(gameDir(context, game, resolution), "active.json"); }

    private static String hex(byte[] bytes) {
        StringBuilder b = new StringBuilder(bytes.length * 2);
        for (byte v : bytes) b.append(Character.forDigit((v >>> 4) & 15, 16)).append(Character.forDigit(v & 15, 16));
        return b.toString();
    }

    private static String hash(File file) throws Exception {
        MessageDigest digest = MessageDigest.getInstance("SHA-256");
        try (InputStream in = new FileInputStream(file)) {
            byte[] buffer = new byte[128 * 1024];
            for (int n; (n = in.read(buffer)) != -1;) digest.update(buffer, 0, n);
        }
        return hex(digest.digest());
    }

    private static void validateManifest(JSONObject m) throws Exception {
        if ((m.getInt("format") != 1 && m.getInt("format") != 2) || m.getInt("runtime_abi") != 2 || !"aarch64".equals(m.getString("architecture")) ||
                !"oryon-1".equals(m.getString("cpu")) || !"CUSA02320".equals(m.getString("title_id")) ||
                !"1.02".equals(m.getString("version")) || !supportsResolution(m.getString("resolution")) ||
                !m.getString("game").matches("u[123]")) throw new IOException("Unsupported AOT package configuration");
        for (String key : new String[] {"boot_sha256", "patch_sha256", "compiler_input_sha256", "executable_sha256",
                                        "compiler_sha256", "library_sha256"})
            if (!m.getString(key).matches("[0-9a-f]{64}")) throw new IOException("Invalid " + key);
        if (m.getInt("format") == 2) {
            JSONObject patches = m.getJSONObject("resolution_patches");
            if (patches.length() != 3 || !patches.getString(m.getString("resolution")).equals(m.getString("patch_sha256")))
                throw new IOException("Invalid dynamic resolution map");
            for (String size : new String[] {"640x360", "960x540", "1280x720"})
                if (!patches.getString(size).matches("[0-9a-f]{64}")) throw new IOException("Invalid resolution checksum");
        }
        if (m.getLong("compiled_units") <= 0 || !"0x73".equals(m.getString("abi_flags"))) throw new IOException("Unsupported AOT unit table");
        long size = m.getLong("library_size");
        if (size <= 64 || size > MAX_LIBRARY) throw new IOException("Invalid AOT library size");
    }

    private static void checkElf(File library) throws IOException {
        byte[] h = new byte[20];
        try (InputStream in = new FileInputStream(library)) {
            if (in.readNBytes(h, 0, h.length) != h.length || h[0] != 0x7f || h[1] != 'E' || h[2] != 'L' || h[3] != 'F' ||
                h[4] != 2 || h[5] != 1 || h[16] != 3 || h[17] != 0 || (h[18] & 255) != 183 || h[19] != 0)
                throw new IOException("AOT package does not contain an ARM64 shared library");
        }
    }

    private static JSONObject selectedManifest(JSONObject manifest, String resolution) throws Exception {
        if (manifest.getInt("format") != 3) return manifest;
        return manifest.getJSONObject("variants").getJSONObject("1920x1080".equals(resolution) ? "native" : "universal");
    }

    private static void validatePackage(JSONObject m) throws Exception {
        if (m.getInt("format") != 3) {
            validateManifest(m);
            return;
        }
        JSONObject universal = selectedManifest(m, "960x540"), nativeSize = selectedManifest(m, "1920x1080");
        validateManifest(universal);
        validateManifest(nativeSize);
        if (universal.getInt("format") != 2 || nativeSize.getInt("format") != 1 ||
                !"1920x1080".equals(nativeSize.getString("resolution")) ||
                !m.getString("game").equals(universal.getString("game")) || !m.getString("game").equals(nativeSize.getString("game")) ||
                !universal.getString("boot_sha256").equals(nativeSize.getString("boot_sha256")) ||
                !universal.getString("executable_sha256").equals(nativeSize.getString("executable_sha256")))
            throw new IOException("Incompatible AOT bundle variants");
    }

    private static File importLibrary(ZipInputStream zip, String entryName, JSONObject m, File folder,
                                      BooleanSupplier canceled, BiConsumer<Long, Long> progress, long completed, long total) throws Exception {
        ZipEntry entry = zip.getNextEntry();
        if (entry == null || !entryName.equals(entry.getName())) throw new IOException("Expected " + entryName);
        File temp = File.createTempFile("import-", ".partial", folder);
        boolean verified = false;
        try {
            MessageDigest digest = MessageDigest.getInstance("SHA-256");
            byte[] buffer = new byte[128 * 1024];
            long count = 0;
            try (FileOutputStream out = new FileOutputStream(temp)) {
                for (int n; (n = zip.read(buffer)) != -1;) {
                    if (canceled.getAsBoolean()) throw new IOException("Import canceled");
                    count += n;
                    if (count > m.getLong("library_size")) throw new IOException("Unexpected AOT library size");
                    digest.update(buffer, 0, n);
                    out.write(buffer, 0, n);
                    progress.accept(completed + count, total);
                }
                out.getFD().sync();
            }
            String sha = m.getString("library_sha256");
            if (count != m.getLong("library_size") || !sha.equals(hex(digest.digest()))) throw new IOException("AOT library checksum mismatch");
            checkElf(temp);
            if (canceled.getAsBoolean()) throw new IOException("Import canceled");
            if (!temp.setReadOnly()) throw new IOException("Cannot make AOT library read-only");
            verified = true;
            return temp;
        } finally {
            if (!verified) temp.delete();
        }
    }

    static synchronized String importPackage(Context context, InputStream input, BooleanSupplier canceled,
                                             BiConsumer<Long, Long> progress) throws Exception {
        if (input == null) throw new IOException("Cannot open package");
        try (ZipInputStream zip = new ZipInputStream(input)) {
            ZipEntry entry = zip.getNextEntry();
            if (entry == null || !"manifest.json".equals(entry.getName())) throw new IOException("Expected manifest.json first");
            ByteArrayOutputStream bytes = new ByteArrayOutputStream();
            byte[] buffer = new byte[128 * 1024];
            for (int n; (n = zip.read(buffer)) != -1;) {
                if (bytes.size() + n > 65536) throw new IOException("AOT manifest too large");
                bytes.write(buffer, 0, n);
            }
            JSONObject m = new JSONObject(bytes.toString("UTF-8"));
            validatePackage(m);
            String game = m.getString("game");
            boolean bundle = m.getInt("format") == 3;
            String resolution = bundle ? "all" : m.getInt("format") == 2 ? "universal" : m.getString("resolution");
            File folder = gameDir(context, game, resolution);
            if (!folder.isDirectory() && !folder.mkdirs()) throw new IOException("Cannot create AOT directory");
            File[] incomplete = folder.listFiles((dir, name) -> name.endsWith(".partial"));
            if (incomplete != null) for (File f : incomplete) f.delete();
            File marker = File.createTempFile("manifest-", ".partial", folder);
            File first = null, second = null, firstTemp = null, secondTemp = null;
            try {
                JSONObject primary = selectedManifest(m, "960x540");
                JSONObject nativeSize = bundle ? selectedManifest(m, "1920x1080") : null;
                long primarySize = primary.getLong("library_size");
                long total = primarySize + (bundle ? nativeSize.getLong("library_size") : 0);
                firstTemp = importLibrary(zip, "libbbaot.so", primary, folder, canceled, progress, 0, total);
                if (bundle) secondTemp = importLibrary(zip, "libbbaot-1080.so", nativeSize, folder, canceled, progress, primarySize, total);
                if (zip.getNextEntry() != null) throw new IOException("Unexpected entry in AOT package");
                if (canceled.getAsBoolean()) throw new IOException("Import canceled");
                first = new File(folder, "libbbaot-" + primary.getString("library_sha256") + ".so");
                Files.move(firstTemp.toPath(), first.toPath(), StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
                if (bundle) {
                    second = new File(folder, "libbbaot-" + nativeSize.getString("library_sha256") + ".so");
                    Files.move(secondTemp.toPath(), second.toPath(), StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
                }
                try (FileOutputStream out = new FileOutputStream(marker)) {
                    out.write(m.toString().getBytes(StandardCharsets.UTF_8));
                    out.getFD().sync();
                }
                Files.move(marker.toPath(), active(context, game, resolution).toPath(), StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
                // Old libraries may still be mapped by a running game; unlinking preserves those mappings.
                File[] old = folder.listFiles((dir, name) -> name.startsWith("libbbaot-") && name.endsWith(".so"));
                if (old != null) for (File f : old) if (!f.equals(first) && !f.equals(second)) f.delete();
                return game.toUpperCase(java.util.Locale.ROOT) + " " + (bundle ? "all resolutions" : resolution);
            } finally {
                if (firstTemp != null) firstTemp.delete();
                if (secondTemp != null) secondTemp.delete();
                marker.delete();
            }
        }
    }

    private static String storageResolution(Context context, String game, String resolution) {
        String best = resolution;
        long newest = active(context, game, best).lastModified();
        for (String candidate : new String[] {"universal", "all"}) {
            if ("universal".equals(candidate) && "1920x1080".equals(resolution)) continue;
            long modified = active(context, game, candidate).lastModified();
            if (modified > 0 && modified >= newest) {
                newest = modified;
                best = candidate;
            }
        }
        return best;
    }

    static synchronized void clear(Context context, String game, String resolution) throws IOException {
        if (!game.matches("u[123]") || !supportsResolution(resolution)) throw new IOException("Invalid game");
        for (String storage : new String[] {resolution, "universal", "all"}) {
            if ("universal".equals(storage) && "1920x1080".equals(resolution)) continue;
            File folder = gameDir(context, game, storage);
            Files.deleteIfExists(active(context, game, storage).toPath());
            File[] files = folder.listFiles((dir, name) -> (name.startsWith("libbbaot-") && name.endsWith(".so")) || name.endsWith(".partial"));
            if (files != null) for (File f : files) Files.deleteIfExists(f.toPath());
        }
    }

    static boolean installed(Context context, String game, String resolution) {
        try {
            String storage = storageResolution(context, game, resolution);
            JSONObject packageManifest = new JSONObject(Files.readString(active(context, game, storage).toPath()));
            validatePackage(packageManifest);
            JSONObject m = selectedManifest(packageManifest, resolution);
            return game.equals(m.getString("game")) && patchHash(m, resolution) != null && new File(gameDir(context, game, storage), "libbbaot-" + m.getString("library_sha256") + ".so").isFile();
        } catch (Exception e) { return false; }
    }

    private static String patchHash(JSONObject m, String resolution) throws Exception {
        if (m.getInt("format") == 2) return m.getJSONObject("resolution_patches").optString(resolution, null);
        return resolution.equals(m.getString("resolution")) ? m.getString("patch_sha256") : null;
    }

    static final class Resolved {
        final File library;
        final boolean dynamicResolution;
        Resolved(File library, boolean dynamicResolution) {
            this.library = library;
            this.dynamicResolution = dynamicResolution;
        }
    }

    static Resolved resolve(Context context, String game, String resolution, File boot, File patch) throws Exception {
        if (!supportsResolution(resolution)) throw new IOException("Unsupported AOT resolution");
        String storage = storageResolution(context, game, resolution);
        if (!active(context, game, storage).isFile()) throw new IOException("Import the compiled " + game.toUpperCase(java.util.Locale.ROOT) + " package first");
        JSONObject packageManifest = new JSONObject(Files.readString(active(context, game, storage).toPath()));
        validatePackage(packageManifest);
        JSONObject m = selectedManifest(packageManifest, resolution);
        String expectedPatch = patchHash(m, resolution);
        if (!game.equals(m.getString("game")) || expectedPatch == null || !boot.isFile() || patch == null || !patch.isFile() ||
                !hash(boot).equals(m.getString("boot_sha256")) || !hash(patch).equals(expectedPatch))
            throw new IOException("AOT package does not match the prepared executable or resolution patch");
        File library = new File(gameDir(context, game, storage), "libbbaot-" + m.getString("library_sha256") + ".so");
        if (!library.isFile() || library.length() != m.getLong("library_size") ||
                !hash(library).equals(m.getString("library_sha256"))) throw new IOException("AOT library missing or corrupted");
        checkElf(library);
        return new Resolved(library, m.getInt("format") == 2);
    }
}
