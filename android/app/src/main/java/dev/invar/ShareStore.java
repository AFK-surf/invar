package dev.invar;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileNotFoundException;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.ByteBuffer;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.SecureRandom;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.Comparator;
import java.util.List;
import java.util.Locale;
import java.util.Set;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Pure-JDK storage and streaming logic for Android sharing and staged picks:
 * - Outgoing shares live in unique per-share token subdirectories ({@code cacheDir/shared/<token>/payload} +
 *   {@code name}), preventing consecutive same-name or different-name shares from clobbering earlier recipients,
 *   preserving dotfiles (e.g. {@code .gitignore}) via safe internal tokens, and supporting 0-byte files.
 * - Incoming shares stream directly to disk with a fixed 64 KiB buffer (zero {@code ByteArrayOutputStream} heap
 *   amplification for large videos).
 * - Unknown-size or non-seekable picked streams spill cleanly to disk past {@code wholeLimit} and support ranged
 *   reads and SHA-256 hashing directly from the staged file.
 */
final class ShareStore {
    static final String SHARED_DIR = "shared";
    static final String SHARED_IN_DIR = "shared-in";
    static final String PICKED_STAGED_DIR = "picked-staged";
    static final String ITEM_PREFIX = "item";
    static final long OUT_TTL_MS = 24L * 60L * 60L * 1000L;
    static final int OUT_MAX_KEEP = 32;
    static final int STREAM_BUF_BYTES = 1 << 16;

    private static final AtomicLong TOKEN_SEQ = new AtomicLong();
    private static final SecureRandom RNG = new SecureRandom();

    private ShareStore() {}

    static final class StagedOut {
        final String token;
        final String displayName;
        final String uriSegment;
        final File payload;

        StagedOut(String token, String displayName, String uriSegment, File payload) {
            this.token = token;
            this.displayName = displayName;
            this.uriSegment = uriSegment;
            this.payload = payload;
        }
    }

    static final class SpillResult {
        final byte[] bytes;
        final File stagedFile;
        final long size;
        final boolean tooLarge;

        private SpillResult(byte[] bytes, File stagedFile, long size, boolean tooLarge) {
            this.bytes = bytes;
            this.stagedFile = stagedFile;
            this.size = size;
            this.tooLarge = tooLarge;
        }

        static SpillResult memory(byte[] bytes) {
            return new SpillResult(bytes, null, bytes.length, false);
        }

        static SpillResult staged(File file, long size) {
            return new SpillResult(null, file, size, false);
        }

        static SpillResult tooLarge() {
            return new SpillResult(null, null, -1L, true);
        }
    }

    /** Sanitizes an arbitrary filename while preserving valid dotfiles such as {@code .gitignore}. */
    static String sanitizeDisplayName(String raw) {
        if (raw == null) return "file";
        StringBuilder sb = new StringBuilder(raw.length());
        for (int i = 0; i < raw.length(); i++) {
            char c = raw.charAt(i);
            if (c == '/' || c == '\\' || c == '\0' || c == '\r' || c == '\n') {
                sb.append('_');
            } else {
                sb.append(c);
            }
        }
        String s = sb.toString().trim();
        if (s.isEmpty() || ".".equals(s) || "..".equals(s)) return "file";
        return s;
    }

    /** Safe non-dot URI tail segment while {@code query()} still returns the exact {@code displayName}. */
    static String uriSegmentFor(String displayName) {
        String s = sanitizeDisplayName(displayName);
        return s.startsWith(".") ? "file" + s : s;
    }

    static boolean isValidToken(String token) {
        if (token == null || token.isEmpty() || token.length() > 96) return false;
        for (int i = 0; i < token.length(); i++) {
            char c = token.charAt(i);
            boolean ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || c == '-';
            if (!ok) return false;
        }
        return true;
    }

    private static boolean isSafeFlatName(String name) {
        return name != null && !name.isEmpty() && !name.contains("/") && !name.contains("\\") && !name.startsWith(".");
    }

    static String nextToken(long nowMs) {
        return Long.toHexString(nowMs)
                + "-" + Long.toHexString(TOKEN_SEQ.incrementAndGet())
                + "-" + Integer.toHexString(RNG.nextInt() & 0x7fffffff);
    }

    /** Writes an outgoing shared file (including 0-byte files and dotfiles) into its own unique directory. */
    static StagedOut stageOut(File cacheDir, String rawName, byte[] data, long nowMs) throws IOException {
        if (cacheDir == null || data == null) throw new IOException("invalid share target");
        StagedOut staged = beginStageOut(cacheDir, rawName, nowMs);
        try {
            try (FileOutputStream out = new FileOutputStream(staged.payload)) {
                out.write(data);
            }
            return finishStageOut(staged, nowMs);
        } catch (IOException | RuntimeException e) {
            abortStageOut(staged);
            throw e;
        }
    }

