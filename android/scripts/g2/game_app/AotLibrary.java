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
    static boolean supportsResolution(String resolution) { return "960x540".equals(resolution) || "1280x720".equals(resolution); }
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
        if (m.getInt("format") != 1 || m.getInt("runtime_abi") != 2 || !"aarch64".equals(m.getString("architecture")) ||
                !"oryon-1".equals(m.getString("cpu")) || !"CUSA02320".equals(m.getString("title_id")) ||
                !"1.02".equals(m.getString("version")) || !supportsResolution(m.getString("resolution")) ||
                !m.getString("game").matches("u[123]")) throw new IOException("Unsupported AOT package configuration");
        for (String key : new String[] {"boot_sha256", "patch_sha256", "compiler_input_sha256", "executable_sha256",
                                        "compiler_sha256", "library_sha256"})
            if (!m.getString(key).matches("[0-9a-f]{64}")) throw new IOException("Invalid " + key);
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
            validateManifest(m);
            String game = m.getString("game"), resolution = m.getString("resolution"), sha = m.getString("library_sha256");
            File folder = gameDir(context, game, resolution);
            if (!folder.isDirectory() && !folder.mkdirs()) throw new IOException("Cannot create AOT directory");
            File[] incomplete = folder.listFiles((dir, name) -> name.endsWith(".partial"));
            if (incomplete != null) for (File f : incomplete) f.delete();
            File temp = File.createTempFile("import-", ".partial", folder);
            File marker = File.createTempFile("manifest-", ".partial", folder);
            try {
                entry = zip.getNextEntry();
                if (entry == null || !"libbbaot.so".equals(entry.getName())) throw new IOException("Expected libbbaot.so");
                MessageDigest digest = MessageDigest.getInstance("SHA-256");
                long count = 0;
                try (FileOutputStream out = new FileOutputStream(temp)) {
                    for (int n; (n = zip.read(buffer)) != -1;) {
                        if (canceled.getAsBoolean()) throw new IOException("Import canceled");
                        count += n;
                        if (count > m.getLong("library_size")) throw new IOException("Unexpected AOT library size");
                        digest.update(buffer, 0, n);
                        out.write(buffer, 0, n);
                        progress.accept(count, m.getLong("library_size"));
                    }
                    out.getFD().sync();
                }
                if (count != m.getLong("library_size") || !sha.equals(hex(digest.digest()))) throw new IOException("AOT library checksum mismatch");
                if (zip.getNextEntry() != null) throw new IOException("Unexpected entry in AOT package");
                checkElf(temp);
                if (canceled.getAsBoolean()) throw new IOException("Import canceled");
                if (!temp.setReadOnly()) throw new IOException("Cannot make AOT library read-only");
                File library = new File(folder, "libbbaot-" + sha + ".so");
                Files.move(temp.toPath(), library.toPath(), StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
                try (FileOutputStream out = new FileOutputStream(marker)) {
                    out.write(m.toString().getBytes(StandardCharsets.UTF_8));
                    out.getFD().sync();
                }
                Files.move(marker.toPath(), active(context, game, resolution).toPath(), StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
                // Old libraries may still be mapped by a running game, but unlinking preserves those mappings.
                File[] old = folder.listFiles((dir, name) -> name.startsWith("libbbaot-") && name.endsWith(".so"));
                if (old != null) for (File f : old) if (!f.equals(library)) f.delete();
                return game.toUpperCase(java.util.Locale.ROOT) + " " + resolution;
            } finally {
                temp.delete(); marker.delete();
            }
        }
    }

    static synchronized void clear(Context context, String game, String resolution) throws IOException {
        if (!game.matches("u[123]") || !supportsResolution(resolution)) throw new IOException("Invalid game");
        File folder = gameDir(context, game, resolution);
        Files.deleteIfExists(active(context, game, resolution).toPath());
        File[] files = folder.listFiles((dir, name) -> (name.startsWith("libbbaot-") && name.endsWith(".so")) || name.endsWith(".partial"));
        if (files != null) for (File f : files) Files.deleteIfExists(f.toPath());
    }

    static boolean installed(Context context, String game, String resolution) {
        try {
            JSONObject m = new JSONObject(Files.readString(active(context, game, resolution).toPath()));
            validateManifest(m);
            return game.equals(m.getString("game")) && resolution.equals(m.getString("resolution")) && new File(gameDir(context, game, resolution), "libbbaot-" + m.getString("library_sha256") + ".so").isFile();
        } catch (Exception e) { return false; }
    }

    static File resolve(Context context, String game, String resolution, File boot, File patch) throws Exception {
        if (!supportsResolution(resolution)) throw new IOException("AOT currently supports 960x540 and 1280x720");
        if (!active(context, game, resolution).isFile()) throw new IOException("Import the compiled " + game.toUpperCase(java.util.Locale.ROOT) + " package first");
        JSONObject m = new JSONObject(Files.readString(active(context, game, resolution).toPath()));
        validateManifest(m);
        if (!game.equals(m.getString("game")) || !resolution.equals(m.getString("resolution")) || !boot.isFile() || patch == null || !patch.isFile() ||
                !hash(boot).equals(m.getString("boot_sha256")) || !hash(patch).equals(m.getString("patch_sha256")))
            throw new IOException("AOT package does not match the prepared executable or resolution patch");
        File library = new File(gameDir(context, game, resolution), "libbbaot-" + m.getString("library_sha256") + ".so");
        if (!library.isFile() || library.length() != m.getLong("library_size") ||
                !hash(library).equals(m.getString("library_sha256"))) throw new IOException("AOT library missing or corrupted");
        checkElf(library);
        return library;
    }
}
