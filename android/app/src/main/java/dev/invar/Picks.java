package dev.invar;

import android.app.Activity;
import android.content.ActivityNotFoundException;
import android.content.ClipData;
import android.content.ContentResolver;
import android.content.Context;
import android.content.Intent;
import android.database.Cursor;
import android.graphics.Bitmap;
import android.net.Uri;
import android.os.Build;
import android.os.ParcelFileDescriptor;
import android.os.ext.SdkExtensions;
import android.provider.MediaStore;
import android.provider.OpenableColumns;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.InputStream;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.List;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;

/**
 * Files picked through the system's own pickers: the photo picker on photos and videos (ACTION_PICK_IMAGES where
 * available, else the documents UI on images and videos), the documents UI on any file (ACTION_OPEN_DOCUMENT), and a
 * photo taken now (ACTION_IMAGE_CAPTURE's photo whole, written into the cache's camera/; its small preview where a
 * camera answers only that). Files larger than {@link #WHOLE} are held ({@link Held}) and read in chunks via
 * {@link #read}, {@link #hash}, and {@link #release}. Unknown-size or non-seekable (pipe/virtual) document providers
 * spill cleanly to a temporary staged file so ranged reads never fail with {@code ESPIPE} and Java heap never OOMs.
 */
public final class Picks {
    private Picks() {}

    /**
     * An ask: 0 asking, 1 answered, -1 called off or unreadable; what was picked (its info: its id held, 0 for one read
     * whole, its size, its address; "" for a photo taken or a file given by its path).
     */
    static final class Ask {
        volatile int state;
        final List<String> names = new ArrayList<>();
        final List<byte[]> bytes = new ArrayList<>();
        final List<String> infos = new ArrayList<>();
        final List<Integer> heldIds = new ArrayList<>();
        /** a file bigger than WHOLE may be held (the asker sends it up through the core), else each is read whole */
        boolean hold;
        /** hold=true + by_path=true (bits 16|32): hold EVERY picked file with 0 bytes read into RAM up front */
        boolean holdAll;
        volatile boolean taken;
        volatile boolean cancelled;
        /** a photo taken now: where the camera writes it whole (the cache's camera/), else only its small preview */
        File photo;
    }

    /** A file held by its URI or a staged local temp file, read a part at a time. */
    static final class Held {
        final Uri uri;
        volatile File stagedFile;
        volatile boolean deleteOnRelease;
        volatile boolean released;
        long size;

        Held(Uri uri, File stagedFile, long size, boolean deleteOnRelease) {
            this.uri = uri;
            this.stagedFile = stagedFile;
            this.size = size;
            this.deleteOnRelease = deleteOnRelease;
        }
    }

    /** Files read whole up to this; bigger ones held (a Java array of a video's size is more than the heap gives). */
    static final long WHOLE = 16L << 20;
    static final ConcurrentHashMap<Integer, Held> held = new ConcurrentHashMap<>();
    private static int nextHeld = 1;

    static final ConcurrentHashMap<Integer, Ask> asks = new ConcurrentHashMap<>();
    private static int next = 1;
    /** Request codes of the pickers' answers: this and the ask's id. */
    static final int REQUEST = 0x5000;
    private static final long MAX = 1L << 30;
    private static final long STAGE_TTL_MS = 24L * 60L * 60L * 1000L;

    /** Registers a staged local file (e.g. from {@link Shares}) as a held file owned by {@link #release(int)}. */
    static int holdStagedFile(File stagedFile, long size) {
        int h;
        synchronized (Picks.class) {
            h = nextHeld++;
        }
        held.put(h, new Held(null, stagedFile, size, true));
        return h;
    }

    /** Atomically detaches a staged file handle (for legacy whole-read fallback) without deleting the file yet. */
    static File detachStagedFile(int file) {
        Held h = held.remove(file);
        if (h == null) return null;
        synchronized (h) {
            h.released = true;
            File f = h.stagedFile;
            h.stagedFile = null;
            h.deleteOnRelease = false;
            return f;
        }
    }