    // Only set operations hold the lock. File I/O must never block reservations.
    private static final Set<File> activeOut = Collections.synchronizedSet(new java.util.HashSet<>());

    static StagedOut reserveStageOut(File cacheDir, String rawName, long nowMs) throws IOException {
        if (cacheDir == null) throw new IOException("invalid share target");
        String displayName = sanitizeDisplayName(rawName);
        String token = nextToken(nowMs);
        File dir = new File(new File(cacheDir, SHARED_DIR), token);
        StagedOut staged = new StagedOut(token, displayName, uriSegmentFor(displayName), new File(dir, "payload"));
        activeOut.add(dir);
        return staged;
    }

    static void prepareStageOut(StagedOut staged, long nowMs) throws IOException {
        File dir = staged.payload.getParentFile();
        if (!dir.isDirectory() && !dir.mkdirs()) throw new IOException("cannot create share directory");
        try (FileOutputStream out = new FileOutputStream(new File(dir, "name"))) {
            out.write(staged.displayName.getBytes(StandardCharsets.UTF_8));
        }
        dir.setLastModified(nowMs);
        pruneOut(dir.getParentFile(), nowMs, OUT_TTL_MS, OUT_MAX_KEEP, staged.token);
    }

    static StagedOut beginStageOut(File cacheDir, String rawName, long nowMs) throws IOException {
        StagedOut staged = reserveStageOut(cacheDir, rawName, nowMs);
        try {
            prepareStageOut(staged, nowMs);
            return staged;
        } catch (IOException | RuntimeException e) {
            abortStageOut(staged);
            throw e;
        }
    }

    static StagedOut finishStageOut(StagedOut staged) throws IOException {
        return finishStageOut(staged, System.currentTimeMillis());
    }

    static StagedOut finishStageOut(StagedOut staged, long nowMs) throws IOException {
        if (!staged.payload.isFile()) throw new IOException("missing share payload");
        File dir = staged.payload.getParentFile();
        // Refresh the retention window when supported, then make the directory eligible for pruning.
        staged.payload.setLastModified(nowMs);
        dir.setLastModified(nowMs);
        activeOut.remove(dir);
        return staged;
    }

    static void abortStageOut(StagedOut staged) {
        File dir = staged.payload.getParentFile();
        try {
            deleteRecursively(dir);
        } finally {
            activeOut.remove(dir);
        }
    }

    private static final class DirAge {
        final File dir;
        final long mtime;

        DirAge(File dir, long mtime) {
            this.dir = dir;
            this.mtime = mtime;
        }
    }

    /** Prunes only stale outgoing share entries (older than {@code ttlMs} or beyond {@code maxKeep} newest). */
    static void pruneOut(File sharedRoot, long nowMs, long ttlMs, int maxKeep, String keepToken) {
        File[] entries = sharedRoot.listFiles();
        if (entries == null) return;
        List<DirAge> keptDirs = new ArrayList<>();
        long cutoff = nowMs - ttlMs;
        for (File e : entries) {
            if (activeOut.contains(e)) continue;
            if (keepToken != null && keepToken.equals(e.getName())) continue;
            long mtime = e.lastModified();
            if (e.isDirectory()) {
                if (mtime < cutoff) {
                    deleteRecursively(e);
                } else {
                    keptDirs.add(new DirAge(e, mtime));
                }
            } else if (mtime < cutoff) {
                e.delete();
            }
        }
        int limit = Math.max(0, maxKeep - (keepToken != null ? 1 : 0));
        if (keptDirs.size() > limit) {
            Collections.sort(keptDirs, new Comparator<DirAge>() {
                @Override
                public int compare(DirAge a, DirAge b) {
                    return Long.compare(b.mtime, a.mtime);
                }
            });
            for (int i = limit; i < keptDirs.size(); i++) {
                deleteRecursively(keptDirs.get(i).dir);
            }
        }
    }

