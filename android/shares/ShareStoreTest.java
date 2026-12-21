package dev.invar;

import java.io.ByteArrayInputStream;
import java.io.File;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;

/** Pure-JDK regression tests for {@link ShareStore} and {@link WebFileChooser}. */
public final class ShareStoreTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    private static byte[] readAll(File f) throws IOException {
        return Files.readAllBytes(f.toPath());
    }

    private static void pruneBySnapshot(File tmp) {
        class Entry extends File {
            final long age;
            int reads;

            Entry(String name, long age) {
                super(tmp, name);
                this.age = age;
                check(mkdir(), "create snapshot entry");
            }

            @Override public long lastModified() {
                check(++reads == 1, "mtime read again while sorting");
                return age;
            }
        }
        Entry middle = new Entry("middle", 20), oldest = new Entry("oldest", 10), newest = new Entry("newest", 30);
        File root = new File(tmp.getPath()) {
            @Override public File[] listFiles() { return new File[] {middle, oldest, newest}; }
        };
        ShareStore.pruneOut(root, 40, 100, 2, null);
        check(!oldest.exists() && middle.exists() && newest.exists(), "evict oldest from snapshot");
        check(middle.reads == 1 && oldest.reads == 1 && newest.reads == 1, "one mtime per directory");
    }

    public static void main(String[] args) throws Exception {
        File tmp = Files.createTempDirectory("invar-share-store-test").toFile();
        try {
            pruneBySnapshot(tmp);
            long t0 = 1_700_000_000_000L;

            ShareStore.StagedOut firstStream = ShareStore.reserveStageOut(tmp, ".profile", t0);
            File firstDir = firstStream.payload.getParentFile();
            check(!firstDir.getParentFile().exists(), "reservation touched storage");
            ShareStore.prepareStageOut(firstStream, t0);
            check(".profile".equals(new String(readAll(new File(firstDir, "name")), StandardCharsets.UTF_8)),
                    "worker prepares the name");
            ShareStore.StagedOut otherStream = ShareStore.beginStageOut(tmp, ".profile", t0);
            check(!firstStream.token.equals(otherStream.token), "unique live streams");
            check(!firstStream.payload.exists() && ".profile".equals(firstStream.displayName), "dotfile metadata");
            Files.write(firstStream.payload.toPath(), new byte[0]);
            ShareStore.finishStageOut(firstStream);
            Files.write(otherStream.payload.toPath(), new byte[] {1});
            ShareStore.abortStageOut(otherStream);
            check(!otherStream.payload.getParentFile().exists(), "abort cleans directory");
            check(firstStream.payload.isFile() && firstStream.payload.length() == 0, "empty file survives");
            ShareStore.abortStageOut(firstStream);

            File isolated = new File(tmp, "prune-streams");
            File sharedRoot = new File(isolated, ShareStore.SHARED_DIR);
            ShareStore.StagedOut live = ShareStore.beginStageOut(isolated, "active", t0);
            ShareStore.StagedOut stop = ShareStore.beginStageOut(isolated, "stop", t0);
            Files.write(live.payload.toPath(), new byte[] {9});
            // Creating the payload updates the parent directory to the real clock.
            check(live.payload.getParentFile().setLastModified(t0), "age live directory");
            long later = t0 + ShareStore.OUT_TTL_MS + 1;
            for (int i = 0; i <= ShareStore.OUT_MAX_KEEP; i++) {
                ShareStore.stageOut(isolated, "other", new byte[0], later + i);
            }
            check(live.payload.isFile() && stop.payload.getParentFile().isDirectory(), "live over capacity");
            long expired = later + ShareStore.OUT_TTL_MS + ShareStore.OUT_MAX_KEEP + 2;
            ShareStore.pruneOut(sharedRoot, expired, ShareStore.OUT_TTL_MS, ShareStore.OUT_MAX_KEEP, null);
            check(live.payload.isFile() && stop.payload.getParentFile().isDirectory(), "live beyond TTL");
            ShareStore.abortStageOut(stop);
            ShareStore.finishStageOut(live, expired);
            check(live.payload.lastModified() == expired && live.payload.getParentFile().lastModified() == expired,
                    "refresh file and directory on publication");
            ShareStore.pruneOut(sharedRoot, expired, ShareStore.OUT_TTL_MS, ShareStore.OUT_MAX_KEEP, null);
            check(live.payload.isFile(), "long share expired before delivery");
            ShareStore.pruneOut(sharedRoot, expired + ShareStore.OUT_TTL_MS + 1,
                    ShareStore.OUT_TTL_MS, ShareStore.OUT_MAX_KEEP, null);
            check(!live.payload.getParentFile().exists() && !stop.payload.getParentFile().exists(), "released streams");

            // 1. Consecutive same-name shares: earlier recipient must still read A, not B.
            ShareStore.StagedOut a1 = ShareStore.stageOut(tmp, "report.txt", "AAA-first".getBytes(StandardCharsets.UTF_8), t0);
            ShareStore.StagedOut a2 = ShareStore.stageOut(tmp, "report.txt", "BBB-second".getBytes(StandardCharsets.UTF_8), t0 + 1000);
            check(!a1.token.equals(a2.token), "consecutive same-name shares must have distinct tokens");
            List<String> seg1 = Arrays.asList(ShareStore.ITEM_PREFIX, a1.token, a1.uriSegment);
            List<String> seg2 = Arrays.asList(ShareStore.ITEM_PREFIX, a2.token, a2.uriSegment);
            File f1 = ShareStore.resolveOut(tmp, seg1, "screen-clips", "camera");
            File f2 = ShareStore.resolveOut(tmp, seg2, "screen-clips", "camera");
            check("AAA-first".equals(new String(readAll(f1), StandardCharsets.UTF_8)), "first share must still read A");
            check("BBB-second".equals(new String(readAll(f2), StandardCharsets.UTF_8)), "second share must read B");
            check("report.txt".equals(ShareStore.displayNameOf(tmp, seg1, f1)), "first display name");
            check("report.txt".equals(ShareStore.displayNameOf(tmp, seg2, f2)), "second display name");

            // 2. Consecutive different-name shares: first remains readable after second is staged.
            ShareStore.StagedOut b1 = ShareStore.stageOut(tmp, "other.txt", "OTHER".getBytes(StandardCharsets.UTF_8), t0 + 2000);
            File f1Again = ShareStore.resolveOut(tmp, seg1, "screen-clips", "camera");
            check("AAA-first".equals(new String(readAll(f1Again), StandardCharsets.UTF_8)), "earlier share survives different-name share");
            File fb = ShareStore.resolveOut(tmp, Arrays.asList(ShareStore.ITEM_PREFIX, b1.token, b1.uriSegment), "screen-clips", "camera");
            check("OTHER".equals(new String(readAll(fb), StandardCharsets.UTF_8)), "different-name share readable");

            // 3. Dotfile sharing (.gitignore, .env): resolves safely without leading dot in path token, preserves display name.
            ShareStore.StagedOut dot = ShareStore.stageOut(tmp, ".gitignore", "node_modules/\n".getBytes(StandardCharsets.UTF_8), t0 + 3000);
            check(!dot.uriSegment.startsWith("."), "URI segment must not start with dot");
            check(".gitignore".equals(dot.displayName), "display name preserves dotfile");
            List<String> segDot = Arrays.asList(ShareStore.ITEM_PREFIX, dot.token, dot.uriSegment);
            File fDot = ShareStore.resolveOut(tmp, segDot, "screen-clips", "camera");
            check("node_modules/\n".equals(new String(readAll(fDot), StandardCharsets.UTF_8)), "dotfile payload readable");
            check(".gitignore".equals(ShareStore.displayNameOf(tmp, segDot, fDot)), "dotfile DISPLAY_NAME preserved");
            check("".equals(ShareStore.mimeExtensionOf(".gitignore")), "dotfile has no bogus extension");
            check("txt".equals(ShareStore.mimeExtensionOf("report.txt")), "regular extension extracted");

            // 4. 0-byte file sharing: staged and resolved cleanly as a 0-byte file.
            ShareStore.StagedOut empty = ShareStore.stageOut(tmp, "empty.txt", new byte[0], t0 + 4000);
            List<String> segEmpty = Arrays.asList(ShareStore.ITEM_PREFIX, empty.token, empty.uriSegment);
            File fEmpty = ShareStore.resolveOut(tmp, segEmpty, "screen-clips", "camera");
            check(fEmpty.length() == 0L, "0-byte file length is 0");
            check("empty.txt".equals(ShareStore.displayNameOf(tmp, segEmpty, fEmpty)), "0-byte display name");

            // 5. Security: path traversal and invalid tokens rejected.
            boolean rejected = false;
            try {
                ShareStore.resolveOut(tmp, Arrays.asList(ShareStore.ITEM_PREFIX, "../evil", "x"), "screen-clips", "camera");
            } catch (FileNotFoundException expected) {
                rejected = true;
            }
            check(rejected, "path traversal token must be rejected");

            boolean rejectedDotLegacy = false;
            try {
                ShareStore.resolveOut(tmp, Collections.singletonList(".secret"), "screen-clips", "camera");
            } catch (FileNotFoundException expected) {
                rejectedDotLegacy = true;
            }
            check(rejectedDotLegacy, "legacy dotfile flat path must still be rejected");

            // 6. Streaming incoming share directly to disk (handles large streams and > max rejection without OOM).
            final int totalBytes = 256 * 1024;
            InputStream bigStream = new InputStream() {
                int rem = totalBytes;
                @Override
                public int read() {
                    if (rem <= 0) return -1;
                    rem--;
                    return (rem & 0xff);
                }
                @Override
                public int read(byte[] b, int off, int len) {
                    if (rem <= 0) return -1;
                    int n = Math.min(len, rem);
                    for (int i = 0; i < n; i++) b[off + i] = (byte) ((totalBytes - rem + i) & 0xff);
                    rem -= n;
                    return n;
                }
            };
            File streamed = new File(tmp, "shared-in/batch1/0.bin");
            long wrote = ShareStore.streamToFile(bigStream, streamed, 1L << 20);
            check(wrote == totalBytes, "streamed exact byte count");
            byte[] slice = ShareStore.readRange(streamed, wrote, 1000, 1016);
            check(slice.length == 16, "range read length");
            check((slice[0] & 0xff) == (1000 & 0xff), "range read byte 0");
            String digest = ShareStore.sha256(streamed);
            check(digest.length() == 64, "sha256 hex length");
            byte[] loaded = ShareStore.readAndDeleteStaged(streamed, 1L << 20);
            check(loaded.length == totalBytes, "readAndDeleteStaged returns exact bytes");
            check(!streamed.exists(), "readAndDeleteStaged deletes temp file");

            // Oversized stream rejected and partial file deleted.
            File overFile = new File(tmp, "shared-in/batch1/over.bin");
            long overRes = ShareStore.streamToFile(new ByteArrayInputStream(new byte[1024]), overFile, 512);
            check(overRes == -1L, "stream over maxBytes returns -1");
            check(!overFile.exists(), "partial oversized file deleted");

            // 7. Unknown-size / sequential pipe spill-to-disk for Picks.
            File pickStage = new File(tmp, "picked-staged");
            ShareStore.SpillResult small = ShareStore.spillOrBuffer(
                    new ByteArrayInputStream("small".getBytes(StandardCharsets.UTF_8)), pickStage, 1024, 4096);
            check(!small.tooLarge && small.stagedFile == null && small.bytes != null && small.bytes.length == 5,
                    "small unknown-size stream stays in memory");

            byte[] mediumData = new byte[2048];
            for (int i = 0; i < mediumData.length; i++) mediumData[i] = (byte) (i * 31);
            ShareStore.SpillResult spilled = ShareStore.spillOrBuffer(
                    new ByteArrayInputStream(mediumData), pickStage, 1024, 4096);
            check(!spilled.tooLarge && spilled.bytes == null && spilled.stagedFile != null && spilled.size == 2048,
                    "unknown-size stream past wholeLimit spills to staged file");
            byte[] range = ShareStore.readRange(spilled.stagedFile, spilled.size, 1500, 1600);
            check(range.length == 100 && range[0] == mediumData[1500] && range[99] == mediumData[1599],
                    "ranged read from spilled staged file matches exact bytes");
            spilled.stagedFile.delete();

            ShareStore.SpillResult tooBig = ShareStore.spillOrBuffer(
                    new ByteArrayInputStream(new byte[5000]), pickStage, 1024, 4096);
            check(tooBig.tooLarge && tooBig.stagedFile == null, "stream exceeding maxLimit rejected cleanly");
            String[] leftover = pickStage.list();
            check(leftover == null || leftover.length == 0, "no temp file left behind after tooLarge");

            // 7b. streamToFile (used by hold=true + by_path=true unknown-size streams): 0-byte, exact cap, overflow cleanup.
            File zeroDest = new File(pickStage, "zero.bin");
            long zw = ShareStore.streamToFile(new ByteArrayInputStream(new byte[0]), zeroDest, 4096);
            check(zw == 0 && zeroDest.isFile() && zeroDest.length() == 0, "streamToFile preserves 0-byte unknown-size stream");
            zeroDest.delete();
            File overDest = new File(pickStage, "over.bin");
            long ow = ShareStore.streamToFile(new ByteArrayInputStream(new byte[5000]), overDest, 4096);
            check(ow == -1L && !overDest.exists(), "streamToFile rejects > maxBytes and deletes partial temp file");

            // 8. WebFileChooser lifecycle (single, multi, cancel, destroy cleanup).
            WebFileChooser<String> chooser = new WebFileChooser<>();
            final String[][] got = new String[3][];
            final int[] calls = new int[3];
            int c0 = chooser.register(10, r -> { calls[0]++; got[0] = r; });
            int c1 = chooser.register(10, r -> { calls[1]++; got[1] = r; });
            int c2 = chooser.register(20, r -> { calls[2]++; got[2] = r; });
            check(c0 >= WebFileChooser.REQUEST_BASE && c1 != c0 && c2 != c1, "unique request codes in 0x7000 range");
            check(!chooser.deliver(0x5001, new String[] {"wrong"}), "non-chooser request code ignored");
            check(chooser.deliver(c0, new String[] {"content://a", "content://b"}), "multi-select delivery succeeds");
            check(calls[0] == 1 && got[0] != null && got[0].length == 2, "multi-select callback got both URIs once");
            check(!chooser.deliver(c0, new String[] {"dup"}), "duplicate delivery ignored");
            // Destroying owner 10 cancels c1 with null, leaves owner 20 pending.
            chooser.cancelOwner(10);
            check(calls[1] == 1 && got[1] == null, "destroy cancels pending callback with null");
            check(chooser.pendingCount() == 1, "other view's pending chooser untouched");
            chooser.cancelRequest(c2);
            check(calls[2] == 1 && got[2] == null && chooser.pendingCount() == 0, "cancelRequest completes with null");

            System.out.println("PASS: ShareStoreTest (all 8 test groups passed)");
        } finally {
            ShareStore.deleteRecursively(tmp);
        }
    }
}