    /** Returns the set of currently active staged files so cleanup never deletes an in-use held file. */
    static Set<File> activeStagedFiles() {
        Set<File> active = new HashSet<>();
        for (Held h : held.values()) {
            File f = h.stagedFile;
            if (f != null) active.add(f);
        }
        return active;
    }

    static synchronized int start(int kind) {
        int what = kind & 15;
        if (what < 1 || what > 3) return 0;
        boolean single = (kind & 64) != 0;
        boolean imagesOnly = (kind & 128) != 0;
        int id = next++;
        Ask ask = new Ask();
        ask.hold = (kind & 16) != 0;
        ask.holdAll = ask.hold && (kind & 32) != 0;
        asks.put(id, ask);
        String given = Env.get("INVAR_PICK_FILES");
        if (given != null && !given.isEmpty()) {
            new Thread(() -> given(id, given.split("\\|")), "invar-pick").start();
        } else {
            Host.main.post(() -> open(id, what, single, imagesOnly));
        }
        return id;
    }

    private static void given(int id, String[] paths) {
        Ask k = asks.get(id);
        if (k == null) return;
        for (String p : paths) {
            if (k.cancelled) break;
            File f = new File(p);
            if (k.holdAll) {
                if (!f.isFile()) continue;
                long len = f.length();
                if (len < 0 || len > MAX) continue;
                int h;
                synchronized (Picks.class) {
                    h = nextHeld++;
                }
                held.put(h, new Held(null, f, len, false));
                synchronized (k) {
                    k.heldIds.add(h);
                    k.names.add(f.getName());
                    k.bytes.add(new byte[0]);
                    k.infos.add(h + "\t" + len + "\t");
                }
                continue;
            }
            try (InputStream in = new java.io.FileInputStream(f)) {
                ByteArrayOutputStream out = new ByteArrayOutputStream();
                byte[] buf = new byte[1 << 16];
                for (int r; (r = in.read(buf)) > 0; ) out.write(buf, 0, r);
                synchronized (k) {
                    k.names.add(f.getName());
                    k.bytes.add(out.toByteArray());
                    k.infos.add("");
                }
            } catch (Exception e) {
                Host.log("pick: a file given (path of " + p.length() + "): " + e.getClass().getSimpleName());
            }
        }
        done(id, k, k.names.isEmpty() ? -1 : 1);
    }

    private static void open(int id, int kind, boolean single, boolean imagesOnly) {
        Activity a = Host.activity;
        Intent i;
        if (kind == 1) {
            if (Build.VERSION.SDK_INT >= 33
                    || (Build.VERSION.SDK_INT >= 30 && SdkExtensions.getExtensionVersion(Build.VERSION_CODES.R) >= 2)) {
                i = new Intent(MediaStore.ACTION_PICK_IMAGES);
                if (imagesOnly) {
                    i.setType("image/*");
                }
                if (!single) {
                    i.putExtra(MediaStore.EXTRA_PICK_IMAGES_MAX, MediaStore.getPickImagesMaxLimit());
                }
            } else {
                i = documents(imagesOnly ? "image/*" : "*/*", !single);
                i.putExtra(Intent.EXTRA_MIME_TYPES,
                        imagesOnly ? new String[] {"image/*"} : new String[] {"image/*", "video/*"});
            }
        } else if (kind == 2) {
            i = documents(imagesOnly ? "image/*" : "*/*", !single);
        } else {
            i = new Intent(MediaStore.ACTION_IMAGE_CAPTURE);
            Ask k = asks.get(id);
            Uri out = k != null ? photoFile(a, k) : null;
            if (out != null) {
                i.putExtra(MediaStore.EXTRA_OUTPUT, out);
                i.setClipData(ClipData.newRawUri("", out));
                i.addFlags(Intent.FLAG_GRANT_WRITE_URI_PERMISSION | Intent.FLAG_GRANT_READ_URI_PERMISSION);
            }
        }
        try {
            a.startActivityForResult(i, REQUEST + id);
        } catch (ActivityNotFoundException | NullPointerException e) {
            Host.log("pick: no picker for " + i.getAction() + ": " + e.getClass().getSimpleName());
            done(id, -1);
        }
    }