    /** Resolves a provider URI's path segments safely under {@code cacheDir}. */
    static File resolveOut(File cacheDir, List<String> segments, String clipsDir, String cameraDir)
            throws FileNotFoundException {
        if (cacheDir == null || segments == null || segments.isEmpty()) throw new FileNotFoundException();
        if (segments.size() == 3 && ITEM_PREFIX.equals(segments.get(0))) {
            String token = segments.get(1);
            if (!isValidToken(token)) throw new FileNotFoundException();
            File f = new File(new File(new File(cacheDir, SHARED_DIR), token), "payload");
            if (!f.isFile()) throw new FileNotFoundException(token);
            return f;
        }
        if (segments.size() == 2 && (clipsDir.equals(segments.get(0)) || cameraDir.equals(segments.get(0)))) {
            String name = segments.get(1);
            if (!isSafeFlatName(name)) throw new FileNotFoundException();
            File f = new File(new File(cacheDir, segments.get(0)), name);
            if (!f.isFile()) throw new FileNotFoundException(name);
            return f;
        }
        if (segments.size() == 1) {
            String name = segments.get(0);
            if (!isSafeFlatName(name)) throw new FileNotFoundException();
            File f = new File(new File(cacheDir, SHARED_DIR), name);
            if (!f.isFile()) throw new FileNotFoundException(name);
            return f;
        }
        throw new FileNotFoundException();
    }

    /** Returns the original display name for an outgoing share URI (preserving dotfiles such as {@code .gitignore}). */
    static String displayNameOf(File cacheDir, List<String> segments, File resolved) {
        if (cacheDir != null && segments != null && segments.size() == 3 && ITEM_PREFIX.equals(segments.get(0))) {
            String token = segments.get(1);
            if (isValidToken(token)) {
                File nameFile = new File(new File(new File(cacheDir, SHARED_DIR), token), "name");
                if (nameFile.isFile() && nameFile.length() > 0 && nameFile.length() <= 4096) {
                    try (FileInputStream in = new FileInputStream(nameFile)) {
                        byte[] buf = new byte[(int) nameFile.length()];
                        int off = 0;
                        while (off < buf.length) {
                            int r = in.read(buf, off, buf.length - off);
                            if (r <= 0) break;
                            off += r;
                        }
                        if (off > 0) return new String(buf, 0, off, StandardCharsets.UTF_8);
                    } catch (IOException ignored) {
                    }
                }
            }
        }
        return resolved != null ? resolved.getName() : "file";
    }

    /** Extracts a lowercase filename extension without treating a leading dot (e.g. {@code .gitignore}) as an extension. */
    static String mimeExtensionOf(String displayName) {
        if (displayName == null) return "";
        int dot = displayName.lastIndexOf('.');
        if (dot <= 0 || dot + 1 >= displayName.length()) return "";
        return displayName.substring(dot + 1).toLowerCase(Locale.ROOT);
    }

    /**
     * Streams {@code in} directly to {@code dest} using a single 64 KiB buffer.
     * Returns total bytes written (including {@code 0L} for 0-byte files), or {@code -1L} (deleting {@code dest})
     * if the stream exceeds {@code maxBytes}.
     */
    static long streamToFile(InputStream in, File dest, long maxBytes) throws IOException {
        File parent = dest.getParentFile();
        if (parent != null && !parent.isDirectory() && !parent.mkdirs()) {
            throw new IOException("cannot create staging directory");
        }
        long total = 0;
        byte[] buf = new byte[STREAM_BUF_BYTES];
        boolean completed = false;
        try (FileOutputStream out = new FileOutputStream(dest)) {
            for (int r; (r = in.read(buf)) > 0; ) {
                total += r;
                if (total > maxBytes) {
                    return -1L;
                }
                out.write(buf, 0, r);
            }
            completed = true;
            return total;
        } finally {
            if (!completed) {
                dest.delete();
            }
        }
    }

    /** Reads a staged file into an exact-sized byte array once (no doubling buffer) and always deletes the file. */
    static byte[] readAndDeleteStaged(File f, long maxBytes) throws IOException {
        if (f == null || !f.isFile()) return new byte[0];
        try {
            long len = f.length();
            if (len < 0 || len > maxBytes || len > Integer.MAX_VALUE) {
                throw new IOException("staged file exceeds whole-read limit: " + len);
            }
            byte[] out = new byte[(int) len];
            try (FileInputStream in = new FileInputStream(f)) {
                int off = 0;
                while (off < out.length) {
                    int r = in.read(out, off, out.length - off);
                    if (r <= 0) break;
                    off += r;
                }
                if (off != out.length) {
                    out = Arrays.copyOf(out, off);
                }
            }
            return out;
        } finally {
            File parent = f.getParentFile();
            f.delete();
            if (parent != null) {
                String[] rest = parent.list();
                if (rest != null && rest.length == 0) parent.delete();
            }
        }
    }

