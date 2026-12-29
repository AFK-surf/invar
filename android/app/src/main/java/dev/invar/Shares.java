package dev.invar;

import android.content.ActivityNotFoundException;
import android.content.ClipData;
import android.content.ContentProvider;
import android.content.ContentResolver;
import android.content.ContentValues;
import android.content.Context;
import android.content.Intent;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.net.Uri;
import android.os.Build;
import android.os.ParcelFileDescriptor;
import android.provider.OpenableColumns;

import java.io.File;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.io.InputStream;
import java.util.ArrayList;
import java.util.List;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

/**
 * Sharing out and in (@hostapi.share, @hostapi.shared_in):
 * - Outgoing files are written into unique per-share directories ({@code cacheDir/shared/<token>/payload} +
 *   {@code name}) served via {@link Files} ({@code content://<pkg>.shared/item/<token>/<segment>}) so consecutive
 *   shares (same-name or different-name) never clobber earlier recipients, dotfiles such as {@code .gitignore} are
 *   preserved cleanly, and 0-byte files share as real file attachments.
 * - Incoming shares stream each attachment directly to disk with a fixed 64 KiB buffer (zero heap amplification on
 *   large videos up to 1 GiB); files over {@link Picks#WHOLE} are exposed via {@link Picks#holdStagedFile} ({@code held}
 *   in the JSON payload), and skipped/oversized/unreadable attachments are reported in {@code missing}.
 */
final class Shares {
    private static final Object IN_LOCK = new Object();

    private static final class StagedIn {
        final File file;
        final int heldId;
        boolean consumed;

        StagedIn(File file, int heldId) {
            this.file = file;
            this.heldId = heldId;
        }
    }

    /** What was shared in, as JSON text ({text, title, files: [{name, type, size, held?}], missing?}); taken once. */
    static volatile String sharedIn;
    /** Staged files for the pending untaken {@link #sharedIn}. */
    private static StagedIn[] pendingItems = new StagedIn[0];
    /** Staged files for the most recently taken {@link #sharedIn}, read on demand by {@link #sharedFile(int)}. */
    private static StagedIn[] takenItems = new StagedIn[0];
    /** Those of them that the app does not have yet. */
    static final SharesWaiting waiting = new SharesWaiting();
    /** The cache's directory of the pictures put on the clipboard (Device.clipSet), read through Files too. */
    static final String CLIPS = "screen-clips";
    /** The cache's directory of a photo the camera writes whole for the composer (Picks: ACTION_IMAGE_CAPTURE's
     * EXTRA_OUTPUT), written and read through Files: <authority>/camera/<name>. */
    static final String CAMERA = "camera";
    /** A file shared in is accepted up to 1 GiB. */
    private static final long MAX = 1L << 30;
    /** Staged incoming share files older than 24 hours that are no longer held are pruned. */
    private static final long IN_TTL_MS = 24L * 60L * 60L * 1000L;