    /** An empty file of the cache's camera/ for the camera to write a photo into, by its address (Shares.Files). */
    private static Uri photoFile(Activity a, Ask k) {
        try {
            File dir = new File(a.getCacheDir(), Shares.CAMERA);
            if (!dir.isDirectory() && !dir.mkdirs()) return null;
            File f = new File(dir, "photo-" + System.currentTimeMillis() + ".jpg");
            if (!f.exists() && !f.createNewFile()) return null;
            k.photo = f;
            return new Uri.Builder().scheme("content").authority(a.getPackageName() + ".shared")
                    .appendPath(Shares.CAMERA).appendPath(f.getName()).build();
        } catch (java.io.IOException e) {
            Host.log("pick: " + e.getClass().getSimpleName());
            return null;
        }
    }

    private static Intent documents(String type, boolean allowMultiple) {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType(type);
        i.putExtra(Intent.EXTRA_ALLOW_MULTIPLE, allowMultiple);
        return i;
    }

    private static void done(int id, Ask k, int state) {
        boolean cancelled = false;
        if (k != null) {
            synchronized (k) {
                if (k.cancelled || asks.get(id) != k) {
                    cancelled = true;
                    for (int h : k.heldIds) release(h);
                    k.heldIds.clear();
                } else {
                    k.state = state;
                }
            }
        }
        if (!cancelled) {
            Native.tell(Native.OUTSIDE_PICK, id, state);
        }
    }

    private static void done(int id, int state) {
        done(id, asks.get(id), state);
    }