    /**
     * Reads {@code in} into memory while {@code total <= wholeLimit}, spilling to a temporary file under
     * {@code stageDir} as soon as the stream exceeds {@code wholeLimit}, and failing cleanly if {@code > maxLimit}.
     */
    static SpillResult spillOrBuffer(InputStream in, File stageDir, long wholeLimit, long maxLimit) throws IOException {
        byte[] buf = new byte[STREAM_BUF_BYTES];
        ByteArrayOutputStream mem = new ByteArrayOutputStream();
        File staged = null;
        FileOutputStream fos = null;
        long total = 0;
        boolean ok = false;
        try {
            for (int r; (r = in.read(buf)) > 0; ) {
                total += r;
                if (total > maxLimit) {
                    return SpillResult.tooLarge();
                }
                if (fos == null && total > wholeLimit) {
                    if (stageDir == null) throw new IOException("no staging directory");
                    if (!stageDir.isDirectory() && !stageDir.mkdirs()) {
                        throw new IOException("cannot create staging directory");
                    }
                    staged = new File(stageDir, "pick-" + nextToken(System.currentTimeMillis()) + ".bin");
                    fos = new FileOutputStream(staged);
                    mem.writeTo(fos);
                    mem = null;
                }
                if (fos != null) {
                    fos.write(buf, 0, r);
                } else {
                    mem.write(buf, 0, r);
                }
            }
            ok = true;
            if (fos != null) {
                fos.close();
                fos = null;
                return SpillResult.staged(staged, total);
            }
            return SpillResult.memory(mem.toByteArray());
        } finally {
            if (fos != null) {
                try {
                    fos.close();
                } catch (IOException ignored) {
                }
            }
            if (!ok && staged != null) {
                staged.delete();
            }
        }
    }

    /** Reads byte range {@code [start, end)} from a staged local file. */
    static byte[] readRange(File file, long knownSize, long start, long end) throws IOException {
        if (file == null || !file.isFile()) throw new IOException("staged file missing");
        if (start < 0 || end < start) throw new IllegalArgumentException("invalid range: [" + start + ", " + end + ")");
        long span = Math.max(0L, Math.min(end, knownSize) - start);
        if (span > Integer.MAX_VALUE) throw new IOException("range too large: " + span);
        int n = (int) span;
        if (n == 0) return new byte[0];
        byte[] out = new byte[n];
        try (FileInputStream in = new FileInputStream(file)) {
            FileChannel ch = in.getChannel();
            ByteBuffer bb = ByteBuffer.wrap(out);
            long at = start;
            while (bb.hasRemaining()) {
                int r = ch.read(bb, at);
                if (r <= 0) break;
                at += r;
            }
            return bb.position() == n ? out : Arrays.copyOf(out, bb.position());
        }
    }

    /** Computes lowercase hex SHA-256 of a staged local file without loading it into heap. */
    static String sha256(File file) throws Exception {
        if (file == null || !file.isFile()) throw new IOException("staged file missing");
        MessageDigest d = MessageDigest.getInstance("SHA-256");
        try (FileInputStream in = new FileInputStream(file)) {
            byte[] buf = new byte[1 << 20];
            for (int r; (r = in.read(buf)) > 0; ) {
                d.update(buf, 0, r);
            }
        }
        StringBuilder s = new StringBuilder(64);
        for (byte b : d.digest()) {
            s.append(String.format(Locale.ROOT, "%02x", b & 0xff));
        }
        return s.toString();
    }

    static void deleteRecursively(File f) {
        if (f == null || !f.exists()) return;
        if (f.isDirectory()) {
            File[] kids = f.listFiles();
            if (kids != null) {
                for (File k : kids) deleteRecursively(k);
            }
        }
        f.delete();
    }

    /** Removes stale staging files/dirs older than {@code maxAgeMs} that are not in {@code activeFiles}. */
    static void pruneStagedDirs(File baseDir, long nowMs, long maxAgeMs, Set<File> activeFiles) {
        if (baseDir == null || !baseDir.isDirectory()) return;
        File[] entries = baseDir.listFiles();
        if (entries == null) return;
        long cutoff = nowMs - maxAgeMs;
        for (File e : entries) {
            if (e.isDirectory()) {
                File[] kids = e.listFiles();
                boolean hasActive = false;
                if (kids != null) {
                    for (File k : kids) {
                        if (activeFiles != null && activeFiles.contains(k)) {
                            hasActive = true;
                        } else if (k.lastModified() < cutoff) {
                            deleteRecursively(k);
                        }
                    }
                }
                if (!hasActive) {
                    String[] rem = e.list();
                    if (rem == null || rem.length == 0) e.delete();
                }
            } else {
                if (activeFiles != null && activeFiles.contains(e)) continue;
                if (e.lastModified() < cutoff) e.delete();
            }
        }
    }
}
