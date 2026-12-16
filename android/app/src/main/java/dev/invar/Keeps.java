package dev.invar;

import android.app.Activity;
import android.content.ActivityNotFoundException;
import android.content.ContentResolver;
import android.content.ContentUris;
import android.content.ContentValues;
import android.content.Intent;
import android.database.Cursor;
import android.net.Uri;
import android.os.Environment;
import android.provider.MediaStore;
import android.provider.OpenableColumns;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.Arrays;
import java.util.concurrent.ConcurrentHashMap;

/**
 * Files the app has read kept on the phone (src/hostapi/keep.mbt): its bytes put a part at a time into a file of the
 * cache (keeping/), then, once all there, copied into Downloads through MediaStore, nothing asked, as the app's
 * Android app's download() does; a picture into the gallery's
 * Pictures/<the app's name> the same way; or where the person chooses, the documents UI's ACTION_CREATE_DOCUMENT.
 * Copied off the main thread; MoonBit asks after each keep every frame (android_host.c).
 */
public final class Keeps {
    private Keeps() {}

    /** A keep: 0 keeping, 1 kept, 2 called off, -1 failed; where it went; its part file while it comes. */
    static final class Keep {
        volatile int state;
        volatile String where = "";
        final String name, mime;
        final int way;
        final File part;
        FileOutputStream out;
        long size;

        Keep(String name, String mime, int way, File part) {
            this.name = name;
            this.mime = mime;
            this.way = way;
            this.part = part;
        }
    }

    static final ConcurrentHashMap<Integer, Keep> keeps = new ConcurrentHashMap<>();
    private static int next = 1;
    /** Request codes of the documents UI's answers: this and the keep's id. */
    static final int REQUEST = 0x6000;

    static synchronized int begin(String name, String mime, int way) {
        Activity a = Host.activity;
        if (a == null) return 0;
        int id = next++;
        String safe = name.replace('/', '_').replace('\\', '_').trim();
        if (safe.isEmpty() || safe.equals(".") || safe.equals("..")) safe = "file";
        File dir = new File(a.getCacheDir(), "keeping/" + id);
        dir.mkdirs();
        Keep k = new Keep(safe, mime == null || mime.isEmpty() ? "application/octet-stream" : mime, way, new File(dir, safe));
        try {
            k.out = new FileOutputStream(k.part);
        } catch (IOException e) {
            Host.log("keep a file (name of " + safe.length() + "): " + e.getClass().getSimpleName());
            k.state = -1;
        }
        keeps.put(id, k);
        return id;
    }

    static int append(int id, byte[] data) {
        Keep k = keeps.get(id);
        if (k == null || k.out == null || k.state != 0) return 0;
        try {
            k.out.write(data);
            k.size += data.length;
            return 1;
        } catch (IOException e) {
            Host.log("keep a file (name of " + k.name.length() + "): " + e.getClass().getSimpleName());
            close(k);
            done(k, -1, "");
            return 0;
        }
    }

    static void finish(int id) {
        Keep k = keeps.get(id);
        if (k == null || k.out == null || k.state != 0) return;
        close(k);
        if (k.way == 2) {
            Host.main.post(() -> choose(id, k));
        } else if (k.way == 3) {
            new Thread(() -> photos(k), "invar-keep").start();
        } else {
            new Thread(() -> downloads(k), "invar-keep").start();
        }
    }

    private static void close(Keep k) {
        try {
            if (k.out != null) k.out.close();
        } catch (IOException ignored) {
        }
        k.out = null;
    }