    /** MainActivity.onActivityResult: a picker answered. */
    static boolean answered(int request, int result, Intent data) {
        int id = request - REQUEST;
        Ask k = asks.get(id);
        if (k == null) return false;
        File taken = k.photo;
        k.photo = null;
        if (result != Activity.RESULT_OK || (data == null && taken == null)) {
            if (taken != null) taken.delete();
            done(id, -1);
            return true;
        }
        MainActivity act = Host.activity;
        if (act == null) {
            if (taken != null) taken.delete();
            done(id, -1);
            return true;
        }
        Context appCtx = act.getApplicationContext();
        ContentResolver cr = appCtx.getContentResolver();
        File cacheDir = appCtx.getCacheDir();
        new Thread(() -> {
            List<Uri> uris = new ArrayList<>();
            JSONArray extraSkipped = new JSONArray();
            File takenFile = taken;
            if (takenFile != null && takenFile.length() > 0) {
                long len = takenFile.length();
                if (len > MAX) {
                    Host.log("pick: " + takenFile.getName() + " is too big (" + len + " bytes)");
                    extraSkipped.put(takenFile.getName());
                } else if (k.holdAll) {
                    int h = holdStagedFile(takenFile, len);
                    synchronized (k) {
                        k.heldIds.add(h);
                        k.names.add(takenFile.getName());
                        k.bytes.add(new byte[0]);
                        k.infos.add(h + "\t" + len + "\t");
                    }
                    takenFile = null;
                } else {
                    try (InputStream in = new java.io.FileInputStream(takenFile)) {
                        ByteArrayOutputStream out = new ByteArrayOutputStream();
                        byte[] buf = new byte[1 << 16];
                        for (int r; (r = in.read(buf)) > 0; ) out.write(buf, 0, r);
                        synchronized (k) {
                            k.names.add(takenFile.getName());
                            k.bytes.add(out.toByteArray());
                            k.infos.add("");
                        }
                    } catch (Exception e) {
                        Host.log("pick: " + takenFile.getName() + ": " + e.getClass().getSimpleName());
                        extraSkipped.put(takenFile.getName());
                    }
                }
            }
            if (takenFile != null) takenFile.delete();
            if (!k.names.isEmpty() || data == null) {
                postSkipped(id, extraSkipped);
                done(id, k, k.names.isEmpty() ? -1 : 1);
                return;
            }
            if (data.getClipData() != null) {
                for (int n = 0; n < data.getClipData().getItemCount(); n++) uris.add(data.getClipData().getItemAt(n).getUri());
            } else if (data.getData() != null) {
                uris.add(data.getData());
            }
            Bitmap photo = uris.isEmpty() && data.getExtras() != null ? (Bitmap) data.getExtras().get("data") : null;
            if (photo != null) {
                String pname = "photo-" + System.currentTimeMillis() + ".jpg";
                if (k.holdAll) {
                    File stageDir = cacheDir != null ? new File(cacheDir, ShareStore.PICKED_STAGED_DIR) : null;
                    if (stageDir == null || (!stageDir.isDirectory() && !stageDir.mkdirs())) {
                        Host.log("pick: " + pname + ": cannot create staging directory");
                        extraSkipped.put(pname);
                    } else {
                        File dest = new File(stageDir, "pick-" + ShareStore.nextToken(System.currentTimeMillis()) + ".jpg");
                        try (java.io.FileOutputStream fos = new java.io.FileOutputStream(dest)) {
                            photo.compress(Bitmap.CompressFormat.JPEG, 90, fos);
                            fos.flush();
                            long len = dest.length();
                            int h = holdStagedFile(dest, len);
                            synchronized (k) {
                                k.heldIds.add(h);
                                k.names.add(pname);
                                k.bytes.add(new byte[0]);
                                k.infos.add(h + "\t" + len + "\t");
                            }
                        } catch (Exception e) {
                            dest.delete();
                            Host.log("pick: " + pname + ": " + e.getClass().getSimpleName());
                            extraSkipped.put(pname);
                        }
                    }
                } else {
                    ByteArrayOutputStream out = new ByteArrayOutputStream();
                    photo.compress(Bitmap.CompressFormat.JPEG, 90, out);
                    synchronized (k) {
                        k.names.add(pname);
                        k.bytes.add(out.toByteArray());
                        k.infos.add("");
                    }
                }
            }
            postSkipped(id, extraSkipped);
            read(id, cr, cacheDir, k, uris);
            done(id, k, k.names.isEmpty() ? -1 : 1);
        }, "invar-pick").start();
        return true;
    }