    /**
     * MainActivity: an ACTION_SEND or ACTION_SEND_MULTIPLE, kept for the app: its words, the subject the app gave with
     * them, and its files (EXTRA_STREAM, or the clip the system made of it), streamed to disk off the main thread. It
     * is known by the moment it came ({@link SharesWaiting}).
     */
    static void take(Intent intent, long came) {
        if (intent == null) return;
        String action = intent.getAction();
        if (!Intent.ACTION_SEND.equals(action) && !Intent.ACTION_SEND_MULTIPLE.equals(action)) return;
        CharSequence text = intent.getCharSequenceExtra(Intent.EXTRA_TEXT);
        String words = text == null ? "" : text.toString().trim();
        String subject = intent.getStringExtra(Intent.EXTRA_SUBJECT);
        List<Uri> uris = streams(intent);
        if (words.isEmpty() && uris.isEmpty()) return;
        MainActivity a = Host.activity;
        if (a == null && !uris.isEmpty()) return;
        waiting.comes(came);
        if (uris.isEmpty()) {
            keep(came, words, subject, new JSONArray(), new JSONArray(), new StagedIn[0]);
            return;
        }
        Context appCtx = a.getApplicationContext();
        ContentResolver cr = appCtx.getContentResolver();
        File cacheDir = appCtx.getCacheDir();
        new Thread(() -> {
            File stageRoot = new File(cacheDir, ShareStore.SHARED_IN_DIR);
            ShareStore.pruneStagedDirs(stageRoot, System.currentTimeMillis(), IN_TTL_MS, Picks.activeStagedFiles());
            File batchDir = new File(stageRoot, ShareStore.nextToken(System.currentTimeMillis()));
            JSONArray files = new JSONArray();
            JSONArray missing = new JSONArray();
            List<StagedIn> staged = new ArrayList<>();
            int idx = 0;
            for (Uri u : uris) {
                String name = "file";
                long size = -1;
                try (Cursor c = cr.query(u, new String[] {OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE}, null, null, null)) {
                    if (c != null && c.moveToFirst()) {
                        if (!c.isNull(0)) name = c.getString(0);
                        if (!c.isNull(1)) size = c.getLong(1);
                    }
                } catch (Exception e) {
                    Host.log("shared in: " + e.getClass().getSimpleName());
                }
                if (name == null || name.isEmpty()) name = "file";
                if (size > MAX) {
                    Host.log("shared in: a file (name of " + name.length() + ") is too big (" + size + " bytes)");
                    missing.put(name);
                    continue;
                }
                File dest = new File(batchDir, (idx++) + ".bin");
                try (InputStream in = cr.openInputStream(u)) {
                    if (in == null) {
                        Host.log("shared in: a file (name of " + name.length() + "): stream unavailable");
                        missing.put(name);
                        continue;
                    }
                    long written = ShareStore.streamToFile(in, dest, MAX);
                    if (written < 0) {
                        Host.log("shared in: a file (name of " + name.length() + ") exceeded 1 GiB while streaming");
                        missing.put(name);
                        continue;
                    }
                    String type = cr.getType(u);
                    JSONObject entry = new JSONObject()
                            .put("name", name)
                            .put("type", type == null ? "" : type)
                            .put("size", written);
                    if (written > Picks.WHOLE) {
                        int hid = Picks.holdStagedFile(dest, written);
                        entry.put("held", hid);
                        staged.add(new StagedIn(dest, hid));
                    } else {
                        staged.add(new StagedIn(dest, 0));
                    }
                    files.put(entry);
                } catch (Exception e) {
                    dest.delete();
                    Host.log("shared in: a file (name of " + name.length() + "): " + e.getClass().getSimpleName());
                    missing.put(name);
                }
            }
            if (files.length() == 0) {
                ShareStore.deleteRecursively(batchDir);
            }
            if (words.isEmpty() && files.length() == 0 && missing.length() == 0) {
                waiting.isCopied(came, false);
                return;
            }
            keep(came, words, subject, files, missing, staged.toArray(new StagedIn[0]));
        }, "invar-shared-in").start();
    }

    /** The files an intent shares: the clip the system made of its streams, else EXTRA_STREAM itself (one or a list). */
    private static List<Uri> streams(Intent intent) {
        List<Uri> out = new ArrayList<>();
        ClipData clip = intent.getClipData();
        if (clip != null) {
            for (int i = 0; i < clip.getItemCount(); i++) if (clip.getItemAt(i).getUri() != null) out.add(clip.getItemAt(i).getUri());
        }
        if (!out.isEmpty()) return out;
        if (Intent.ACTION_SEND_MULTIPLE.equals(intent.getAction())) {
            List<Uri> list = Build.VERSION.SDK_INT >= 33 ? intent.getParcelableArrayListExtra(Intent.EXTRA_STREAM, Uri.class) : legacyList(intent);
            if (list != null) for (Uri u : list) if (u != null) out.add(u);
        } else {
            Uri u = Build.VERSION.SDK_INT >= 33 ? intent.getParcelableExtra(Intent.EXTRA_STREAM, Uri.class) : legacyOne(intent);
            if (u != null) out.add(u);
        }
        return out;
    }