    /** Into Downloads (MediaStore.Downloads, API 29+: no permission asked), pending until whole; the name as MediaStore made it. */
    private static void downloads(Keep k) {
        ContentResolver cr = Host.activity.getContentResolver();
        ContentValues values = new ContentValues();
        values.put(MediaStore.Downloads.DISPLAY_NAME, k.name);
        if (!k.mime.equals("application/octet-stream")) values.put(MediaStore.Downloads.MIME_TYPE, k.mime);
        values.put(MediaStore.Downloads.IS_PENDING, 1);
        Uri uri = null;
        try {
            uri = cr.insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, values);
            if (uri == null) throw new IOException("MediaStore made no entry");
            copy(cr, uri, k);
            ContentValues whole = new ContentValues();
            whole.put(MediaStore.Downloads.IS_PENDING, 0);
            cr.update(uri, whole, null, null);
            String shown = nameOf(cr, uri, k.name);
            Host.log("keep: a file (name of " + shown.length() + ", " + k.size + " bytes) in Downloads");
            done(k, 1, "Download/" + shown);
        } catch (Exception e) {
            Host.log("keep a file (name of " + k.name.length() + "): " + e.getClass().getSimpleName());
            if (uri != null) try { cr.delete(uri, null, null); } catch (Exception ignored) { }
            done(k, -1, "");
        }
    }

    /**
     * A picture or a film into the gallery (MediaStore.Images or .Video, API 29+: no permission asked), in Pictures/ or
     * Movies/ under the app's name, pending until whole; where it went said as Pictures/… or Movies/… and its name as
     * MediaStore made it. A film by its MIME type, or its name's when none is given.
     */
    private static void photos(Keep k) {
        Activity a = Host.activity;
        ContentResolver cr = a.getContentResolver();
        String guessed = java.net.URLConnection.guessContentTypeFromName(k.name);
        String mime = k.mime.startsWith("image/") || k.mime.startsWith("video/") ? k.mime
                : guessed != null && (guessed.startsWith("image/") || guessed.startsWith("video/")) ? guessed : "image/png";
        boolean film = mime.startsWith("video/");
        String dir = (film ? Environment.DIRECTORY_MOVIES : Environment.DIRECTORY_PICTURES) + "/"
                + a.getApplicationInfo().loadLabel(a.getPackageManager());
        ContentValues values = new ContentValues();
        values.put(MediaStore.MediaColumns.DISPLAY_NAME, k.name);
        values.put(MediaStore.MediaColumns.MIME_TYPE, mime);
        values.put(MediaStore.MediaColumns.RELATIVE_PATH, dir);
        values.put(MediaStore.MediaColumns.IS_PENDING, 1);
        Uri uri = null;
        try {
            uri = cr.insert(film ? MediaStore.Video.Media.EXTERNAL_CONTENT_URI : MediaStore.Images.Media.EXTERNAL_CONTENT_URI, values);
            if (uri == null) throw new IOException("MediaStore made no entry");
            copy(cr, uri, k);
            ContentValues whole = new ContentValues();
            whole.put(MediaStore.MediaColumns.IS_PENDING, 0);
            cr.update(uri, whole, null, null);
            String shown = nameOf(cr, uri, k.name);
            Host.log("keep: a file (name of " + shown.length() + ", " + k.size + " bytes) in " + dir);
            done(k, 1, dir + "/" + shown);
        } catch (Exception e) {
            Host.log("keep a file (name of " + k.name.length() + "): " + e.getClass().getSimpleName());
            if (uri != null) try { cr.delete(uri, null, null); } catch (Exception ignored) { }
            done(k, -1, "");
        }
    }

    /** The documents UI asks where (named as the file is), then the file is copied there. */
    private static void choose(int id, Keep k) {
        Activity a = Host.activity;
        Intent i = new Intent(Intent.ACTION_CREATE_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType(k.mime)
                .putExtra(Intent.EXTRA_TITLE, k.name);
        try {
            a.startActivityForResult(i, REQUEST + id);
        } catch (ActivityNotFoundException | NullPointerException e) {
            Host.log("keep: no documents UI: " + e);
            done(k, -1, "");
        }
    }

    /** MainActivity.onActivityResult: the documents UI answered. */
    static boolean answered(int request, int result, Intent data) {
        int id = request - REQUEST;
        Keep k = keeps.get(id);
        if (k == null || request < REQUEST || request >= REQUEST + 0x1000) return false;
        if (result != Activity.RESULT_OK || data == null || data.getData() == null) {
            done(k, 2, "");
            return true;
        }
        Uri uri = data.getData();
        ContentResolver cr = Host.activity.getContentResolver();
        new Thread(() -> {
            try {
                copy(cr, uri, k);
                String shown = nameOf(cr, uri, k.name);
                Host.log("keep: a file (name of " + shown.length() + ", " + k.size + " bytes) where chosen");
                done(k, 1, shown);
            } catch (Exception e) {
                Host.log("keep a file (name of " + k.name.length() + "): " + e.getClass().getSimpleName());
                done(k, -1, "");
            }
        }, "invar-keep").start();
        return true;
    }

    private static void copy(ContentResolver cr, Uri uri, Keep k) throws IOException {
        try (OutputStream out = cr.openOutputStream(uri, "w"); InputStream in = new FileInputStream(k.part)) {
            if (out == null) throw new IOException("no stream for " + uri);
            byte[] buf = new byte[1 << 16];
            for (int r; (r = in.read(buf)) > 0; ) out.write(buf, 0, r);
        }
    }

    private static String nameOf(ContentResolver cr, Uri uri, String fallback) {
        try (Cursor c = cr.query(uri, new String[] {OpenableColumns.DISPLAY_NAME}, null, null, null)) {
            if (c != null && c.moveToFirst() && !c.isNull(0)) return c.getString(0);
        } catch (Exception ignored) {
        }
        return fallback;
    }

    private static void drop(Keep k) {
        k.part.delete();
        File dir = k.part.getParentFile();
        if (dir != null) dir.delete();
    }

    private static void done(Keep k, int state, String where) {
        drop(k);
        k.where = where;
        k.state = state;
        Host.requestFrame();
    }

    static int state(int id) {
        Keep k = keeps.get(id);
        return k == null ? -1 : k.state;
    }

    static String where(int id) {
        Keep k = keeps.get(id);
        return k == null ? "" : k.where;
    }

    /**
     * Bytes {@code start} to {@code end} of a file kept in Downloads, read back ({@code where} as a keep said it:
     * "Download/" and its name as MediaStore made it, an entry of this app's): null when it is no longer there, or it
     * was kept where the person chose (theirs, named only). The the app client core's downloads read a chat's file
     * saved here from here (CoreHost's kept.read).
     */
    public static byte[] read(String where, long start, long end) {
        String in = Environment.DIRECTORY_DOWNLOADS + "/";
        MainActivity a = Host.activity;
        if (where == null || a == null || !where.startsWith(in) || start < 0 || end < start || (end - start) > Integer.MAX_VALUE) {
            return null;
        }
        ContentResolver cr = a.getContentResolver();
        String[] cols = {MediaStore.Downloads._ID, MediaStore.Downloads.SIZE};
        String which = MediaStore.Downloads.DISPLAY_NAME + " = ? AND " + MediaStore.Downloads.RELATIVE_PATH + " = ?";
        try (Cursor c = cr.query(MediaStore.Downloads.EXTERNAL_CONTENT_URI, cols, which, new String[] {where.substring(in.length()), in}, null)) {
            if (c == null || !c.moveToFirst()) return null;
            long size = c.isNull(1) ? -1L : c.getLong(1);
            long requested = end - start;
            if (size >= 0L) {
                if (start >= size) return new byte[0];
                requested = Math.min(requested, size - start);
            }
            int want = (int) requested;
            if (want == 0) return new byte[0];
            Uri uri = ContentUris.withAppendedId(MediaStore.Downloads.EXTERNAL_CONTENT_URI, c.getLong(0));
            try (InputStream s = cr.openInputStream(uri)) {
                if (s == null) return null;
                for (long skipped = 0; skipped < start;) {
                    long n = s.skip(start - skipped);
                    if (n <= 0) return null;
                    skipped += n;
                }
                java.io.ByteArrayOutputStream out = new java.io.ByteArrayOutputStream(Math.min(want, 65536));
                byte[] buf = new byte[Math.min(want, 65536)];
                int remaining = want;
                while (remaining > 0) {
                    int n = s.read(buf, 0, Math.min(buf.length, remaining));
                    if (n < 0) break;
                    out.write(buf, 0, n);
                    remaining -= n;
                }
                return out.toByteArray();
            }
        } catch (Exception e) {
            Host.log("keep: a file (of " + where.length() + ") not read back: " + e.getClass().getSimpleName());
            return null;
        }
    }

    /** Let go of; one still coming is called off, its part file removed (one being copied finishes on its own). */
    static void end(int id) {
        Keep k = keeps.remove(id);
        if (k != null && k.out != null) {
            close(k);
            drop(k);
        }
    }
}