    /**
     * Each of {@code uris} read whole into the ask, or held when bigger than {@link #WHOLE} (one over 1 GiB left out).
     * Known-size files over {@link #WHOLE} register immediately as URI-backed {@link Held} handles (zero extra IPC or
     * upfront copy on pick; non-seekable pipe providers stage on demand during background {@link #read}). Unknown-size
     * document providers spill to {@code cacheDir/picked-staged/} as soon as streamed bytes exceed {@link #WHOLE}.
     */
    private static void read(int id, ContentResolver cr, File cacheDir, Ask k, List<Uri> uris) {
        File stageDir = cacheDir != null ? new File(cacheDir, ShareStore.PICKED_STAGED_DIR) : null;
        if (stageDir != null) {
            ShareStore.pruneStagedDirs(stageDir, System.currentTimeMillis(), STAGE_TTL_MS, activeStagedFiles());
        }
        JSONArray skipped = new JSONArray();
        for (Uri u : uris) {
            if (k.cancelled) break;
            if (u == null) continue;
            String name = "file";
            long size = -1;
            try (Cursor c = cr.query(u, new String[] {OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE}, null, null, null)) {
                if (c != null && c.moveToFirst()) {
                    if (!c.isNull(0)) name = c.getString(0);
                    if (!c.isNull(1)) size = c.getLong(1);
                }
            } catch (Exception e) {
                Host.log("pick: " + e.getClass().getSimpleName());
            }
            if (name == null || name.isEmpty()) name = "file";
            if (size > MAX) {
                Host.log("pick: a file (name of " + name.length() + ") is too big (" + size + " bytes)");
                skipped.put(name);
                continue;
            }
            if ((k.holdAll && size > 0) || (k.hold && size > WHOLE)) {
                int h;
                synchronized (Picks.class) {
                    h = nextHeld++;
                }
                held.put(h, new Held(u, null, size, false));
                synchronized (k) {
                    k.heldIds.add(h);
                    k.names.add(name);
                    k.bytes.add(new byte[0]);
                    k.infos.add(h + "\t" + size + "\t" + u);
                }
                continue;
            }
            if (k.holdAll && size <= 0) {
                // Strict zero-copy mode when provider reports unknown or 0 size (some cloud providers report 0 for
                // non-empty entries): stream directly to staged file using a single 64 KiB buffer (0 heap buffering)
                // so genuine 0-byte files stay 0 bytes and non-empty files get their exact real byte count.
                if (stageDir == null) {
                    skipped.put(name);
                    continue;
                }
                File dest = new File(stageDir, "pick-" + ShareStore.nextToken(System.currentTimeMillis()) + ".bin");
                try (InputStream in = cr.openInputStream(u)) {
                    if (in == null) {
                        skipped.put(name);
                        continue;
                    }
                    long written = ShareStore.streamToFile(in, dest, MAX);
                    if (written < 0) {
                        Host.log("pick: a file (name of " + name.length() + ") exceeded 1 GiB");
                        skipped.put(name);
                        continue;
                    }
                    int h = holdStagedFile(dest, written);
                    synchronized (k) {
                        k.heldIds.add(h);
                        k.names.add(name);
                        k.bytes.add(new byte[0]);
                        k.infos.add(h + "\t" + written + "\t" + u);
                    }
                } catch (Exception e) {
                    dest.delete();
                    Host.log("pick: a file (name of " + name.length() + "): " + e.getClass().getSimpleName());
                    skipped.put(name);
                }
                continue;
            }
            if (k.hold && size < 0) {
                // Unknown-size document provider: buffer up to WHOLE, spill to staged file past WHOLE.
                try (InputStream in = cr.openInputStream(u)) {
                    if (in == null) {
                        skipped.put(name);
                        continue;
                    }
                    ShareStore.SpillResult res = ShareStore.spillOrBuffer(in, stageDir, WHOLE, MAX);
                    if (res.tooLarge) {
                        Host.log("pick: a file (name of " + name.length() + ") exceeded 1 GiB");
                        skipped.put(name);
                        continue;
                    }
                    if (res.stagedFile != null) {
                        int h = holdStagedFile(res.stagedFile, res.size);
                        synchronized (k) {
                            k.heldIds.add(h);
                            k.names.add(name);
                            k.bytes.add(new byte[0]);
                            k.infos.add(h + "\t" + res.size + "\t" + u);
                        }
                    } else {
                        synchronized (k) {
                            k.names.add(name);
                            k.bytes.add(res.bytes);
                            k.infos.add("0\t" + res.bytes.length + "\t" + u);
                        }
                    }
                } catch (Exception e) {
                    Host.log("pick: a file (name of " + name.length() + "): " + e.getClass().getSimpleName());
                    skipped.put(name);
                }
                continue;
            }
            try (InputStream in = cr.openInputStream(u)) {
                if (in == null) {
                    skipped.put(name);
                    continue;
                }
                int initCap = (size > 0 && size <= WHOLE) ? (int) size : 4096;
                ByteArrayOutputStream out = new ByteArrayOutputStream(initCap);
                byte[] buf = new byte[1 << 16];
                for (int r; (r = in.read(buf)) > 0; ) {
                    out.write(buf, 0, r);
                    if (out.size() > MAX) break;
                }
                if (out.size() > MAX) {
                    skipped.put(name);
                    continue;
                }
                synchronized (k) {
                    k.names.add(name);
                    k.bytes.add(out.toByteArray());
                    k.infos.add("0\t" + out.size() + "\t" + u);
                }
            } catch (Exception e) {
                Host.log("pick: a file (name of " + name.length() + "): " + e.getClass().getSimpleName());
                skipped.put(name);
            }
        }
        postSkipped(id, skipped);
    }