    @SuppressWarnings("deprecation")
    private static List<Uri> legacyList(Intent intent) {
        return intent.getParcelableArrayListExtra(Intent.EXTRA_STREAM);
    }

    @SuppressWarnings("deprecation")
    private static Uri legacyOne(Intent intent) {
        return intent.getParcelableExtra(Intent.EXTRA_STREAM);
    }

    private static void cleanupItems(StagedIn[] items, boolean releaseHeld) {
        if (items == null) return;
        for (StagedIn item : items) {
            if (item == null || item.consumed) continue;
            item.consumed = true;
            if (item.heldId > 0) {
                if (releaseHeld) {
                    Picks.release(item.heldId);
                }
            } else if (item.file != null) {
                File parent = item.file.getParentFile();
                item.file.delete();
                if (parent != null) {
                    String[] rest = parent.list();
                    if (rest != null && rest.length == 0) parent.delete();
                }
            }
        }
    }

    private static void keep(long came, String words, String subject, JSONArray files, JSONArray missing, StagedIn[] items) {
        try {
            JSONObject o = new JSONObject().put("text", words);
            if (subject != null && !subject.trim().isEmpty() && !subject.trim().equals(words)) o.put("title", subject.trim());
            if (files.length() > 0) o.put("files", files);
            if (missing != null && missing.length() > 0) o.put("missing", missing);
            StagedIn[] replaced = items;
            synchronized (IN_LOCK) {
                if (waiting.isCopied(came, true)) {
                    replaced = pendingItems;
                    pendingItems = items;
                    sharedIn = o.toString();
                }
            }
            // Untaken batch replaced before the app saw it (this one, where a newer one is there): release held handles and
            // delete staged files.
            cleanupItems(replaced, true);
            if (replaced == items) {
                Host.log("shared in: a newer one is there");
                return;
            }
            Host.log("shared in: " + words.length() + " characters"
                    + (subject != null ? " (subject of " + subject.length() + ")" : "")
                    + (files.length() > 0 ? ", " + files.length() + " files" : "")
                    + (missing != null && missing.length() > 0 ? ", " + missing.length() + " missing" : ""));
            Host.requestFrame();
        } catch (JSONException ignored) {
            waiting.isCopied(came, false);
            cleanupItems(items, true);
        }
    }

    static String sharedIn() {
        String s;
        StagedIn[] previousTaken = null;
        synchronized (IN_LOCK) {
            s = sharedIn;
            if (s == null) return null;
            sharedIn = null;
            waiting.isTaken();
            previousTaken = takenItems;
            takenItems = pendingItems;
            pendingItems = new StagedIn[0];
        }
        // Previous taken batch: delete any unconsumed small staged files, but leave held handles owned by the caller.
        cleanupItems(previousTaken, false);
        return s;
    }

    /**
     * The i-th file of what was shared in, taken once (empty after, or for none).
     * Callers aware of {@code held} stream files {@code > Picks.WHOLE} via {@code Picks.read}/{@code release} and skip
     * calling this method; legacy callers that still invoke {@code sharedFile(i)} on a held entry atomically detach it
     * from {@link Picks} and read+delete the staged file once (catching OOM cleanly so neither heap nor disk leaks).
     */
    static byte[] sharedFile(int i) {
        StagedIn item;
        synchronized (IN_LOCK) {
            if (i < 0 || i >= takenItems.length) return new byte[0];
            item = takenItems[i];
            if (item == null || item.consumed) return new byte[0];
            item.consumed = true;
            takenItems[i] = null;
        }
        File target = item.heldId > 0 ? Picks.detachStagedFile(item.heldId) : item.file;
        if (target == null) return new byte[0];
        try {
            return ShareStore.readAndDeleteStaged(target, MAX);
        } catch (IOException | OutOfMemoryError e) {
            Host.log("shared in read failed: " + e.getClass().getSimpleName());
            return new byte[0];
        }
    }