    private static void postSkipped(int id, JSONArray skipped) {
        if (skipped == null || skipped.length() == 0) return;
        try {
            Native.post("system", new JSONObject()
                    .put("pick_skipped", new JSONObject().put("pick", id).put("names", skipped))
                    .toString());
        } catch (JSONException ignored) {
        }
    }

    /** A photo of the gallery (Gallery.java's content:// address) read whole, as a pick of it. */
    static synchronized int photo(String src) {
        MainActivity a = Host.activity;
        if (a == null) return 0;
        int id = next++;
        Ask k = new Ask();
        k.hold = true;
        asks.put(id, k);
        Context appCtx = a.getApplicationContext();
        ContentResolver cr = appCtx.getContentResolver();
        File cacheDir = appCtx.getCacheDir();
        new Thread(() -> {
            List<Uri> uris = new ArrayList<>();
            uris.add(Uri.parse(src));
            read(id, cr, cacheDir, k, uris);
            done(id, k.names.isEmpty() ? -1 : 1);
        }, "invar-pick").start();
        return id;
    }

    static int state(int id) {
        Ask k = asks.get(id);
        return k == null ? -1 : k.state;
    }

    static int count(int id) {
        Ask k = asks.get(id);
        return k == null ? 0 : k.names.size();
    }

    static String name(int id, int i) {
        Ask k = asks.get(id);
        return k == null || i < 0 || i >= k.names.size() ? "" : k.names.get(i);
    }

    static byte[] bytes(int id, int i) {
        Ask k = asks.get(id);
        return k == null || i < 0 || i >= k.bytes.size() ? new byte[0] : k.bytes.get(i);
    }

    static String info(int id, int i) {
        Ask k = asks.get(id);
        if (k == null || i < 0 || i >= k.infos.size()) return "";
        k.taken = true;
        return k.infos.get(i);
    }

    static void end(int id) {
        Ask k = asks.remove(id);
        if (k != null) {
            synchronized (k) {
                k.cancelled = true;
                if (!k.taken) {
                    for (int h : k.heldIds) release(h);
                    k.heldIds.clear();
                }
            }
        }
    }

    // ── a file held, as the core reads it going up (picked.read, picked.hash, picked.release) ──

    /** True when {@code err} indicates a non-seekable pipe/FIFO/virtual descriptor (ESPIPE/EINVAL/EOPNOTSUPP). */
    private static boolean isNonSeekableError(Throwable err) {
        for (Throwable t = err; t != null; t = t.getCause()) {
            if (t instanceof ErrnoException) {
                int eno = ((ErrnoException) t).errno;
                if (eno == OsConstants.ESPIPE || eno == OsConstants.EINVAL || eno == OsConstants.EOPNOTSUPP) {
                    return true;
                }
            }
            String msg = t.getMessage();
            if (msg != null && (msg.contains("ESPIPE") || msg.contains("Illegal seek"))) {
                return true;
            }
        }
        return false;
    }

    /**
     * Stages a non-seekable URI-backed {@link Held} entry to a local temp file outside {@code synchronized (h)} so
     * concurrent {@link #release(int)} calls never block behind a large copy.
     */
    private static File stageHeldUri(Held h, MainActivity a) throws java.io.IOException {
        File existing = h.stagedFile;
        if (existing != null) return existing;
        if (h.released) throw new java.io.IOException("file released");
        File stageDir = new File(a.getApplicationContext().getCacheDir(), ShareStore.PICKED_STAGED_DIR);
        File dest = new File(stageDir, "pick-" + ShareStore.nextToken(System.currentTimeMillis()) + ".bin");
        long written;
        try (InputStream in = a.getContentResolver().openInputStream(h.uri)) {
            if (in == null) throw new java.io.IOException("not readable");
            written = ShareStore.streamToFile(in, dest, MAX);
            if (written < 0) throw new java.io.IOException("file too large");
        } catch (java.io.IOException e) {
            dest.delete();
            throw e;
        }
        synchronized (h) {
            if (h.released) {
                dest.delete();
                throw new java.io.IOException("file released");
            }
            if (h.stagedFile != null) {
                dest.delete();
                return h.stagedFile;
            }
            h.stagedFile = dest;
            h.size = written;
            h.deleteOnRelease = true;
            return dest;
        }
    }

    /** Bytes [start, end) of a file held: as many as there are (fewer at its end). */
    public static byte[] read(int file, long start, long end) throws java.io.IOException {
        Held h = held.get(file);
        if (h == null) throw new java.io.IOException("no such file picked: " + file);
        if (start < 0 || end < start) throw new IllegalArgumentException("invalid range: [" + start + ", " + end + ")");
        File staged = h.stagedFile;
        if (staged != null) {
            return ShareStore.readRange(staged, h.size, start, end);
        }
        long span = Math.max(0L, Math.min(end, h.size) - start);
        if (span > Integer.MAX_VALUE) throw new java.io.IOException("range too large: " + span);
        int n = (int) span;
        if (n == 0) return new byte[0];
        MainActivity a = Host.activity;
        if (a == null) throw new java.io.IOException("host activity unavailable");
        byte[] out = new byte[n];
        try (ParcelFileDescriptor fd = a.getContentResolver().openFileDescriptor(h.uri, "r")) {
            if (fd == null) throw new java.io.IOException("not readable");
            try (java.io.FileInputStream in = new java.io.FileInputStream(fd.getFileDescriptor())) {
                java.nio.channels.FileChannel ch = in.getChannel();
                java.nio.ByteBuffer buf = java.nio.ByteBuffer.wrap(out);
                long at = start;
                while (buf.hasRemaining()) {
                    int r = ch.read(buf, at);
                    if (r <= 0) break;
                    at += r;
                }
                return buf.position() == n ? out : java.util.Arrays.copyOf(out, buf.position());
            }
        } catch (java.io.IOException seekErr) {
            if (!isNonSeekableError(seekErr)) throw seekErr;
            File fallback = stageHeldUri(h, a);
            return ShareStore.readRange(fallback, h.size, start, end);
        }
    }

    /** A file held's SHA-256 (lowercase hex), read through once. */
    public static String hash(int file) throws Exception {
        Held h = held.get(file);
        if (h == null) throw new java.io.IOException("no such file picked: " + file);
        File staged = h.stagedFile;
        if (staged != null) {
            return ShareStore.sha256(staged);
        }
        MainActivity a = Host.activity;
        if (a == null) throw new java.io.IOException("host activity unavailable");
        java.security.MessageDigest d = java.security.MessageDigest.getInstance("SHA-256");
        try (InputStream in = a.getContentResolver().openInputStream(h.uri)) {
            if (in == null) throw new java.io.IOException("not readable");
            byte[] buf = new byte[1 << 20];
            for (int r; (r = in.read(buf)) > 0; ) d.update(buf, 0, r);
        }
        StringBuilder s = new StringBuilder();
        for (byte b : d.digest()) s.append(String.format("%02x", b & 0xff));
        return s.toString();
    }

    /** A file held let go of (gone up, or taken out of the message). */
    public static void release(int file) {
        Held h = held.remove(file);
        if (h == null) return;
        File toDelete;
        synchronized (h) {
            h.released = true;
            toDelete = h.deleteOnRelease ? h.stagedFile : null;
            h.stagedFile = null;
        }
        if (toDelete != null) {
            File parent = toDelete.getParentFile();
            toDelete.delete();
            if (parent != null && !ShareStore.PICKED_STAGED_DIR.equals(parent.getName())) {
                String[] rest = parent.list();
                if (rest != null && rest.length == 0) parent.delete();
            }
        }
    }
}