    /** Words, or a file of `data` named `name` (`mime`), handed to the system's share sheet; false when no app takes it. */
    static boolean share(String text, String name, String mime, byte[] data) {
        Context c = Host.activity;
        if (c == null) return false;
        String shareName = name == null ? "" : name;
        ShareStore.StagedOut staged = null;
        try {
            if (data != null && !shareName.isEmpty()) {
                staged = ShareStore.stageOut(c.getCacheDir(), shareName, data, System.currentTimeMillis());
            }
            if (launch(c, text, shareName, mime, staged)) return true;
        } catch (IOException | RuntimeException e) {
            Host.log("share: " + e.getClass().getSimpleName());
        }
        abortLater(staged);
        return false;
    }

    private static void abortLater(ShareStore.StagedOut staged) {
        if (staged != null) KeepStage.runCleanup(() -> ShareStore.abortStageOut(staged));
    }

    private static void failed(ShareStore.StagedOut staged, String name, String reason) {
        abortLater(staged);
        try {
            Native.post("system", new JSONObject()
                    .put("share_failed", new JSONObject().put("name", name).put("reason", reason)).toString());
        } catch (JSONException ignored) {
        }
    }

    private static boolean launch(Context c, String text, String name, String mime, ShareStore.StagedOut staged) {
        Intent send = new Intent(Intent.ACTION_SEND);
        if (staged != null) {
            Uri uri = new Uri.Builder()
                    .scheme("content")
                    .authority(c.getPackageName() + ".shared")
                    .appendPath(ShareStore.ITEM_PREFIX)
                    .appendPath(staged.token)
                    .appendPath(staged.uriSegment)
                    .build();
            String resolvedMime = (mime == null || mime.isEmpty()) ? "application/octet-stream" : mime;
            send.setType(resolvedMime)
                    .putExtra(Intent.EXTRA_STREAM, uri)
                    .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
            send.setClipData(ClipData.newRawUri(staged.displayName, uri));
        } else {
            send.setType("text/plain").putExtra(Intent.EXTRA_TEXT, text == null ? "" : text);
        }
        Intent chooser = Intent.createChooser(send, null).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        // Let a scripted run finish before the chooser covers the app.
        boolean scripted = Env.get("INVAR_DRIVE_B64") != null || Env.get("INVAR_DRIVE") != null;
        return Host.mainHandler().postDelayed(() -> {
            Context front = Host.activity;
            if (front == null) {
                failed(staged, name, "not_in_front");
                return;
            }
            try {
                front.startActivity(chooser);
            } catch (RuntimeException e) {
                failed(staged, name, e instanceof ActivityNotFoundException ? "no_app" : "launch_failed");
            }
        }, scripted ? 1500 : 0);
    }

    private static final class PendingShare {
        final String name, mime;
        final ShareStore.StagedOut staged;
        final KeepStage stage;

        PendingShare(String name, String mime, ShareStore.StagedOut staged) {
            this.name = name;
            this.mime = mime;
            this.staged = staged;
            stage = new KeepStage(staged.payload, file -> {
                ShareStore.prepareStageOut(staged, System.currentTimeMillis());
                return new java.io.FileOutputStream(file);
            });
        }

        void ready() {
            try {
                ShareStore.finishStageOut(staged);
                Context c = Host.activity;
                if (c == null) failed(staged, name, "not_in_front");
                else if (!launch(c, "", name, mime, staged)) failed(staged, name, "launch_failed");
            } catch (IOException | RuntimeException e) {
                failed(staged, name, "stage_failed");
            }
        }
    }

    private static final java.util.Map<Integer, PendingShare> outgoing = new java.util.HashMap<>();
    private static int nextShare;

    static int shareBegin(String name, String mime) {
        MainActivity c = Host.activity;
        if (c == null || c.keepCache == null || name == null || name.isEmpty()) return 0;
        ShareStore.StagedOut staged = null;
        try {
            staged = ShareStore.reserveStageOut(c.keepCache, name, System.currentTimeMillis());
            synchronized (outgoing) {
                int id = ++nextShare;
                outgoing.put(id, new PendingShare(name, mime, staged));
                return id;
            }
        } catch (IOException | RuntimeException e) {
            abortLater(staged);
            return 0;
        }
    }

    static boolean shareAppend(int id, byte[] chunk) {
        synchronized (outgoing) {
            PendingShare item = outgoing.get(id);
            return item != null && item.stage.append(chunk);
        }
    }

    static boolean shareFinish(int id) {
        PendingShare item;
        synchronized (outgoing) { item = outgoing.remove(id); }
        if (item == null) return false;
        item.stage.finish(item::ready, () -> failed(item.staged, item.name, "stage_failed"));
        return true;
    }

    static void shareEnd(int id) {
        PendingShare item;
        synchronized (outgoing) { item = outgoing.remove(id); }
        if (item == null) return;
        item.stage.cancel(() -> ShareStore.abortStageOut(item.staged));
    }

    /**
     * The files handed to another app: read only, from unique per-share directories under the cache's shared/,
     * clipboard pictures under screen-clips/, and camera captures under camera/.
     */
    public static final class Files extends ContentProvider {
        @Override
        public boolean onCreate() {
            return true;
        }

        private File fileOf(Uri uri) throws FileNotFoundException {
            Context c = getContext();
            if (c == null || uri == null) throw new FileNotFoundException();
            return ShareStore.resolveOut(c.getCacheDir(), uri.getPathSegments(), CLIPS, CAMERA);
        }

        @Override
        public ParcelFileDescriptor openFile(Uri uri, String mode) throws FileNotFoundException {
            if (!"r".equals(mode)) {
                // (only the camera's photo is written, into the empty file Picks made for it)
                List<String> path = uri.getPathSegments();
                if (path.size() != 2 || !CAMERA.equals(path.get(0))) throw new SecurityException("read only");
                return ParcelFileDescriptor.open(fileOf(uri), ParcelFileDescriptor.parseMode(mode));
            }
            return ParcelFileDescriptor.open(fileOf(uri), ParcelFileDescriptor.MODE_READ_ONLY);
        }

        @Override
        public Cursor query(Uri uri, String[] projection, String selection, String[] args, String sort) {
            try {
                Context c = getContext();
                File f = fileOf(uri);
                String display = ShareStore.displayNameOf(c != null ? c.getCacheDir() : null, uri.getPathSegments(), f);
                MatrixCursor m = new MatrixCursor(new String[] {OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE});
                m.addRow(new Object[] {display, f.length()});
                return m;
            } catch (FileNotFoundException e) {
                return null;
            }
        }

        @Override
        public String getType(Uri uri) {
            Context c = getContext();
            String display = null;
            if (c != null && uri != null) {
                display = ShareStore.displayNameOf(c.getCacheDir(), uri.getPathSegments(), null);
            }
            if (display == null || "file".equals(display)) {
                display = uri != null ? uri.getLastPathSegment() : null;
            }
            String ext = ShareStore.mimeExtensionOf(display);
            String t = ext.isEmpty() ? null : android.webkit.MimeTypeMap.getSingleton().getMimeTypeFromExtension(ext);
            return t == null ? "application/octet-stream" : t;
        }

        @Override
        public Uri insert(Uri uri, ContentValues values) {
            return null;
        }

        @Override
        public int delete(Uri uri, String selection, String[] args) {
            return 0;
        }

        @Override
        public int update(Uri uri, ContentValues values, String selection, String[] args) {
            return 0;
        }
    }
}
